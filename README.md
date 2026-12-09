# DuckDB Tencent Cloud Extension

[简体中文](README.zh-CN.md)

The `tencentcloud` extension lets you check your Tencent Cloud identity, list COS buckets, and browse TCLake catalogs and tables from DuckDB. With `httpfs`, DuckDB can also read and write COS objects using `cos://` paths.

![DuckDB terminal demo showing the current identity, COS buckets, TCLake catalogs, schemas, and tables, and a table's columns and storage location](docs/terminal-demo.gif)

*TPC-H demo data. Run these queries with a discovery-enabled build and a configured TCCLI profile. To regenerate the recording locally, run `vhs docs/terminal-demo.tape`. [MP4](docs/terminal-demo.mp4) · [VHS tape](docs/terminal-demo.tape)*

## Quick start

DuckDB **2.0.0 and later** support `cos://` paths. DuckDB **1.5.5 and 1.5.6** can access COS with explicit `s3://` scopes (see below). The extension is available through the [DuckDB Community Extensions repository](https://github.com/duckdb/community-extensions/pull/3892). In a standard DuckDB session, install it once:

```sql
INSTALL tencentcloud FROM community;
```

Then load it by name in each session. This was verified with DuckDB 2.0.1 on macOS ARM64. Configure credentials using one of the sources below. Set your region when creating the secret. In each object path, replace `<bucket-name-appid>` with the full COS bucket name, including its APPID.

```sql
INSTALL httpfs;
LOAD httpfs;
LOAD tencentcloud;

CREATE SECRET cos_data (
    TYPE cos, PROVIDER credential_chain,
    REGION 'ap-guangzhou'
);

SELECT count(*) FROM 'cos://<bucket-name-appid>/events/*.parquet';
```

To write a Parquet file:

```sql
COPY (SELECT 42 AS id) TO 'cos://<bucket-name-appid>/output/sample.parquet' (FORMAT PARQUET);
```

### DuckDB 1.5.x (Variegata)

The 1.5.x `httpfs` does not support custom URL scheme aliases. For COS reads and writes, use `s3://` and an explicit scope so the Tencent credentials are not used for unrelated S3 buckets:

```sql
CREATE SECRET cos_data (
    TYPE cos, PROVIDER credential_chain,
    REGION 'ap-guangzhou',
    SCOPE 's3://<bucket-name-appid>/'
);
SELECT count(*) FROM 's3://<bucket-name-appid>/events/*.parquet';
```

Check the [compatibility matrix](https://duckdb.org/community_extensions/extensions/tencentcloud) for published community packages. Older DuckDB releases may require a version-matched source build.

DuckDB 2.0 also registers `cosn://` for older catalog metadata. To use that alias, explicitly include the matching `cosn://<bucket-name-appid>/` in the secret scope; ordinary `cos://` secrets do not match it automatically.

## Native identity and discovery

These read-only table functions let you check your identity, list COS buckets, and browse TCLake before choosing a catalog. Use a native build that includes resource discovery. If your community build predates these functions, [build from source](#build-from-source) and load the resulting `tencentcloud.duckdb_extension` by path.

### Choose an identity

With an existing TCCLI profile or other configured credentials, load the extension and run `FROM tencentcloud_identity();`. The default chain resolves credentials on the first query that needs them, caches them for the connection, and refreshes credentials with a known expiry. Loading the extension and listing DuckDB secrets do not resolve the default identity. Use `SET tencentcloud_default_credentials = false;` to turn off the default chain for discovery.

To select a profile explicitly, create a cloud API secret:

```sql
CREATE SECRET tc (
    TYPE tencentcloud,
    PROVIDER credential_chain,
    PROFILE 'dev',
    REGION 'ap-shanghai'
);
```

All six functions accept two optional named arguments.

| Argument | Behavior |
|---|---|
| `secret := VARCHAR` | Uses the named `TYPE tencentcloud` secret. If omitted, DuckDB selects the sole explicit Tencent Cloud secret or, if none exists, uses the default chain. Specify the name when there is more than one. |
| `region := VARCHAR` | Overrides the selected identity's region for STS and TCLake calls. For `cos_buckets()`, this argument filters the bucket list. Omitting it lists buckets across regions. |

Discovery requires `enable_external_access`. Service failures raise SQL errors with the error code and request ID when available. For object reads or writes through `httpfs`, use a separate `TYPE cos` secret.

### Function reference

#### `tencentcloud_identity()`

Calls STS `GetCallerIdentity`. Returns `account_id`, `user_id`, `principal_id`, `arn`, `type`, and `request_id`.

```sql
FROM tencentcloud_identity();
```

#### `cos_buckets()`

Lists ordinary COS buckets visible to the caller. Returns the full bucket `name` including the APPID suffix, `region`, and `created_at` as a timestamp with time zone. Use the full name in `cos://<name>/` paths.

```sql
FROM cos_buckets(region := 'ap-shanghai');
```

#### `tclake_catalogs()`

Lists the top-level catalogs returned by DLC `DescribeCatalogs` in the selected region. Returns `catalog_id`, `name`, the service-reported `type`, `region`, `created_at`, and `updated_at`. The two time columns preserve the service's text values. Use the returned `name` in the next three functions. [Tencent Cloud API](https://cloud.tencent.com/document/api/1342/138721)

```sql
FROM tclake_catalogs();
```

#### `tclake_schemas(catalog)`

Lists the visible schemas of a named catalog. Returns `catalog_name`, `schema_name`, and `region`. [Tencent Cloud API](https://cloud.tencent.com/document/api/1342/138720)

```sql
FROM tclake_schemas('tpch');
```

#### `tclake_tables(catalog)` and `tclake_tables(catalog, schema)`

Lists tables by name, either across all visible schemas in the catalog or within the named schema. Returns `catalog_name`, `schema_name`, `table_name`, and `region`. [Tencent Cloud API](https://cloud.tencent.com/document/api/1342/138722)

```sql
FROM tclake_tables('tpch', 'sf1');
```

#### `tclake_table_info(catalog, schema, table)`

Returns one row of table metadata, including the table's name, format, type, comment, `location`, column definitions, and `request_id`. `columns` is a list of structs with each column's name, type, type text, comment, nullability, and primary key flag. `metadata_location` and `manifest_location` are populated when reported by the service, for example the Iceberg metadata path or the Lance manifest path. These fields describe the table and its storage. Table scans require a separate data access path. [Tencent Cloud API](https://cloud.tencent.com/document/api/1342/138724)

```sql
FROM tclake_table_info('tpch', 'sf1', 'nation', secret := 'tc');
```

## Authentication

By default the provider checks these sources in order:

1. **Environment** — `TENCENTCLOUD_SECRET_ID` and `TENCENTCLOUD_SECRET_KEY`. For temporary credentials, also set `TENCENTCLOUD_TOKEN`.
2. **tccli profile** — reads the profile named by `TCCLI_PROFILE`, or `default`, from `~/.tccli/`. Add `PROFILE 'dev'` to `CREATE SECRET` to select a profile explicitly.
3. **TKE workload identity** — associate the ServiceAccount with a trusted CAM role. The provider exchanges its projected OIDC token for temporary credentials through STS.
4. **CVM instance role** — retrieves temporary credentials from the instance metadata service.

Set `CHAIN` to `'env'`, `'profile'`, `'tke_oidc'`, or `'cvm_role'` to select a single source. TKE requires `TKE_REGION`, `TKE_PROVIDER_ID`, `TKE_ROLE_ARN`, and `TKE_WEB_IDENTITY_TOKEN_FILE`. See the [TKE Pod identity guide](https://www.tencentcloud.com/document/product/457/85231) for cluster setup.

For clusters with private network access only, set `TENCENTCLOUD_STS_ENDPOINT=sts.internal.tencentcloudapi.com`.

The `config` provider accepts explicit credentials. Use `CHAIN 'sts'` with `ASSUME_ROLE_ARN` to assume a CAM role, or specify an ordered chain such as `CHAIN 'env;profile;cvm_role'`.

The [`v2.0-cyanoptera`](https://github.com/YimingQiao/duckdb-tencentcloud/tree/v2.0-cyanoptera) branch maintains DuckDB 2.0.x compatibility. Each supported patch version has its own binary.

## Browser WebAssembly

On DuckDB-Wasm 2.0.1 (exception-handling and threaded builds), the `config`
provider supports authenticated reads through the browser HTTPFS implementation.
Use temporary, least-privilege COS credentials and an explicit bucket scope:

```sql
LOAD httpfs;
LOAD tencentcloud;
CREATE SECRET browser_cos (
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
Do not expose long-lived COS keys in a web page. Check the community compatibility
matrix before installing a published Wasm package. The 1.5.6 exception-handling
build also works with an explicit `s3://` scope when compiled using the
matching Emscripten 3.1.71 toolchain; the 2.0.1 builds use 6.0.9.

## Build from source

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
