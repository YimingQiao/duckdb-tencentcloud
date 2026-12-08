# DuckDB 腾讯云扩展

[English](README.md)

`tencentcloud` 扩展为 DuckDB 访问腾讯云对象存储（COS）提供身份认证。配合 `httpfs`，DuckDB 可以通过 `cos://` 路径读写 COS 对象。

## 快速开始

**DuckDB 2.0.0 及以上**支持 `cos://` 路径，**DuckDB 1.5.5 和 1.5.6** 可通过显式限定范围的 `s3://` 路径访问 COS（见下文）。扩展已被 [DuckDB 社区扩展仓库](https://github.com/duckdb/community-extensions/pull/3892)收录。在普通 DuckDB 会话中安装一次：

```sql
INSTALL tencentcloud FROM community;
```

之后每次会话可直接按名称加载。这已在 macOS ARM64 上使用 DuckDB 2.0.1 验证。按下节说明配置凭证来源，并在创建 Secret 时填写所在地域。读写对象时，将路径中的 `<bucket-name-appid>` 替换为存储桶全名（含 APPID）。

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

写入示例：

```sql
COPY (SELECT 42 AS id) TO 'cos://<bucket-name-appid>/output/sample.parquet' (FORMAT PARQUET);
```

### DuckDB 1.5.x（Variegata）

1.5.x 的 `httpfs` 不支持自定义 URL 协议别名。读写 COS 时请使用 `s3://`，并显式设置存储桶范围，避免将腾讯云凭证用于无关的 S3 存储桶：

```sql
CREATE SECRET cos_data (
    TYPE cos, PROVIDER credential_chain,
    REGION 'ap-guangzhou',
    SCOPE 's3://<bucket-name-appid>/'
);
SELECT count(*) FROM 's3://<bucket-name-appid>/events/*.parquet';
```

请通过[兼容性矩阵](https://duckdb.org/community_extensions/extensions/tencentcloud)确认社区扩展发布包的可用性；旧版本可能需要从对应版本的源码构建。

DuckDB 2.0 也为旧 Catalog 元数据注册 `cosn://` 别名。使用时需显式设置对应的 `cosn://<bucket-name-appid>/` Secret 范围；普通的 `cos://` Secret 不会自动匹配它。

## 身份认证

扩展默认按以下顺序查找凭证：

1. **环境变量**：设置 `TENCENTCLOUD_SECRET_ID` 和 `TENCENTCLOUD_SECRET_KEY`。使用临时凭证时还需设置 `TENCENTCLOUD_TOKEN`。
2. **tccli 配置**：从 `~/.tccli/` 读取 `TCCLI_PROFILE` 指定的配置，默认名称为 `default`。也可以在 `CREATE SECRET` 中加入 `PROFILE 'dev'`，直接选用指定配置。
3. **TKE 工作负载身份**：将 ServiceAccount 绑定到受信任的 CAM 角色。扩展读取 TKE 注入的 OIDC 令牌，向 STS 申请临时凭证。
4. **CVM 实例角色**：从实例元数据服务获取临时凭证。

要指定唯一的凭证来源，可将 `CHAIN` 设为 `'env'`、`'profile'`、`'tke_oidc'` 或 `'cvm_role'`。TKE 需要 `TKE_REGION`、`TKE_PROVIDER_ID`、`TKE_ROLE_ARN` 和 `TKE_WEB_IDENTITY_TOKEN_FILE`。集群配置参见[腾讯云 Pod 使用 CAM 角色指南](https://cloud.tencent.com/document/product/457/137141)。

仅允许内网访问的集群可设置 `TENCENTCLOUD_STS_ENDPOINT=sts.internal.tencentcloudapi.com`。

需要显式提供凭证时，可选用 `config`。要扮演 CAM 角色，可使用 `CHAIN 'sts'` 和 `ASSUME_ROLE_ARN`。也可通过 `CHAIN 'env;profile;cvm_role'` 指定凭证查找顺序。

DuckDB 2.0.x 的修复在 `v2.0` 分支维护，每个 DuckDB 补丁版本单独构建发布包。

## 浏览器 WebAssembly

DuckDB-Wasm 2.0.1（异常处理及多线程构建）中的 `config` provider 可通过浏览器 HTTPFS 读取已认证的 COS 对象。请使用权限最小的临时凭证及明确的存储桶范围：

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

存储桶须配置允许浏览器来源及相应 HTTP 请求头的 CORS 规则。浏览器不能直接使用原生环境变量、tccli 配置、实例元数据及原生 STS 请求；调用 `credential_chain` 会明确报错，不会自动切换身份。不要将长期 COS 密钥暴露在网页中。安装 Wasm 发布包前请查看社区兼容性矩阵。1.5.6 的异常处理构建使用匹配的 Emscripten 3.1.71 编译时，也可以通过显式的 `s3://` 范围读取 COS；2.0.1 构建使用 6.0.9。

在 DuckDB-Wasm 1.5.6 上读取 COS 请使用 `wasm_eh`。已发布的 `wasm_threads` 版 `httpfs` 需要非共享内存，而多线程 DuckDB 使用共享内存，因此加载 `httpfs` 时就会失败。

## 从源码构建

支持 Linux（x86_64、ARM64）、macOS（x86_64、ARM64）和 Windows（x64、ARM64，MSVC，DuckDB 2.0）。

在 Linux 和 macOS 上，安装 CMake、Ninja、C++ 工具链、libcurl、OpenSSL 和 Python 3.10 或更高版本，然后在仓库根目录运行：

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
