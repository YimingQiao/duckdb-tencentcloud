#include "cos_buckets.hpp"
#include "tencentcloud_tls.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/scalar/string_common.hpp"

#include <libxml/parser.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <ctime>
#include <map>
#include <limits>
#include <set>

namespace duckdb {
namespace {
constexpr const char *COS_HOST = "service.cos.myqcloud.com";
constexpr size_t MAX_PAGE_BYTES = 8 * 1024 * 1024;

string Hex(const unsigned char *bytes, size_t count) {
	const char *digits = "0123456789abcdef";
	string result;
	result.reserve(count * 2);
	for (size_t i = 0; i < count; ++i) {
		result += digits[bytes[i] >> 4];
		result += digits[bytes[i] & 15];
	}
	return result;
}

string HmacSHA1(const string &key, const string &data) {
	unsigned char digest[SHA_DIGEST_LENGTH];
	unsigned int size = 0;
	if (key.size() > static_cast<size_t>((std::numeric_limits<int>::max)()) ||
	    !HMAC(EVP_sha1(), key.data(), static_cast<int>(key.size()),
	          reinterpret_cast<const unsigned char *>(data.data()), data.size(), digest, &size)) {
		throw IOException("Could not sign COS request");
	}
	return Hex(digest, size);
}

string Encode(CURL *curl, const string &value) {
	std::unique_ptr<char, decltype(&curl_free)> encoded(curl_easy_escape(curl, value.c_str(), value.size()), curl_free);
	if (!encoded) {
		throw IOException("Could not encode COS request");
	}
	return encoded.get();
}

string Authorization(CURL *curl, const TencentCredentials &credentials, const string &host,
                     const string &query, const string &parameter_names) {
	auto now = std::time(nullptr);
	auto window = std::to_string(now - 30) + ";" + std::to_string(now + 300);
	auto canonical = "get\n/\n" + query + "\nhost=" + Encode(curl, host) + "\n";
	unsigned char hash[SHA_DIGEST_LENGTH];
	if (!SHA1(reinterpret_cast<const unsigned char *>(canonical.data()), canonical.size(), hash)) {
		throw IOException("Could not hash COS request");
	}
	auto to_sign = "sha1\n" + window + "\n" + Hex(hash, sizeof(hash)) + "\n";
	auto signature = HmacSHA1(HmacSHA1(credentials.key, window), to_sign);
	return "Authorization: q-sign-algorithm=sha1&q-ak=" + credentials.id + "&q-sign-time=" + window +
	       "&q-key-time=" + window + "&q-header-list=host&q-url-param-list=" + parameter_names +
	       "&q-signature=" + signature;
}

struct COSResponse {
	string body;
	string request_id;
	long status = 0;
};

size_t AppendBody(char *data, size_t size, size_t count, void *target) {
	auto &response = *static_cast<COSResponse *>(target);
	if (size && count > (MAX_PAGE_BYTES - response.body.size()) / size) {
		return 0;
	}
	response.body.append(data, size * count);
	return size * count;
}

size_t ReadHeader(char *data, size_t size, size_t count, void *target) {
	auto &response = *static_cast<COSResponse *>(target);
	string line(data, size * count);
	auto separator = line.find(':');
	if (separator != string::npos && StringUtil::CIEquals(line.substr(0, separator), "x-cos-request-id")) {
		response.request_id = line.substr(separator + 1);
		StringUtil::Trim(response.request_id);
	}
	return size * count;
}

void AddHeader(std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> &headers, const string &value) {
	auto next = curl_slist_append(headers.get(), value.c_str());
	if (!next) {
		throw IOException("Could not build COS headers");
	}
	headers.release();
	headers.reset(next);
}

COSResponse FetchPage(CURL *curl, const TencentCredentials &credentials, const string &host,
                      const std::map<string, string> &parameters) {
	string query;
	string names;
	for (const auto &parameter : parameters) {
		if (!query.empty()) {
			query += "&";
			names += ";";
		}
		query += parameter.first + "=" + Encode(curl, parameter.second);
		names += parameter.first;
	}
	std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
	if (!credentials.id.empty()) AddHeader(headers, Authorization(curl, credentials, host, query, names));
	if (!credentials.token.empty()) {
		AddHeader(headers, "x-cos-security-token: " + credentials.token);
	}
	auto url = "https://" + host + "/?" + query;
	COSResponse response;
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.get());
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, AppendBody);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
	curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, ReadHeader);
	curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response);
	auto result = curl_easy_perform(curl);
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
	if (result != CURLE_OK) {
		throw IOException("COS transport error: %s", curl_easy_strerror(result));
	}
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
	return response;
}

bool IsElement(xmlNodePtr node, const char *name) {
	return node && node->type == XML_ELEMENT_NODE && xmlStrEqual(node->name, BAD_CAST name);
}

xmlNodePtr Child(xmlNodePtr node, const char *name) {
	for (auto child = node ? node->children : nullptr; child; child = child->next) {
		if (IsElement(child, name)) {
			return child;
		}
	}
	return nullptr;
}

string Text(xmlNodePtr node, const char *name) {
	auto element = Child(node, name);
	if (!element) {
		return {};
	}
	std::unique_ptr<xmlChar, decltype(xmlFree)> text(xmlNodeGetContent(element), xmlFree);
	return text ? reinterpret_cast<const char *>(text.get()) : "";
}

using COSDocument = std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)>;

COSDocument ParsePage(const COSResponse &response, const char *root_name, const char *action) {
	COSDocument xml(xmlReadMemory(response.body.data(), static_cast<int>(response.body.size()), nullptr, nullptr,
	                         XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING),
	                xmlFreeDoc);
	auto root = xml && !xml->intSubset && !xml->extSubset ? xmlDocGetRootElement(xml.get()) : nullptr;
	if (response.status != 200 || IsElement(root, "Error")) {
		auto request = response.request_id.empty() ? Text(root, "RequestId") : response.request_id;
		auto code = Text(root, "Code");
		throw IOException("COS %s failed (HTTP %d, %s, RequestId: %s)", action, response.status,
		                  code.empty() ? "UnknownError" : code, request.empty() ? "unavailable" : request);
	}
	if (!IsElement(root, root_name)) {
		throw IOException("Invalid COS %s XML (RequestId: %s)", action, response.request_id);
	}
	return xml;
}

string NextMarker(xmlNodePtr root, const COSResponse &response) {
	auto truncated = Text(root, "IsTruncated");
	auto next = Text(root, "NextMarker");
	if (truncated == "true" && next.empty()) {
		throw IOException("COS response is missing NextMarker (RequestId: %s)", response.request_id);
	}
	// Older responses indicate pagination only through NextMarker.
	return truncated == "false" ? "" : next;
}

string ReadPage(const COSResponse &response, vector<vector<Value>> &rows) {
	auto xml = ParsePage(response, "ListAllMyBucketsResult", "List Buckets");
	auto root = xmlDocGetRootElement(xml.get());
	auto buckets = Child(root, "Buckets");
	for (auto bucket = buckets ? buckets->children : nullptr; bucket; bucket = bucket->next) {
		if (!IsElement(bucket, "Bucket")) {
			continue;
		}
		auto name = Text(bucket, "Name");
		auto location = Text(bucket, "Location");
		auto created = Text(bucket, "CreationDate");
		if (name.empty() || location.empty() || created.empty()) {
			throw IOException("Invalid COS bucket entry (RequestId: %s)", response.request_id);
		}
		rows.push_back({Value(name), Value(location),
		                Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::FromString(created, true).value))});
	}
	return NextMarker(root, response);
}

std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> COSClient() {
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
	if (!curl) {
		throw IOException("Could not initialize COS client");
	}
	curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
	curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 15000L);
	ConfigureTencentTLS(curl.get());
	return curl;
}

} // namespace

vector<vector<Value>> ListCOSBuckets(const TencentCredentials &credentials, const string &region) {
	auto curl = COSClient();

	vector<vector<Value>> rows;
	std::set<string> used_markers;
	string marker;
	do {
		std::map<string, string> parameters {{"max-keys", "2000"}};
		if (!region.empty()) parameters["region"] = region;
		if (!marker.empty()) parameters["marker"] = marker;
		auto response = FetchPage(curl.get(), credentials, COS_HOST, parameters);
		marker = ReadPage(response, rows);
		if (!marker.empty() && !used_markers.insert(marker).second) {
			throw IOException("COS List Buckets repeated a pagination marker (RequestId: %s)", response.request_id);
		}
	} while (!marker.empty());
	return rows;
}

COSDirectory::COSDirectory(string input, bool recurse, bool usage_p)
    : curl(COSClient()), recursive(recurse || usage_p), usage(usage_p) {
	if ((!StringUtil::StartsWith(input, "cos://") && !StringUtil::StartsWith(input, "cosn://")) ||
	    input.find_first_of("#\r\n") != string::npos) {
		throw InvalidInputException("Expected a cos:// or cosn:// path");
	}
	auto start = input.find("://") + 3;
	auto slash = input.find('/', start);
	if (slash == string::npos) {
		slash = input.size();
		input += '/';
	}
	bucket = ValidateTencentDNSLabel(input.substr(start, slash - start), "bucket");
	auto wildcard = input.find_first_of("*?[", slash);
	if (wildcard != string::npos || (usage && input.back() != '/')) {
		auto base = input.rfind('/', wildcard) + 1;
		path = input.substr(0, base);
		pattern = StringUtil::Split(input.substr(base), '/');
		recursive = pattern.size() > 1 || pattern.front() == "**";
	} else {
		path = std::move(input);
		if (path.back() != '/') path += '/';
	}
	prefix = path.substr(slash + 1);
}

// DuckDB matches each component. Only ** may cross a directory boundary.
bool COSDirectory::Matches(const string &relative) const {
	if (pattern.empty()) return true;
	auto parts = StringUtil::Split(relative, '/');
	idx_t i = 0, j = 0, retry = 0, next = 0;
	while (i < parts.size()) {
		if (j < pattern.size() && pattern[j] == "**") {
			retry = ++j;
			next = i;
		} else if (j < pattern.size() && Glob(parts[i].data(), parts[i].size(), pattern[j].data(), pattern[j].size())) {
			i++;
			j++;
		} else if (retry) {
			j = retry;
			i = ++next;
		} else {
			return false;
		}
	}
	while (j < pattern.size() && pattern[j] == "**") j++;
	return j == pattern.size();
}

void COSDirectory::NextPage(vector<vector<Value>> &rows) {
	auto host = bucket + ".cos." + ValidateTencentDNSLabel(identity.region, "region") + ".myqcloud.com";
	std::map<string, string> params {{"encoding-type", "url"}, {"max-keys", "1000"}};
	if (!recursive) params["delimiter"] = "/";
	if (!prefix.empty()) params["prefix"] = prefix;
	if (!marker.empty()) params["marker"] = marker;
	auto response = FetchPage(curl.get(), identity.credentials, host, params);
	auto xml = ParsePage(response, "ListBucketResult", "List Objects");
	auto root = xmlDocGetRootElement(xml.get());
	bool encoded = Text(root, "EncodingType") == "url";
	auto decode = [&](const string &key) {
		if (!encoded || key.empty()) return key;
		int length = 0;
		std::unique_ptr<char, decltype(&curl_free)> decoded(
		    curl_easy_unescape(curl.get(), key.data(), static_cast<int>(key.size()), &length), curl_free);
		if (!decoded) throw IOException("Could not decode COS object name");
		return string(decoded.get(), length);
	};
	for (auto node = root->children; node; node = node->next) {
		bool directory = IsElement(node, "CommonPrefixes");
		if (!directory && !IsElement(node, "Contents")) continue;
		auto key = decode(Text(node, directory ? "Prefix" : "Key"));
		if (key.empty() || !StringUtil::StartsWith(key, prefix)) {
			throw IOException("Invalid COS entry outside requested directory (RequestId: %s)", response.request_id);
		}
		auto relative = key.substr(prefix.size());
		// Flat recursive listings have no CommonPrefixes. Reconstruct each parent once.
		if (!usage) {
			for (auto slash = relative.find('/'); slash != string::npos; slash = relative.find('/', slash + 1)) {
				auto dir = relative.substr(0, slash);
				if (dir.empty() || !directories.insert(dir).second || !Matches(dir)) continue;
				rows.push_back({Value(dir.substr(dir.rfind('/') + 1)), Value(path + dir + "/"), Value("directory"),
				                Value(LogicalType::UBIGINT), Value(LogicalType::TIMESTAMP_TZ)});
			}
		}
		if (directory || relative.empty() || relative.back() == '/' || !Matches(relative)) continue;
		auto size = Value(Text(node, "Size")).DefaultCastAs(LogicalType::UBIGINT);
		if (usage) {
			auto &total = totals[path + relative.substr(0, relative.rfind('/') + 1)];
			auto bytes = size.GetValue<uint64_t>();
			if (bytes > NumericLimits<uint64_t>::Maximum() - total.bytes) throw OutOfRangeException("COS size overflow");
			total.count++;
			total.bytes += bytes;
			continue;
		}
		auto modified = Timestamp::FromString(Text(node, "LastModified"), true);
		rows.push_back({Value(relative.substr(relative.rfind('/') + 1)), Value(path + relative), Value("file"),
		                std::move(size), Value::TIMESTAMPTZ(timestamp_tz_t(modified.value))});
	}
	marker = decode(NextMarker(root, response));
	finished = marker.empty();
	if (usage && finished) {
		for (auto &item : totals) {
			rows.push_back({Value(item.first), Value::UBIGINT(item.second.count), Value::UBIGINT(item.second.bytes)});
		}
		totals.clear();
	}
	if (!finished && !markers.insert(marker).second) {
		throw IOException("COS List Objects repeated a pagination marker (RequestId: %s)", response.request_id);
	}
}
} // namespace duckdb
