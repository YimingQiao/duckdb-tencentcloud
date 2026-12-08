# DuckDB Tencent Cloud Extension

[简体中文](README.zh-CN.md)

The `tencentcloud` extension authenticates DuckDB access to Tencent Cloud Object Storage (COS). With `httpfs`, DuckDB can read and write COS objects using `cos://` paths.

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

## Authentication

By default the provider checks these sources in order:

1. **Environment** — `TENCENTCLOUD_SECRET_ID` and `TENCENTCLOUD_SECRET_KEY`. For temporary credentials, also set `TENCENTCLOUD_TOKEN`.
2. **tccli profile** — reads the profile named by `TCCLI_PROFILE`, or `default`, from `~/.tccli/`. Add `PROFILE 'dev'` to `CREATE SECRET` to select a profile explicitly.
3. **TKE workload identity** — associate the ServiceAccount with a trusted CAM role. The provider exchanges its projected OIDC token for temporary credentials through STS.
4. **CVM instance role** — retrieves temporary credentials from the instance metadata service.

Set `CHAIN` to `'env'`, `'profile'`, `'tke_oidc'`, or `'cvm_role'` to select a single source. TKE requires `TKE_REGION`, `TKE_PROVIDER_ID`, `TKE_ROLE_ARN`, and `TKE_WEB_IDENTITY_TOKEN_FILE`. See the [TKE Pod identity guide](https://www.tencentcloud.com/document/product/457/85231) for cluster setup.

For clusters with private network access only, set `TENCENTCLOUD_STS_ENDPOINT=sts.internal.tencentcloudapi.com`.

The `config` provider accepts explicit credentials. Use `CHAIN 'sts'` with `ASSUME_ROLE_ARN` to assume a CAM role, or specify an ordered chain such as `CHAIN 'env;profile;cvm_role'`.

The `v2.0` branch maintains DuckDB 2.0.x compatibility. Each supported patch version has its own binary.

## Build from source

Supported platforms are Linux (x86_64 and ARM64), macOS (ARM64), and Windows (x64, MSVC).

On Linux and macOS, install CMake, Ninja, a C++ toolchain, libcurl, OpenSSL, and Python 3.10 or later. From the repository root, run:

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
