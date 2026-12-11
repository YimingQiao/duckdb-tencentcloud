# DuckDB 腾讯云扩展

[English](README.md)

在 DuckDB 中查询腾讯云身份、对象存储桶和 TCLake 元数据，或使用 `httpfs` 读写对象存储数据。

![DuckDB 终端录屏](docs/terminal-demo.gif)

TPC-H 演示数据。[MP4](docs/terminal-demo.mp4) · [VHS 脚本](docs/terminal-demo.tape)

## 安装

```sql
INSTALL tencentcloud FROM community;
LOAD tencentcloud;
```

各版本的发布情况见[社区扩展兼容性矩阵](https://duckdb.org/community_extensions/extensions/tencentcloud)。

## 身份与资源发现

如果社区包还没有这些函数，可以[从源码构建](#从源码构建)，然后按路径加载生成的 `tencentcloud.duckdb_extension`。

将 `tpch`、`sf1` 和 `nation` 换成自己账号下的名称。凭证配置见[身份认证](#身份认证)。

```sql
FROM tencentcloud_identity();
FROM cos_buckets(region := 'ap-shanghai');
FROM tclake_catalogs();
FROM tclake_schemas('tpch');
FROM tclake_tables('tpch', 'sf1');
FROM tclake_table_info('tpch', 'sf1', 'nation');
```

DuckDB 在首次需要认证时查找默认凭证，在当前连接中缓存，并在已知凭证快到期时刷新。用 `SET tencentcloud_default_credentials = false;` 关闭资源发现的默认凭证链。

指定 TCCLI profile 时，创建 `TYPE tencentcloud` Secret。

```sql
CREATE SECRET tc (
    TYPE tencentcloud, PROVIDER credential_chain,
    PROFILE 'dev', REGION 'ap-shanghai'
);
FROM tencentcloud_identity(secret := 'tc');
```

这六个函数都接受可选参数 `secret` 和 `region`。

- `secret` 指定 `TYPE tencentcloud` Secret 的名称。省略时使用唯一的显式 Secret，找不到时走默认凭证链。有多个时需指定名称。
- `region` 覆盖 STS 和 TCLake 查询的地域。在 `cos_buckets()` 中，它按地域筛选，省略时列出所有地域的桶。

`TYPE tencentcloud` 的地域优先级：`REGION` → `TENCENTCLOUD_REGION` → tccli profile → COS 桶最多的地域 → `ap-guangzhou`。

云端调用失败时，错误会包含服务端提供的错误码和请求 ID。

### 函数

- `tencentcloud_identity()` 调用 STS `GetCallerIdentity`，返回 `account_id`、`user_id`、`principal_id`、`arn`、`type` 和 `request_id`。
- `cos_buckets()` 返回带 APPID 后缀的桶名 `name`、`region` 和创建时间 `created_at`（`TIMESTAMPTZ`）。`cos://<name>/` 使用完整桶名。
- `tclake_catalogs()` 列出所选地域的 TCLake Lakehouse 和 Volume 数据目录，返回 `region`、`catalog_id`、`name`、`type`、`comment`、`status`、`created_at`、`updated_at` 和 `error`。状态为服务返回的数值，时间字段以文本返回。[DescribeCatalogs](https://cloud.tencent.com/document/api/1342/138721), `Type=LAKEHOUSE` / `Type=VOLUME`
- `tclake_schemas(catalog)` 列出可见的 schema，返回 `catalog_name`、`schema_name`、`region` 和 `error`。[DescribeSchemaNamesPage](https://cloud.tencent.com/document/api/1342/138720)
- `tclake_tables(catalog[, schema])` 列出一个 schema 或所有可见 schema 中的表，返回 `catalog_name`、`schema_name`、`table_name`、`region` 和 `error`。[DescribeCatalogTableNamesPage](https://cloud.tencent.com/document/api/1342/138722)
- `tclake_table_info(catalog, schema, table)` 返回一行表元数据，包括表格式、类型、注释、`location`、`columns` 和 `request_id`。`columns` 是结构体列表，字段为 `name`、`type`、`type_text`、`comment`、`nullable` 和 `is_primary_key`。`metadata_location` 和 `manifest_location` 取自服务端返回值。读取数据行需要相应的表扫描入口。[DescribeCatalogTableInfo](https://cloud.tencent.com/document/api/1342/138724)

三个列表函数通过 `error` 列返回服务错误，成功行的 `error` 为 NULL；某个目录类型或 schema 查询失败时返回错误行，其他独立查询继续执行。无效参数仍会抛出 SQL 错误。

## 读写对象存储数据

DuckDB 2.0 及以上用 `httpfs` 和 `TYPE cos` Secret 读写对象。路径中的 `<bucket-name-appid>` 是带 APPID 后缀的完整桶名。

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

要访问 catalog 元数据里的 `cosn://` 路径，将对应的 `cosn://<bucket-name-appid>/` 加入 Secret 的 `SCOPE`。

### DuckDB 1.5.x（Variegata）

DuckDB 1.5.5 和 1.5.6 使用 `s3://` 路径，并将 Secret 的范围限定到对象存储桶。

```sql
CREATE SECRET storage_data (
    TYPE cos, PROVIDER credential_chain,
    REGION 'ap-guangzhou',
    SCOPE 's3://<bucket-name-appid>/'
);
SELECT count(*) FROM 's3://<bucket-name-appid>/events/*.parquet';
```

## 身份认证

扩展默认按以下顺序查找凭证：

1. **环境变量**：设置 `TENCENTCLOUD_SECRET_ID` 和 `TENCENTCLOUD_SECRET_KEY`。使用临时凭证时还需设置 `TENCENTCLOUD_TOKEN`。
2. **tccli 配置**：从 `~/.tccli/` 读取 `TCCLI_PROFILE` 指定的配置，默认名称为 `default`。也可以在 `CREATE SECRET` 中加入 `PROFILE 'dev'`，直接选用指定配置。
3. **TKE 工作负载身份**：将 ServiceAccount 绑定到受信任的 CAM 角色。扩展读取 TKE 注入的 OIDC 令牌，向 STS 申请临时凭证。
4. **CVM 实例角色**：从实例元数据服务获取临时凭证。

对于临时凭证，扩展会读取 profile 中的 `expiresAt`（如有），并把过期时间传递给 DuckDB。HTTPFS 刷新凭证时会重新读取 profile；已过期的凭证会明确报错。浏览器授权或 SSO 登录会话仍由登录方续期，扩展无需执行 tccli，也不会交换浏览器登录令牌。需要原生自动续期时，可使用 CAM 角色、CVM 实例角色或 TKE 工作负载身份。

要指定唯一的凭证来源，可将 `CHAIN` 设为 `'env'`、`'profile'`、`'tke_oidc'` 或 `'cvm_role'`。TKE 需要 `TKE_REGION`、`TKE_PROVIDER_ID`、`TKE_ROLE_ARN` 和 `TKE_WEB_IDENTITY_TOKEN_FILE`。集群配置参见[腾讯云 Pod 使用 CAM 角色指南](https://cloud.tencent.com/document/product/457/137141)。

仅允许内网访问的集群可设置 `TENCENTCLOUD_STS_ENDPOINT=sts.internal.tencentcloudapi.com`。

需要显式提供凭证时，可选用 `config`。要扮演 CAM 角色，可使用 `CHAIN 'sts'` 和 `ASSUME_ROLE_ARN`。也可通过 `CHAIN 'env;profile;cvm_role'` 指定凭证查找顺序。

## 浏览器 WebAssembly

DuckDB-Wasm 2.0.1（异常处理及多线程构建）中的 `config` provider 支持通过浏览器 HTTPFS 认证并读取对象存储数据。请使用权限最小的临时凭证及明确的存储桶范围：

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

存储桶须配置允许浏览器来源及相应 HTTP 请求头的 CORS 规则。浏览器不能直接使用原生环境变量、tccli 配置、实例元数据及原生 STS 请求；调用 `credential_chain` 会明确报错，不会自动切换身份。不要将长期对象存储密钥暴露在网页中。安装 Wasm 发布包前请查看社区兼容性矩阵。1.5.6 的异常处理构建使用匹配的 Emscripten 3.1.71 编译时，也可以通过显式的 `s3://` 范围读取对象存储数据；2.0.1 构建使用 6.0.9。

## 从源码构建

[`v2.0-cyanoptera`](https://github.com/YimingQiao/duckdb-tencentcloud/tree/v2.0-cyanoptera) 分支维护 DuckDB 2.0.x。扩展二进制需与 DuckDB 的补丁版本匹配。

支持 Linux（x86_64、ARM64）、macOS（x86_64、ARM64）和 Windows（x64、ARM64，MSVC，DuckDB 2.0）。

在 Linux 和 macOS 上，安装 CMake、Ninja、C++ 工具链、libcurl 7.68+、OpenSSL、libxml2 和 Python 3.10 或更高版本，然后在仓库根目录运行：

```sh
git submodule update --init --recursive
GEN=ninja make
make test
```

在 Windows 上，从 Visual Studio x64 开发者命令提示符启动 Git Bash，确保 CMake、Ninja 和 Python 可用，并将 `VCPKG_INSTALLATION_ROOT` 设为已完成引导安装的 vcpkg 目录。在仓库根目录按所用 DuckDB 版本构建：

```sh
git submodule update --init --recursive
git -C duckdb checkout v2.0.1
scripts/build_for_cli.sh v2.0.1
```
