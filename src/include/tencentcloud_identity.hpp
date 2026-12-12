#pragma once
#include "duckdb/main/secret/secret.hpp"
#include "tencentcloud_credentials.hpp"

namespace duckdb {
class ExtensionLoader;
string ValidateTencentDNSLabel(const string &label, const string &key);
CreateSecretInput TencentRefreshInput(const KeyValueSecret &secret);
void RegisterDiscovery(ExtensionLoader &);
unique_ptr<BaseSecret> CreateTencentSecret(ClientContext &, CreateSecretInput &);
unique_ptr<BaseSecret> CreateTencentFederationSecret(ClientContext &, CreateSecretInput &);
void RegisterTencentDefaultIdentity(ExtensionLoader &);
struct TencentCloudIdentity {
	TencentCredentials credentials;
	string region;
};
TencentCloudIdentity ResolveTencentCloudIdentity(ClientContext &, const string &name, const string &region);
} // namespace duckdb
