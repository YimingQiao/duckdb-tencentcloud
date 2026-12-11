# DuckDB Tencent Cloud Extension

[简体中文](README.zh-CN.md)

Query your Tencent Cloud identity, object storage buckets, and TCLake metadata from DuckDB. Read and write object storage data using `httpfs`.

![DuckDB terminal demo](docs/terminal-demo.gif)

TPC-H demo data. [MP4](docs/terminal-demo.mp4) · [VHS script](docs/terminal-demo.tape)

## Install

```sql
INSTALL tencentcloud FROM community;
LOAD tencentcloud;
```

See the [community package matrix](https://duckdb.org/community_extensions/extensions/tencentcloud) for supported versions.

## Identity and resource discovery

If the community package lacks them, [build from source](#build-from-source) and load the resulting `tencentcloud.duckdb_extension` by path.

Replace `tpch`, `sf1`, and `nation` with names from your account. See [Authentication](#authentication) for credential setup.

```sql
FROM tencentcloud_identity();
FROM cos_buckets(region := 'ap-shanghai');
FROM tclake_catalogs();
FROM tclake_schemas('tpch');
FROM tclake_tables('tpch', 'sf1');
FROM tclake_table_info('tpch', 'sf1', 'nation');
```

DuckDB resolves the default credentials on the first query that needs them, caches them for the connection, and refreshes them when the expiry is known. Use `SET tencentcloud_default_credentials = false;` to disable the default chain for discovery.

To select a TCCLI profile explicitly, create a `TYPE tencentcloud` secret.

```sql
CREATE SECRET tc (
    TYPE tencentcloud, PROVIDER credential_chain,
    PROFILE 'dev', REGION 'ap-shanghai'
);
FROM tencentcloud_identity(secret := 'tc');
```

All discovery functions accept `secret` and `region` as optional named arguments.

- `secret` selects a `TYPE tencentcloud` secret by name. By default the functions use the sole explicit secret or, if none exists, the default chain. Specify a name when there are several.
- `region` overrides the identity's region for STS and TCLake. In `cos_buckets()` it filters the results by region. Omit it to list buckets across regions.

For `TYPE tencentcloud`, region precedence is `REGION` → `TENCENTCLOUD_REGION` → tccli profile → region with the most COS buckets → `ap-guangzhou`.

Service errors include the error code and request ID when available.

In a Tencent Cloud VPC without public internet access, use the private API
endpoints for catalog discovery and caller identity:

```sql
SET tencentcloud_use_internal_endpoint = true;
```


### Functions

- `tclake_table_partitions(catalog, schema, table)` lists authoritative DMS partition records (name, values, location, InputFormat, SerDe and allowlisted SerDe parameters). It requires DMS metadata permissions and never falls back to directory discovery. The table-info function also exposes allowlisted compression and text-format properties, including table-level overrides.

- `tencentcloud_identity()` calls STS `GetCallerIdentity` and returns `account_id`, `user_id`, `principal_id`, `arn`, `type`, and `request_id`.
- `cos_buckets()` returns the full bucket `name` with its APPID suffix, `region`, and `created_at` (`TIMESTAMPTZ`). Use the name in `cos://<name>/` paths.
- `tclake_catalogs()` lists TCLake Lakehouse and Volume catalogs in the selected region. It returns `region`, `catalog_id`, `name`, `type`, `comment`, `status`, `created_at`, `updated_at`, and `error`. The status is the numeric service status and timestamps are returned as text. [DescribeCatalogs](https://cloud.tencent.com/document/api/1342/138721), `Type=LAKEHOUSE` / `Type=VOLUME`
- `tclake_schemas(catalog)` returns `catalog_name`, `schema_name`, `region`, and `error` for visible schemas. [DescribeSchemaNamesPage](https://cloud.tencent.com/document/api/1342/138720)
- `tclake_tables(catalog[, schema])` lists tables in one schema or across visible schemas. It returns `catalog_name`, `schema_name`, `table_name`, `region`, and `error`. [DescribeCatalogTableNamesPage](https://cloud.tencent.com/document/api/1342/138722)
- `tclake_table_info(catalog, schema, table)` returns one metadata row with the table format, type, comment, `location`, `columns`, and `request_id`. `columns` is a list of structs with `name`, `type`, `type_text`, `comment`, `nullable`, and `is_primary_key`. `metadata_location` and `manifest_location` are populated when the service reports them. It also exposes allowlisted Hive storage properties, identity partition keys and flags for unsupported SerDe/partition options. Arbitrary table properties are not returned. Reading table rows requires a separate scan. [DescribeCatalogTableInfo](https://cloud.tencent.com/document/api/1342/138724)

The three listing functions report service errors in an `error` column. Successful rows have `error IS NULL`; a failed catalog type or schema returns an error row and other independent listings continue. Invalid arguments still raise SQL errors.

## Read and write object storage data

On DuckDB 2.0+, use `httpfs` and a `TYPE cos` secret. Replace `<bucket-name-appid>` with the full bucket name, including its APPID.

```sql
INSTALL httpfs;
LOAD httpfs;

CREATE SECRET storage_data (
    TYPE cos, PROVIDER credential_chain,
    REGION 'ap-guangzhou'
);

SELECT count(*) FROM 'cos://<bucket-name-appid>/events/*.parquet';
COPY (SELECT 42 AS id) TO 'cos://<bucket-name-appid>/output/sample.parquet' (FORMAT PARQUET);
```

To use a `cosn://` path from catalog metadata, add the matching `cosn://<bucket-name-appid>/` to the secret's `SCOPE`.

### DuckDB 1.5.x (Variegata)

With DuckDB 1.5.5 or 1.5.6, use `s3://` and scope the secret to the object storage bucket.

```sql
CREATE SECRET storage_data (
    TYPE cos, PROVIDER credential_chain,
    REGION 'ap-guangzhou',
    SCOPE 's3://<bucket-name-appid>/'
);
SELECT count(*) FROM 's3://<bucket-name-appid>/events/*.parquet';
```

## Authentication

By default the provider checks these sources in order:

1. **Environment** — `TENCENTCLOUD_SECRET_ID` and `TENCENTCLOUD_SECRET_KEY`. For temporary credentials, also set `TENCENTCLOUD_TOKEN`.
2. **tccli profile** — reads the profile named by `TCCLI_PROFILE`, or `default`, from `~/.tccli/`. Add `PROFILE 'dev'` to `CREATE SECRET` to select a profile explicitly.
3. **TKE workload identity** — associate the ServiceAccount with a trusted CAM role. The provider exchanges its projected OIDC token for temporary credentials through STS.
4. **CVM instance role** — retrieves temporary credentials from the instance metadata service.

For a profile with temporary credentials, the extension reads `expiresAt` when present and passes the expiration to DuckDB. A refreshed profile is re-read on an HTTPFS credential refresh. Expired credentials produce an explicit error. Browser authorization and SSO sessions must still be renewed by the login provider; the extension does not run tccli or exchange browser login tokens. For native automatic renewal, use a CAM role, CVM instance role or TKE workload identity.

Set `CHAIN` to `'env'`, `'profile'`, `'tke_oidc'`, or `'cvm_role'` to select a single source. TKE requires `TKE_REGION`, `TKE_PROVIDER_ID`, `TKE_ROLE_ARN`, and `TKE_WEB_IDENTITY_TOKEN_FILE`. See the [TKE Pod identity guide](https://www.tencentcloud.com/document/product/457/85231) for cluster setup.

For clusters with private network access only, set `TENCENTCLOUD_STS_ENDPOINT=sts.internal.tencentcloudapi.com`.

The `config` provider accepts explicit credentials. Use `CHAIN 'sts'` with `ASSUME_ROLE_ARN` to assume a CAM role, or specify an ordered chain such as `CHAIN 'env;profile;cvm_role'`.

For services that require temporary credentials without a CAM role, create a
`TYPE tencentcloud, PROVIDER federation` secret from an existing named
Tencent Cloud secret. Supply a CAM `POLICY` JSON document and optionally
`DURATION_SECONDS` (default 1800). The provider uses STS GetFederationToken,
whose permissions are limited to the intersection of the source identity
and the requested policy. It records expiration and refresh parameters.
The standard credential chain is unchanged.


## Browser WebAssembly

On DuckDB-Wasm 2.0.1 (exception-handling and threaded builds), the `config`
provider supports authenticated reads through the browser HTTPFS implementation.
Use temporary, least-privilege object storage credentials and an explicit bucket scope:

```sql
LOAD httpfs;
LOAD tencentcloud;
CREATE SECRET browser_storage (
    TYPE cos, PROVIDER config,
    REGION 'ap-guangzhou', KEY_ID '<temporary-id>',
    SECRET '<temporary-key>', SESSION_TOKEN '<temporary-token>',
    SCOPE 'cos://<bucket-name-appid>/'
);
SELECT count(*) FROM 'cos://<bucket-name-appid>/events/*.parquet';
```

The bucket must allow the browser origin and required HTTP headers in its CORS
configuration. The browser cannot use native environment/profile discovery,
instance metadata, or native STS requests; `credential_chain` reports an explicit
unsupported-operation error instead of silently falling back to another identity.
Do not expose long-lived object storage keys in a web page. Check the community
compatibility matrix before installing a published Wasm package. The 1.5.6 exception-handling
build also works with an explicit `s3://` scope when compiled using the
matching Emscripten 3.1.71 toolchain; the 2.0.1 builds use 6.0.9.

## Build from source

The [`v2.0-cyanoptera`](https://github.com/YimingQiao/duckdb-tencentcloud/tree/v2.0-cyanoptera) branch tracks DuckDB 2.0.x. Use an extension binary built for your DuckDB patch version.

Supported platforms are Linux (x86_64 and ARM64), macOS (x86_64 and ARM64), and Windows (x64 and ARM64, MSVC, DuckDB 2.0).

On Linux and macOS, install CMake, Ninja, a C++ toolchain, libcurl 7.68+, OpenSSL, libxml2, and Python 3.10 or later. From the repository root, run:

```sh
git submodule update --init --recursive
GEN=ninja make
make test
```

On Windows, start Git Bash from an x64 Visual Studio Developer Command Prompt with CMake, Ninja, and Python available. Set `VCPKG_INSTALLATION_ROOT` to a bootstrapped vcpkg checkout. From the repository root, build for the DuckDB version you use:

```sh
git submodule update --init --recursive
git -C duckdb checkout v2.0.1
scripts/build_for_cli.sh v2.0.1
```

### API diagnostics (DuckDB 2.0)

```sql
CALL enable_logging('TencentCloudAPI', storage='memory');
SELECT * FROM tclake_catalogs();
SELECT operation, request_id, error_code, duration_ms, success,
       attempt, will_retry, retry_delay_ms
FROM duckdb_logs_parsed('TencentCloudAPI');
```

This records each HTTP attempt for a read-only DLC or STS discovery request,
including separate pagination requests. Transient network errors, throttling
and service errors use bounded exponential backoff. Authorization and
validation failures are not retried. Set `tencentcloud_api_max_retries`
(default 2, range 0–5) to change the retry limit. The log does not contain
credentials or request bodies.

### Raw catalog metadata

Table details and partition discovery expose a `response` column containing
the service object as JSON text. Catalog, schema and table lists return
only their structured columns.
For tables with metadata that cannot be normalized, use a direct response
function:

```sql
SELECT json_extract(response, '$.Table.Properties')
FROM tclake_get_table_response('catalog', 'schema', 'table');
```

### DuckDB HTTP transport (DuckDB 2.0)

```sql
CALL enable_logging(['HTTP', 'TencentCloudAPI'], storage='memory');
SELECT * FROM tclake_catalogs();
```

By default, read-only DLC and STS discovery requests are sent via
DuckDB's HTTP transport using the Tencent SDK's TC3 signing primitives.
It honors DuckDB's proxy and CA settings, requires certificate verification,
does not follow redirects, and retains the API layer's bounded retry policy.
Set `tencentcloud_network_calls_via_duckdb = false` to use the SDK
transport instead. COS bucket discovery and credential refresh are unchanged. The HTTP log follows DuckDB's redaction
settings; keep redaction enabled when working with credentials.

### Concurrent metadata discovery

```sql
SELECT * FROM tclake_get_schema_response('catalog', 'schema');
SELECT table_name, table_format
FROM tclake_table_infos('catalog', 'schema', ['orders', 'customers']);
SET tencentcloud_table_info_parallelism = 4;
SET tencentcloud_partition_page_parallelism = 4;
```

The schema response uses DescribeDMSDatabase and requires its permissions.
Table metadata batches accept up to 100 unique names and issue independent
detail requests concurrently (1–8 workers, default 4). The DLC API does not
provide a usable multi-table detail response in the tested catalog, so this
reduces latency, not the number of remote requests.

Partition pagination is sequential by default. When enabled, fixed-size
pages after the first full page can run concurrently (1–8 workers). Short
first pages keep sequential pagination; inconsistent subsequent page lengths,
totals or duplicate partition names fail rather than silently skipping data.
