"""Run with Python 3, a version-matched DuckDB CLI and the httpfs extension installed."""
import json
import os
import tempfile
from pathlib import Path
import subprocess
import sys
import unittest

EXTENSION = Path(sys.argv.pop(1) if len(sys.argv) > 1 else
                 Path(__file__).resolve().parents[2] / "tencentcloud.duckdb_extension").resolve()
PREFIX = "LOAD httpfs; LOAD '" + str(EXTENSION).replace("'", "''") + "'; "
BUCKET = "s3://demo-1250000000/"
OPTIONS = "TYPE s3, PROVIDER tencentcloud, REGION 'ap-guangzhou', BUCKET 'demo-1250000000'"
CREDENTIALS = {"TENCENTCLOUD_SECRET_ID": "fixture-id",
               "TENCENTCLOUD_SECRET_KEY": "fixture-key"}


def execute(sql, credentials):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("TENCENTCLOUD_", "TKE_")) and k != "TCCLI_PROFILE"}
    return subprocess.run([os.environ.get("DUCKDB_CLI", "duckdb"), "-init", os.devnull, "-unsigned", "-csv", "-noheader",
                           ":memory:", "-c", PREFIX + sql], env={**env, **credentials},
                          capture_output=True, text=True)


class TencentSecretTests(unittest.TestCase):
    def test_public_cos_providers(self):
        for provider, options, env, internal in (
            ("credential_chain", ", CHAIN 'env'", CREDENTIALS, "tencentcloud"),
            ("config", ", KEY_ID 'fixture-id', SECRET 'fixture-key', SESSION_TOKEN 'fixture-token'", {}, "config"),
        ):
            with self.subTest(provider=provider):
                result = execute(
                    f"CREATE SECRET native_cos (TYPE cos, PROVIDER {provider}, REGION 'ap-guangzhou', "
                    f"BUCKET 'demo-1250000000'{options}); "
                    "SELECT type, provider FROM duckdb_secrets() WHERE name='native_cos'; "
                    "SELECT count(*) FROM which_secret('cos://demo-1250000000/data','s3') WHERE name='native_cos'; "
                    "SELECT count(*) FROM which_secret('s3://demo-1250000000/data','s3') WHERE name='native_cos'; "
                    "SELECT count(*) FROM which_secret('cos://other/data','s3') WHERE name='native_cos'; "
                    "SELECT secret_string FROM duckdb_secrets() WHERE name='native_cos';", env)
                self.assertEqual(result.returncode, 0, result.stderr)
                rows = result.stdout.splitlines()
                self.assertEqual(rows[-5:-1], [f"s3,{internal}", "1", "0", "0"])
                self.assertIn("endpoint=cos.ap-guangzhou.myqcloud.com", rows[-1])
                self.assertNotIn("fixture-", result.stdout)

    def test_cos_config_default_and_legacy_scope(self):
        result = execute("CREATE SECRET manual (TYPE cos, REGION 'ap-guangzhou', "
                         "KEY_ID 'fixture-id', SECRET 'fixture-key', SCOPE 's3://legacy/'); "
                         "SELECT name FROM which_secret('s3://legacy/data','s3');", {})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[-1], "manual")

    def test_legacy_cosn_scope_is_explicit_and_bucket_scoped(self):
        for provider, options, env in (
            ("config", ", KEY_ID 'fixture-id', SECRET 'fixture-key', SESSION_TOKEN 'fixture-token'", {}),
            ("credential_chain", ", CHAIN 'env'", CREDENTIALS),
        ):
            result = execute(
                f"CREATE SECRET legacy (TYPE cos, PROVIDER {provider}, REGION 'ap-guangzhou', "
                f"BUCKET 'demo-1250000000', SCOPE ['s3://demo-1250000000/table/', "
                f"'cos://demo-1250000000/table/', 'cosn://demo-1250000000/table/']{options}); "
                "SELECT count(*) FROM which_secret('cosn://demo-1250000000/table/data','s3') WHERE name='legacy'; "
                "SELECT count(*) FROM which_secret('cosn://demo-1250000000/sibling/data','s3') WHERE name='legacy'; "
                "SELECT count(*) FROM which_secret('cosn://other/table/data','s3') WHERE name='legacy';", env)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.splitlines()[-3:], ["1", "0", "0"])
        result = execute("CREATE SECRET invalid (TYPE cos, REGION 'ap-guangzhou', "
                         "BUCKET 'demo-1250000000', SCOPE 'cosn://other/data/');", {})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SCOPE must begin", result.stderr)
        result = execute("CREATE SECRET default_cos (TYPE cos, REGION 'ap-guangzhou'); "
                         "SELECT count(*) FROM which_secret('cosn://demo-1250000000/data','s3') "
                         "WHERE name='default_cos';", {})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[-1], "0")

    def test_cos_invalid_options(self):
        for options, error in [
            ("PROVIDER config, REGION 'ap-guangzhou', KEY_ID 'fixture-id'", "Set both"),
            ("PROVIDER config, REGION 'bad region'", "DNS label"),
            ("PROVIDER credential_chain, REGION 'ap-guangzhou', SCOPE 'https://example.com/'", "COS SCOPE"),
        ]:
            result = execute(f"CREATE SECRET invalid_cos (TYPE cos, {options});", CREDENTIALS)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)

    def test_ordered_chain(self):
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root) / ".tccli"
            folder.mkdir()
            (folder / "default.credential").write_text(json.dumps(
                {"secretId": "profile-id", "secretKey": "profile-key", "token": "profile-token"}))
            prefix = "SET home_directory='" + root.replace("'", "''") + "'; "
            for chain, env, token in [
                ("env;profile", CREDENTIALS, False),
                ("profile;env", CREDENTIALS, True),
                ("env;profile", {}, True),
            ]:
                result = execute(prefix + f"CREATE SECRET ordered (TYPE cos, PROVIDER credential_chain, "
                                 f"CHAIN '{chain}', REGION 'ap-guangzhou'); "
                                 "SELECT secret_string FROM duckdb_secrets() WHERE name='ordered';", env)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual("session_token=redacted" in result.stdout, token)
            result = execute(prefix + "CREATE SECRET bad (TYPE cos, PROVIDER credential_chain, "
                             "CHAIN 'env;unknown', REGION 'ap-guangzhou');", CREDENTIALS)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("CHAIN", result.stderr)

    def test_web_identity_validation(self):
        result = execute("CREATE SECRET missing (TYPE cos, PROVIDER credential_chain, "
                         "CHAIN 'web_identity', REGION 'ap-guangzhou');", {})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TKE", result.stderr)
        result = execute("CREATE SECRET bad (TYPE cos, PROVIDER credential_chain, "
                         "CHAIN 'web_identity', REGION 'ap-guangzhou', "
                         "ASSUME_ROLE_ARN 'qcs::cam::uin/12345678:roleName/TestRole', "
                         "OIDC_PROVIDER_ID 'fixture', WEB_IDENTITY_TOKEN_FILE 'https://example.com/token');", {})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("absolute local file path", result.stderr)

    def test_sts_validation_before_network(self):
        prefix = "TYPE cos, PROVIDER credential_chain, REGION 'ap-guangzhou'"
        role = "ASSUME_ROLE_ARN 'qcs::cam::uin/12345678:roleName/TestRole'"
        for options, error, env in [
            ("CHAIN 'sts', SOURCE_CHAIN 'sts'", "SOURCE_CHAIN", {}),
            ("CHAIN 'sts', SOURCE_CHAIN 'env'", "ASSUME_ROLE_ARN", {}),
            ("CHAIN 'env', " + role, "requires CHAIN", CREDENTIALS),
            ("CHAIN 'sts', " + role + ", DURATION_SECONDS 43201", "DURATION_SECONDS", CREDENTIALS),
            ("CHAIN 'sts', " + role + ", SESSION_NAME 'bad session'", "SESSION_NAME", CREDENTIALS),
            ("CHAIN 'sts', " + role + ", EXTERNAL_ID 'x'", "EXTERNAL_ID", CREDENTIALS),
            ("CHAIN 'sts', " + role + ", SOURCE_CHAIN 'env'", "Set both", {}),
            ("CHAIN 'sts', SOURCE_CHAIN 'env'", "Set both",
             {"TENCENTCLOUD_ROLE_ARN": "qcs::cam::uin/12345678:roleName/TestRole"}),
        ]:
            with self.subTest(options=options):
                result = execute(f"CREATE SECRET sts_test ({prefix}, {options});", env)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(error, result.stderr)

    def test_secret_mapping_and_scope(self):
        for token in ("", "fixture-token"):
            with self.subTest(temporary=bool(token)):
                result = execute(f"CREATE SECRET cos ({OPTIONS}); "
                                 "SELECT secret_string FROM duckdb_secrets() WHERE name='cos'; "
                                 f"SELECT count(*) FROM which_secret('{BUCKET}file','s3') WHERE name='cos'; "
                                 "SELECT count(*) FROM which_secret('s3://other/file','s3') WHERE name='cos';",
                                 {**CREDENTIALS, "TENCENTCLOUD_TOKEN": token})
                self.assertEqual(result.returncode, 0, result.stderr)
                for expected in ("endpoint=cos.ap-guangzhou.myqcloud.com", "url_style=vhost",
                                 "use_ssl=true", "key_id=redacted", "secret=redacted"):
                    self.assertIn(expected, result.stdout)
                self.assertEqual("session_token=redacted" in result.stdout, bool(token))
                self.assertNotIn("fixture-", result.stdout)
                self.assertEqual(result.stdout.splitlines()[-2:], ["1", "0"])

    def test_incomplete_credentials(self):
        for missing in CREDENTIALS:
            with self.subTest(missing=missing):
                result = execute(f"CREATE SECRET cos ({OPTIONS});",
                                 {k: v for k, v in CREDENTIALS.items() if k != missing})
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Set both", result.stderr)

    def test_missing_region_fails_at_creation(self):
        with tempfile.TemporaryDirectory() as home:
            setup = "SET home_directory='" + home.replace("'", "''") + "'; SET s3_region=''; "
            result = execute(setup + "CREATE SECRET cos (TYPE s3, PROVIDER tencentcloud);", CREDENTIALS)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Tencent COS requires region", result.stderr)
            self.assertIn("TENCENTCLOUD_REGION", result.stderr)

    def test_multi_bucket_region(self):
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root) / ".tccli"
            folder.mkdir()
            (folder / "dev.configure").write_text(json.dumps({"_sys_param": {"region": "ap-beijing"}}))
            sql = "SET home_directory='" + root.replace("'", "''") + "'; "
            create = "CREATE SECRET multi (TYPE s3, PROVIDER tencentcloud"
            query = ("SELECT secret_string FROM duckdb_secrets() WHERE name='multi'; "
                     "SELECT count(*) FROM which_secret('s3://second/data', 's3') WHERE name='multi';")
            env = {**CREDENTIALS, "TCCLI_PROFILE": "dev"}
            for prefix, options, extra, region in [
                ("", "", {}, "ap-beijing"),
                ("", "", {"TENCENTCLOUD_REGION": "ap-shanghai"}, "ap-shanghai"),
                ("SET s3_region='ap-chengdu'; ", "", {"TENCENTCLOUD_REGION": "ap-shanghai"}, "ap-chengdu"),
                ("SET s3_region='ap-chengdu'; ", ", REGION 'ap-guangzhou'", {}, "ap-guangzhou"),
            ]:
                result = execute(sql + prefix + create + options + "); " + query, {**env, **extra})
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("cos." + region + ".myqcloud.com", result.stdout)
                self.assertEqual(result.stdout.splitlines()[-1], "1")
            result = execute(sql + create + ", SCOPE 's3://first/'); " + query, env)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.splitlines()[-1], "0")

    def test_cos_alias(self):
        cli = os.environ.get("DUCKDB_CLI", "duckdb")
        ext = str(EXTENSION).replace("'", "''")
        version = subprocess.check_output([cli, "-csv", "-noheader", "-c", "SELECT version();"], text=True).strip()
        if version.startswith("v1.5."):
            # Variegata httpfs has no custom URL alias setting. Test the explicit
            # S3-compatible COS scope instead of claiming cos:// support.
            result = execute(
                "CREATE SECRET legacy (TYPE cos, PROVIDER credential_chain, CHAIN 'env', "
                "REGION 'ap-guangzhou', SCOPE 's3://demo-1250000000/'); "
                "SELECT name FROM which_secret('s3://demo-1250000000/data', 's3'); "
                "SELECT count(*) FROM which_secret('s3://other/data', 's3') WHERE name='legacy'; "
                "SELECT count(*) FROM duckdb_settings() WHERE name='s3_url_scheme_aliases';", CREDENTIALS)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.splitlines()[-3:], ["legacy", "0", "0"])
            return
        for setup in ("LOAD httpfs; SET GLOBAL s3_url_scheme_aliases=['other']; " + f"LOAD '{ext}';",
                      f"LOAD '{ext}'; LOAD httpfs;"):
            result = subprocess.run([cli, "-unsigned", "-csv", "-noheader", "-c", setup +
                f" CREATE SECRET cos_test ({OPTIONS}); "
                "SELECT current_setting('s3_url_scheme_aliases'); "
                "SELECT name FROM which_secret('cos://demo-1250000000/data', 's3'); "
                "SELECT count(*) FROM which_secret('cos://other/data', 's3') WHERE name='cos_test';"],
                env={**os.environ, **CREDENTIALS}, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            aliases, match, outside = result.stdout.splitlines()[-3:]
            self.assertIn("cos", aliases)
            self.assertIn("cosn", aliases)
            if "other" in setup:
                self.assertIn("other", aliases)
            self.assertEqual((match, outside), ("cos_test", "0"))

    def test_prefix(self):
        result = execute(f"CREATE SECRET cos ({OPTIONS}, SCOPE '{BUCKET}data/'); "
                         f"SELECT count(*) FROM which_secret('{BUCKET}outside','s3') WHERE name='cos';",
                         CREDENTIALS)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[-1], "0")

    def test_profile(self):
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root) / ".tccli"
            folder.mkdir()
            profile = folder / "dev.credential"
            profile.write_text(json.dumps({"secretId": "fixture-id", "secretKey": "fixture-key",
                                           "token": "fixture-token"}))
            prefix = "SET home_directory='" + root.replace("'", "''") + "'; "
            sql = prefix + f"CREATE SECRET cos ({OPTIONS}, PROFILE 'dev'); "
            result = execute(sql + "SELECT secret_string FROM duckdb_secrets() WHERE name='cos';", {})
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("session_token=redacted", result.stdout)
            self.assertNotIn("fixture-", result.stdout)
            profile.write_text("invalid fixture-key")
            result = execute(sql, {})
            self.assertNotEqual(result.returncode, 0)
            self.assertNotIn("fixture-key", result.stderr)
            self.assertIn("credential JSON", result.stderr)

    def test_profile_expiration(self):
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root) / ".tccli"
            folder.mkdir()
            profile = folder / "dev.credential"
            credentials = {"secretId": "fixture-id", "secretKey": "fixture-key",
                           "token": "fixture-token"}
            prefix = "SET home_directory='" + root.replace("'", "''") + "'; "
            sql = prefix + f"CREATE SECRET cos ({OPTIONS}, CHAIN 'profile', PROFILE 'dev'); "
            profile.write_text(json.dumps({**credentials, "expiresAt": 4102444800}))
            result = execute(sql + "SELECT secret_string FROM duckdb_secrets() WHERE name='cos';", {})
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("expiration_epoch_ms=4102444800000", result.stdout)
            self.assertNotIn("fixture-", result.stdout)
            for expires in (1, "invalid", -1, 9223372036854775807):
                with self.subTest(expires=expires):
                    profile.write_text(json.dumps({**credentials, "expiresAt": expires}))
                    result = execute(sql, {})
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("expir", result.stderr.lower())
                    self.assertNotIn("fixture-key", result.stderr)

    def test_default_chain(self):
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root) / ".tccli"
            folder.mkdir()
            profile = folder / "default.credential"
            profile.write_text(json.dumps({"secretId": "profile-id", "secretKey": "profile-key",
                                           "token": "profile-token"}))
            prefix = "SET home_directory='" + root.replace("'", "''") + "'; "
            sql = prefix + f"CREATE SECRET cos ({OPTIONS}); SELECT secret_string FROM duckdb_secrets();"
            result = execute(sql, {})
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("session_token=redacted", result.stdout)
            result = execute(sql, CREDENTIALS)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn("session_token=redacted", result.stdout)
            profile.rename(folder / "dev.credential")
            result = execute(sql, {"TCCLI_PROFILE": "dev"})
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("session_token=redacted", result.stdout)
            result = execute(sql, {"TCCLI_PROFILE": "missing"})
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("missing.credential", result.stderr)
            profile.write_text("{bad")
            result = execute(sql, {})
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("credential JSON", result.stderr)
            profile.write_text(json.dumps({"secretId": "fixture-id", "secretKey": "fixture-key",
                                           "role-arn": "fixture-role"}))
            result = execute(sql, {})
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("ASSUME_ROLE_ARN", result.stderr)

    def test_tencentcloud_identity_isolated_from_s3(self):
        setup = ("CREATE SECRET aws_s3 (TYPE s3, KEY_ID 'fixture-s3-id', SECRET 'fixture-s3-key', "
                 "REGION 'us-east-1', SCOPE 's3://fixture-aws/'); "
                 "CREATE SECRET cloud (TYPE tencentcloud, PROVIDER config, KEY_ID 'fixture-tc-id', "
                 "SECRET 'fixture-tc-key', REGION 'ap-shanghai'); ")
        result = execute(setup + "SELECT name FROM which_secret('s3://fixture-aws/data', 's3'); "
                         "SELECT count(*) FROM which_secret('s3://other/data', 's3');", {})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[-2:], ["aws_s3", "0"])
        result = execute(setup + "FROM tencentcloud_identity(secret := 'aws_s3');", {})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TYPE tencentcloud", result.stderr)

    def test_external_access(self):
        sql = "FROM duckdb_secrets(); SET enable_external_access=false; "
        result = execute(sql + f"CREATE SECRET cos ({OPTIONS});", CREDENTIALS)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("external access", result.stderr)

    def test_invalid_configuration(self):
        for options, error in ((OPTIONS + ", REFRESH 'bad'", "REFRESH"),
                               (OPTIONS + ", PROFILE '../bad'", "PROFILE"),
                               (OPTIONS + ", CHAIN 'other'", "CHAIN"),
                               (OPTIONS + ", SCOPE 's3://other/'", "SCOPE"),
                               (OPTIONS.replace("ap-guangzhou", "../invalid"), "DNS label"),
                               ("TYPE s3, PROVIDER tencentcloud, BUCKET 'Bad Bucket', REGION 'ap-beijing'", "DNS label")):
            with self.subTest(options=options):
                result = execute(f"CREATE SECRET cos ({options});", CREDENTIALS)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(error, result.stderr)


if __name__ == "__main__":
    unittest.main()
