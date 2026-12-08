#!/usr/bin/env bash
# Build-time smoke test only. No real credentials or network inside fixture.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
if [[ ${1:-} == --inside ]]; then
    public=$2
    ip link set lo up
    certs=$(mktemp -d)
    trap 'umount /etc/hosts 2>/dev/null || true; rm -rf "$certs"' EXIT
    host=fixture-1250000000.cos.ap-guangzhou.myqcloud.com
    printf '127.0.0.1 localhost %s\n' "$host" > "$certs/hosts"
    mount --bind "$certs/hosts" /etc/hosts
    openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj "/CN=$host" \
      -addext "subjectAltName=DNS:$host" -keyout "$certs/key.pem" -out "$certs/cert.pem" 2>/dev/null
    # Chromium trusts only this fixture's self-signed key, not arbitrary certificates.
    export FIXTURE_SPKI=$(openssl x509 -in "$certs/cert.pem" -pubkey -noout | openssl pkey -pubin -outform der | openssl dgst -sha256 -binary | openssl base64 -A)
    python3 "$here/fixture.py" "$certs" "$public"
    exit
fi
extension=$(realpath "${1:?provide the wasm extension}")
export DUCKDB_TAG=${DUCKDB_TAG:-v2.0.1} WASM_ARCH=${WASM_ARCH:-wasm_eh}
public=$(mktemp -d)
trap 'rm -rf "$public"' EXIT
cp "$here/fixture.html" "$public/"
package=duckdb-wasm
entry=browser-entry.mjs
if [[ "$DUCKDB_TAG" == v1.5.* ]]; then
    package=duckdb-wasm-lts
    entry=browser-entry-lts.mjs
fi
ln -s "$here/node_modules/@duckdb/$package/dist" "$public/dist"
"$here/node_modules/.bin/esbuild" "$here/$entry" --bundle --format=esm --platform=browser --outfile="$public/browser-bundle.mjs"
cp "$extension" "$public/tencentcloud.duckdb_extension.wasm"
curl -fsSL --compressed "https://extensions.duckdb.org/$DUCKDB_TAG/$WASM_ARCH/httpfs.duckdb_extension.wasm" -o "$public/httpfs.duckdb_extension.wasm"
if [[ $(id -u) == 0 ]]; then
    unshare --mount --net --propagation private "$0" --inside "$public"
else
    unshare -Urmn --propagation private "$0" --inside "$public"
fi
