#pragma once

#include "tencentcloud_credentials.hpp"

namespace duckdb {
struct TencentAPIRequest {
	string body;
	vector<string> headers;
};

struct TencentAPIResponse {
	long status;
	string body;
};

TencentAPIRequest SignTencentRequest(const TencentCredentials &source, const string &region, const string &host,
                                     const string &service, const string &version, const string &action,
                                     string body, int64_t timestamp);
TencentAPIResponse SendTencentRequest(const string &host, const TencentAPIRequest &request, size_t limit);
} // namespace duckdb
