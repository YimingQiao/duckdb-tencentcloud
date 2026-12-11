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
from urllib.parse import parse_qs, urlsplit

EXTENSION = Path(sys.argv.pop(1)).resolve()
HOSTS = ("sts.tencentcloudapi.com", "dlc.tencentcloudapi.com", "service.cos.myqcloud.com")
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
        elif action == "DescribeCatalogs":
            offset = payload["Offset"]
            if self.server.mode == "retry_fail" or (
                self.server.mode == "retry_once" and offset == 0 and
                sum(c[0] == action for c in self.server.calls) == 1
            ):
                self.reply({"Error": {"Code": "InternalError"}, "RequestId": "catalog-retry"}, status=503)
            elif self.server.mode == "empty":
                self.reply({"Catalogs": [], "Total": 0})
            else:
                index = ("LAKEHOUSE", "VOLUME").index(payload["Type"])
                self.reply({"Catalogs": [{"Id": str(index), "Name": f"catalog-{index}",
                            "Type": payload["Type"]}], "Total": 1})
        elif action in ("DescribeSchemaNamesPage", "DescribeCatalogTableNamesPage"):
            field, names = (("SchemaNames", ["default", "sales"]) if action == "DescribeSchemaNamesPage"
                            else ("TableNames", ["orders", "nation"] if payload["SchemaName"] == "sales" else []))
            offset = 0 if self.server.mode == "repeat" else payload["Offset"]
            self.reply({field: [{"Name": name} for name in names[offset:offset + 1]] or None,
                        "TotalCount": len(names), "RequestId": "names-ok"})
        elif action == "DescribeDMSDatabase":
            if self.server.mode == "denied":
                self.reply({"Error": {"Code": "UnauthorizedOperation"}, "RequestId": "schema-denied"})
            else:
                self.reply({"Name": payload["Name"], "SchemaName": payload["SchemaName"],
                            "Location": "cos://fixture/schema", "Asset": {"Owner": "fixture"},
                            "RequestId": "schema-ok"})
        elif action == "DescribeDMSPartitions":
            if self.server.mode == "denied":
                self.reply({"Error": {"Code": "UnauthorizedOperation"}, "RequestId": "part-denied"})
            else:
                offset = payload["Offset"]
                many = self.server.mode in ("parallel", "short_parallel", "duplicate_parallel")
                total = 250 if many else 2
                limit = payload["Limit"] if many else 1
                if self.server.mode == "short_parallel" and offset == 100:
                    limit -= 1
                if self.server.mode == "duplicate_parallel" and offset == 100:
                    offset = 0
                if many and payload["Offset"] > 0:
                    self.server.barrier.wait(timeout=5)
                self.reply({"Partitions": [{"Name": f"dt={i}", "DatabaseName": payload["DatabaseName"],
                            "TableName": payload["TableName"], "Values": [str(i)],
                            "Sds": {"Location": f"cosn://fixture/table/dt={i}", "InputFormat": "fixture-input",
                                    "SerdeLib": "fixture-serde", "StoredAsSubDirectories": False,
                                    "SerdeParams": [{"Key": "field.delim", "Value": "9"}]}}
                            for i in range(offset, min(total, offset + limit))],
                            "Total": total, "RequestId": "parts-ok"})
        elif action == "DescribeCatalogTableInfo":
            if self.server.mode == "denied":
                self.reply({"Error": {"Code": "UnauthorizedOperation"}, "RequestId": "table-denied"})
            else:
                if self.server.mode == "batch_tables":
                    self.server.barrier.wait(timeout=5)
                lance = payload["TableName"] == "lance"
                columns = [{"Name": "id", "Type": "integer", "TypeText": "int", "Comment": "",
                            "Nullable": False, "IsPrimaryKey": True}] if not lance else []
                if self.server.mode == "bad_metadata":
                    columns = [{"Type": "unsupported"}]
                storage_property = {"Key": "lance.manifest-location" if lance else "metadata_location",
                                    "Value": "manifest.lance" if lance else "cosn://fixture/metadata.json"}
                self.reply({"Table": {"Name": payload["TableName"], "TableType": "Managed",
                                      "TableFormat": "Lance" if lance else "TCIceberg", "Columns": columns,
                                      "Properties": [{"Key": "location", "Value": "cosn://fixture/table"},
                                                     storage_property, {"Key": "parquet.compression", "Value": "zstd"},
                                                     {"Key": "field.delim", "Value": "9"}]},
                            "RequestId": "table-ok"})
        else:
            self.reply({"Error": {"Code": "UnexpectedAction"}}, status=400)

    def do_GET(self):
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
        server = socketserver.ThreadingTCPServer(("127.0.0.1", 0), HTTPSProxy)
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
        return list(csv.reader(result.stdout.splitlines()))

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
                            "SELECT type FROM tclake_catalogs();", **env)
        self.assertEqual(rows[:2], [[name + "-1250000000", REGION, "2025-01-01 01:23:45+00"]
                                    for name in ("first", "second")])
        self.assertEqual(rows[2:], [["2"], ["LAKEHOUSE"], ["VOLUME"]])
        calls = self.server.calls
        self.assertTrue(all(call[2] == "fixture-token" for call in calls))
        self.assertNotIn("region", calls[0][1])
        self.assertEqual(calls[1][1]["marker"], ["next&+"])
        self.assertEqual(calls[2][1]["region"], [REGION])
        self.assertEqual(calls[4][1], {"Type": "LAKEHOUSE", "Limit": 100, "Offset": 0})
        self.assertEqual(calls[5][1], {"Type": "VOLUME", "Limit": 100, "Offset": 0})
        self.server.mode = "empty"
        self.assertEqual(self.run_sql("SELECT count(*) FROM cos_buckets(); "
                                      "SELECT count(*) FROM tclake_catalogs();", **env), [["0"], ["0"]])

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

    def test_catalog_schema_and_table_pagination(self):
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
        self.assertEqual([(action, payload.get("SchemaName"), payload["Offset"]) for action, payload, _ in calls],
                         [("DescribeSchemaNamesPage", None, 0), ("DescribeSchemaNamesPage", None, 1),
                          ("DescribeCatalogTableNamesPage", "sales", 0), ("DescribeCatalogTableNamesPage", "sales", 1),
                          ("DescribeSchemaNamesPage", None, 0), ("DescribeSchemaNamesPage", None, 1),
                          ("DescribeCatalogTableNamesPage", "default", 0),
                          ("DescribeCatalogTableNamesPage", "sales", 0), ("DescribeCatalogTableNamesPage", "sales", 1)])

    def test_table_info_columns_and_storage(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """SELECT table_format, metadata_location, manifest_location IS NULL, columns[1].name,
                      columns[1].type_text, columns[1].nullable, columns[1].is_primary_key, request_id
               FROM tclake_table_info('catalog', 'sales', 'orders', region := 'ap-shanghai');
               SELECT table_format, metadata_location IS NULL, manifest_location, len(columns)
               FROM tclake_table_info('catalog', 'sales', 'lance');""", **env)
        self.assertEqual(rows, [["TCIceberg", "cosn://fixture/metadata.json", "true", "id", "int",
                                 "false", "true", "table-ok"],
                                ["Lance", "true", "manifest.lance", "0"]])
        self.assertEqual(self.server.calls[0][1], {"CatalogName": "catalog", "SchemaName": "sales",
                                                   "TableName": "orders"})

    def test_hive_partition_and_writer_properties(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """SELECT hive_properties['parquet.compression'], hive_properties['field.delim']
               FROM tclake_table_info('catalog', 'sales', 'orders');
               SELECT partition_name, values[1], location, serde_properties['field.delim'],
                      unsupported_serde_options
               FROM tclake_table_partitions('catalog', 'sales', 'orders')
               ORDER BY partition_name;""", **env)
        self.assertEqual(rows, [["zstd", "9"],
                                ["dt=0", "0", "cosn://fixture/table/dt=0", "9", "false"],
                                ["dt=1", "1", "cosn://fixture/table/dt=1", "9", "false"]])
        partition_calls = [call[1] for call in self.server.calls if call[0] == "DescribeDMSPartitions"]
        self.assertEqual([x["Offset"] for x in partition_calls], [0, 1])
        self.assertEqual(partition_calls[0]["DatasourceConnectionName"], "catalog")
        self.server.mode = "denied"
        result = self.execute("SELECT * FROM tclake_table_partitions('catalog','sales','orders');", **env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("UnauthorizedOperation", result.stderr)

    def test_api_diagnostics_per_page(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """CALL enable_logging('TencentCloudAPI', storage='memory');
               SELECT count(*) FROM tclake_table_partitions('catalog','sales','orders');
               SELECT count(*), count(request_id), bool_and(success)
               FROM duckdb_logs_parsed('TencentCloudAPI')
               WHERE operation='DescribeDMSPartitions';""", **env)
        self.assertEqual(rows[-2:], [["2"], ["2", "2", "true"]])

    def test_api_retries(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        self.server.mode = "retry_once"
        rows = self.run_sql(
            """CALL enable_logging('TencentCloudAPI', storage='memory');
               SELECT count(*) FROM tclake_catalogs();
               SELECT attempt, will_retry, retry_delay_ms, success, error_code, request_id
               FROM duckdb_logs_parsed('TencentCloudAPI')
               WHERE operation='DescribeCatalogs' ORDER BY timestamp;""", **env)
        self.assertEqual(rows[-4:], [
            ["2"], ["1", "true", "100", "false", "InternalError", "catalog-retry"],
            ["2", "false", "0", "true", "NULL", "NULL"], ["1", "false", "0", "true", "NULL", "NULL"]
        ])
        self.assertEqual([(call[1]["Type"], call[1]["Offset"]) for call in self.server.calls],
                         [("LAKEHOUSE", 0), ("LAKEHOUSE", 0), ("VOLUME", 0)])
        self.server.mode = "retry_fail"
        for retries in (0, 2):
            self.server.calls.clear()
            rows = self.run_sql(f"SET tencentcloud_api_max_retries={retries}; SELECT type, error FROM tclake_catalogs();", **env)
            self.assertEqual(len(rows), 2)
            self.assertEqual([row[0] for row in rows], ["LAKEHOUSE", "VOLUME"])
            for _, error in rows:
                self.assertIn("InternalError", error)
                self.assertIn("catalog-retry", error)
            self.assertEqual(len(self.server.calls), 2 * (retries + 1))
        self.server.calls.clear()
        self.server.mode = "denied"
        result = self.execute("FROM tencentcloud_identity();", **env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("AuthFailure.UnauthorizedOperation", result.stderr)
        self.assertEqual(len(self.server.calls), 1)

    def test_raw_metadata(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """SELECT name FROM tclake_catalogs() ORDER BY name;
               SELECT json_extract_string(response, '$.Table.Properties[2].Value')
               FROM tclake_table_info('catalog','sales','orders');
               SELECT json_extract_string(response, '$.Sds.Location')
               FROM tclake_table_partitions('catalog','sales','orders') ORDER BY partition_name;""", **env)
        self.assertEqual(rows, [["catalog-0"], ["catalog-1"], ["zstd"],
                                ["cosn://fixture/table/dt=0"], ["cosn://fixture/table/dt=1"]])
        rows = self.run_sql(
            """SELECT schema_name FROM tclake_schemas('catalog') ORDER BY schema_name;
               SELECT table_name FROM tclake_tables('catalog','sales') ORDER BY table_name;""", **env)
        self.assertEqual(rows, [["default"], ["sales"], ["nation"], ["orders"]])
        self.server.mode = "bad_metadata"
        result = self.execute("FROM tclake_table_info('catalog','sales','orders');", **env)
        self.assertNotEqual(result.returncode, 0)
        rows = self.run_sql(
            """SELECT json_extract_string(response,'$.Table.Columns[0].Type')
               FROM tclake_get_table_response('catalog','sales','orders');""", **env)
        self.assertEqual(rows, [["unsupported"]])

    def test_duckdb_http_transport(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key",
               "TENCENTCLOUD_TOKEN": "fixture-token"}
        self.server.mode = "retry_once"
        rows = self.run_sql(
            """CALL enable_logging(['HTTP','TencentCloudAPI'], storage='memory');
               SELECT count(*) FROM tclake_catalogs();
               SELECT count(*), count(*) FILTER (WHERE will_retry)
               FROM duckdb_logs_parsed('TencentCloudAPI');
               SELECT count(*) FROM duckdb_logs_parsed('HTTP');
               SELECT count(*) FROM duckdb_logs() WHERE message LIKE '%fixture-id%' OR message LIKE '%fixture-token%';
               """, **env)
        self.assertEqual(rows[-4:], [["2"], ["3", "1"], ["3"], ["0"]])
        self.assertTrue(all(call[2] == "fixture-token" for call in self.server.calls))
        self.assertEqual([(call[1]["Type"], call[1]["Offset"]) for call in self.server.calls],
                         [("LAKEHOUSE", 0), ("LAKEHOUSE", 0), ("VOLUME", 0)])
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
               SELECT count(*) FROM tclake_catalogs();
               SELECT count(*) FROM duckdb_logs_parsed('HTTP');
               SELECT count(*) FROM duckdb_logs_parsed('TencentCloudAPI');""", **env)
        self.assertEqual(rows[-3:], [["2"], ["0"], ["2"]])

    def test_schema_response_and_table_batch(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        rows = self.run_sql(
            """SELECT schema_name, location, json_extract_string(response,'$.Asset.Owner')
               FROM tclake_get_schema_response('catalog','sales');""", **env)
        self.assertEqual(rows, [["sales", "cos://fixture/schema", "fixture"]])
        self.assertEqual(self.server.calls[-1][1], {"DatasourceConnectionName": "catalog", "Name": "sales", "SchemaName": "sales"})
        self.server.calls.clear()
        self.server.mode = "batch_tables"
        self.server.barrier = threading.Barrier(2)
        rows = self.run_sql(
            """SELECT table_name, table_format FROM tclake_table_infos('catalog','sales',['orders','lance'])
               ORDER BY table_name;""", **env)
        self.assertEqual(rows, [["lance", "Lance"], ["orders", "TCIceberg"]])
        self.assertEqual(sorted(call[1]["TableName"] for call in self.server.calls), ["lance", "orders"])
        self.server.mode = "ok"
        for arg in ("NULL", "['orders','orders']", "['orders',NULL]"):
            result = self.execute(f"FROM tclake_table_infos('catalog','sales',{arg});", **env)
            self.assertNotEqual(result.returncode, 0)

    def test_parallel_partition_pages(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        self.server.mode = "parallel"
        self.server.barrier = threading.Barrier(2)
        rows = self.run_sql(
            """SET tencentcloud_partition_page_parallelism=2;
               SELECT count(*),count(DISTINCT partition_name)
               FROM tclake_table_partitions('catalog','sales','orders');""", **env)
        self.assertEqual(rows, [["250", "250"]])
        self.assertEqual(sorted(call[1]["Offset"] for call in self.server.calls), [0, 100, 200])
        for mode, expected in (("short_parallel", "page changed"), ("duplicate_parallel", "Repeated DMS partition")):
            self.server.mode = mode
            self.server.calls.clear()
            self.server.barrier = threading.Barrier(2)
            result = self.execute("SET tencentcloud_partition_page_parallelism=2; FROM tclake_table_partitions('catalog','sales','orders');", **env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(expected, result.stderr)
        self.server.mode = "ok"
        self.server.calls.clear()
        rows = self.run_sql("SET tencentcloud_partition_page_parallelism=2; SELECT count(*) FROM tclake_table_partitions('catalog','sales','orders');", **env)
        self.assertEqual(rows, [["2"]])
        self.assertEqual([call[1]["Offset"] for call in self.server.calls], [0, 1])

    def test_catalog_navigation_validation_and_errors(self):
        env = {"TENCENTCLOUD_SECRET_ID": "fixture-id", "TENCENTCLOUD_SECRET_KEY": "fixture-key"}
        for sql in ("FROM tclake_schemas(NULL);", "FROM tclake_tables('catalog', '');",
                    "FROM tclake_table_info('catalog', 'sales', NULL);"):
            result = self.execute(sql, **env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("non-empty name", result.stderr)
        self.assertEqual(self.server.calls, [])
        self.server.mode = "denied"
        result = self.execute("FROM tclake_table_info('catalog', 'sales', 'orders');", **env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("UnauthorizedOperation", result.stderr)
        self.assertIn("table-denied", result.stderr)
        self.server.mode = "repeat"
        rows = self.run_sql("SELECT error FROM tclake_tables('catalog', 'sales');", **env)
        self.assertEqual(len(rows), 1)
        self.assertIn("repeated name", rows[0][0])
        self.assertIn("names-ok", rows[0][0])


if __name__ == "__main__":
    unittest.main()
