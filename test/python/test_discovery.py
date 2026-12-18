"""Offline HTTPS integration tests for the native discovery functions."""

import csv
import json
import os
from pathlib import Path
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler
from urllib.parse import parse_qs, quote, urlsplit

EXTENSION = Path(sys.argv.pop(1)).resolve()
BUCKET_HOST = "fixture-123.cos.ap-shanghai.myqcloud.com"
HOSTS = ("sts.tencentcloudapi.com", "tccatalog.tencentcloudapi.com", "service.cos.myqcloud.com", BUCKET_HOST)
ROLE = "qcs::cam::uin/12345678:roleName/FixtureRole"
REGION = "ap-shanghai"


class HTTPSProxy(socketserver.StreamRequestHandler):
    """Terminate CONNECT locally. All provider URLs and TLS checks stay enabled."""

    def handle(self):
        line = self.rfile.readline().decode("ascii").split()
        if len(line) != 3 or line[0] != "CONNECT" or line[1] not in {f"{h}:443" for h in HOSTS}:
            self.wfile.write(b"HTTP/1.1 502 Bad Gateway\r\n\r\n")
            return
        while self.rfile.readline() not in (b"\r\n", b""):
            pass
        self.wfile.write(b"HTTP/1.1 200 Connection established\r\n\r\n")
        with self.server.tls.wrap_socket(self.request, server_side=True) as connection:
            Service(connection, self.client_address, self.server)


class Service(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, payload, status=200, request_id="fixture"):
        if isinstance(payload, dict):
            payload = json.dumps({"Response": payload}).encode()
        self.send_response(status)
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("x-cos-request-id", request_id)
        self.end_headers()
        self.wfile.write(payload)

    def do_POST(self):
        action = self.headers["X-TC-Action"]
        payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        token = self.headers.get("X-TC-Token")
        self.server.calls.append((action, payload, token))
        if action == "GetCallerIdentity":
            if self.server.mode == "denied":
                self.reply({"Error": {"Code": "AuthFailure.UnauthorizedOperation"},
                            "RequestId": "sts-denied"}, status=403)
            else:
                self.reply({"AccountId": "123", "UserId": "456", "PrincipalId": "456",
                            "Arn": "qcs::cam::123:uin/456", "Type": "CAMUser", "RequestId": "sts-ok"})
        elif action == "AssumeRole":
            self.server.assumes += 1
            number = self.server.assumes
            expires = int(time.time()) + (30 if number == 1 else 3600)
            self.reply({"ExpiredTime": expires, "Credentials": {"TmpSecretId": f"id-{number}",
                        "TmpSecretKey": f"key-{number}", "Token": f"token-{number}"}})
        elif action == "DescribeCatalogNames":
            if self.server.mode == "regional_error" and self.headers["X-TC-Region"] == "ap-beijing":
                self.reply({"Error": {"Code": "UnauthorizedOperation"}, "RequestId": "regional-denied"})
            elif self.server.mode == "retry_fail" or (
                self.server.mode == "retry_once" and
                sum(c[0] == action for c in self.server.calls) == 1
            ):
                self.reply({"Error": {"Code": "InternalError"}, "RequestId": "catalog-retry"}, status=503)
            elif self.server.mode == "empty":
                self.reply({"CatalogNames": []})
            else:
                self.reply({"CatalogNames": [{"Name": f"catalog-{i}"} for i in range(2)]})
        elif action in ("DescribeTableInfo", "DescribeTableNames") and payload["CatalogName"] == "vol":
            self.reply({"Error": {"Code": "FailedOperation.MetalakeUnsupportedOperationError"}})
        elif action == "DescribeVolume":
            self.reply({"Volume": {"Name": payload["VolumeName"], "Type": "managed",
                                   "StorageLocation": "cosn://fixture/sales/raw",
                                   "Audit": {"Creator": "owner", "LastModifier": "editor"}}})
        elif action == "DescribeVolumeNames":
            self.reply({"VolumeNames": [{"Name": "raw"}]})
        elif action == "DescribeCatalog":
            index = int(payload["CatalogName"][-1])
            self.reply({"Catalog": {"Id": str(index), "Name": payload["CatalogName"],
                                    "Type": ("LAKEHOUSE", "OTHER")[index], "Status": 2,
                                    "Audit": {"CreatedAt": 1788939063514, "LastModifiedAt": 1789357648921}}})
        elif action in ("DescribeSchemaNames", "DescribeTableNames"):
            field, names = (("SchemaNames", ["default", "sales"]) if action == "DescribeSchemaNames"
                            else ("TableNames", ["orders", "nation"] if payload["SchemaName"] == "sales" else []))
            if self.server.mode == "repeat":
                names *= 2
            self.reply({field: [{"Name": name} for name in names], "RequestId": "names-ok"})
        elif action == "DescribeSchema":
            self.reply({"Schema": {"Name": payload["SchemaName"], "Audit": {"Creator": "fixture"},
                                   "Properties": [{"Key": "location", "Value": "cos://fixture/schema"}]},
                        "RequestId": "schema-ok"})
        elif action == "DescribeTableInfo":
            if self.server.mode == "denied":
                self.reply({"Error": {"Code": "UnauthorizedOperation"}, "RequestId": "table-denied"})
            else:
                if self.server.mode == "batch_tables":
                    self.server.barrier.wait(timeout=5)
                elif self.server.mode == "refill_tables":
                    self.server.visit_table(payload["TableName"])
                lance = payload["TableName"] == "lance"
                columns = [{"Name": "id", "Type": "integer", "TypeText": "int", "Comment": "",
                            "Nullable": False, "IsPrimaryKey": True}] if not lance else []
                if self.server.mode == "bad_metadata":
                    columns = [{"Type": "unsupported"}]
                storage_property = {"Key": "lance.manifest-location" if lance else "metadata_location",
                                    "Value": "manifest.lance" if lance else "cosn://fixture/metadata.json"}
                self.reply({"Table": {"Name": payload["TableName"], "TableType": "Managed", "FormatType": "v2", "TableMode": "",
                                      "TableFormat": "Lance" if lance else "TCIceberg", "Columns": columns,
                                      "Properties": [{"Key": "location", "Value": "cosn://fixture/table"},
                                                     storage_property, {"Key": "parquet.compression", "Value": "zstd"},
                                                     {"Key": "field.delim", "Value": "9"}]},
                            "RequestId": "table-ok"})
        else:
            self.reply({"Error": {"Code": "UnexpectedAction"}}, status=400)

    def list_objects(self):
        params = parse_qs(urlsplit(self.path).query)
        self.server.calls.append(("ListObjects", params, self.headers.get("x-cos-security-token")))
        prefix = params.get("prefix", [""])[0]
        keys = [("sales/raw/", 0), ("sales/raw/a + &.parquet", 7), ("sales/raw/sub/中文.parquet", 11),
                ("sales/raw/sub/b.csv", 3), ("sales/raw2/other.parquet", 20)]
        entries = {}
        for key, size in keys:
            if not key.startswith(prefix):
                continue
            tail = key[len(prefix):]
            if params.get("delimiter") == ["/"] and "/" in tail:
                folder = prefix + tail.split("/")[0] + "/"
                entries[folder] = f"<CommonPrefixes><Prefix>{quote(folder)}</Prefix></CommonPrefixes>"
            else:
                entries[key] = (f"<Contents><Key>{quote(key)}</Key><Size>{size}</Size>"
                                "<LastModified>2026-01-02T03:04:05.000Z</LastModified></Contents>")
        keys = sorted(k for k in entries if k > params.get("marker", [""])[0])
        page = "<IsTruncated>false</IsTruncated>"
        if len(keys) > 1 or self.server.mode == "repeat":
            marker = "repeat" if self.server.mode == "repeat" else keys[0]
            page = f"<IsTruncated>true</IsTruncated><NextMarker>{quote(marker)}</NextMarker>"
        content = entries[keys[0]] if keys else ""
        self.reply(f"<ListBucketResult><EncodingType>url</EncodingType>{content}{page}</ListBucketResult>".encode())

    def do_GET(self):
        if self.headers["Host"] == BUCKET_HOST:
            return self.list_objects()
        query = parse_qs(urlsplit(self.path).query)
        self.server.calls.append(("ListBuckets", query, self.headers.get("x-cos-security-token")))
        if self.server.mode == "denied":
            self.reply(b"<Error><Code>AccessDenied</Code></Error>", status=403, request_id="cos-denied")
            return
        if self.server.mode == "empty":
            self.reply(b"<ListAllMyBucketsResult><Buckets/></ListAllMyBucketsResult>")
            return
        marker = query.get("marker")
        name = "second" if marker else "first"
        if self.server.mode == "repeat" or not marker:
            page = "<IsTruncated>true</IsTruncated><NextMarker>next&amp;+</NextMarker>"
        else:
            page = "<IsTruncated>false</IsTruncated>"
        self.reply((f"<ListAllMyBucketsResult>{page}<Buckets><Bucket><Name>{name}-1250000000</Name>"
                    f"<Location>{REGION}</Location><CreationDate>2025-01-01T01:23:45.000Z</CreationDate>"
                    "</Bucket></Buckets></ListAllMyBucketsResult>").encode())


class DiscoveryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.folder = Path(cls.temp.name)
        cert, key = cls.folder / "fixture.crt", cls.folder / "fixture.key"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", f"/CN={HOSTS[0]}", "-addext",
                        "subjectAltName=" + ",".join(f"DNS:{host}" for host in HOSTS),
                        "-keyout", str(key), "-out", str(cert)], capture_output=True, check=True)
        class FixtureServer(socketserver.ThreadingTCPServer):
            request_queue_size = 32

        server = FixtureServer(("127.0.0.1", 0), HTTPSProxy)
        cls.server = server
        server.tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        server.tls.load_cert_chain(cert, key)
        cls.env = {k: v for k, v in os.environ.items()
                   if not k.startswith(("TENCENTCLOUD_", "TKE_")) and k != "TCCLI_PROFILE"}
        cls.env.update(HTTPS_PROXY=f"http://127.0.0.1:{server.server_address[1]}", NO_PROXY="", no_proxy="",
                       SSL_CERT_FILE=str(cert), TENCENTCLOUD_REGION=REGION)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        cls.addClassCleanup(server.server_close)
        cls.addClassCleanup(server.shutdown)
        config = cls.folder / ".tccli"
        config.mkdir()
        (config / "fixture.credential").write_text(json.dumps({"secretId": "fixture-id", "secretKey": "fixture-key",
                                                                 "role-arn": ROLE}))
        (config / "fixture.configure").write_text(json.dumps({"region": REGION}))

    def setUp(self):
        self.server.calls = []
        self.server.mode = "ok"
        self.server.assumes = 0

    def execute(self, sql, **env):
        extension = str(EXTENSION).replace("'", "''")
        extension_dir = os.environ.get("DUCKDB_EXTENSION_DIRECTORY", str(Path.home() / ".duckdb/extensions"))
        prefix = (f"SET home_directory='{self.folder}'; SET extension_directories=['{extension_dir}']; "
                  f"LOAD '{extension}'; LOAD httpfs; SET http_proxy='{self.env['HTTPS_PROXY']}'; "
                  f"SET ca_cert_file='{self.folder / 'fixture.crt'}'; ")
        return subprocess.run([os.environ.get("DUCKDB_CLI", "duckdb"), "-init", os.devnull, "-unsigned",
                               "-batch", "-bail", "-csv", "-noheader", ":memory:", "-c", prefix + sql],
                              env={**self.env, **env}, capture_output=True, text=True, timeout=40)

    def run_sql(self, sql, prefix="", **env):
        result = self.execute(prefix + sql, **env)
        self.assertEqual(result.returncode, 0, result.stderr)
        # The CLI can emit a terminal reset before the first CSV row.
        return list(csv.reader(result.stdout.replace("\x1b[00m", "").splitlines()))

    def test_explicit_selection_and_access(self):
        config = "TYPE tencentcloud, PROVIDER config, KEY_ID 'ephemeral-id', SECRET 'ephemeral-key', REGION 'ap-shanghai'"
        setup = f"CREATE SECRET a ({config}); CREATE SECRET foreign_cos (TYPE cos, REGION 'ap-shanghai'); "
        rows = self.run_sql("SELECT type, arn FROM tencentcloud_identity();", prefix=setup)
        self.assertEqual(rows[-1], ["CAMUser", "qcs::cam::123:uin/456"])
        for query, message in [
            ("FROM tencentcloud_identity(secret := 'foreign_cos');", "TYPE tencentcloud"),
            ("FROM tencentcloud_identity(secret := 'missing');", "TYPE tencentcloud"),
            (f"CREATE SECRET b ({config}); FROM tencentcloud_identity();", "Multiple Tencent Cloud identities"),
            ("PREPARE id AS FROM tencentcloud_identity(secret := 'a'); "
             "SET enable_external_access=false; EXECUTE id;", "require external access"),
        ]:
            result = self.execute(setup + query)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(message, result.stderr)
        self.assertEqual(len(self.server.calls), 1)
        rows = self.run_sql(f"CREATE SECRET b ({config}); SET tencentcloud_default_credentials=false; "
                            "SELECT type FROM tencentcloud_identity(secret := 'b');", prefix=setup)
        self.assertEqual(rows[-1], ["CAMUser"])

    def test_lazy_default_cache_and_refresh(self):
        rows = self.run_sql("SELECT count(*) FROM duckdb_secrets(); PREPARE deferred AS "
                            "SELECT type FROM tencentcloud_identity(); EXECUTE deferred; EXECUTE deferred; "
                            "EXECUTE deferred; SELECT count(*) FROM duckdb_secrets();",
                            TCCLI_PROFILE="fixture")
        self.assertEqual(rows, [["0"], ["CAMUser"], ["CAMUser"], ["CAMUser"], ["0"]])
        self.assertEqual([call[0] for call in self.server.calls],
                         ["AssumeRole", "GetCallerIdentity", "AssumeRole", "GetCallerIdentity", "GetCallerIdentity"])
        self.assertEqual([call[2] for call in self.server.calls if call[0] == "GetCallerIdentity"],
                         ["token-1", "token-2", "token-2"])
        self.assertTrue(all(call[1]["RoleArn"] == ROLE for call in self.server.calls if call[0] == "AssumeRole"))
        self.server.calls.clear()
        result = self.execute("SET tencentcloud_default_credentials=false; FROM tencentcloud_identity();",
                              TCCLI_PROFILE="fixture")
        self.assertIn("Default credentials are disabled", result.stderr)
        self.assertEqual(self.server.calls, [])

    def test_listing_and_loading_are_offline(self):
        rows = self.run_sql("SELECT count(*) FROM duckdb_secrets(); EXPLAIN SELECT * FROM tclake_catalogs();",
                            TCCLI_PROFILE="fixture")
        self.assertEqual(rows[0], ["0"])
        self.assertEqual(self.server.calls, [])

    def test_explicit_refresh_uses_profile(self):
        setup = "CREATE SECRET role (TYPE tencentcloud, PROFILE 'fixture'); "
        rows = self.run_sql("SELECT type FROM tencentcloud_identity(secret := 'role'); "
                            "SELECT type FROM tencentcloud_identity(secret := 'role');",
                            prefix=setup, TCCLI_PROFILE="does_not_exist")
        self.assertEqual(rows[-2:], [["CAMUser"], ["CAMUser"]])
        self.assertEqual([call[2] for call in self.server.calls if call[0] == "GetCallerIdentity"],
                         ["token-2", "token-2"])

    def test_pagination_scope_and_empty_results(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key",
               "TENCENTCLOUD_TOKEN": "fixture-token"}
        rows = self.run_sql("SET TimeZone='UTC'; SELECT name, region, created_at FROM cos_buckets(); "
                            "SELECT count(*) FROM cos_buckets(region := 'ap-shanghai'); "
                            "SELECT catalog_name, region FROM tclake_catalogs('ap-shanghai');", **env)
        self.assertEqual(rows[:2], [[name + "-1250000000", REGION, "2025-01-01 01:23:45+00"]
                                    for name in ("first", "second")])
        self.assertEqual(rows[2:], [["2"], ["catalog-0", REGION], ["catalog-1", REGION]])
        calls = self.server.calls
        self.assertTrue(all(call[2] == "fixture-token" for call in calls))
        self.assertNotIn("region", calls[0][1])
        self.assertEqual(calls[1][1]["marker"], ["next&+"])
        self.assertEqual(calls[2][1]["region"], [REGION])
        self.assertEqual(calls[4][1], {})
        self.assertEqual([c[0] for c in calls[4:]], ["DescribeCatalogNames"])
        self.server.mode = "empty"
        self.assertEqual(self.run_sql("SELECT count(*) FROM cos_buckets(); "
                                      "SELECT count(*) FROM tclake_catalogs('ap-shanghai');", **env), [["0"], ["0"]])

    def test_errors_preserve_service_codes(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        self.server.mode = "denied"
        for function, code, request in [("cos_buckets", "AccessDenied", "cos-denied"),
                                         ("tencentcloud_identity", "AuthFailure.UnauthorizedOperation", "sts-denied")]:
            result = self.execute(f"FROM {function}();", **env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(code, result.stderr)
            self.assertIn(request, result.stderr)
        self.server.mode = "repeat"
        result = self.execute("FROM cos_buckets();", **env)
        self.assertIn("repeated a pagination marker", result.stderr)

    def test_catalog_schema_and_table_names(self):
        setup = ("CREATE SECRET tc (TYPE tencentcloud, PROVIDER config, KEY_ID 'fixture-id', SECRET 'fixture-key', "
                 "SESSION_TOKEN 'fixture-token', REGION 'ap-shanghai'); ")
        rows = self.run_sql(
            """SELECT schema_name FROM tclake_schemas('cat"alog', secret := 'tc') ORDER BY 1;
               SELECT table_name FROM tclake_tables('cat"alog', 'sales', secret := 'tc') ORDER BY 1;
               SELECT schema_name, table_name FROM tclake_tables('cat"alog', secret := 'tc') ORDER BY 1, 2;""",
            prefix=setup)
        self.assertEqual(rows[-6:], [["default"], ["sales"], ["nation"], ["orders"],
                                     ["sales", "nation"], ["sales", "orders"]])
        calls = self.server.calls
        self.assertTrue(all(payload["CatalogName"] == 'cat"alog' and token == "fixture-token"
                            for _, payload, token in calls))
        self.assertEqual([(action, payload.get("SchemaName")) for action, payload, _ in calls],
                         [("DescribeSchemaNames", None), ("DescribeTableNames", "sales"),
                          ("DescribeSchemaNames", None), ("DescribeTableNames", "default"),
                          ("DescribeTableNames", "sales")])
        self.assertTrue(all("Offset" not in payload for _, payload, _ in calls))

    def test_qualified_names(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql("""
            SELECT table_name FROM tclake_tables('demo.sales') ORDER BY table_name;
            SELECT schema_name FROM tclake_schema_info('demo.sales');
            SELECT schema_name FROM tclake_get_schema_response('demo.sales');
            SELECT table_name FROM tclake_get_table_response('demo.sales.orders');
            SELECT table_name FROM tclake_table_metadata('demo.sales.orders');
            SELECT table_name FROM tclake_table_metadata('demo.sales', ['orders','lance']) ORDER BY 1;
            SELECT catalog_name, schema_name, table_name FROM tclake_table_metadata('"d.b".sales."my.table"');
        """, **env)
        self.assertEqual(rows, [["nation"], ["orders"], ["sales"], ["sales"], ["orders"], ["orders"],
                                ["lance"], ["orders"], ["d.b", "sales", "my.table"]])
        self.server.calls.clear()
        for name in ('demo', 'demo.sales', 'demo..orders', 'demo.sales.orders.', 'a.b.c.d', '.sales.orders'):
            result = self.execute(f"FROM tclake_table_metadata('{name}');", **env)
            self.assertNotEqual(result.returncode, 0, name)
        self.assertEqual(self.server.calls, [])

    def test_volume_discovery_only(self):
        setup = """CREATE SECRET tc (TYPE tencentcloud, PROVIDER config, KEY_ID 'fixture-id',
                   SECRET 'fixture-key', SESSION_TOKEN 'fixture-token', REGION 'ap-shanghai'); """
        rows = self.run_sql("""
            SELECT table_name FROM tclake_tables('vol', 'sales');
            SELECT table_type, table_format, location, columns IS NULL, created_by, updated_by
            FROM tclake_table_metadata('vol', 'sales', 'raw');
            SELECT table_format FROM tclake_table_metadata('vol', 'sales', ['raw']);
            SELECT contains(response, 'StorageLocation') FROM tclake_get_table_response('vol', 'sales', 'raw');
        """, prefix=setup)
        self.assertEqual(rows[-4:], [["raw"], ["Managed", "Volume", "cosn://fixture/sales/raw/", "true",
                                               "owner", "editor"], ["Volume"], ["true"]])
        result = self.execute(setup + """CREATE SECRET files (TYPE cos, PROVIDER tclake,
                              CATALOG 'demo', SCHEMA 'sales', VOLUME 'raw');""")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("tclake", result.stderr)
        self.assertEqual([c[0] for c in self.server.calls], ["DescribeTableNames", "DescribeVolumeNames"] +
                         ["DescribeTableInfo", "DescribeVolume"] * 3)

    def test_cos_directory(self):
        setup = """CREATE SECRET files (TYPE cos, PROVIDER config, KEY_ID 'fixture-id',
                    SECRET 'fixture-key', SESSION_TOKEN 'cos-token', REGION 'ap-shanghai',
                    SCOPE ['cos://fixture-123/sales/raw/', 'cosn://fixture-123/sales/raw/']); """
        root = "cosn://fixture-123/sales/raw/"
        rows = self.run_sql(f"""
            SELECT name, path, type, coalesce(size, 0), last_modified IS NULL
            FROM cos_ls('{root}') ORDER BY name;
            SELECT type, count(*) FROM cos_ls('{root}', recursive := true) GROUP BY type ORDER BY type;
            SELECT name FROM cos_ls('{root}**/*.parquet') ORDER BY name;
            SELECT * FROM cos_du('{root}') ORDER BY directory;
            SELECT file_count, total_size FROM cos_du('{root}**/*.parquet') ORDER BY directory;
            SELECT total_size FROM cos_du('cos://fixture-123/sales/raw/sub/b.csv');
            SELECT count(*) FROM cos_ls('{root}empty/');
        """, prefix=setup)
        self.assertEqual(rows[-12:], [
            ["a + &.parquet", root + "a + &.parquet", "file", "7", "false"],
            ["sub", root + "sub/", "directory", "0", "true"],
            ["directory", "1"], ["file", "3"], ["a + &.parquet"], ["中文.parquet"],
            [root, "1", "7"], [root + "sub/", "2", "14"], ["1", "7"], ["1", "11"], ["3"], ["0"]])
        calls = [c for c in self.server.calls if c[0] == "ListObjects"]
        self.assertTrue(all(c[2] == "cos-token" for c in calls))
        self.assertEqual(calls[0][1]["delimiter"], ["/"])
        self.assertEqual(calls[2][1]["marker"], ["sales/raw/a + &.parquet"])
        self.assertNotIn("delimiter", calls[3][1])
        for path, error in [("s3://fixture-123/", "cos://"), ("cos://fixture-123/sales/raw2/", "covering")]:
            result = self.execute(setup + f"FROM cos_ls('{path}', secret := 'files');")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
        self.server.mode = "repeat"
        result = self.execute(setup + f"FROM cos_ls('{root}');")
        self.assertIn("repeated a pagination marker", result.stderr)

    def test_catalog_regions(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        self.server.mode = "regional_error"
        rows = self.run_sql(
            """SELECT region, catalog_name, error LIKE '%regional-denied%'
               FROM tclake_catalogs(['ap-shanghai', NULL, '', 'ap-beijing']);
               SELECT count(DISTINCT region), count(error) FROM tclake_catalogs();
               SELECT count(*) FROM tclake_catalogs(region := 'ap-shanghai');""", **env)
        self.assertEqual(rows, [["ap-shanghai", "catalog-0", "NULL"], ["ap-shanghai", "catalog-1", "NULL"],
                                ["ap-beijing", "NULL", "true"], ["13", "1"], ["2"]])
        self.assertEqual(len(self.server.calls), 16)
        result = self.execute("FROM tclake_catalogs('ap-beijing');", **env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("regional-denied", result.stderr)
        self.server.calls.clear()
        for arg in ("NULL::VARCHAR", "NULL::VARCHAR[]", "[]::VARCHAR[]", "[NULL, '']::VARCHAR[]",
                    "['ap-shanghai','invalid.host']", "'ap-shanghai', region := 'ap-beijing'"):
            result = self.execute(f"FROM tclake_catalogs({arg});", **env)
            self.assertNotEqual(result.returncode, 0, arg)
        self.assertEqual(self.server.calls, [])

    def test_catalog_schema_and_table_details(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """SELECT catalog_name, catalog_type, status, epoch_ms(created_at), epoch_ms(updated_at)
               FROM tclake_catalog_info('catalog-1');
               SELECT schema_name, location, created_at IS NULL, updated_at IS NULL
               FROM tclake_schema_info('catalog-1', 'sales');
               SELECT table_format, properties['format_type'], properties['table_mode'] = '', typeof(created_at)
               FROM tclake_table_metadata('catalog-1', 'sales', 'orders');""", **env)
        self.assertEqual(rows, [["catalog-1", "OTHER", "2", "1788939063514", "1789357648921"],
                                ["sales", "cos://fixture/schema", "true", "true"],
                                ["TCIceberg", "v2", "true", "TIMESTAMP WITH TIME ZONE"]])
        self.assertEqual([c[0] for c in self.server.calls], ["DescribeCatalog", "DescribeSchema", "DescribeTableInfo"])

    def test_table_info_columns_and_storage(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """SELECT table_format, properties['metadata_location'], properties['lance.manifest-location'] IS NULL, columns[1].name,
                      columns[1].type_text, columns[1].nullable, columns[1].is_primary_key, properties['parquet.compression']
               FROM tclake_table_metadata('catalog', 'sales', 'orders', region := 'ap-shanghai');
               SELECT table_format, properties['metadata_location'] IS NULL, properties['lance.manifest-location'], len(columns)
               FROM tclake_table_metadata('catalog', 'sales', 'lance');""", **env)
        self.assertEqual(rows, [["TCIceberg", "cosn://fixture/metadata.json", "true", "id", "int",
                                 "false", "true", "zstd"],
                                ["Lance", "true", "manifest.lance", "0"]])
        self.assertEqual(self.server.calls[0][1], {"CatalogName": "catalog", "SchemaName": "sales",
                                                   "TableName": "orders"})

    def test_api_retries(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        self.server.mode = "retry_once"
        if self.run_sql("SELECT version() LIKE 'v1.5.%';") == [["true"]]:
            self.assertEqual(self.run_sql("SELECT count(*) FROM tclake_catalogs('ap-shanghai');", **env), [["2"]])
        else:
            rows = self.run_sql(
                """CALL enable_logging('TencentCloudAPI', storage='memory');
                   SELECT count(*) FROM tclake_catalogs('ap-shanghai');
                   SELECT attempt, will_retry, retry_delay_ms, success, error_code, request_id
                   FROM duckdb_logs_parsed('TencentCloudAPI')
                   WHERE operation='DescribeCatalogNames' ORDER BY timestamp;""", **env)
            self.assertEqual(rows[-3:], [
                ["2"], ["1", "true", "100", "false", "InternalError", "catalog-retry"],
                ["2", "false", "0", "true", "NULL", "NULL"]
            ])
        self.assertEqual([call[0] for call in self.server.calls],
                         ["DescribeCatalogNames"] * 2)
        self.server.mode = "retry_fail"
        for retries in (0, 2):
            self.server.calls.clear()
            result = self.execute(f"SET tencentcloud_api_max_retries={retries}; FROM tclake_catalogs('ap-shanghai');", **env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("InternalError", result.stderr)
            self.assertIn("catalog-retry", result.stderr)
            self.assertEqual(len(self.server.calls), retries + 1)
        self.server.calls.clear()
        self.server.mode = "denied"
        result = self.execute("FROM tencentcloud_identity();", **env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("AuthFailure.UnauthorizedOperation", result.stderr)
        self.assertEqual(len(self.server.calls), 1)

    def test_raw_metadata(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """SELECT catalog_name FROM tclake_catalogs('ap-shanghai') ORDER BY catalog_name;
               SELECT json_extract_string(response, '$.Table.Properties[2].Value')
               FROM tclake_get_table_response('catalog','sales','orders');
               """, **env)
        self.assertEqual(rows, [["catalog-0"], ["catalog-1"], ["zstd"]])
        rows = self.run_sql(
            """SELECT schema_name FROM tclake_schemas('catalog') ORDER BY schema_name;
               SELECT table_name FROM tclake_tables('catalog','sales') ORDER BY table_name;""", **env)
        self.assertEqual(rows, [["default"], ["sales"], ["nation"], ["orders"]])
        self.server.mode = "bad_metadata"
        result = self.execute("FROM tclake_table_metadata('catalog','sales','orders');", **env)
        self.assertNotEqual(result.returncode, 0)
        rows = self.run_sql(
            """SELECT json_extract_string(response,'$.Table.Columns[0].Type')
               FROM tclake_get_table_response('catalog','sales','orders');""", **env)
        self.assertEqual(rows, [["unsupported"]])

    def test_duckdb_http_transport(self):
        if self.run_sql("SELECT version() LIKE 'v1.5.%';") == [["true"]]:
            self.skipTest("DuckDB 1.5 uses the native HTTP transport and has no TencentCloudAPI log type")
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key",
               "TENCENTCLOUD_TOKEN": "fixture-token"}
        if self.run_sql("SELECT version() = 'v2.0.0';") == [["true"]]:
            rows = self.run_sql("""CALL enable_logging(['HTTP','TencentCloudAPI'], storage='memory');
                SELECT count(*) FROM tclake_catalogs('ap-shanghai');
                SELECT count(*) FROM duckdb_logs_parsed('HTTP');
                SELECT count(*) FROM duckdb_logs_parsed('TencentCloudAPI');""", **env)
            self.assertEqual(rows[-3:], [["2"], ["0"], ["1"]])
            return
        self.server.mode = "retry_once"
        rows = self.run_sql(
            """CALL enable_logging(['HTTP','TencentCloudAPI'], storage='memory');
               SELECT count(*) FROM tclake_catalogs('ap-shanghai');
               SELECT count(*), count(*) FILTER (WHERE will_retry)
               FROM duckdb_logs_parsed('TencentCloudAPI');
               SELECT count(*) FROM duckdb_logs_parsed('HTTP');
               SELECT count(*) FROM duckdb_logs() WHERE message LIKE '%fixture-id%' OR message LIKE '%fixture-token%';
               """, **env)
        self.assertEqual(rows[-4:], [["2"], ["2", "1"], ["2"], ["0"]])
        self.assertTrue(all(call[2] == "fixture-token" for call in self.server.calls))
        self.assertEqual([call[0] for call in self.server.calls],
                         ["DescribeCatalogNames"] * 2)
        self.server.calls.clear()
        self.server.mode = "denied"
        result = self.execute("FROM tencentcloud_identity();", **env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("AuthFailure.UnauthorizedOperation", result.stderr)
        self.assertEqual(len(self.server.calls), 1)

        self.server.calls.clear()
        self.server.mode = "ok"
        rows = self.run_sql(
            """SET tencentcloud_network_calls_via_duckdb=false;
               CALL enable_logging(['HTTP','TencentCloudAPI'], storage='memory');
               SELECT count(*) FROM tclake_catalogs('ap-shanghai');
               SELECT count(*) FROM duckdb_logs_parsed('HTTP');
               SELECT count(*) FROM duckdb_logs_parsed('TencentCloudAPI');""", **env)
        self.assertEqual(rows[-3:], [["2"], ["0"], ["1"]])

    def test_schema_response_and_table_batch(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """SELECT schema_name, location, json_extract_string(response,'$.Schema.Audit.Creator')
               FROM tclake_get_schema_response('catalog','sales');""", **env)
        self.assertEqual(rows, [["sales", "cos://fixture/schema", "fixture"]])
        self.assertEqual(self.server.calls[-1][1], {"CatalogName": "catalog", "SchemaName": "sales"})
        self.server.calls.clear()
        self.server.mode = "batch_tables"
        self.server.barrier = threading.Barrier(2)
        rows = self.run_sql(
            """SELECT table_name, table_format FROM tclake_table_metadata('catalog','sales',['orders','lance'])
               ORDER BY table_name;""", **env)
        self.assertEqual(rows, [["lance", "Lance"], ["orders", "TCIceberg"]])
        self.assertEqual(sorted(call[1]["TableName"] for call in self.server.calls), ["lance", "orders"])
        self.server.mode = "ok"
        for arg in ("NULL", "['orders','orders']", "['orders',NULL]"):
            result = self.execute(f"FROM tclake_table_metadata('catalog','sales',{arg});", **env)
            self.assertNotEqual(result.returncode, 0)

    def test_table_batch_default_sixteen_workers(self):
        # All sixteen requests must reach the TLS fixture before any returns.
        names = [f"t{i}" for i in range(16)]
        barrier = threading.Barrier(len(names), timeout=8)
        self.server.mode = "refill_tables"
        self.server.visit_table = lambda _: barrier.wait()
        env = dict(TENCENTCLOUD_SECRET_ID="fixture-id", TENCENTCLOUD_SECRET_KEY="fixture-key",
                   TENCENTCLOUD_TOKEN="fixture-token")
        sql = f"SELECT table_name FROM tclake_table_metadata('catalog','sales',{names});"
        rows = self.run_sql("SET tencentcloud_api_max_retries=0; " + sql, **env)
        self.assertEqual(rows, [[name] for name in names])
        self.assertEqual(len(self.server.calls), 16)
        for invalid in (0, 17):
            result = self.execute(f"SET tencentcloud_table_info_parallelism={invalid}; " + sql, **env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("between 1 and 16", result.stderr)
        self.assertEqual(len(self.server.calls), 16)

    def test_table_batch_refills_free_slots_in_input_order(self):
        # Hold the first request until the last one starts. With two slots,
        # the other slot must process all remaining tables without a batch barrier.
        first_pair = threading.Barrier(2)
        last_started = threading.Event()
        stalled = threading.Event()
        lock = threading.Lock()
        active = peak = 0

        def visit(name):
            nonlocal active, peak
            with lock:
                active += 1
                peak = max(peak, active)
            try:
                if name in ("slow", "fast"):
                    first_pair.wait(timeout=5)
                if name == "slow" and not last_started.wait(timeout=5):
                    stalled.set()
                if name == "last":
                    last_started.set()
            finally:
                with lock:
                    active -= 1

        self.server.mode = "refill_tables"
        self.server.visit_table = visit
        rows = self.run_sql(
            """SET tencentcloud_table_info_parallelism=2;
               SET tencentcloud_api_max_retries=0;
               SELECT table_name FROM tclake_table_metadata('catalog','sales',['slow','fast','next','last']);""",
            TENCENTCLOUD_SECRET_ID="fixture-id", TENCENTCLOUD_SECRET_KEY="fixture-key",
            TENCENTCLOUD_TOKEN="fixture-token")
        self.assertFalse(stalled.is_set())
        self.assertEqual(peak, 2)
        names = ["slow", "fast", "next", "last"]
        self.assertEqual(rows, [[name] for name in names])
        self.assertCountEqual([(a, p["TableName"], t) for a, p, t in self.server.calls],
                              [("DescribeTableInfo", name, "fixture-token") for name in names])

    def test_catalog_navigation_validation_and_errors(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        for sql in ("FROM tclake_schemas(NULL);", "FROM tclake_tables('catalog', '');",
                    "FROM tclake_table_metadata('catalog', 'sales', NULL::VARCHAR);"):
            result = self.execute(sql, **env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("non-empty name", result.stderr)
        self.assertEqual(self.server.calls, [])
        self.server.mode = "denied"
        result = self.execute("FROM tclake_table_metadata('catalog', 'sales', 'orders');", **env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("UnauthorizedOperation", result.stderr)
        self.assertIn("table-denied", result.stderr)
        self.server.mode = "repeat"
        result = self.execute("FROM tclake_tables('catalog', 'sales');", **env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("repeated name", result.stderr)
        self.assertIn("names-ok", result.stderr)


if __name__ == "__main__":
    unittest.main()
