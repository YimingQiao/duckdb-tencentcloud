#include "tencentcloud_extension.hpp"
#include "tencentcloud_identity.hpp"
#include "tencentcloud_credentials.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/planner/extension_callback.hpp"

namespace duckdb {

static void RegisterCOSAlias(DBConfig &config) {
	Value current;
	if (!config.TryGetCurrentSetting("s3_url_scheme_aliases", current) || current.IsNull()) {
		return;
	}
	auto aliases = ListValue::GetChildren(current);
	bool changed = false;
	for (const auto *scheme : {"cos", "cosn"}) {
		bool found = false;
		for (const auto &alias : aliases) {
			found |= alias.GetValue<string>() == scheme;
		}
		if (!found) {
			aliases.emplace_back(scheme);
			changed = true;
		}
	}
	if (changed) {
		config.SetOptionByName("s3_url_scheme_aliases", Value::LIST(LogicalType::VARCHAR, std::move(aliases)));
	}
}

class TencentcloudLoadCallback : public ExtensionCallback {
	void OnExtensionLoaded(DatabaseInstance &db, const string &name) override {
		if (name == "httpfs") {
			RegisterCOSAlias(DBConfig::GetConfig(db));
		}
	}
};

static void LoadTencentcloud(ExtensionLoader &loader) {
	RegisterTencentSecret(loader);
#ifndef __EMSCRIPTEN__
	RegisterTencentDefaultIdentity(loader);
	RegisterDiscovery(loader);
#endif
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	ExtensionCallback::Register(config, make_shared_ptr<TencentcloudLoadCallback>());
	RegisterCOSAlias(config);
}

void TencentcloudExtension::Load(ExtensionLoader &loader) {
	LoadTencentcloud(loader);
}

std::string TencentcloudExtension::Name() {
	return "tencentcloud";
}

} // namespace duckdb

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(tencentcloud, loader) {
	duckdb::LoadTencentcloud(loader);
}
}
