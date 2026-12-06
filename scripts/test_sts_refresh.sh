#!/usr/bin/env bash
# Run on Linux as root; all fixture routes and trust changes are isolated.
set -euo pipefail
if [[ "${1:-}" != --inside ]]; then
    exec unshare --mount --net --propagation private "$0" --inside "$@"
fi
shift
extension=$(realpath "${1:?provide the extension binary}")
root=$(mktemp -d)
cleanup() {
    umount /etc/hosts 2>/dev/null || true
    umount /etc/ssl/certs/ca-certificates.crt 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT
ip link set lo up
printf '%s\n' '127.0.0.1 localhost sts.tencentcloudapi.com fixture-1250000000.cos.ap-guangzhou.myqcloud.com' > "$root/hosts"
mount --bind "$root/hosts" /etc/hosts
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=sts.tencentcloudapi.com \
    -addext 'subjectAltName=DNS:sts.tencentcloudapi.com,DNS:fixture-1250000000.cos.ap-guangzhou.myqcloud.com' \
    -keyout "$root/key.pem" -out "$root/cert.pem" 2>/dev/null
# Only this namespace sees the fixture CA; no system trust store is changed.
mount --bind "$root/cert.pem" /etc/ssl/certs/ca-certificates.crt
python3 test/python/test_sts_refresh.py "$extension" "$root"
