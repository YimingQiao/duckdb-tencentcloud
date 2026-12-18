# DuckDB 腾讯云扩展

[English](README.md) · [快速开始](#快速开始) · [COS](#cos) · [TCLake](#tclake) · [身份认证](#身份认证) · [源码构建](#从源码构建)

在 DuckDB 里浏览腾讯云对象存储（COS）、查看 TCLake 表结构，直接用 SQL 查询云上的 Parquet 文件。

![在 DuckDB 命令行中浏览腾讯云上的 TPC-H 数据](docs/terminal-demo.gif)

[观看演示](docs/terminal-demo.mp4) · [查看录屏脚本](docs/terminal-demo.tape) · [支持的版本和平台](https://duckdb.org/community_extensions/extensions/tencentcloud)

## 快速开始

如果已配置腾讯云凭证，在 DuckDB 2.0 中执行以下 SQL，先确认当前账号，再查看上海地域的存储桶。

```sql
INSTALL tencentcloud FROM community;
LOAD tencentcloud;
INSTALL httpfs;
LOAD httpfs;

FROM tencentcloud_identity();
FROM cos_buckets(region := 'ap-shanghai');
```

> [!NOTE]
> 本文示例对应当前分支。如果社区安装包还没有某个函数，可以按所用的 DuckDB 版本[从源码构建](#从源码构建)。

## COS

使用 `cos_buckets()` 返回的完整桶名，保留末尾的 APPID。把下面的 `analytics-1250000000` 和 `events/` 换成你的桶名和目录。

### 浏览文件和目录

```sql
FROM cos_ls('cos://analytics-1250000000/');
FROM cos_ls('cos://analytics-1250000000/events/', recursive := true);
```

每行包含名称 `name`、完整路径 `path`、类型 `type`、字节数 `size` 和修改时间 `last_modified`。把目录的 `path` 复制到下一条查询，就能继续往下看。目录路径以 `/` 结尾，大小和修改时间为 NULL。

| 函数 | 返回内容 |
| --- | --- |
| `cos_buckets()` | 所有地域的桶名、地域和创建时间 |
| `cos_ls(path)` | 当前层的文件和子目录 |
| `cos_du(path)` | 按文件的直接父目录统计文件数和总字节数 |
| `glob(pattern)` | DuckDB 内置函数，只返回匹配的文件路径 |

### 查找大文件，统计目录大小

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

给 `cos_du` 传目录时，请在末尾加 `/`。也可以传单个文件或通配符。两个函数都支持用 `*` 匹配一层、用 `**` 跨层匹配。使用通配符时，搜索深度由模式决定，忽略 `recursive`。

### 读写 Parquet

DuckDB 通过 `httpfs` 读写文件。为存储桶创建一个 COS Secret，同时覆盖 `cos://` 和 `cosn://` 两种路径。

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
<summary>向 COS 写入一个示例文件</summary>

```sql
COPY (SELECT 42 AS id)
TO 'cos://analytics-1250000000/output/sample.parquet' (FORMAT PARQUET);
```

</details>

## TCLake

### 浏览 Catalog

从地域开始，把每一步查到的名称用于下一步。这里以 `demo` Catalog 下的 `sales` Schema 为例。

```sql
FROM tclake_catalogs('ap-shanghai');
FROM tclake_schemas('demo');
FROM tclake_tables('demo.sales');
FROM tclake_table_metadata('demo.sales.orders');
```

<details>
<summary>查看元数据、跨地域查询和批量查表</summary>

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

也可以分开传参，例如 `tclake_table_metadata('demo', 'sales', 'orders')`。如果名称本身含点，请用双引号包住这一段，例如 `'demo.sales."orders.2026"'`。

省略 Schema 可以列出整个 Catalog 的表。向 `tclake_table_metadata()` 传入单个名称或名称列表，即可查看存储路径、列定义、创建人、最后修改人和时间。通过 `properties['metadata_location']` 查看 Iceberg 元数据路径，通过 `properties['lance.manifest-location']` 查看 Lance 清单路径。批量查询最多接受 100 个不重复的表名。`tencentcloud_table_info_parallelism` 可设为 1 到 16，默认并发数为 16。

`tclake_catalogs()` 默认查询[文档列出的 13 个地域](https://cloud.tencent.com/document/api/1784/115901)。单地域查询失败会直接报错。跨地域查询会为每个失败的地域保留一行，`error` 给出原因，`catalog_name` 为 NULL。没有 Catalog 的地域不返回行。

需要查看原始响应时，可以使用 `tclake_get_schema_response` 和 `tclake_get_table_response`。

```sql
FROM tclake_get_schema_response('demo.sales');
SELECT json_extract(response, '$.Table.Properties')
FROM tclake_get_table_response('demo.sales.orders');
```

</details>

### 查看 Volume

```sql
FROM tclake_tables('files.sales');
SELECT table_name, table_type, table_format, location
FROM tclake_table_metadata('files.sales.raw');
```

Volume 也用这两个函数查询。扩展将 `table_format` 标为 `Volume`，`columns` 为 NULL。查询路径不会申请文件访问权限。如需自动授权，请先加载配套的 `tclake` 扩展，执行 `ATTACH 'files' AS lake (TYPE tclake)`，再查询元数据。在同一连接中首次访问返回的 COS 目录时，`tclake` 会自动申请限定到该目录的临时凭证。如果当前身份已有底层桶的访问权限，也可以直接使用 COS 路径。

## 身份认证

默认凭证链依次检查环境变量、tccli 配置、TKE 工作负载身份和 CVM 实例角色。要用特定的 tccli 配置查询云资源，可以在 DuckDB 中为它创建一个命名身份。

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

- **资源发现**默认使用唯一的 `TYPE tencentcloud` Secret。未创建时使用默认凭证链，有多个时用 `secret := 'tc'` 指定。`region` 选择 API 地域，在 `cos_buckets()` 中用于筛选桶。
- **目录查询**优先使用路径匹配的 COS Secret。没有匹配时，`cos_ls` 和 `cos_du` 使用资源发现身份。也可以显式指定 `secret := 'tc'`。
- **文件读写**使用作用域匹配的 `TYPE cos` Secret。要使用同一份配置，请在上面的 COS 凭证链示例中加上 `PROFILE 'dev'`。

<details>
<summary>凭证来源、地域和续期</summary>

| `CHAIN` | 配置 |
| --- | --- |
| `env` | `TENCENTCLOUD_SECRET_ID` 和 `TENCENTCLOUD_SECRET_KEY`，临时凭证还需要 `TENCENTCLOUD_TOKEN` |
| `profile` | 依次使用 `PROFILE`、`TCCLI_PROFILE` 或 `~/.tccli/` 下的 `default` |
| `tke_oidc` | 按[腾讯云指南](https://cloud.tencent.com/document/product/457/137141)配置 `TKE_REGION`、`TKE_PROVIDER_ID`、`TKE_ROLE_ARN`、`TKE_WEB_IDENTITY_TOKEN_FILE` |
| `cvm_role` | 从 CVM 实例元数据服务获取临时凭证 |

用 `CHAIN 'env;profile;cvm_role'` 自定义查找顺序。`TYPE tencentcloud` 的地域优先级为 `REGION` → `TENCENTCLOUD_REGION` → tccli 配置 → COS 桶最多的地域 → `ap-guangzhou`。

DuckDB 按连接缓存默认身份。设置 `tencentcloud_default_credentials = false` 可关闭资源发现的默认凭证链。如果配置中包含 `expiresAt`，扩展可以在刷新时重新读取配置。浏览器或 SSO 会话仍需通过登录服务续期。

使用 `CHAIN 'sts'` 和 `ASSUME_ROLE_ARN` 扮演 CAM 角色。没有角色时，可用 `TYPE tencentcloud, PROVIDER federation` 配合命名的 `SOURCE_SECRET` 和 JSON 格式的 CAM `POLICY` 申请临时身份。STS 授权范围是源身份权限与策略的交集，`DURATION_SECONDS` 默认值为 1800。

</details>

<details>
<summary>内网访问和 API 诊断</summary>

在私有网络中，可为 Catalog 和身份查询启用内网端点。STS 凭证请求使用环境变量 `TENCENTCLOUD_STS_ENDPOINT=sts.internal.tencentcloudapi.com`。

```sql
SET tencentcloud_use_internal_endpoint = true;
```

在 DuckDB 2.0 中，可以查看每次 API 请求的请求 ID、错误和重试记录。

```sql
CALL enable_logging('TencentCloudAPI', storage='memory');
FROM tclake_catalogs('ap-shanghai');

SELECT operation, request_id, error_code, duration_ms, success,
       attempt, will_retry, retry_delay_ms
FROM duckdb_logs_parsed('TencentCloudAPI');
```

DuckDB 2.0.0 使用 libcurl 查询资源。自 2.0.1 起，只读 TCCatalog 和 STS 资源查询默认使用 DuckDB 的 HTTP 通道，遵循代理和 CA 设置。请保持 HTTP 日志脱敏开启。设置 `tencentcloud_network_calls_via_duckdb = false` 可切换到 libcurl。COS 列举操作直接使用 libcurl。`tencentcloud_api_max_retries` 控制临时 API 故障的最大重试次数（0 到 5，默认 2）。

</details>

## 版本兼容

<details>
<summary>DuckDB 1.5.5 和 1.5.6</summary>

通过 `httpfs` 读写文件时使用 `s3://`，并将 Secret 的范围限定到对应的桶。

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

浏览器中请使用权限最小的临时凭证和 `config` Provider。切勿把长期密钥写进网页。请在 COS 的 CORS 配置中允许应用来源和所需请求头。浏览器中无法使用原生资源发现函数和自动凭证提供程序。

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

本地构建 DuckDB-Wasm 2.0.1 的 EH 和多线程版本使用 Emscripten 6.0.9。1.5.6 EH 版本使用 Emscripten 3.1.71 和 `s3://` 作用域。

</details>

## 从源码构建

[`v2.0-cyanoptera`](https://github.com/YimingQiao/duckdb-tencentcloud/tree/v2.0-cyanoptera) 分支维护 DuckDB 2.0.x。扩展二进制需与 DuckDB 的补丁版本匹配。

支持 Linux（x86_64、ARM64）、macOS（x86_64、ARM64）和 Windows（x64、ARM64，MSVC，DuckDB 2.0）。

在 Linux 和 macOS 上，安装 CMake、Ninja、C++ 工具链、libcurl 7.68+、OpenSSL、libxml2 和 Python 3.10 或更高版本，然后在仓库根目录运行以下命令。

```sh
git submodule update --init --recursive
GEN=ninja make
make test
```

在 Windows 上，从 Visual Studio x64 开发者命令提示符启动 Git Bash，确保 CMake、Ninja 和 Python 可用，并将 `VCPKG_INSTALLATION_ROOT` 设为已完成引导安装的 vcpkg 目录。在仓库根目录按所用 DuckDB 版本构建。

```sh
git submodule update --init --recursive
git -C duckdb checkout v2.0.1
scripts/build_for_cli.sh v2.0.1
```
