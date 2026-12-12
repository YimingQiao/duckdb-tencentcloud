#pragma once

#include "tencentcloud_api.hpp"

namespace duckdb {

struct TencentSTSOptions {
	string role_arn;
	string region;
	string session_name = "duckdb";
	string external_id;
	int32_t duration_seconds = 1800;
};

using TencentSTSRequest = TencentAPIRequest;
using TencentSTSTransport = std::function<string(const TencentSTSRequest &)>;

void ValidateTencentSTSOptions(const TencentSTSOptions &options);
TencentSTSRequest BuildTencentSTSRequest(const TencentCredentials &source, const TencentSTSOptions &options,
                                        int64_t timestamp);
TencentCredentials AssumeTencentRole(const TencentCredentials &source, const TencentSTSOptions &options,
                                     const TencentSTSTransport &transport, int64_t timestamp);
TencentSTSRequest BuildTencentFederationRequest(const TencentCredentials &source, const string &region,
                                                const string &policy, int32_t duration, int64_t timestamp);
TencentCredentials GetTencentFederationToken(const TencentCredentials &source, const string &region,
                                             const string &policy, int32_t duration,
                                             const TencentSTSTransport &transport, int64_t timestamp);
TencentCredentials AssumeTencentWebIdentity(const TencentSTSOptions &options, const string &provider_id,
                                             const string &token, const TencentSTSTransport &transport,
                                             int64_t timestamp);
string SendTencentSTSRequest(const TencentSTSRequest &request);

} // namespace duckdb
