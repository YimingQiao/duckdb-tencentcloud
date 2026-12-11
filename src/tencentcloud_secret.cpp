#include "tencentcloud_credentials.hpp"
#include "tencentcloud_sts.hpp"
#include "tencentcloud_identity.hpp"
#include <algorithm>
#include <map>
#include <cstdio>
#ifndef __EMSCRIPTEN__
#include "cos_buckets.hpp"
#endif
#include <ctime>
#include "duckdb/main/settings.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"

namespace duckdb {

string ValidateTencentDNSLabel(const string &label, const string &key) {
	if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
	    label.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != string::npos) {
		throw InvalidInputException("%s must be a lowercase DNS label", key);
	}
	return label;
}

#ifndef __EMSCRIPTEN__
static constexpr const char *DEFAULT_TENCENT_REGION = "ap-guangzhou";

static string DefaultTencentRegion() {
	std::fprintf(stderr, "Warning: No region configured. Defaulting to %s.\n", DEFAULT_TENCENT_REGION);
	return DEFAULT_TENCENT_REGION;
}

static string InferTencentRegion(const TencentCredentials &credentials) {
	try {
		std::map<string, idx_t> counts;
		for (const auto &row : ListCOSBuckets(credentials, "")) {
			auto region = ValidateTencentDNSLabel(row[1].GetValue<string>(), "bucket region");
			++counts[region];
		}
		string best = DEFAULT_TENCENT_REGION;
		idx_t max_count = 0;
		for (const auto &entry : counts) {
			if (entry.second > max_count) {
				best = entry.first;
				max_count = entry.second;
			}
		}
		if (max_count == 0) {
			return DefaultTencentRegion();
		}
		std::fprintf(stderr, "Warning: No region configured. Using %s based on COS bucket distribution.\n", best.c_str());
		return best;
	} catch (const IOException &) {
		return DefaultTencentRegion();
	}
}

struct WebIdentityConfig {
	TencentSTSOptions options;
	string provider_id;
	string token_file;
};

static vector<string> ParseChain(const string &chain, bool assuming_role = false) {
	auto names = chain == "default"
	                 ? (assuming_role ? vector<string> {"env", "profile", "cvm_role"}
	                                  : vector<string> {"env", "profile", "tke_oidc", "cvm_role"})
	                 : StringUtil::Split(chain, ';');
	for (auto &name : names) {
		StringUtil::Trim(name);
		if (name != "env" && name != "profile" && name != "cvm_role" &&
		    ((name != "web_identity" && name != "tke_oidc") || assuming_role)) {
			throw InvalidInputException("CHAIN must contain env, profile, tke_oidc, web_identity or cvm_role (or sts alone)");
		}
	}
	return names;
}

static bool HasSource(const vector<string> &names, const string &source) {
	return std::find(names.begin(), names.end(), source) != names.end();
}

static TencentCredentials ResolveCredentials(ClientContext &context, string &chain, string &profile,
                                             const string &region, const WebIdentityConfig &web,
                                             bool assuming_role = false) {
	auto names = ParseChain(chain, assuming_role);
	const bool allow_missing = chain == "default" || names.size() > 1;
	for (auto &name : names) {
		if (name == "env") {
			TencentCredentials env;
			env.id = FileSystem::GetEnvVariable("TENCENTCLOUD_SECRET_ID");
			env.key = FileSystem::GetEnvVariable("TENCENTCLOUD_SECRET_KEY");
			env.token = FileSystem::GetEnvVariable("TENCENTCLOUD_TOKEN");
			if (!assuming_role && !FileSystem::GetEnvVariable("TENCENTCLOUD_ROLE_ARN").empty()) {
				throw InvalidInputException("TENCENTCLOUD_ROLE_ARN requires STS role assumption");
			}
			if (allow_missing && env.id.empty() && env.key.empty() && env.token.empty()) {
				continue;
			}
			if (env.id.empty() || env.key.empty()) {
				throw InvalidInputException("Set both TENCENTCLOUD_SECRET_ID and TENCENTCLOUD_SECRET_KEY");
			}
			chain = name;
			return env;
		}
		if (name == "profile") {
			const bool optional_profile = allow_missing && profile.empty();
			if (profile.empty()) {
				profile = "default";
			}
			auto credentials = ReadTencentProfile(context, profile, optional_profile, region.empty() ? DEFAULT_TENCENT_REGION : region);
			if (!credentials.id.empty()) {
				chain = name;
				return credentials;
			}
			continue;
		}
		if (name == "tke_oidc") {
			if (allow_missing && FileSystem::GetEnvVariable("TKE_ROLE_ARN").empty() &&
			    FileSystem::GetEnvVariable("TKE_PROVIDER_ID").empty() &&
			    FileSystem::GetEnvVariable("TKE_WEB_IDENTITY_TOKEN_FILE").empty()) {
				continue;
			}
			chain = name;
			return ReadTencentWorkloadIdentity(context);
		}
		if (name == "web_identity") {
			const bool configured = !web.options.role_arn.empty() || !web.provider_id.empty() || !web.token_file.empty();
			if (!configured && allow_missing) {
				continue;
			}
			if (web.options.role_arn.empty() || web.provider_id.empty() || web.token_file.empty()) {
				throw InvalidInputException("TKE web identity requires TKE_ROLE_ARN, TKE_PROVIDER_ID and TKE_WEB_IDENTITY_TOKEN_FILE");
			}
			ValidateTencentSTSOptions(web.options);
			auto token = ReadTencentWebIdentityToken(context, web.token_file);
			chain = name;
			return AssumeTencentWebIdentity(web.options, web.provider_id, token, SendTencentSTSRequest,
			                                std::time(nullptr));
		}
		if (name == "cvm_role") {
			auto credentials = allow_missing ? TryReadTencentInstanceRole()
			                                 : ReadTencentInstanceRole(FetchTencentMetadata);
			if (!credentials.id.empty()) {
				chain = name;
				return credentials;
			}
		}
	}
	throw InvalidInputException("No Tencent credentials found in CHAIN");
}

#endif

static string GetOption(const CreateSecretInput &input, const string &name, const string &fallback = "") {
	auto it = input.options.find(name);
	if (it == input.options.end()) {
		return fallback;
	}
	if (it->second.IsNull()) {
		throw InvalidInputException("%s cannot be NULL", name);
	}
	return it->second.GetValue<string>();
}

#ifndef __EMSCRIPTEN__
static string ResolveRegion(ClientContext &context, const CreateSecretInput &input, const string &profile) {
	string region;
	if (input.options.count("region")) {
		region = GetOption(input, "region", "");
	} else {
		Value setting;
		if (input.type != "tencentcloud" && context.TryGetCurrentSetting("s3_region", setting) && !setting.IsNull()) {
			region = setting.GetValue<string>();
		}
		if (region.empty()) {
			region = FileSystem::GetEnvVariable("TENCENTCLOUD_REGION");
		}
		if (region.empty()) {
			region = ReadTencentProfileRegion(context, profile.empty() ? "default" : profile);
		}
		if (region.empty() && input.type != "tencentcloud") {
			throw InvalidInputException("Tencent COS requires region: set REGION, s3_region, TENCENTCLOUD_REGION or the tccli profile region");
		}
	}
	if (!region.empty() || input.options.count("region")) {
		ValidateTencentDNSLabel(region, "region");
	}
	return region;
}

#endif

static vector<string> ResolveScopes(const CreateSecretInput &input) {
	auto scopes = input.scope;
	if (input.type == "tencentcloud") {
		if (!scopes.empty() || input.options.count("bucket")) {
			throw InvalidInputException("TYPE tencentcloud does not accept COS scopes or buckets");
		}
		return {""};
	}
	if (input.options.count("bucket")) {
		auto bucket = ValidateTencentDNSLabel(GetOption(input, "bucket", ""), "bucket") + "/";
		auto prefix = "s3://" + bucket;
		auto cos_prefix = "cos://" + bucket;
		auto cosn_prefix = "cosn://" + bucket;
		if (scopes.empty()) {
			if (input.type != "cos") {
				scopes.push_back(prefix);
			}
			scopes.push_back(cos_prefix);
		}
		for (auto &scope : scopes) {
			if (scope.compare(0, prefix.size(), prefix) != 0 && scope.compare(0, cos_prefix.size(), cos_prefix) != 0 &&
			    scope.compare(0, cosn_prefix.size(), cosn_prefix) != 0) {
				throw InvalidInputException("SCOPE must begin with s3://<BUCKET>/, cos://<BUCKET>/ or cosn://<BUCKET>/");
			}
		}
	} else if (scopes.empty()) {
		if (input.type == "cos") {
			scopes = {"cos://"};
		} else {
			scopes = {"s3://", "s3n://", "s3a://", "cos://"};
		}
	}
	if (input.type == "cos") {
		for (const auto &scope : scopes) {
			if (!StringUtil::StartsWith(scope, "cos://") && !StringUtil::StartsWith(scope, "cosn://") &&
			    !StringUtil::StartsWith(scope, "s3://")) {
				throw InvalidInputException("COS SCOPE must begin with cos://, cosn:// or s3://");
			}
		}
	}
	return scopes;
}

// httpfs currently looks up S3-compatible secrets by a fixed list of types.
// Keep the actual secret as s3 until httpfs supports cos natively.
static unique_ptr<KeyValueSecret> BuildCompatibleSecret(const CreateSecretInput &input, const char *provider,
                                                        const string &region, const TencentCredentials &credentials,
                                                        vector<string> scopes) {
	const bool cloud = input.type == "tencentcloud";
	auto secret = make_uniq<KeyValueSecret>(std::move(scopes), cloud ? "tencentcloud" : "s3",
	                                       cloud && string(provider) == "tencentcloud" ? "credential_chain" : provider,
	                                       input.name);
	secret->redact_keys = {"key_id", "secret", "session_token"};
	auto &values = secret->secret_map;
	values["key_id"] = Value(credentials.id);
	values["secret"] = Value(credentials.key);
	if (!credentials.token.empty()) {
		values["session_token"] = Value(credentials.token);
	}
	values["region"] = Value(region);
	if (!cloud) {
		values["endpoint"] = Value("cos." + region + ".myqcloud.com");
		values["url_style"] = Value("vhost");
		values["use_ssl"] = Value::BOOLEAN(true);
	}
	return secret;
}

static unique_ptr<BaseSecret> CreateCOSConfigSecret(ClientContext &context, CreateSecretInput &input) {
	TencentCredentials credentials;
	credentials.id = GetOption(input, "key_id");
	credentials.key = GetOption(input, "secret");
	credentials.token = GetOption(input, "session_token");
	if (credentials.id.empty() != credentials.key.empty() ||
	    (!credentials.token.empty() && credentials.id.empty())) {
		throw InvalidInputException("Set both KEY_ID and SECRET for %s authentication",
		                            input.type == "tencentcloud" ? "Tencent Cloud" : "COS");
	}
	if (input.type == "tencentcloud" && credentials.id.empty()) {
		throw InvalidInputException("TYPE tencentcloud requires explicit credentials with PROVIDER config");
	}
	auto scopes = ResolveScopes(input);
	string region;
#ifndef __EMSCRIPTEN__
	if (input.type == "tencentcloud") {
		region = ResolveRegion(context, input, FileSystem::GetEnvVariable("TCCLI_PROFILE"));
		if (region.empty()) {
			if (Settings::Get<EnableExternalAccessSetting>(context)) {
				region = InferTencentRegion(credentials);
			} else {
				region = DefaultTencentRegion();
			}
		}
	} else
#endif
	{
		region = ValidateTencentDNSLabel(GetOption(input, "region"), "region");
	}
	return BuildCompatibleSecret(input, "config", region, credentials, std::move(scopes));
}

#ifndef __EMSCRIPTEN__
unique_ptr<BaseSecret> CreateTencentFederationSecret(ClientContext &context, CreateSecretInput &input) {
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw PermissionException("Tencent credentials require external access");
	}
	auto source_name = GetOption(input, "source_secret");
	auto source_storage = GetOption(input, "source_storage");
	if (source_name.empty() && source_storage != "tencentcloud_default") {
		throw InvalidInputException("Federation requires SOURCE_SECRET or the default Tencent Cloud identity");
	}
	if (!source_name.empty() && source_name == static_cast<const string &>(input.name)) {
		throw InvalidInputException("Federation source must be a different secret");
	}
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = SecretManager::Get(context).GetSecretByName(transaction, source_name, source_storage);
	if (!entry || entry->secret->GetType() != "tencentcloud") {
		throw InvalidInputException("Federation source must be a TYPE tencentcloud secret");
	}
	source_storage = entry->storage_mode;
	auto &kv = static_cast<const KeyValueSecret &>(*entry->secret);
	auto read = [&](const char *key) {
		auto value = kv.TryGetValue(key);
		return value.IsNull() ? string() : value.ToString();
	};
	TencentCredentials source;
	source.id = read("key_id");
	source.key = read("secret");
	source.token = read("session_token");
	auto region = GetOption(input, "region", read("region"));
	auto policy = GetOption(input, "policy");
	auto duration = input.options.find("duration_seconds");
	if (duration != input.options.end() && duration->second.IsNull()) {
		throw InvalidInputException("DURATION_SECONDS cannot be NULL");
	}
	int32_t seconds = duration == input.options.end() ? 1800 : duration->second.GetValue<int32_t>();
	auto credentials = GetTencentFederationToken(source, region, policy, seconds, SendTencentSTSRequest, std::time(nullptr));
	auto secret = BuildCompatibleSecret(input, "federation", region, credentials, ResolveScopes(input));
	secret->secret_map["expiration_epoch_ms"] = Value::BIGINT(credentials.expiration * 1000);
	child_list_t<Value> refresh;
	refresh.emplace_back("source_secret", Value(source_name));
	refresh.emplace_back("source_storage", Value(source_storage));
	refresh.emplace_back("region", Value(region));
	refresh.emplace_back("policy", Value(policy));
	refresh.emplace_back("duration_seconds", Value::INTEGER(seconds));
	secret->secret_map["refresh_info"] = Value::STRUCT(std::move(refresh));
	secret->redact_keys.insert("refresh_info");
	return std::move(secret);
}

unique_ptr<BaseSecret> CreateTencentSecret(ClientContext &context, CreateSecretInput &input) {
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw PermissionException("Tencent credentials require external access");
	}
	auto chain = StringUtil::Lower(GetOption(input, "chain", input.options.count("profile") ? "profile" : "default"));
	auto refresh = StringUtil::Lower(GetOption(input, "refresh", ""));
	if (input.options.count("refresh") && refresh != "auto" && refresh != "none") {
		throw InvalidInputException("REFRESH must be auto or none");
	}
	const bool sts = chain == "sts";
	auto source_chain = sts ? StringUtil::Lower(GetOption(input, "source_chain",
	                                                     input.options.count("profile") ? "profile" : "default"))
	                        : chain;
	vector<string> names;
	try {
		names = ParseChain(source_chain, sts);
	} catch (const InvalidInputException &) {
		if (sts) {
			throw InvalidInputException("SOURCE_CHAIN must contain env, profile or cvm_role");
		}
		throw;
	}
	const bool web_enabled = !sts && HasSource(names, "web_identity");
	const bool explicit_web = web_enabled && names.size() == 1;
	for (const auto name : {"source_chain", "external_id"}) {
		if (!sts && input.options.count(name)) {
			throw InvalidInputException("%s requires CHAIN 'sts'", name);
		}
	}
	for (const auto name : {"assume_role_arn", "session_name", "duration_seconds"}) {
		if (!sts && !explicit_web && input.options.count(name)) {
			throw InvalidInputException("%s requires CHAIN 'sts' or 'web_identity'", name);
		}
	}
	for (const auto name : {"oidc_provider_id", "web_identity_token_file", "sts_region"}) {
		if (!explicit_web && input.options.count(name)) {
			throw InvalidInputException("%s requires CHAIN 'web_identity'", name);
		}
	}
	if (input.options.count("profile") && !HasSource(names, "profile")) {
		throw InvalidInputException("PROFILE requires a profile credential source");
	}
	auto profile = GetOption(input, "profile", FileSystem::GetEnvVariable("TCCLI_PROFILE"));
	if (input.options.count("profile") && profile.empty()) {
		throw InvalidInputException("PROFILE cannot be empty");
	}
	auto region = ResolveRegion(context, input, profile);
	// Validate scope before attempting to discover credentials.
	auto scopes = ResolveScopes(input);
	TencentCredentials credentials;
	TencentSTSOptions sts_options;
	WebIdentityConfig web;
	if (web_enabled) {
		web.options.role_arn = GetOption(input, "assume_role_arn", FileSystem::GetEnvVariable("TKE_ROLE_ARN"));
		web.provider_id = GetOption(input, "oidc_provider_id", FileSystem::GetEnvVariable("TKE_PROVIDER_ID"));
		web.token_file = GetOption(input, "web_identity_token_file", FileSystem::GetEnvVariable("TKE_WEB_IDENTITY_TOKEN_FILE"));
		auto sts_region = FileSystem::GetEnvVariable("TKE_REGION");
		web.options.region = GetOption(input, "sts_region", sts_region.empty() ? (region.empty() ? DEFAULT_TENCENT_REGION : region) : sts_region);
		web.options.session_name = GetOption(input, "session_name", "duckdb");
	}
	auto duration = input.options.find("duration_seconds");
	if (duration != input.options.end()) {
		if (duration->second.IsNull()) {
			throw InvalidInputException("DURATION_SECONDS cannot be NULL");
		}
		sts_options.duration_seconds = duration->second.GetValue<int32_t>();
		web.options.duration_seconds = sts_options.duration_seconds;
	}
	if (sts) {
		sts_options.role_arn = GetOption(input, "assume_role_arn", FileSystem::GetEnvVariable("TENCENTCLOUD_ROLE_ARN"));
		sts_options.region = region.empty() ? DEFAULT_TENCENT_REGION : region;
		sts_options.session_name = GetOption(input, "session_name", "duckdb");
		sts_options.external_id = GetOption(input, "external_id");
		ValidateTencentSTSOptions(sts_options);
		auto source = ResolveCredentials(context, source_chain, profile, region, web, true);
		credentials = AssumeTencentRole(source, sts_options, SendTencentSTSRequest, std::time(nullptr));
	} else {
		credentials = ResolveCredentials(context, chain, profile, region, web);
	}
	if (region.empty()) {
		region = InferTencentRegion(credentials);
	}
	auto secret = BuildCompatibleSecret(input, "tencentcloud", region, credentials, std::move(scopes));
	auto &values = secret->secret_map;
	if (refresh == "auto" || (refresh.empty() && chain != "env")) {
		child_list_t<Value> fields;
		// Keep retries on the identity source selected when this secret was created.
		auto options = input.options;
		options["chain"] = Value(chain);
		options["region"] = Value(region);
		if (!sts && chain != "web_identity") {
			for (const auto name : {"assume_role_arn", "session_name", "duration_seconds", "oidc_provider_id",
			                       "web_identity_token_file", "sts_region"}) {
				options.erase(name);
			}
		}
		if (!sts && chain != "profile") {
			options.erase("profile");
		}
		if (chain == "web_identity") {
			options["assume_role_arn"] = Value(web.options.role_arn);
			options["oidc_provider_id"] = Value(web.provider_id);
			options["web_identity_token_file"] = Value(web.token_file);
			options["sts_region"] = Value(web.options.region);
			options["session_name"] = Value(web.options.session_name);
			options["duration_seconds"] = Value::INTEGER(web.options.duration_seconds);
		}
		if (sts) {
			// Pin the resolved source and role so a refresh cannot silently use another identity.
			options["assume_role_arn"] = Value(sts_options.role_arn);
			options["source_chain"] = Value(source_chain);
			options["session_name"] = Value(sts_options.session_name);
			options["duration_seconds"] = Value::INTEGER(sts_options.duration_seconds);
		}
		if ((sts ? source_chain : chain) == "profile") {
			options["profile"] = Value(profile);
		}
		for (const auto &option : options) {
			fields.emplace_back(option.first, option.second);
		}
		values["refresh_info"] = Value::STRUCT(std::move(fields));
		secret->redact_keys.insert("refresh_info");
	}
	if (credentials.expiration) {
		values["expiration_epoch_ms"] = Value::BIGINT(credentials.expiration * 1000);
	}
	return std::move(secret);
}

#else
// Browser WASM cannot discover native environment, tccli, CVM or TKE credentials
// or use the native STS transport. Never silently fall back to another identity.
unique_ptr<BaseSecret> CreateTencentSecret(ClientContext &, CreateSecretInput &) {
	throw NotImplementedException("Automatic Tencent credential discovery is unavailable in WebAssembly; use TYPE cos, PROVIDER config with temporary credentials");
}
#endif

#ifdef __EMSCRIPTEN__
unique_ptr<BaseSecret> CreateTencentFederationSecret(ClientContext &, CreateSecretInput &) {
	throw NotImplementedException("Tencent STS is unavailable in WebAssembly");
}
#endif

void RegisterTencentSecret(ExtensionLoader &loader) {
	SecretType cloud;
	cloud.name = decltype(cloud.name)("tencentcloud");
	cloud.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	cloud.default_provider = "credential_chain";
	cloud.extension = "tencentcloud";
	loader.RegisterSecretType(cloud);
	SecretType cos;
	cos.name = decltype(cos.name)("cos");
	cos.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	cos.default_provider = "config";
	cos.extension = "tencentcloud";
	loader.RegisterSecretType(cos);

	CreateSecretFunction provider;
	provider.secret_type = "s3";
	provider.provider = "tencentcloud";
	provider.function = CreateTencentSecret;
	for (auto name : {"region", "bucket", "chain", "profile", "refresh", "assume_role_arn", "source_chain",
	                  "session_name", "external_id", "oidc_provider_id", "web_identity_token_file", "sts_region"}) {
		provider.named_parameters[name] = LogicalType::VARCHAR;
	}
	provider.named_parameters["duration_seconds"] = LogicalType::INTEGER;
	loader.RegisterFunction(provider);

	provider.secret_type = "cos";
	provider.provider = "credential_chain";
	loader.RegisterFunction(provider);
	provider.secret_type = "tencentcloud";
	provider.named_parameters.erase("bucket");
	loader.RegisterFunction(provider);

	CreateSecretFunction federation;
	federation.secret_type = "tencentcloud";
	federation.provider = "federation";
	federation.function = CreateTencentFederationSecret;
	for (auto name : {"source_secret", "source_storage", "region", "policy"}) {
		federation.named_parameters[name] = LogicalType::VARCHAR;
	}
	federation.named_parameters["duration_seconds"] = LogicalType::INTEGER;
	loader.RegisterFunction(federation);

	CreateSecretFunction config;
	config.secret_type = "cos";
	config.provider = "config";
	config.function = CreateCOSConfigSecret;
	for (auto name : {"region", "bucket", "key_id", "secret", "session_token"}) {
		config.named_parameters[name] = LogicalType::VARCHAR;
	}
	loader.RegisterFunction(config);
	config.secret_type = "tencentcloud";
	config.named_parameters.erase("bucket");
	loader.RegisterFunction(config);
}
} // namespace duckdb
