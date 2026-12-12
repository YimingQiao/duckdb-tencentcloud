#include "tencentcloud_identity.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/secret/secret_storage.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include <ctime>

namespace duckdb {
CreateSecretInput TencentRefreshInput(const KeyValueSecret &secret) {
	auto info = secret.TryGetValue("refresh_info");
	if (info.IsNull()) {
		throw InvalidInputException("Tencent Cloud credentials have expired; recreate the secret");
	}
	CreateSecretInput input;
	input.type = secret.GetType();
	if (secret.GetType() == "s3") input.scope = secret.GetScope();
	input.persist_type = SecretPersistType::TEMPORARY;
	input.name = secret.GetName();
	input.provider = secret.GetProvider();
	auto &fields = StructValue::GetChildren(info);
	auto &types = StructType::GetChildTypes(info.type());
	for (idx_t i = 0; i < fields.size(); i++) {
		input.options[static_cast<const string &>(types[i].first)] = fields[i];
	}
	return input;
}

namespace {
constexpr const char *DEFAULT_STORAGE = "tencentcloud_default";
constexpr const char *DEFAULT_SETTING = "tencentcloud_default_credentials";
constexpr const char *CACHE_KEY = "tencentcloud.identity";
static string GetSecretString(const KeyValueSecret &secret, const char *key) {
	auto value = secret.TryGetValue(key);
	return value.IsNull() ? "" : value.GetValue<string>();
}

static bool Expired(const KeyValueSecret &secret) {
	auto expiration = secret.TryGetValue("expiration_epoch_ms");
	return !expiration.IsNull() && expiration.GetValue<int64_t>() <= (int64_t(std::time(nullptr)) + 60) * 1000;
}

static bool IsTencentCloudSecret(const BaseSecret &secret) {
	return secret.GetType() == "tencentcloud";
}

// The fallback is private to discovery. Never participate in S3 path lookups or
// enumerate credentials while DuckDB lists secrets. Cache per connection because
// profile discovery uses the connection's filesystem configuration.
struct RefreshedSecret {
	unique_ptr<const BaseSecret> original;
	unique_ptr<BaseSecret> refreshed;
};

struct IdentityCache : ClientContextState {
	mutex lock;
	unique_ptr<BaseSecret> fallback;
	case_insensitive_map_t<RefreshedSecret> explicit_secrets;
};

bool DefaultEnabled(ClientContext &context) {
	Value enabled;
	return !context.TryGetCurrentSetting(DEFAULT_SETTING, enabled) || enabled.IsNull() || enabled.GetValue<bool>();
}

static unique_ptr<BaseSecret> Refresh(ClientContext &context, const KeyValueSecret &secret) {
	auto input = TencentRefreshInput(secret);
	if (secret.GetProvider() == "federation") {
		return CreateTencentFederationSecret(context, input);
	}
	return CreateTencentSecret(context, input);
}

class DefaultIdentityStorage : public SecretStorage {
public:
	DefaultIdentityStorage() : SecretStorage(DEFAULT_STORAGE, 100) {
	}

	vector<SecretEntry> AllSecrets(optional_ptr<CatalogTransaction>) override {
		return {};
	}
	SecretMatch LookupSecret(const string &, const string &, optional_ptr<CatalogTransaction>) override {
		return {};
	}
	unique_ptr<SecretEntry> StoreSecret(unique_ptr<const BaseSecret>, OnCreateConflict,
	                                    optional_ptr<CatalogTransaction>) override {
		throw InvalidInputException("Tencent Cloud default storage is read-only");
	}
	void DropSecretByName(const decltype(CreateSecretInput().name) &, OnEntryNotFound,
	                      optional_ptr<CatalogTransaction>) override {
		throw InvalidInputException("Use tencentcloud_default_credentials to disable the default identity");
	}
	unique_ptr<SecretEntry> GetSecretByName(const string &name, optional_ptr<CatalogTransaction> txn) override {
		// An empty internal lookup key cannot collide with an explicit SQL secret.
		if (!name.empty() || !txn || !txn->context) {
			return nullptr;
		}
		auto &context = *txn->context;
		if (!Settings::Get<EnableExternalAccessSetting>(context) || !DefaultEnabled(context)) {
			return nullptr;
		}
		auto state = context.registered_state->GetOrCreate<IdentityCache>(CACHE_KEY);
		lock_guard<mutex> guard(state->lock);
		if (!state->fallback) {
			CreateSecretInput input;
			input.type = "tencentcloud";
			input.name = "__tencentcloud_default";
			input.provider = "credential_chain";
			input.options["refresh"] = Value("auto");
			state->fallback = CreateTencentSecret(context, input);
		} else if (Expired(static_cast<const KeyValueSecret &>(*state->fallback))) {
			state->fallback = Refresh(context, static_cast<const KeyValueSecret &>(*state->fallback));
		}
		auto entry = make_uniq<SecretEntry>(state->fallback->Clone());
		entry->storage_mode = GetName();
		entry->persist_type = SecretPersistType::TEMPORARY;
		return entry;
	}
};

static unique_ptr<SecretEntry> FindTencentCloudSecret(ClientContext &context, const string &name) {
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw PermissionException("Tencent Cloud API calls require external access");
	}
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto &manager = SecretManager::Get(context);
	if (!name.empty()) {
		auto entry = manager.GetSecretByName(transaction, name);
		if (!entry || !IsTencentCloudSecret(*entry->secret)) {
			throw InvalidInputException("Specify an existing TYPE tencentcloud secret");
		}
		return entry;
	}
	auto entries = manager.AllSecrets(transaction);
	unique_ptr<SecretEntry> selected;
	for (const auto &entry : entries) {
		if (!IsTencentCloudSecret(*entry.secret)) {
			continue;
		}
		if (selected) {
			throw InvalidInputException("Multiple Tencent Cloud identities: specify secret := '<name>'");
		}
		selected = make_uniq<SecretEntry>(entry);
	}
	if (selected) {
		return selected;
	}
	if (!DefaultEnabled(context)) {
		throw InvalidInputException("Default credentials are disabled; create an explicit Tencent Cloud secret");
	}
	return manager.GetSecretByName(transaction, "", DEFAULT_STORAGE);
}

// Refresh in memory without changing the lifetime or storage of an explicit secret.
unique_ptr<const BaseSecret> ResolveSecret(ClientContext &context, const string &name) {
	auto entry = FindTencentCloudSecret(context, name);
	auto &secret = static_cast<const KeyValueSecret &>(*entry->secret);
	if (entry->storage_mode == DEFAULT_STORAGE || !Expired(secret)) {
		return std::move(entry->secret);
	}
	auto state = context.registered_state->GetOrCreate<IdentityCache>(CACHE_KEY);
	lock_guard<mutex> guard(state->lock);
	const auto &secret_name = static_cast<const string &>(secret.GetName());
	auto &cached = state->explicit_secrets[secret_name];
	if (!cached.original || static_cast<const KeyValueSecret &>(*cached.original).secret_map != secret.secret_map ||
	    Expired(static_cast<const KeyValueSecret &>(*cached.refreshed))) {
		auto refreshed = Refresh(context, secret);
		cached.original = std::move(entry->secret);
		cached.refreshed = std::move(refreshed);
	}
	return cached.refreshed->Clone();
}
} // namespace

void RegisterTencentDefaultIdentity(ExtensionLoader &loader) {
	SecretManager::Get(loader.GetDatabaseInstance()).LoadSecretStorage(make_uniq<DefaultIdentityStorage>());
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption(DEFAULT_SETTING,
	                          "Resolve the default Tencent Cloud credential chain when no explicit identity is present",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
}

TencentCloudIdentity ResolveTencentCloudIdentity(ClientContext &context, const string &name, const string &region) {
	if (!region.empty()) {
		ValidateTencentDNSLabel(region, "region");
	}
	auto resolved_secret = ResolveSecret(context, name);
	auto &resolved = static_cast<const KeyValueSecret &>(*resolved_secret);
	TencentCloudIdentity result;
	result.credentials.id = GetSecretString(resolved, "key_id");
	result.credentials.key = GetSecretString(resolved, "secret");
	result.credentials.token = GetSecretString(resolved, "session_token");
	result.region = region.empty() ? GetSecretString(resolved, "region") : region;
	if (result.credentials.id.empty() || result.credentials.key.empty() || result.region.empty()) {
		throw InvalidInputException("Tencent Cloud identity requires credentials and region");
	}
	return result;
}
} // namespace duckdb
