#include "tencentcloud_credentials.hpp"
#include "tencentcloud_sts.hpp"
#include "tencentcloud_tls.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "yyjson.hpp"
#include <curl/curl.h>
#include <ctime>
#ifdef _WIN32
#include "duckdb/common/windows_util.hpp"
#endif
#include <limits>
#include <memory>

namespace duckdb {
using namespace duckdb_yyjson;

static constexpr size_t MAX_DOCUMENT = 64 * 1024;

static string ReadField(yyjson_val *object, const char *name) {
	auto value = yyjson_obj_get(object, name);
	if (!value || yyjson_is_null(value)) {
		return {};
	}
	if (!yyjson_is_str(value)) {
		throw InvalidInputException("Invalid Tencent credential field type");
	}
	return string(yyjson_get_str(value), yyjson_get_len(value));
}

static TencentCredentials ParseCredentials(const string &body, bool instance_role, const string &region = "") {
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(yyjson_read(body.data(), body.size(), 0),
	                                                            yyjson_doc_free);
	auto root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
	if (!yyjson_is_obj(root)) {
		throw InvalidInputException("Invalid Tencent credential JSON");
	}
	TencentCredentials credentials;
	if (instance_role) {
		credentials.id = ReadField(root, "TmpSecretId");
		credentials.key = ReadField(root, "TmpSecretKey");
		credentials.token = ReadField(root, "Token");
		credentials.expiration = yyjson_get_sint(yyjson_obj_get(root, "ExpiredTime"));
		if (ReadField(root, "Code") != "Success" || credentials.token.empty() ||
		    credentials.expiration <= std::time(nullptr) ||
		    credentials.expiration > (std::numeric_limits<int64_t>::max)() / 1000) {
			throw IOException("CVM returned invalid or expired role credentials");
		}
	} else {
		auto role = ReadField(root, "role-arn");
		auto use_cvm = yyjson_obj_get(root, "use-cvm-role");
		if (ReadField(root, "type") == "cvm-role" || yyjson_is_true(use_cvm)) {
			return ReadTencentInstanceRole(FetchTencentMetadata);
		}
		credentials.id = ReadField(root, "secretId");
		credentials.key = ReadField(root, "secretKey");
		credentials.token = ReadField(root, "token");
		auto expires = yyjson_obj_get(root, "expiresAt");
		if (expires) {
			if (!yyjson_is_int(expires) || yyjson_get_sint(expires) <= 0 ||
			    yyjson_get_sint(expires) > (std::numeric_limits<int64_t>::max)() / 1000) {
				throw InvalidInputException("Invalid tccli credential expiration");
			}
			credentials.expiration = yyjson_get_sint(expires);
		}
		if (credentials.expiration && credentials.expiration <= std::time(nullptr)) {
			throw InvalidInputException("tccli profile credentials have expired; obtain fresh credentials for the profile");
		}
		if (!role.empty()) {
			TencentSTSOptions options;
			options.role_arn = role;
			options.region = region;
			auto session = ReadField(root, "role-session-name");
			if (!session.empty()) {
				options.session_name = session;
			}
			ValidateTencentSTSOptions(options);
			if (credentials.id.empty() || credentials.key.empty()) {
				throw InvalidInputException("tccli role assumption requires source credentials");
			}
			return AssumeTencentRole(credentials, options, SendTencentSTSRequest, std::time(nullptr));
		}
	}
	if (credentials.id.empty() || credentials.key.empty()) {
		throw InvalidInputException("Tencent credentials are missing a key pair");
	}
	return credentials;
}

static string ReadProfileFile(ClientContext &context, const string &profile, const string &suffix, bool allow_missing) {
	if (profile.empty() || profile.size() > 128 ||
	    profile.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != string::npos) {
		throw InvalidInputException("PROFILE must be an alphanumeric tccli profile name (also allows _ and -)");
	}
	auto &fs = FileSystem::GetFileSystem(context);
	auto directory = fs.JoinPath(fs.GetHomeDirectory(), ".tccli");
	auto path = fs.JoinPath(directory, profile + suffix);
	auto flags = FileFlags::FILE_FLAGS_READ;
	if (allow_missing) {
		flags = flags | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS;
	}
	unique_ptr<FileHandle> file;
	try {
		file = fs.OpenFile(path, flags);
	} catch (const IOException &) {
#ifdef _WIN32
		// DuckDB's optional open handles a missing file, but Windows reports
		// a missing parent directory with a different error code.
		if (allow_missing && !FileSystem::IsRemoteFile(path)) {
			const auto unicode_path = WindowsUtil::UTF8ToUnicode(directory.c_str());
			if (GetFileAttributesW(unicode_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
				const auto error = GetLastError();
				if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
					return {};
				}
			}
		}
#endif
		throw;
	}
	if (!file) {
		return {};
	}
	auto size = file->GetFileSize();
	if (!size || size > (suffix == ".configure" ? 1024 * 1024 : MAX_DOCUMENT)) {
		throw InvalidInputException("Unexpected tccli credential file size");
	}
	string body(size, '\0');
	file->Read(&body[0], size, 0);
	return body;
}

TencentCredentials ReadTencentProfile(ClientContext &context, const string &profile, bool allow_missing, const string &region) {
	auto body = ReadProfileFile(context, profile, ".credential", allow_missing);
	if (body.empty()) {
		return {};
	}
	return ParseCredentials(body, false, region);
}

string ReadTencentWebIdentityToken(ClientContext &context, const string &path) {
	auto &fs = FileSystem::GetFileSystem(context);
	if (!fs.IsPathAbsolute(path) || path.find("://") != string::npos) {
		throw InvalidInputException("WEB_IDENTITY_TOKEN_FILE must be an absolute local file path");
	}
	auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	auto size = file->GetFileSize();
	if (!size || size > MAX_DOCUMENT) {
		throw InvalidInputException("Invalid TKE web identity token file size");
	}
	string token(size, '\0');
	file->Read(&token[0], size, 0);
	StringUtil::Trim(token);
	return token;
}

string ReadTencentProfileRegion(ClientContext &context, const string &profile) {
	auto body = ReadProfileFile(context, profile, ".configure", true);
	if (body.empty()) {
		return {};
	}
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(yyjson_read(body.data(), body.size(), 0), yyjson_doc_free);
	auto root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
	if (!yyjson_is_obj(root)) {
		throw InvalidInputException("Invalid tccli configuration JSON");
	}
	auto settings = yyjson_obj_get(root, "_sys_param");
	return ReadField(settings ? settings : root, "region");
}

static size_t AppendResponse(char *data, size_t size, size_t count, void *user_data) {
	auto &body = *static_cast<string *>(user_data);
	if (size && count > (MAX_DOCUMENT - body.size()) / size) {
		return 0;
	}
	try {
		body.append(data, size * count);
	} catch (...) {
		return 0;
	}
	return size * count;
}

static string ReadProjectedToken(ClientContext &context, const string &path) {
	auto &fs = FileSystem::GetFileSystem(context);
	if (!fs.IsPathAbsolute(path)) {
		throw InvalidInputException("TKE token must be a local absolute file");
	}
	auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	auto size = file->GetFileSize();
	if (!size || size > MAX_DOCUMENT) {
		throw InvalidInputException("Invalid TKE token file size");
	}
	string token(size, '\0');
	file->Read(&token[0], size, 0);
	StringUtil::Trim(token);
	if (token.empty() ||
	    token.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") != string::npos) {
		throw InvalidInputException("Invalid TKE identity token");
	}
	return token;
}

static string ExchangeProjectedToken(const string &region, const string &provider, const string &role,
                                     const string &token) {
	std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(yyjson_mut_doc_new(nullptr),
	                                                                    yyjson_mut_doc_free);
	auto obj = doc ? yyjson_mut_obj(doc.get()) : nullptr;
	if (!obj || !yyjson_mut_obj_add_str(doc.get(), obj, "ProviderId", provider.c_str()) ||
	    !yyjson_mut_obj_add_str(doc.get(), obj, "WebIdentityToken", token.c_str()) ||
	    !yyjson_mut_obj_add_str(doc.get(), obj, "RoleArn", role.c_str()) ||
	    !yyjson_mut_obj_add_str(doc.get(), obj, "RoleSessionName", "duckdb-tencentcloud")) {
		throw IOException("Cannot construct TKE role request");
	}
	yyjson_mut_doc_set_root(doc.get(), obj);
	std::unique_ptr<char, decltype(&std::free)> payload(yyjson_mut_write(doc.get(), 0, nullptr), std::free);
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
	std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
	auto add_header = [&](const string &value) {
		auto next = curl_slist_append(headers.get(), value.c_str());
		if (!next) {
			throw IOException("Cannot allocate STS headers");
		}
		headers.release();
		headers.reset(next);
	};
	add_header("Content-Type: application/json");
	add_header("Authorization: SKIP");
	add_header("X-TC-Action: AssumeRoleWithWebIdentity");
	add_header("X-TC-Version: 2018-08-13");
	add_header("X-TC-Timestamp: " + std::to_string(std::time(nullptr)));
	add_header("X-TC-Region: " + region);
	if (!curl || !payload) {
		throw IOException("Cannot initialize STS request");
	}
	string body;
	const auto endpoint = FileSystem::GetEnvVariable("TENCENTCLOUD_STS_ENDPOINT");
	if (!endpoint.empty() && endpoint != "sts.tencentcloudapi.com" && endpoint != "sts.internal.tencentcloudapi.com") {
		throw InvalidInputException("TENCENTCLOUD_STS_ENDPOINT must name a Tencent Cloud STS endpoint");
	}
	const char *url = endpoint == "sts.internal.tencentcloudapi.com" ? "https://sts.internal.tencentcloudapi.com/"
	                                                               : "https://sts.tencentcloudapi.com/";
	curl_easy_setopt(curl.get(), CURLOPT_URL, url);
	ConfigureTencentTLS(curl.get());
	curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
	curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, payload.get());
	curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
	curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 10000L);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, AppendResponse);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &body);
	auto result = curl_easy_perform(curl.get());
	long status = 0;
	curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
	if (result != CURLE_OK || status != 200) {
		throw IOException("TKE STS request failed (HTTP %ld)", status);
	}
	return body;
}

static TencentCredentials ParseSTSResponse(const string &body) {
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> parsed(yyjson_read(body.data(), body.size(), 0),
	                                                               yyjson_doc_free);
	auto response = parsed ? yyjson_obj_get(yyjson_doc_get_root(parsed.get()), "Response") : nullptr;
	if (auto error = yyjson_obj_get(response, "Error")) {
		auto code = ReadField(error, "Code");
		if (code.empty() || code.size() > 80 ||
		    code.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.") != string::npos) {
			code = "Unknown";
		}
		throw IOException("AssumeRoleWithWebIdentity failed (%s)", code);
	}
	auto keys = yyjson_obj_get(response, "Credentials");
	TencentCredentials creds;
	creds.id = ReadField(keys, "TmpSecretId");
	creds.key = ReadField(keys, "TmpSecretKey");
	creds.token = ReadField(keys, "Token");
	creds.expiration = yyjson_get_sint(yyjson_obj_get(response, "ExpiredTime"));
	if (creds.id.empty() || creds.key.empty() || creds.token.empty() || creds.expiration <= std::time(nullptr) ||
	    creds.expiration > (std::numeric_limits<int64_t>::max)() / 1000) {
		throw IOException("STS returned incomplete or expired credentials");
	}
	return creds;
}

TencentCredentials ReadTencentWorkloadIdentity(ClientContext &context) {
	auto required = [](const char *name) {
		auto value = FileSystem::GetEnvVariable(name);
		if (value.empty()) {
			throw InvalidInputException("TKE workload identity requires %s", name);
		}
		return value;
	};
	auto region = required("TKE_REGION");
	if (region.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != string::npos) {
		throw InvalidInputException("Invalid TKE_REGION");
	}
	auto provider = required("TKE_PROVIDER_ID");
	auto role = required("TKE_ROLE_ARN");
	auto path = required("TKE_WEB_IDENTITY_TOKEN_FILE");
	return ParseSTSResponse(ExchangeProjectedToken(region, provider, role, ReadProjectedToken(context, path)));
}

static string FetchMetadata(const string &url, bool allow_unavailable) {
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> request(curl_easy_init(), curl_easy_cleanup);
	if (!request) {
		throw IOException("Failed to initialize CVM metadata client");
	}
	string body;
	auto curl = request.get();
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_PROXY, "");
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 3000L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, AppendResponse);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
	auto result = curl_easy_perform(curl);
	long status = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
	if (allow_unavailable && (result == CURLE_COULDNT_RESOLVE_HOST || result == CURLE_COULDNT_CONNECT ||
	                          result == CURLE_OPERATION_TIMEDOUT || (result == CURLE_OK && status == 404))) {
		return {};
	}
	if (result != CURLE_OK || status != 200) {
		throw IOException("CVM metadata request failed (HTTP %ld); check the attached instance role", status);
	}
	return body;
}

string FetchTencentMetadata(const string &url) {
	return FetchMetadata(url, false);
}

static const string CVM_ROLE_URL = "http://metadata.tencentyun.com/latest/meta-data/cam/security-credentials/";

TencentCredentials TryReadTencentInstanceRole() {
	auto role = FetchMetadata(CVM_ROLE_URL, true);
	if (role.empty()) {
		return {};
	}
	return ReadTencentInstanceRole([&](const string &url) {
		return url == CVM_ROLE_URL ? role : FetchTencentMetadata(url);
	});
}

TencentCredentials ReadTencentInstanceRole(const TencentMetadataReader &fetch) {
	const auto &endpoint = CVM_ROLE_URL;
	auto role = fetch(endpoint);
	StringUtil::Trim(role);
	if (role.empty() || role.size() > 128 || role == "." || role == ".." ||
	    role.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+=,.@_-") !=
	        string::npos) {
		throw IOException("CVM metadata did not return a valid instance role name");
	}
	return ParseCredentials(fetch(endpoint + role), true);
}
} // namespace duckdb
