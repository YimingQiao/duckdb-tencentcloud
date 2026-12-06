#!/usr/bin/env bash
# Runs on a disposable Linux CI runner. Redirect only the fixture bucket to SeaweedFS.
set -euo pipefail
extension=$(realpath "${1:?provide the extension binary}")
# Exercise the actual STS provider/renewal path before starting the S3 fixture.
sudo env HOME="$HOME" DUCKDB_CLI="$(command -v duckdb)" \
    "$(dirname "$0")/test_sts_refresh.sh" "$extension"
endpoint=cos.us-east-1.myqcloud.com
bucket=fixture-1250000000
second=second-1250000000
tmp=$(mktemp -d)
container="tencentcloud-s3-$RANDOM"
cleanup() {
    docker rm -f "$container" >/dev/null 2>&1 || true
    sudo sed -i "/# $container\$/d" /etc/hosts
    rm -rf "$tmp"
}
trap cleanup EXIT
echo "127.0.0.1 $endpoint $bucket.$endpoint $second.$endpoint # $container" | sudo tee -a /etc/hosts >/dev/null
mkdir -p "$tmp/certs" "$tmp/.tccli"
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj "/CN=$endpoint" \
    -addext "subjectAltName=DNS:$endpoint,DNS:*.$endpoint" \
    -keyout "$tmp/certs/private.key" -out "$tmp/certs/public.crt" 2>/dev/null
export AWS_ACCESS_KEY_ID=fixture-access-id AWS_SECRET_ACCESS_KEY=fixture-signing-key AWS_DEFAULT_REGION=us-east-1
cat > "$tmp/identity.json" <<JSON
{"identities":[{"name":"fixture","credentials":[{"accessKey":"$AWS_ACCESS_KEY_ID","secretKey":"$AWS_SECRET_ACCESS_KEY"}],"actions":["Admin","Read","Write","List"]}]}
JSON
# This throwaway key must be readable by the unprivileged container user.
chmod 644 "$tmp/certs/private.key"
docker run --detach --name "$container" --publish 127.0.0.1:443:9443 \
    --volume "$tmp/certs:/certs:ro" --volume "$tmp/identity.json:/identity.json:ro" \
    chrislusf/seaweedfs:4.47 server -dir=/data -ip=localhost -ip.bind=0.0.0.0 \
    -master.volumeSizeLimitMB=128 -s3 -s3.port.https=9443 -s3.domainName="$endpoint" \
    -s3.key.file=/certs/private.key -s3.cert.file=/certs/public.crt -s3.config=/identity.json >/dev/null
for attempt in $(seq 1 30); do
    if AWS_MAX_ATTEMPTS=1 aws --cli-connect-timeout 2 --cli-read-timeout 3 --ca-bundle "$tmp/certs/public.crt" --endpoint-url "https://$endpoint" s3api list-buckets >/dev/null 2>&1; then
        break
    fi
    if [[ "$attempt" == 30 || "$(docker inspect --format '{{.State.Running}}' "$container")" != true ]]; then
        docker logs --tail 40 "$container" >&2
        exit 1
    fi
    sleep 1
done
aws --ca-bundle "$tmp/certs/public.crt" --endpoint-url "https://$endpoint" s3api create-bucket --bucket "$bucket"
aws --ca-bundle "$tmp/certs/public.crt" --endpoint-url "https://$endpoint" s3api create-bucket --bucket "$second"
scheme=s3
if duckdb -csv -noheader -c "LOAD httpfs; SELECT name FROM duckdb_settings() WHERE name='s3_url_scheme_aliases'" | grep -qx s3_url_scheme_aliases; then
    scheme=cos
fi
export TENCENTCLOUD_SECRET_ID="$AWS_ACCESS_KEY_ID" TENCENTCLOUD_SECRET_KEY="$AWS_SECRET_ACCESS_KEY"
duckdb -unsigned -bail -csv -noheader >"$tmp/write-result" <<SQL
LOAD httpfs;
LOAD '$extension';
SET ca_cert_file='$tmp/certs/public.crt';
CREATE SECRET writer (TYPE cos, PROVIDER config, REGION 'us-east-1', KEY_ID 'fixture-access-id', SECRET 'fixture-signing-key', SCOPE ['s3://', 'cos://']);
COPY (SELECT 8 AS n) TO '$scheme://$second/fixture.parquet' (FORMAT PARQUET);
COPY (SELECT 42 AS n) TO 's3://$bucket/fixture.parquet' (FORMAT PARQUET);
SQL
# Authentication must fail with the first key. The same DuckDB process must
# resolve the profile again and retry with its replacement to read the object.
unset TENCENTCLOUD_SECRET_ID TENCENTCLOUD_SECRET_KEY
export TCCLI_PROFILE=reader
printf '{"secretId":"fixture-access-id","secretKey":"expired-fixture"}' > "$tmp/.tccli/reader.credential"
printf '{"secretId":"fixture-access-id","secretKey":"fixture-signing-key"}' > "$tmp/.tccli/new.credential"
duckdb -unsigned -bail -csv -noheader >"$tmp/read-result" <<SQL
LOAD httpfs;
LOAD '$extension';
SET ca_cert_file='$tmp/certs/public.crt';
SET home_directory='$tmp';
CREATE SECRET reader (TYPE cos, PROVIDER credential_chain, REGION 'us-east-1', SCOPE ['s3://', 'cos://']);
.shell mv '$tmp/.tccli/new.credential' '$tmp/.tccli/reader.credential'
SELECT sum(n) FROM read_parquet(['s3://$bucket/fixture.parquet', '$scheme://$second/fixture.parquet']);
SQL
grep -qx 50 "$tmp/read-result"
