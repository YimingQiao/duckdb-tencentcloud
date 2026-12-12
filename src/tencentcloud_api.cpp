#include "tencentcloud_api.hpp"
#include "tencentcloud_tls.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"

#include <curl/curl.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <ctime>
#include <limits>
#include <memory>

namespace duckdb {
static string Hex(const unsigned char *data, size_t length) {
	static constexpr char HEX[] = "0123456789abcdef";
	string result(length * 2, '0');
	for (size_t i = 0; i < length; ++i) {
		result[2 * i] = HEX[data[i] >> 4];
		result[2 * i + 1] = HEX[data[i] & 15];
	}
	return result;
}

static string Hash(const string &value) {
	unsigned char digest[SHA256_DIGEST_LENGTH];
	if (!SHA256(reinterpret_cast<const unsigned char *>(value.data()), value.size(), digest)) {
		throw IOException("Failed to compute Tencent Cloud request hash");
	}
	return Hex(digest, sizeof(digest));
}

static string Sign(const string &key, const string &value) {
	unsigned char digest[SHA256_DIGEST_LENGTH];
	unsigned int size = 0;
	if (key.size() > static_cast<size_t>((std::numeric_limits<int>::max)()) ||
	    !HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
	          reinterpret_cast<const unsigned char *>(value.data()), value.size(), digest, &size) ||
	    size != SHA256_DIGEST_LENGTH) {
		throw IOException("Failed to compute Tencent Cloud request signature");
	}
	return string(reinterpret_cast<const char *>(digest), size);
}

TencentAPIRequest SignTencentRequest(const TencentCredentials &source, const string &region, const string &host,
                                     const string &service, const string &version, const string &action,
                                     string body, int64_t timestamp) {
	static constexpr auto id_chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
	if (source.id.empty() || source.key.empty() || source.id.find_first_not_of(id_chars) != string::npos ||
	    source.token.find_first_of("\r\n\0", 0, 3) != string::npos) {
		throw InvalidInputException("Invalid source credentials for Tencent Cloud");
	}
	auto time = static_cast<time_t>(timestamp);
	struct tm utc {};
	char date[11];
#ifdef _WIN32
	const bool valid_time = gmtime_s(&utc, &time) == 0;
#else
	const bool valid_time = gmtime_r(&time, &utc) != nullptr;
#endif
	if (!valid_time || std::strftime(date, sizeof(date), "%Y-%m-%d", &utc) != 10) {
		throw IOException("Invalid timestamp for Tencent Cloud");
	}

	TencentAPIRequest request;
	request.body = std::move(body);

	// Tencent Cloud API 3.0 TC3-HMAC-SHA256, signing the POST body and mandatory headers.
	const string content_type = "application/json; charset=utf-8";
	const string signed_headers = "content-type;host;x-tc-action";
	const string canonical_request = "POST\n/\n\ncontent-type:" + content_type + "\nhost:" + host +
	                                 "\nx-tc-action:" + StringUtil::Lower(action) + "\n\n" + signed_headers + "\n" + Hash(request.body);
	const string credential_scope = string(date) + "/" + service + "/tc3_request";
	const string string_to_sign = "TC3-HMAC-SHA256\n" + std::to_string(timestamp) + "\n" + credential_scope +
	                              "\n" + Hash(canonical_request);
	const auto signing_key = Sign(Sign(Sign("TC3" + source.key, date), service), "tc3_request");
	const auto signature = Sign(signing_key, string_to_sign);
	const auto authorization = "TC3-HMAC-SHA256 Credential=" + source.id + "/" + credential_scope +
	                           ", SignedHeaders=" + signed_headers + ", Signature=" +
	                           Hex(reinterpret_cast<const unsigned char *>(signature.data()), signature.size());
	request.headers = {"Content-Type: " + content_type, string("Host: ") + host, "X-TC-Action: " + action,
	                   "X-TC-Version: " + version, "X-TC-Region: " + region,
	                   "X-TC-Timestamp: " + std::to_string(timestamp), "Authorization: " + authorization};
	if (!source.token.empty()) {
		request.headers.push_back("X-TC-Token: " + source.token);
	}
	return request;
}

struct ResponseBuffer {
	size_t limit;
	string body;
};

static size_t AppendResponse(char *data, size_t size, size_t count, void *user_data) {
	auto &buffer = *static_cast<ResponseBuffer *>(user_data);
	auto &body = buffer.body;
	if (size && count > (buffer.limit - body.size()) / size) {
		return 0;
	}
	try {
		body.append(data, size * count);
	} catch (...) {
		return 0;
	}
	return size * count;
}

TencentAPIResponse SendTencentRequest(const string &host, const TencentAPIRequest &request, size_t limit) {
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
	if (!curl) {
		throw IOException("Failed to initialize Tencent Cloud HTTPS client");
	}
	std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
	for (const auto &header : request.headers) {
		auto next = curl_slist_append(headers.get(), header.c_str());
		if (!next) {
			throw IOException("Failed to allocate Tencent Cloud request headers");
		}
		headers.release();
		headers.reset(next);
	}
	ResponseBuffer response {limit, {}};
	auto url = "https://" + host + "/";
	curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
	curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
	curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, request.body.data());
	curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(request.body.size()));
	curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
	curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 10000L);
	ConfigureTencentTLS(curl.get());
	curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, AppendResponse);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
	const auto status = curl_easy_perform(curl.get());
	long http_status = 0;
	curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &http_status);
	if (status != CURLE_OK) return {0, {}};
	return {http_status, std::move(response.body)};
}
} // namespace duckdb
