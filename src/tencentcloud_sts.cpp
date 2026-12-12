#include "tencentcloud_sts.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "yyjson.hpp"

#include <ctime>
#include <limits>
#include <memory>

namespace duckdb {
using namespace duckdb_yyjson;

static constexpr const char *STS_HOST = "sts.tencentcloudapi.com";
static constexpr size_t MAX_RESPONSE_SIZE = 64 * 1024;

static bool ValidCharacters(const string &value, const string &extra) {
	return value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789" + extra) ==
	       string::npos;
}

void ValidateTencentSTSOptions(const TencentSTSOptions &options) {
	const string arn_prefix = "qcs::cam::uin/";
	if (!StringUtil::StartsWith(options.role_arn, arn_prefix) || options.role_arn.size() > 512 ||
	    !ValidCharacters(options.role_arn, "_:/+=,.@-")) {
		throw InvalidInputException("ASSUME_ROLE_ARN must be a Tencent CAM role ARN");
	}
	auto separator = options.role_arn.find(':', arn_prefix.size());
	if (separator == string::npos || separator == arn_prefix.size() ||
	    options.role_arn.substr(arn_prefix.size(), separator - arn_prefix.size()).find_first_not_of("0123456789") !=
	        string::npos) {
		throw InvalidInputException("ASSUME_ROLE_ARN must contain the owning account UIN");
	}
	const auto role = options.role_arn.substr(separator + 1);
	if ((!StringUtil::StartsWith(role, "role/") && !StringUtil::StartsWith(role, "roleName/")) ||
	    role.back() == '/') {
		throw InvalidInputException("ASSUME_ROLE_ARN must identify a Tencent CAM role");
	}
	if (options.session_name.size() < 2 || options.session_name.size() > 128 ||
	    !ValidCharacters(options.session_name, "_+=,.@-")) {
		throw InvalidInputException("SESSION_NAME must be 2-128 characters and use valid STS session characters");
	}
	if (!options.external_id.empty() && (options.external_id.size() < 2 || options.external_id.size() > 128 ||
	                                    !ValidCharacters(options.external_id, "_+=,.@:/-"))) {
		throw InvalidInputException("EXTERNAL_ID must be 2-128 characters and use valid STS external ID characters");
	}
	if (options.duration_seconds <= 0 || options.duration_seconds > 43200) {
		throw InvalidInputException("DURATION_SECONDS must be between 1 and 43200");
	}
	if (options.region.empty() || options.region.size() > 63 || options.region.front() == '-' ||
	    options.region.back() == '-' ||
	    options.region.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != string::npos) {
		throw InvalidInputException("STS region must be a lowercase DNS label");
	}
}

static TencentSTSRequest SignSTSRequest(const TencentCredentials &source, const string &region,
                                       const string &action, string body, int64_t timestamp) {
	return SignTencentRequest(source, region, STS_HOST, "sts", "2018-08-13", action, std::move(body), timestamp);
}

TencentSTSRequest BuildTencentSTSRequest(const TencentCredentials &source, const TencentSTSOptions &options,
                                        int64_t timestamp) {
	ValidateTencentSTSOptions(options);
	// All interpolated values are restricted to the validated ASCII sets above.
	TencentSTSRequest request;
	request.body = "{\"RoleArn\":\"" + options.role_arn + "\",\"RoleSessionName\":\"" +
	               options.session_name + "\",\"DurationSeconds\":" + std::to_string(options.duration_seconds);
	if (!options.external_id.empty()) {
		request.body += ",\"ExternalId\":\"" + options.external_id + "\"";
	}
	request.body += "}";

	return SignSTSRequest(source, options.region, "AssumeRole", std::move(request.body), timestamp);
}

TencentSTSRequest BuildTencentFederationRequest(const TencentCredentials &source, const string &region,
                                                const string &policy, int32_t duration, int64_t timestamp) {
	if (!source.token.empty()) {
		throw InvalidInputException("GetFederationToken requires permanent source credentials");
	}
	if (region.empty() || region.size() > 63 || region.front() == '-' || region.back() == '-' ||
	    !ValidCharacters(region, "-") || region != StringUtil::Lower(region) || duration < 1 || duration > 7200) {
		throw InvalidInputException("Invalid federation region or duration");
	}
	if (policy.empty() || policy.size() > 8192) {
		throw InvalidInputException("POLICY must contain a bounded CAM policy JSON document");
	}
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(yyjson_read(policy.data(), policy.size(), 0),
	                                                          yyjson_doc_free);
	if (!doc || !yyjson_is_obj(yyjson_doc_get_root(doc.get()))) {
		throw InvalidInputException("POLICY must contain a CAM policy JSON object");
	}
	// STS requires a URL-encoded policy inside the JSON request.
	string encoded;
	for (unsigned char c : policy) {
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		    c == '-' || c == '_' || c == '.' || c == '~') {
			encoded.push_back(static_cast<char>(c));
		} else {
			static constexpr char hex[] = "0123456789ABCDEF";
			encoded.push_back('%');
			encoded.push_back(hex[c >> 4]);
			encoded.push_back(hex[c & 15]);
		}
	}
	auto body = "{\"Name\":\"duckdb\",\"Policy\":\"" + encoded +
	            "\",\"DurationSeconds\":" + std::to_string(duration) + "}";
	return SignSTSRequest(source, region, "GetFederationToken", std::move(body), timestamp);
}

static string ReadRequiredString(yyjson_val *object, const char *key) {
	auto value = yyjson_obj_get(object, key);
	if (!yyjson_is_str(value) || yyjson_get_len(value) == 0) {
		throw IOException("Tencent STS returned incomplete credentials");
	}
	return string(yyjson_get_str(value), yyjson_get_len(value));
}

static TencentCredentials ParseSTSResponse(const string &response, int64_t timestamp, const char *operation = "AssumeRole") {
	if (response.size() > MAX_RESPONSE_SIZE) {
		throw IOException("Tencent STS response is too large");
	}
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
	    yyjson_read(response.data(), response.size(), 0), yyjson_doc_free);
	auto root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
	auto envelope = yyjson_obj_get(root, "Response");
	if (!yyjson_is_obj(envelope)) {
		throw IOException("Invalid Tencent STS response JSON");
	}
	auto error = yyjson_obj_get(envelope, "Error");
	if (error) {
		// The error message may include request data. Only report a bounded API error code.
		auto code_value = yyjson_obj_get(error, "Code");
		string code = yyjson_is_str(code_value) ? string(yyjson_get_str(code_value), yyjson_get_len(code_value)) : "";
		if (!code.empty() && code.size() <= 128 && ValidCharacters(code, "._-")) {
			throw IOException("Tencent STS %s failed (%s); check source credentials and permissions",
			                  operation, code);
		}
		throw IOException("Tencent STS %s failed; check source credentials and permissions", operation);
	}
	auto credentials = yyjson_obj_get(envelope, "Credentials");
	if (!yyjson_is_obj(credentials)) {
		throw IOException("Tencent STS returned incomplete credentials");
	}
	TencentCredentials result;
	result.id = ReadRequiredString(credentials, "TmpSecretId");
	result.key = ReadRequiredString(credentials, "TmpSecretKey");
	result.token = ReadRequiredString(credentials, "Token");
	auto expiry = yyjson_obj_get(envelope, "ExpiredTime");
	if (!yyjson_is_int(expiry)) {
		throw IOException("Tencent STS returned an invalid expiration");
	}
	result.expiration = yyjson_get_sint(expiry);
	if (result.expiration <= timestamp || result.expiration > (std::numeric_limits<int64_t>::max)() / 1000) {
		throw IOException("Tencent STS returned invalid or expired credentials");
	}
	return result;
}

TencentCredentials AssumeTencentRole(const TencentCredentials &source, const TencentSTSOptions &options,
                                     const TencentSTSTransport &transport, int64_t timestamp) {
	return ParseSTSResponse(transport(BuildTencentSTSRequest(source, options, timestamp)), timestamp);
}

TencentCredentials GetTencentFederationToken(const TencentCredentials &source, const string &region,
                                             const string &policy, int32_t duration,
                                             const TencentSTSTransport &transport, int64_t timestamp) {
	return ParseSTSResponse(transport(BuildTencentFederationRequest(source, region, policy, duration, timestamp)),
	                        timestamp, "GetFederationToken");
}

TencentCredentials AssumeTencentWebIdentity(const TencentSTSOptions &options, const string &provider_id,
                                             const string &token, const TencentSTSTransport &transport,
                                             int64_t timestamp) {
	ValidateTencentSTSOptions(options);
	if (provider_id.empty() || provider_id.size() > 256 || !ValidCharacters(provider_id, "_-.") ||
	    token.empty() || token.size() > 64 * 1024 || !ValidCharacters(token, "_-.")) {
		throw InvalidInputException("Invalid TKE OIDC provider or web identity token");
	}
	TencentSTSRequest request;
	request.body = "{\"RoleArn\":\"" + options.role_arn + "\",\"RoleSessionName\":\"" + options.session_name +
	               "\",\"DurationSeconds\":" + std::to_string(options.duration_seconds) + ",\"ProviderId\":\"" +
	               provider_id + "\",\"WebIdentityToken\":\"" + token + "\"}";
	// This API authenticates the authorized workload using its OIDC token, not an access key.
	request.headers = {"Content-Type: application/json", string("Host: ") + STS_HOST,
	                   "X-TC-Action: AssumeRoleWithWebIdentity", "X-TC-Version: 2018-08-13",
	                   "X-TC-Region: " + options.region, "X-TC-Timestamp: " + std::to_string(timestamp),
	                   "Authorization: SKIP"};
	return ParseSTSResponse(transport(request), timestamp);
}

string SendTencentSTSRequest(const TencentSTSRequest &request) {
	auto response = SendTencentRequest(STS_HOST, request, MAX_RESPONSE_SIZE);
	if (response.status != 200) {
		throw IOException("Tencent STS HTTPS request failed (HTTP %ld)", response.status);
	}
	return std::move(response.body);
}
} // namespace duckdb
