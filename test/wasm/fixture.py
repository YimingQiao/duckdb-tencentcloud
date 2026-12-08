"""Isolated browser integration: CORS-enabled HTTPS COS fixture with dummy credentials."""
import functools
import hashlib
import hmac
import os
from pathlib import Path
import ssl
import subprocess
import sys
import threading
from http.server import BaseHTTPRequestHandler, SimpleHTTPRequestHandler, ThreadingHTTPServer

DATA = b'n\n42\n'
COS_HOST = 'fixture-1250000000.cos.ap-guangzhou.myqcloud.com'
ORIGIN = 'http://localhost:8000'


class Fixture(BaseHTTPRequestHandler):
    errors = []
    hits = []

    def cors(self):
        self.send_header('Cross-Origin-Resource-Policy', 'cross-origin')
        self.send_header('Access-Control-Allow-Origin', ORIGIN)
        self.send_header('Access-Control-Allow-Headers', '*')
        self.send_header('Access-Control-Allow-Methods', 'GET,HEAD,OPTIONS')
        self.send_header('Access-Control-Expose-Headers', 'Content-Length,Content-Range,Accept-Ranges,ETag')

    def do_OPTIONS(self):
        self.send_response(204)
        self.cors()
        self.end_headers()

    def do_HEAD(self):
        self.serve()

    def do_GET(self):
        self.serve()

    def verify_signature(self):
        # Verify the actual SigV4 signature with the dummy key, not just its presence.
        algorithm, raw = self.headers['Authorization'].split(' ', 1)
        assert algorithm == 'AWS4-HMAC-SHA256', 'wrong signing algorithm'
        fields = dict(entry.strip().split('=', 1) for entry in raw.split(','))
        credential, date, region, service, request = fields['Credential'].split('/')
        assert (credential, region, service, request) == ('fixture-id', 'ap-guangzhou', 's3', 'aws4_request'), 'wrong signing scope'
        signed = fields['SignedHeaders']
        headers = ''.join(f"{name}:{' '.join(self.headers[name].split())}\n" for name in signed.split(';'))
        payload = self.headers.get('X-Amz-Content-Sha256', hashlib.sha256(b'').hexdigest())
        canonical = '\n'.join([self.command, '/data.csv', '', headers, signed, payload])
        scope = '/'.join([date, region, service, request])
        string_to_sign = '\n'.join([algorithm, self.headers['X-Amz-Date'], scope,
                                    hashlib.sha256(canonical.encode()).hexdigest()])
        key = b'AWS4fixture-key'
        for part in [date, region, service, request]:
            key = hmac.new(key, part.encode(), hashlib.sha256).digest()
        expected = hmac.new(key, string_to_sign.encode(), hashlib.sha256).hexdigest()
        assert hmac.compare_digest(expected, fields['Signature']), 'incorrect fixture signature'

    def serve(self):
        try:
            assert self.headers['Host'] == COS_HOST, 'wrong COS endpoint'
            assert self.headers.get('X-Amz-Security-Token') == 'fixture-token', 'missing temporary token'
            assert self.path.split('?')[0] == '/data.csv', 'wrong object path'
            self.verify_signature()
            self.hits.append(self.command)
            range_header = self.headers.get('Range')
            payload, status = DATA, 200
            if range_header:
                start, end = (int(x) for x in range_header.removeprefix('bytes=').split('-'))
                end = min(end, len(DATA) - 1)
                payload, status = DATA[start:end + 1], 206
            self.send_response(status)
            self.send_header('Content-Length', str(len(payload)))
            self.send_header('Content-Type', 'text/csv')
            self.send_header('Accept-Ranges', 'bytes')
            self.send_header('Connection', 'close')
            self.cors()
            if status == 206:
                self.send_header('Content-Range', f'bytes {start}-{end}/{len(DATA)}')
            self.end_headers()
            if self.command != 'HEAD':
                self.wfile.write(payload)
        except Exception as error:
            self.errors.append(str(error))
            self.send_response(403)
            self.cors()
            self.end_headers()


class Static(SimpleHTTPRequestHandler):
    def end_headers(self):
        self.send_header('Cross-Origin-Opener-Policy', 'same-origin')
        self.send_header('Cross-Origin-Embedder-Policy', 'require-corp')
        super().end_headers()


def main():
    cert_dir, public_dir = map(Path, sys.argv[1:3])
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert_dir / 'cert.pem', cert_dir / 'key.pem')
    cos = ThreadingHTTPServer(('127.0.0.1', 443), Fixture)
    cos.socket = context.wrap_socket(cos.socket, server_side=True)
    site = ThreadingHTTPServer(('127.0.0.1', 8000), functools.partial(Static, directory=str(public_dir)))
    for server in (cos, site):
        threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        env = {k: v for k, v in os.environ.items() if 'proxy' not in k.lower()}
        subprocess.run(['node', str(Path(__file__).with_name('browser.cjs'))], env=env, timeout=90, check=True)
        assert not Fixture.errors, Fixture.errors
        assert 'HEAD' in Fixture.hits and 'GET' in Fixture.hits, Fixture.hits
        print('HTTPS object requests:', Fixture.hits)
    finally:
        for server in (cos, site):
            server.shutdown()
            server.server_close()


if __name__ == '__main__':
    main()
