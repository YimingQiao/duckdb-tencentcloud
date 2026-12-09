# DuckDB 腾讯云扩展

[English](README.md)

`tencentcloud` 扩展为 DuckDB 访问腾讯云对象存储（COS）提供身份认证。配合 `httpfs`，DuckDB 可以通过 `cos://` 路径读写 COS 对象。

## 快速开始

最低支持 **DuckDB 2.0.0**。请按下文说明从源码构建扩展。在生成的 `tencentcloud.duckdb_extension` 所在目录启动与构建版本匹配的 `duckdb -unsigned`。

下方示例按文件路径加载本地构建的扩展。待[社区收录申请](https://github.com/duckdb/community-extensions/pull/3892)合并、对应 DuckDB 版本和平台的包上线后，即可在常规 DuckDB 会话中用以下两条语句替换 `LOAD './tencentcloud.duckdb_extension';`：

```sql
INSTALL tencentcloud FROM community;
LOAD tencentcloud;
```

按下节说明配置凭证来源，并在创建 Secret 时填写所在地域。读写对象时，将路径中的 `<bucket-name-appid>` 替换为存储桶全名（含 APPID）。

```sql
INSTALL httpfs;
LOAD httpfs;
LOAD './tencentcloud.duckdb_extension';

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

## 身份认证

扩展默认按以下顺序查找凭证：

1. **环境变量**：设置 `TENCENTCLOUD_SECRET_ID` 和 `TENCENTCLOUD_SECRET_KEY`。使用临时凭证时还需设置 `TENCENTCLOUD_TOKEN`。
2. **tccli 配置**：从 `~/.tccli/` 读取 `TCCLI_PROFILE` 指定的配置，默认名称为 `default`。也可以在 `CREATE SECRET` 中加入 `PROFILE 'dev'`，直接选用指定配置。
3. **TKE 工作负载身份**：将 ServiceAccount 绑定到受信任的 CAM 角色。扩展读取 TKE 注入的 OIDC 令牌，向 STS 申请临时凭证。
4. **CVM 实例角色**：从实例元数据服务获取临时凭证。

要指定唯一的凭证来源，可将 `CHAIN` 设为 `'env'`、`'profile'`、`'tke_oidc'` 或 `'cvm_role'`。TKE 需要 `TKE_REGION`、`TKE_PROVIDER_ID`、`TKE_ROLE_ARN` 和 `TKE_WEB_IDENTITY_TOKEN_FILE`。集群配置参见[腾讯云 Pod 使用 CAM 角色指南](https://cloud.tencent.com/document/product/457/137141)。

仅允许内网访问的集群可设置 `TENCENTCLOUD_STS_ENDPOINT=sts.internal.tencentcloudapi.com`。

需要显式提供凭证时，可选用 `config`。要扮演 CAM 角色，可使用 `CHAIN 'sts'` 和 `ASSUME_ROLE_ARN`。也可通过 `CHAIN 'env;profile;cvm_role'` 指定凭证查找顺序。

DuckDB 2.0.x 的修复在 [`v2.0-cyanoptera`](https://github.com/YimingQiao/duckdb-tencentcloud/tree/v2.0-cyanoptera) 分支维护，每个 DuckDB 补丁版本单独构建发布包。

## 从源码构建

支持 Linux（x86_64、ARM64）、macOS（ARM64）和 Windows（x64，MSVC）。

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
