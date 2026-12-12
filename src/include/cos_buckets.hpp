#pragma once

#include "tencentcloud_identity.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/types/value.hpp"
#include <curl/curl.h>
#include <map>

namespace duckdb {
vector<vector<Value>> ListCOSBuckets(const TencentCredentials &credentials, const string &region);

struct COSDirectory {
	COSDirectory(string input, bool recursive, bool usage);
	void NextPage(vector<vector<Value>> &rows);

	string path;
	TencentCloudIdentity identity;
	bool finished = false;

private:
	bool Matches(const string &relative) const;
	struct Usage {
		uint64_t count = 0;
		uint64_t bytes = 0;
	};
	std::map<string, Usage> totals;
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl;
	string bucket;
	bool recursive;
	bool usage;
	vector<string> pattern;
	unordered_set<string> directories;
	string prefix;
	string marker;
	unordered_set<string> markers;
};
}
