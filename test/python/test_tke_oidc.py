"""Run in an isolated network namespace with the fixture CA trusted and STS on loopback."""
import json
import socket
import ssl
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

cert, key = sys.argv[2:4]
from test_credentials import OPTIONS, execute

HOST = "sts.tencentcloudapi.com"


class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        self.server.requests.append((dict(self.headers), json.loads(self.rfile.read(int(self.headers["Content-Length"])))))
        body = json.dumps({"Response": self.server.response}).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def main():
    assert socket.gethostbyname(HOST) == "127.0.0.1"
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    with HTTPServer(("127.0.0.1", 443), Handler) as server, tempfile.TemporaryDirectory() as folder:
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        server.requests = []
        threading.Thread(target=server.serve_forever, daemon=True).start()
        path = Path(folder) / "token"
        env = {"TKE_REGION": "ap-beijing", "TKE_PROVIDER_ID": "fixture-provider",
               "TKE_ROLE_ARN": "fixture-role", "TKE_WEB_IDENTITY_TOKEN_FILE": str(path)}
        good = {"Credentials": {"TmpSecretId": "id", "TmpSecretKey": "private-key", "Token": "private-token"},
                "ExpiredTime": int(time.time()) + 900}
        for chain, token, response, ok in [
            ("", "jwt.first.token", good, True),
            (", CHAIN 'tke_oidc'", "jwt.next.token", good, True),
            ("", "jwt.next.token", {"Error": {"Message": "private-error"}}, False),
            ("", "jwt.next.token", {**good, "ExpiredTime": 0}, False),
            ("", "jwt.next.token", {"Credentials": {}}, False),
        ]:
            path.write_text(token)
            server.response = response
            result = execute(f"SET home_directory='{folder}'; CREATE SECRET qa ({OPTIONS}{chain}); "
                             "SELECT secret_string FROM duckdb_secrets();", env)
            assert (result.returncode == 0) == ok, result.stderr
            assert len(server.requests) == 1
            headers, payload = server.requests.pop()
            assert headers["Authorization"] == "SKIP"
            assert headers["X-TC-Action"] == "AssumeRoleWithWebIdentity"
            assert headers["X-TC-Region"] == env["TKE_REGION"]
            assert payload == {"ProviderId": "fixture-provider", "RoleArn": "fixture-role",
                               "WebIdentityToken": token, "RoleSessionName": "duckdb-tencentcloud"}
            assert token not in result.stderr + result.stdout
            assert "private-" not in result.stderr + result.stdout
            if ok:
                assert "refresh_info=redacted" in result.stdout
                assert "session_token=redacted" in result.stdout
        setup = f"SET home_directory='{folder}'; CREATE SECRET qa ({OPTIONS});"
        for field in env:
            partial = {k: v for k, v in env.items() if k != field}
            result = execute(setup, partial)
            assert result.returncode != 0 and field in result.stderr
        for contents in ("", "invalid private-token", "x" * 65537):
            path.write_text(contents)
            result = execute(setup, env)
            assert result.returncode != 0 and "private-token" not in result.stderr
        assert not server.requests
        server.shutdown()


if __name__ == "__main__":
    main()
