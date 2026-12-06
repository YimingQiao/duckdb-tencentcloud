#pragma once

#include "duckdb/common/common.hpp"
#include <functional>

namespace duckdb {
class ClientContext;
class ExtensionLoader;

struct TencentCredentials {
	string id;
	string key;
	string token;
	int64_t expiration = 0;
};

TencentCredentials ReadTencentProfile(ClientContext &context, const string &profile, bool allow_missing, const string &region);
string ReadTencentWebIdentityToken(ClientContext &context, const string &path);
string ReadTencentProfileRegion(ClientContext &context, const string &profile);
using TencentMetadataReader = std::function<string(const string &)>;
TencentCredentials ReadTencentInstanceRole(const TencentMetadataReader &fetch);
TencentCredentials ReadTencentWorkloadIdentity(ClientContext &context);
string FetchTencentMetadata(const string &url);
TencentCredentials TryReadTencentInstanceRole();
void RegisterTencentSecret(ExtensionLoader &loader);
} // namespace duckdb
