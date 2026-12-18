# Tencent Cloud for DuckDB

[简体中文](README.zh-CN.md) · [Quick start](#quick-start) · [COS](#cos) · [TCLake](#tclake) · [Authentication](#authentication) · [Build](#build-from-source)

Browse Tencent Cloud Object Storage (COS), explore TCLake catalogs, and query Parquet files directly from DuckDB.

![Exploring TPC-H data on Tencent Cloud in the DuckDB CLI](docs/terminal-demo.gif)

[Watch the demo](docs/terminal-demo.mp4) · [View the script](docs/terminal-demo.tape) · [Supported versions and platforms](https://duckdb.org/community_extensions/extensions/tencentcloud)

## Quick start

With a configured Tencent Cloud identity, run these queries in DuckDB 2.0 to check your account and find a bucket.

```sql
INSTALL tencentcloud FROM community;
LOAD tencentcloud;
INSTALL httpfs;
LOAD httpfs;

FROM tencentcloud_identity();
FROM cos_buckets(region := 'ap-shanghai');
```

> [!NOTE]
> These examples follow the source in this branch. If your community package lacks a function, [build the extension](#build-from-source) for your DuckDB version.

## COS

Use the full bucket name from `cos_buckets()`, including the APPID suffix. Replace `analytics-1250000000` and `events/` with your bucket and directory.

### Browse files and directories

```sql
FROM cos_ls('cos://analytics-1250000000/');
FROM cos_ls('cos://analytics-1250000000/events/', recursive := true);
```

Each row includes `name`, `path`, `type`, `size` (bytes), and `last_modified`. Copy a directory's `path` into the next call to explore it. Directory paths end in `/`, with NULL size and modification time.

| Function | What it returns |
| --- | --- |
| `cos_buckets()` | Bucket name, region, and creation time across all regions |
| `cos_ls(path)` | Files and subdirectories one level below the path |
| `cos_du(path)` | File count and total bytes grouped by immediate parent directory |
| `glob(pattern)` | Matching file paths, using DuckDB's built-in function |

### Find large files and measure storage

```sql
SELECT path, size
FROM cos_ls('cos://analytics-1250000000/events/**/*.parquet')
ORDER BY size DESC
LIMIT 10;

SELECT directory, file_count, format_bytes(total_size::BIGINT) AS size
FROM cos_du('cos://analytics-1250000000/events/')
ORDER BY total_size DESC;

SELECT format_bytes(sum(total_size)::BIGINT) AS parquet_size
FROM cos_du('cos://analytics-1250000000/events/**/*.parquet');
```

For `cos_du`, end a directory path with `/`. You can also pass a single file or a pattern. In either function, `*` matches within one level and `**` spans levels. A pattern determines the search depth even when `recursive` is set.

### Read and write Parquet

DuckDB uses `httpfs` for file I/O. Scope a COS secret to your bucket so both `cos://` and `cosn://` paths work.

```sql
CREATE TEMPORARY SECRET storage_data (
    TYPE cos,
    PROVIDER credential_chain,
    REGION 'ap-shanghai',
    SCOPE ['cos://analytics-1250000000/', 'cosn://analytics-1250000000/']
);

SELECT count(*)
FROM read_parquet('cos://analytics-1250000000/events/**/*.parquet');
```

<details>
<summary>Write a sample file to COS</summary>

```sql
COPY (SELECT 42 AS id)
TO 'cos://analytics-1250000000/output/sample.parquet' (FORMAT PARQUET);
```

</details>

## TCLake

### Explore a catalog

Start with a region, then use names from each result in the next query. These examples use a catalog called `demo` and a schema called `sales`.

```sql
FROM tclake_catalogs('ap-shanghai');
FROM tclake_schemas('demo');
FROM tclake_tables('demo.sales');
FROM tclake_table_metadata('demo.sales.orders');
```

<details>
<summary>Catalog details, regional queries, and batch lookups</summary>

```sql
FROM tclake_catalog_info('demo');
FROM tclake_schema_info('demo.sales');
FROM tclake_tables('demo');

SELECT region, count(catalog_name) AS catalogs, max(error) AS error
FROM tclake_catalogs(['ap-shanghai', 'ap-guangzhou'])
GROUP BY region;

SELECT table_name, table_format
FROM tclake_table_metadata('demo.sales', ['orders', 'customers']);
```

Use a qualified name or pass each component separately, as in `tclake_table_metadata('demo', 'sales', 'orders')`. Double-quote names containing dots inside a qualified name, for example `'demo.sales."orders.2026"'`.

Omit the schema to list tables across the catalog. Pass a name or a list of names to `tclake_table_metadata()`. Each row includes the storage location, column definitions, creator, last editor, and timestamps. Use `properties['metadata_location']` for Iceberg or `properties['lance.manifest-location']` for Lance. A batch accepts up to 100 unique table names. Set `tencentcloud_table_info_parallelism` to 1–16 workers (default 16).

`tclake_catalogs()` checks all 13 [documented regions](https://cloud.tencent.com/document/api/1784/115901). A single-region query raises service errors. Multi-region queries return a row with `error` and a NULL `catalog_name` for each failed region. Empty regions return no rows.

For the raw service response, use `tclake_get_schema_response` or `tclake_get_table_response`.

```sql
FROM tclake_get_schema_response('demo.sales');
SELECT json_extract(response, '$.Table.Properties')
FROM tclake_get_table_response('demo.sales.orders');
```

</details>

### Discover Volumes

```sql
FROM tclake_tables('files.sales');
SELECT table_name, table_type, table_format, location
FROM tclake_table_metadata('files.sales.raw');
```

Volume catalogs use the same functions. Each Volume has `table_format = 'Volume'` and NULL `columns`. Looking up its location does not request file access. For automatic authorization, load a matching `tclake` build and run `ATTACH 'files' AS lake (TYPE tclake)` before the metadata lookup. On first access to the returned COS directory in the same connection, `tclake` requests temporary credentials for that Volume. If your identity already has access to the underlying bucket, you can use its COS path directly.

## Authentication

The default chain checks environment variables, the tccli profile, TKE workload identity, then the CVM instance role. To use a specific profile for discovery, give it a name in DuckDB.

```sql
CREATE TEMPORARY SECRET tc (
    TYPE tencentcloud,
    PROVIDER credential_chain,
    PROFILE 'dev',
    REGION 'ap-shanghai'
);

FROM tencentcloud_identity(secret := 'tc');
FROM cos_buckets(secret := 'tc');
```

- **Discovery** uses the only `TYPE tencentcloud` secret, or the default chain if none exists. With several identities, specify `secret := 'tc'`. The `region` argument selects the API region or filters the bucket list.
- **Directory queries** use the matching COS secret first. Without a match, `cos_ls` and `cos_du` use the discovery identity. You can also pass `secret := 'tc'` explicitly.
- **File reads and writes** use a scoped `TYPE cos` secret. Add `PROFILE 'dev'` to the `credential_chain` example above to read files with the same profile.

<details>
<summary>Credential sources, regions, and renewal</summary>

| `CHAIN` | Configuration |
| --- | --- |
| `env` | `TENCENTCLOUD_SECRET_ID`, `TENCENTCLOUD_SECRET_KEY` and, for temporary credentials, `TENCENTCLOUD_TOKEN` |
| `profile` | `PROFILE`, then `TCCLI_PROFILE`, then `default` in `~/.tccli/` |
| `tke_oidc` | [TKE Pod identity](https://www.tencentcloud.com/document/product/457/85231) with `TKE_REGION`, `TKE_PROVIDER_ID`, `TKE_ROLE_ARN`, `TKE_WEB_IDENTITY_TOKEN_FILE` |
| `cvm_role` | Temporary credentials from the CVM instance metadata service |

Use `CHAIN 'env;profile;cvm_role'` to customize the order. For `TYPE tencentcloud`, region resolution follows `REGION` → `TENCENTCLOUD_REGION` → tccli profile → region with the most COS buckets → `ap-guangzhou`.

DuckDB caches the default identity per connection. Set `tencentcloud_default_credentials = false` to disable the default chain for discovery. When a profile includes `expiresAt`, the extension can re-read it on refresh. Renew browser or SSO sessions with your login provider.

To assume a CAM role, use `CHAIN 'sts'` with `ASSUME_ROLE_ARN`. For a temporary identity without a role, use `TYPE tencentcloud, PROVIDER federation` with a named `SOURCE_SECRET` and a CAM `POLICY` JSON document. STS grants the intersection of the source permissions and the policy. `DURATION_SECONDS` defaults to 1800.

</details>

<details>
<summary>Private endpoints and API diagnostics</summary>

In a private VPC, enable internal endpoints for catalog and identity queries. For STS credential requests, set the environment variable `TENCENTCLOUD_STS_ENDPOINT=sts.internal.tencentcloudapi.com`.

```sql
SET tencentcloud_use_internal_endpoint = true;
```

On DuckDB 2.0, inspect request IDs, errors, and retries for each API attempt.

```sql
CALL enable_logging('TencentCloudAPI', storage='memory');
FROM tclake_catalogs('ap-shanghai');

SELECT operation, request_id, error_code, duration_ms, success,
       attempt, will_retry, retry_delay_ms
FROM duckdb_logs_parsed('TencentCloudAPI');
```

DuckDB 2.0.0 uses libcurl for discovery. On 2.0.1 and later, read-only TCCatalog and STS discovery calls use DuckDB's HTTP transport and honor its proxy and CA settings. Keep HTTP log redaction enabled. Set `tencentcloud_network_calls_via_duckdb = false` to use libcurl. COS listing uses libcurl directly. `tencentcloud_api_max_retries` limits retries for transient API failures (0–5, default 2).

</details>

## Compatibility

<details>
<summary>DuckDB 1.5.5 and 1.5.6</summary>

Use `s3://` for file access through `httpfs` and scope the secret to that bucket.

```sql
CREATE TEMPORARY SECRET legacy_storage (
    TYPE cos, PROVIDER credential_chain,
    REGION 'ap-shanghai',
    SCOPE 's3://analytics-1250000000/'
);

FROM read_parquet('s3://analytics-1250000000/events/*.parquet') LIMIT 5;
```

</details>

<details>
<summary>DuckDB-Wasm</summary>

Use short-lived, least-privilege credentials with the `config` provider. Never embed long-lived keys in a web page. Configure COS CORS for the application's origin and request headers. Native resource discovery and automatic credential providers are unavailable in the browser.

```sql
LOAD httpfs;
LOAD tencentcloud;

CREATE TEMPORARY SECRET browser_storage (
    TYPE cos, PROVIDER config,
    REGION 'ap-shanghai',
    KEY_ID '<temporary-id>',
    SECRET '<temporary-key>',
    SESSION_TOKEN '<temporary-token>',
    SCOPE 'cos://analytics-1250000000/'
);

FROM read_parquet('cos://analytics-1250000000/events/*.parquet') LIMIT 5;
```

For local builds, DuckDB-Wasm 2.0.1 uses Emscripten 6.0.9 for EH and threads. The 1.5.6 EH build uses Emscripten 3.1.71 and an `s3://` scope.

</details>

## Build from source

The [`v2.0-cyanoptera`](https://github.com/YimingQiao/duckdb-tencentcloud/tree/v2.0-cyanoptera) branch tracks DuckDB 2.0.x. Use an extension binary built for your DuckDB patch version.

Supported platforms are Linux (x86_64 and ARM64), macOS (x86_64 and ARM64), and Windows (x64 and ARM64, MSVC, DuckDB 2.0).

On Linux and macOS, install CMake, Ninja, a C++ toolchain, libcurl 7.68+, OpenSSL, libxml2, and Python 3.10 or later. From the repository root, run the following commands.

```sh
git submodule update --init --recursive
GEN=ninja make
make test
```

On Windows, start Git Bash from an x64 Visual Studio Developer Command Prompt with CMake, Ninja, and Python available. Set `VCPKG_INSTALLATION_ROOT` to a bootstrapped vcpkg checkout. From the repository root, build for the DuckDB version you use.

```sh
git submodule update --init --recursive
git -C duckdb checkout v2.0.1
scripts/build_for_cli.sh v2.0.1
```
