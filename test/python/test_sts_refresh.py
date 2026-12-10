"""Offline integration: a local TLS STS endpoint and object store exercise httpfs refresh."""
import hashlib
import hmac
import json
import os
import ssl
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

SOURCE_ID = "fixture-source-id"
SOURCE_KEY = "fixture-source-key"
ROLE = "qcs::cam::uin/12345678:roleName/TestRole"
DATA = b"n\n42\n"
STS_HOST = "sts.tencentcloudapi.com"
COS_HOST = "fixture-1250000000.cos.ap-guangzhou.myqcloud.com"


def digest(value):
    return hashlib.sha256(value).hexdigest()


def sign(key, value):
    return hmac.new(key, value.encode(), hashlib.sha256).digest()


class Fixture(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    calls = 0
    errors = []
    web_identity = False
    token_path = None
    profile_path = None

    def log_message(self, *_):
        pass

    def reply(self, status, body=b"", headers=()):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        for key, value in headers:
            self.send_header(key, value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def do_POST(self):
        try:
            assert self.headers["Host"] == STS_HOST
            body = self.rfile.read(int(self.headers["Content-Length"]))
            request = json.loads(body)
            assert request["RoleArn"] == ROLE
            assert request["RoleSessionName"] == "fixture-session"
            assert request["DurationSeconds"] == 1800
            assert self.headers["X-TC-Version"] == "2018-08-13"
            assert self.headers["X-TC-Region"] == "ap-guangzhou"
            if Fixture.web_identity:
                assert self.headers["X-TC-Action"] == "AssumeRoleWithWebIdentity"
                assert self.headers["Authorization"] == "SKIP"
                assert request["ProviderId"] == "fixture-provider"
                assert request["WebIdentityToken"] == ("fixture.jwt.token" if Fixture.calls == 0 else "replacement.jwt.token")
            else:
                assert self.headers["X-TC-Action"] == "AssumeRole"
                timestamp = int(self.headers["X-TC-Timestamp"])
                date = time.strftime("%Y-%m-%d", time.gmtime(timestamp))
                canonical = ("POST\n/\n\ncontent-type:application/json; charset=utf-8\n"
                             f"host:{STS_HOST}\nx-tc-action:assumerole\n\n"
                             "content-type;host;x-tc-action\n" + digest(body))
                scope = f"{date}/sts/tc3_request"
                to_sign = f"TC3-HMAC-SHA256\n{timestamp}\n{scope}\n" + digest(canonical.encode())
                key = sign(sign(sign(("TC3" + SOURCE_KEY).encode(), date), "sts"), "tc3_request")
                auth = (f"TC3-HMAC-SHA256 Credential={SOURCE_ID}/{scope}, "
                        "SignedHeaders=content-type;host;x-tc-action, Signature=" + sign(key, to_sign).hex())
                assert self.headers["Authorization"] == auth
            Fixture.calls += 1
            number = Fixture.calls
            if Fixture.web_identity and number == 1:
                Fixture.token_path.write_text("replacement.jwt.token")
            response = {"Response": {"Credentials": {"TmpSecretId": f"fixture-id-{number}",
                         "TmpSecretKey": f"fixture-key-{number}", "Token": f"fixture-token-{number}"},
                         "ExpiredTime": int(time.time()) + 1800}}
            self.reply(200, json.dumps(response).encode(), [("Content-Type", "application/json")])
        except Exception as e:
            Fixture.errors.append(f"STS assertion failed: {type(e).__name__}")
            self.reply(400, b"invalid fixture request")

    def do_HEAD(self):
        self.object_request()

    def do_GET(self):
        self.object_request()

    def object_request(self):
        try:
            assert self.headers["Host"] == COS_HOST
            assert self.path.split("?")[0] == "/data.csv"
            token = self.headers.get("X-Amz-Security-Token")
            # Simulate a revoked first token even though its recorded expiration is in the future.
            if token == "fixture-token-1":
                if Fixture.profile_path is not None:
                    replacement = Fixture.profile_path.with_suffix(".new")
                    replacement.write_text(json.dumps({
                        "secretId": "fixture-id-2", "secretKey": "fixture-key-2",
                        "token": "fixture-token-2", "expiresAt": int(time.time()) + 1800}))
                    replacement.replace(Fixture.profile_path)
                self.reply(403, b"<Error><Code>ExpiredToken</Code></Error>")
                return
            assert token == "fixture-token-2"
            assert "Credential=fixture-id-2/" in self.headers.get("Authorization", "")
            headers = [("Accept-Ranges", "bytes"), ("Content-Type", "text/csv")]
            range_header = self.headers.get("Range")
            if self.command == "GET" and range_header:
                start, end = (int(x) for x in range_header.removeprefix("bytes=").split("-"))
                end = min(end, len(DATA) - 1)
                self.reply(206, DATA[start:end + 1], headers + [("Content-Range", f"bytes {start}-{end}/{len(DATA)}")])
            else:
                self.reply(200, DATA, headers)
        except Exception as e:
            Fixture.errors.append(f"COS assertion failed: {type(e).__name__}")
            self.reply(400, b"invalid fixture object request")


def main():
    extension, cert_dir = Path(sys.argv[1]).resolve(), Path(sys.argv[2])
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert_dir / "cert.pem", cert_dir / "key.pem")
    server = ThreadingHTTPServer(("127.0.0.1", 443), Fixture)
    server.socket = context.wrap_socket(server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    cli = os.environ.get("DUCKDB_CLI", "duckdb")
    env = {k: v for k, v in os.environ.items() if not k.startswith(("TENCENTCLOUD_", "TKE_", "AWS_"))
           and k != "TCCLI_PROFILE" and "proxy" not in k.lower()}
    env.update({"TENCENTCLOUD_SECRET_ID": SOURCE_ID, "TENCENTCLOUD_SECRET_KEY": SOURCE_KEY})
    try:
        alias = subprocess.check_output([cli, "-csv", "-noheader", "-c",
            "LOAD httpfs; SELECT count(*) FROM duckdb_settings() WHERE name='s3_url_scheme_aliases';"],
            env=env, text=True).strip() == "1"
        scheme = "cos" if alias else "s3"
        escaped = str(extension).replace("'", "''")
        common = (f"LOAD httpfs; LOAD '{escaped}'; "
                  f"SET ca_cert_file='{cert_dir}/cert.pem'; "
                  f"SET home_directory='{cert_dir}'; ")
        suffix = (f"REGION 'ap-guangzhou', SCOPE '{scheme}://fixture-1250000000/'); "
                  f"SELECT sum(n) FROM read_csv('{scheme}://fixture-1250000000/data.csv', header=true);")
        profile = cert_dir / ".tccli"
        profile.mkdir()
        (profile / "fixture.credential").write_text(json.dumps({
            "secretId": SOURCE_ID, "secretKey": SOURCE_KEY, "role-arn": ROLE,
            "role-session-name": "fixture-session"}))
        token = cert_dir / "web-token"
        token.write_text("fixture.jwt.token")
        clean_env = {k: v for k, v in env.items() if not k.startswith("TENCENTCLOUD_")}
        cases = [
            ("explicit STS", f"CHAIN 'sts', SOURCE_CHAIN 'env', ASSUME_ROLE_ARN '{ROLE}', "
             "SESSION_NAME 'fixture-session', ", env, False),
            ("tccli role profile", "CHAIN 'profile', PROFILE 'fixture', ", clean_env, False),
            ("TKE web identity", f"CHAIN 'web_identity', ASSUME_ROLE_ARN '{ROLE}', "
             f"OIDC_PROVIDER_ID 'fixture-provider', WEB_IDENTITY_TOKEN_FILE '{token}', "
             "SESSION_NAME 'fixture-session', ", clean_env, True),
        ]
        for name, options, case_env, web_identity in cases:
            Fixture.calls = 0
            Fixture.errors = []
            Fixture.web_identity = web_identity
            Fixture.token_path = token
            token.write_text("fixture.jwt.token")
            sql = common + "CREATE SECRET role_test (TYPE cos, PROVIDER credential_chain, " + options + suffix
            result = subprocess.run([cli, "-unsigned", "-bail", "-csv", "-noheader", "-c", sql],
                                    env=case_env, text=True, capture_output=True, timeout=30)
            assert not Fixture.errors, (name, Fixture.errors)
            assert result.returncode == 0, (name, result.stderr)
            assert result.stdout.splitlines()[-1] == "42", (name, result.stdout)
            assert Fixture.calls == 2, f"{name}: expected one initial request and one refresh, got {Fixture.calls}"
            print(f"{name}: SQL credentials and httpfs refresh passed")
        Fixture.profile_path = profile / "rotating.credential"
        Fixture.profile_path.write_text(json.dumps({
            "secretId": "fixture-id-1", "secretKey": "fixture-key-1",
            "token": "fixture-token-1", "expiresAt": int(time.time()) + 1800}))
        Fixture.calls = 0
        Fixture.errors = []
        sql = common + ("CREATE SECRET rotating (TYPE cos, PROVIDER credential_chain, "
                        "CHAIN 'profile', PROFILE 'rotating', REFRESH 'auto', ") + suffix
        result = subprocess.run([cli, "-unsigned", "-bail", "-csv", "-noheader", "-c", sql],
                                env=clean_env, text=True, capture_output=True, timeout=30)
        assert not Fixture.errors, Fixture.errors
        assert result.returncode == 0, result.stderr
        assert result.stdout.splitlines()[-1] == "42", result.stdout
        assert Fixture.calls == 0, "profile reload must not call STS"
        print("Rotated profile: SQL credentials and httpfs refresh passed")
    finally:
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    main()
