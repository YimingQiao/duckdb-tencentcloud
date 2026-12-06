"""Run inside the Linux CI job's loopback-only network namespace."""
import json
import socket
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

from test_credentials import OPTIONS, execute

ROLE_PATH = "/latest/meta-data/cam/security-credentials/"


class RoleMetadata(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.paths.append(self.path)
        if self.path == ROLE_PATH:
            body = b"fixture-role"
        elif self.path == ROLE_PATH + "fixture-role":
            body = json.dumps({"Code": "Success", "TmpSecretId": "fixture-id",
                               "TmpSecretKey": "fixture-key", "Token": "fixture-token",
                               "ExpiredTime": int(time.time()) + 3600}).encode()
        else:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def main():
    assert socket.gethostbyname("metadata.tencentyun.com") == "127.0.0.1"
    with HTTPServer(("127.0.0.1", 80), RoleMetadata) as server, tempfile.TemporaryDirectory() as home:
        server.paths = []
        threading.Thread(target=server.serve_forever, daemon=True).start()
        prefix = "SET home_directory='" + home.replace("'", "''") + "'; "
        sql = prefix + f"CREATE SECRET cos ({OPTIONS}); SELECT secret_string FROM duckdb_secrets();"
        try:
            for profile in (None, {"type": "cvm-role"}):
                if profile:
                    folder = Path(home) / ".tccli"
                    folder.mkdir()
                    (folder / "default.credential").write_text(json.dumps(profile))
                server.paths.clear()
                result = execute(sql, {})
                assert result.returncode == 0, result.stderr
                assert "session_token=redacted" in result.stdout and "fixture-key" not in result.stdout
                assert server.paths == [ROLE_PATH, ROLE_PATH + "fixture-role"], server.paths
        finally:
            server.shutdown()


if __name__ == "__main__":
    main()
