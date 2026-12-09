#pragma once

#include "tencentcloud_credentials.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {
vector<vector<Value>> ListCOSBuckets(const TencentCredentials &credentials, const string &region);
}
