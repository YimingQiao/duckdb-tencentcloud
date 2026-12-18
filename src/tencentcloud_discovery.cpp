#include "tencentcloud_identity.hpp"
#include "cos_buckets.hpp"
#include "tencentcloud_api.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/client_context.hpp"
#include "tccatalog_metadata_cache.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "yyjson.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/string_util.hpp"
#include <atomic>
#include <cstdlib>
#include <ctime>
#include <chrono>
#include <exception>
#include <thread>
#include <future>
#ifdef TENCENTCLOUD_TYPED_KWARGS
#include "duckdb/logging/logger.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/http/http_transport_manager.hpp"
#include "duckdb/main/http/http_util.hpp"
#endif

namespace duckdb {
using namespace duckdb_yyjson;

namespace {
using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

string JsonString(yyjson_val *object, const char *key) {
	auto field = yyjson_obj_get(object, key);
	return yyjson_is_str(field) ? yyjson_get_str(field) : "";
}

Value StringColumn(yyjson_val *object, const char *key) {
	auto field = yyjson_obj_get(object, key);
	return yyjson_is_str(field) ? Value(yyjson_get_str(field)) : Value();
}

Value RawResponse(yyjson_val *value) {
	size_t length = 0;
	std::unique_ptr<char, decltype(&std::free)> json(yyjson_val_write(value, 0, &length), std::free);
	if (!json) throw IOException("Could not encode Tencent Cloud metadata response");
	return Value(string(json.get(), length));
}

constexpr const char *API_RETRIES_SETTING = "tencentcloud_api_max_retries";
constexpr const char *INTERNAL_ENDPOINT_SETTING = "tencentcloud_use_internal_endpoint";

struct DiscoveryClient {
	string service;
	string version;
	string endpoint;
	string region;
	TencentCredentials credentials;
};

DiscoveryClient MakeClient(const char *service, const char *version, const TencentCloudIdentity &identity,
                                     bool internal_endpoint) {
	auto endpoint = string(service) + (internal_endpoint ? ".internal.tencentcloudapi.com" : ".tencentcloudapi.com");
	return {service, version, endpoint, identity.region, identity.credentials};
}

constexpr idx_t TABLE_INFO_PARALLELISM = 16;

idx_t DiscoveryParallelism(ClientContext &context, const char *setting) {
	Value value;
	auto parallelism = TABLE_INFO_PARALLELISM;
	if (context.TryGetCurrentSetting(setting, value) && !value.IsNull()) parallelism = value.GetValue<uint64_t>();
	if (parallelism < 1 || parallelism > TABLE_INFO_PARALLELISM) {
		throw InvalidInputException("%s must be between 1 and %d", setting, TABLE_INFO_PARALLELISM);
	}
	return parallelism;
}

void PrepareConcurrentDiscovery(ClientContext &context) {
#ifdef TENCENTCLOUD_HTTP_TRANSPORT
	Value setting;
	if (!context.TryGetCurrentSetting("tencentcloud_network_calls_via_duckdb", setting) ||
	    setting.IsNull() || setting.GetValue<bool>()) {
		ExtensionHelper::AutoLoadExtension(context, "httpfs");
	}
#endif
}

// Each worker takes the next index as soon as its request finishes. All
// workers join before we return rows or propagate the first error in input order.
template <class T, class Fetch>
vector<T> FetchConcurrent(idx_t count, idx_t concurrency, Fetch fetch) {
	vector<T> results(count);
	const auto workers = MinValue<idx_t>(count, concurrency);
	if (workers <= 1) {
		for (idx_t i = 0; i < count; ++i) results[i] = fetch(i);
		return results;
	}
	std::atomic<idx_t> next {0};
	vector<std::exception_ptr> errors(count);
	auto run = [&] {
		while (true) {
			auto i = next.fetch_add(1);
			if (i >= count) return;
			try {
				results[i] = fetch(i);
			} catch (...) {
				next.store(count); // Stop issuing work, but let in-flight calls finish.
				errors[i] = std::current_exception();
				return;
			}
		}
	};
	vector<std::future<void>> futures;
	futures.reserve(workers - 1);
	for (idx_t i = 1; i < workers; ++i) {
		futures.push_back(std::async(std::launch::async, run));
	}
	run();
	for (auto &future : futures) future.get();
	for (auto &error : errors) {
		if (error) std::rethrow_exception(error);
	}
	return results;
}

#ifdef TENCENTCLOUD_TYPED_KWARGS
LogicalType TencentAPIType() {
	return LogicalType::STRUCT({{"operation", LogicalType::VARCHAR}, {"request_id", LogicalType::VARCHAR},
	                            {"error_code", LogicalType::VARCHAR}, {"duration_ms", LogicalType::DOUBLE},
	                            {"success", LogicalType::BOOLEAN}, {"attempt", LogicalType::UBIGINT},
	                            {"will_retry", LogicalType::BOOLEAN}, {"retry_delay_ms", LogicalType::UBIGINT}});
}

void LogAPI(ClientContext &context, const string &action, const string &request, const string &error,
            std::chrono::steady_clock::time_point start, idx_t attempt, idx_t retry_delay) {
	auto &logger = Logger::Get(context);
	if (!logger.ShouldLog("TencentCloudAPI", LogLevel::LOG_INFO)) return;
	auto duration = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	logger.WriteLog("TencentCloudAPI", LogLevel::LOG_INFO,
	    Value::STRUCT({{"operation", Value(action)}, {"request_id", request.empty() ? Value(LogicalType::VARCHAR) : Value(request)},
	                   {"error_code", error.empty() ? Value(LogicalType::VARCHAR) : Value(error)},
	                   {"duration_ms", Value::DOUBLE(duration)}, {"success", Value::BOOLEAN(error.empty())},
	                   {"attempt", Value::UBIGINT(attempt)}, {"will_retry", Value::BOOLEAN(retry_delay != 0)},
	                   {"retry_delay_ms", Value::UBIGINT(retry_delay)}}).ToString());
}
#endif

struct APIAttempt {
	string transport_error;
	string message;
	string body;
};

#ifdef TENCENTCLOUD_HTTP_TRANSPORT
APIAttempt DuckDBRequest(ClientContext &context, const DiscoveryClient &client, const TencentAPIRequest &signed_request) {
	ExtensionHelper::AutoLoadExtension(context, "httpfs");
	HTTPHeaders headers(DatabaseInstance::GetDatabase(context));
	for (auto &header : signed_request.headers) {
		auto split = header.find(": ");
		headers.Insert(header.substr(0, split), header.substr(split + 2));
	}
	auto &payload = signed_request.body;
	auto url = "https://" + client.endpoint + "/";
	auto session = DBConfig::GetConfig(context).GetHTTPTransportManager().CreateSession(context, url);
	auto &params = session.Parameters();
	params.RequireServerCertificateVerification();
	params.follow_location = false; // Never forward signed credentials to another host.
	params.extra_headers.clear(); // Preserve the signed header set.
	params.retries = 0; // The read-only API layer owns retry policy/diagnostics.
	PostRequestInfo request(url, headers, params, const_data_ptr_cast(payload.data()), payload.size());
	request.try_request = true;
	auto response = session.Request(request);
	if (!response || response->HasRequestError()) return {"NetworkError", "", ""};
	auto status = static_cast<uint16_t>(response->status);
	auto body = std::move(request.buffer_out);
	if (status == 200) return {"", "", std::move(body)};
	return {"ServiceNetworkError", "status=" + std::to_string(status) + ", ", std::move(body)};
}
#endif

APIAttempt RequestOnce(ClientContext &context, DiscoveryClient &client, const char *action, const string &payload) {
	auto request = SignTencentRequest(client.credentials, client.region, client.endpoint, client.service,
	                                  client.version, action, payload, std::time(nullptr));
#ifdef TENCENTCLOUD_HTTP_TRANSPORT
	Value via_duckdb;
	if (!context.TryGetCurrentSetting("tencentcloud_network_calls_via_duckdb", via_duckdb) ||
	    via_duckdb.IsNull() || via_duckdb.GetValue<bool>()) {
		return DuckDBRequest(context, client, request);
	}
#endif
	auto response = SendTencentRequest(client.endpoint, request, 64 * 1024 * 1024);
	if (!response.status) return {"NetworkError", "", ""};
	if (response.status == 200) return {"", "", std::move(response.body)};
	return {"ServiceNetworkError", "status=" + std::to_string(response.status) + ", ", std::move(response.body)};
}

// Retry only transient failures of read-only operations.
bool RetryableAPIError(const string &code, const string &message) {
	if (code == "NetworkError" || code == "InternalError" ||
	    StringUtil::StartsWith(code, "InternalError.") || code == "RequestLimitExceeded" ||
	    StringUtil::StartsWith(code, "RequestLimitExceeded.") || code == "RequestTimeout") {
		return true;
	}
	// Non-200 responses include the HTTP status. Do not retry arbitrary 4xx
	// responses or override an explicit service error code.
	return code == "ServiceNetworkError" &&
	       (StringUtil::StartsWith(message, "status=429,") ||
	        StringUtil::StartsWith(message, "status=500,") ||
	        StringUtil::StartsWith(message, "status=502,") ||
	        StringUtil::StartsWith(message, "status=503,") ||
	        StringUtil::StartsWith(message, "status=504,"));
}

JsonDocument CallAPI(ClientContext &context, DiscoveryClient &client, const char *action, const string &payload,
                     bool allow_volume_fallback = false) {
	Value setting;
	idx_t max_retries = 2;
	if (context.TryGetCurrentSetting(API_RETRIES_SETTING, setting)) {
		max_retries = setting.GetValue<uint64_t>();
	}
	if (max_retries > 5) throw InvalidInputException("%s cannot exceed 5", API_RETRIES_SETTING);
	for (idx_t attempt = 1;; ++attempt) {
		if (context.IsInterrupted()) throw InterruptException();
#ifdef TENCENTCLOUD_TYPED_KWARGS
		auto start_time = std::chrono::steady_clock::now();
#endif
		auto result = RequestOnce(context, client, action, payload);
		auto &transport_error = result.transport_error;
		auto &message = result.message;
		auto &body = result.body;
		JsonDocument document(yyjson_read(body.data(), body.size(), 0), yyjson_doc_free);
		auto response = yyjson_obj_get(yyjson_doc_get_root(document.get()), "Response");
		auto error = yyjson_obj_get(response, "Error");
		auto request = JsonString(response, "RequestId");
		if (!error && transport_error.empty() && yyjson_is_obj(response)) {
#ifdef TENCENTCLOUD_TYPED_KWARGS
			LogAPI(context, action, request, "", start_time, attempt, 0);
#endif
			return document;
		}
		auto code = JsonString(error, "Code");
		if (code.empty()) code = transport_error.empty() ? "InvalidResponse" : transport_error;
		idx_t delay = attempt <= max_retries && RetryableAPIError(code, message) && !context.IsInterrupted()
		                  ? ((code == "RequestLimitExceeded" ? 1000ULL : 100ULL) << (attempt - 1)) : 0;
#ifdef TENCENTCLOUD_TYPED_KWARGS
		LogAPI(context, action, request, code, start_time, attempt, delay);
#endif
		if (allow_volume_fallback && code == "FailedOperation.MetalakeUnsupportedOperationError") {
			return JsonDocument(nullptr, yyjson_doc_free);
		}
		if (!delay) {
			throw IOException("Tencent Cloud %s failed (%s, RequestId: %s)", action, code,
			                  request.empty() ? "unavailable" : request);
		}
		for (idx_t waited = 0; waited < delay; waited += 50) {
			if (context.IsInterrupted()) throw InterruptException();
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
	}
}

vector<vector<Value>> GetIdentity(ClientContext &context, const TencentCloudIdentity &identity, bool internal_endpoint) {
	auto client = MakeClient("sts", "2018-08-13", identity, internal_endpoint);
	auto doc = CallAPI(context, client, "GetCallerIdentity", "{}");
	auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
	auto account = StringColumn(response, "AccountId");
	if (account.IsNull()) {
		throw IOException("Invalid GetCallerIdentity response (RequestId: %s)", JsonString(response, "RequestId"));
	}
	return {{std::move(account), StringColumn(response, "UserId"), StringColumn(response, "PrincipalId"),
	         StringColumn(response, "Arn"), StringColumn(response, "Type"), StringColumn(response, "RequestId")}};
}

string CatalogPayload(const string &catalog, const string &schema, const string &name,
                      const char *field = "TableName") {
	std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(yyjson_mut_doc_new(nullptr),
	                                                                    yyjson_mut_doc_free);
	auto object = doc ? yyjson_mut_obj(doc.get()) : nullptr;
	if (!object || !yyjson_mut_obj_add_str(doc.get(), object, "CatalogName", catalog.c_str()) ||
	    (!schema.empty() && !yyjson_mut_obj_add_str(doc.get(), object, "SchemaName", schema.c_str())) ||
	    (!name.empty() && !yyjson_mut_obj_add_str(doc.get(), object, field, name.c_str()))) {
		throw IOException("Could not construct TCLake catalog request");
	}
	yyjson_mut_doc_set_root(doc.get(), object);
	std::unique_ptr<char, decltype(&std::free)> payload(yyjson_mut_write(doc.get(), 0, nullptr), std::free);
	if (!payload) {
		throw IOException("Could not encode TCLake catalog request");
	}
	return payload.get();
}

vector<string> ListNames(ClientContext &context, DiscoveryClient &client, const char *action, const char *field,
                         const string &payload) {
	auto doc = CallAPI(context, client, action, payload, string(action) == "DescribeTableNames");
	if (!doc) return ListNames(context, client, "DescribeVolumeNames", "VolumeNames", payload);
	auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
	auto entries = yyjson_obj_get(response, field);
	if (!yyjson_is_arr(entries) && !yyjson_is_null(entries)) {
		throw IOException("Invalid %s response (RequestId: %s)", action, JsonString(response, "RequestId"));
	}
	vector<string> names;
	unordered_set<string> seen;
	for (idx_t i = 0; i < yyjson_arr_size(entries); ++i) {
		auto name = JsonString(yyjson_arr_get(entries, i), "Name");
		if (name.empty() || !seen.insert(name).second) {
			throw IOException("Invalid or repeated name in %s (RequestId: %s)", action, JsonString(response, "RequestId"));
		}
		names.push_back(std::move(name));
	}
	return names;
}

vector<string> ListCatalogNames(ClientContext &context, DiscoveryClient &client, const string &catalog, const string &schema) {
	return ListNames(context, client, schema.empty() ? "DescribeSchemaNames" : "DescribeTableNames",
	                 schema.empty() ? "SchemaNames" : "TableNames", CatalogPayload(catalog, schema, ""));
}

Value AuditTimestamp(yyjson_val *object, const char *field) {
	auto ms = yyjson_obj_get(yyjson_obj_get(object, "Audit"), field);
	if (!yyjson_is_int(ms)) return Value(LogicalType::TIMESTAMP_TZ);
	return Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::FromEpochMs(yyjson_get_sint(ms)).value));
}

LogicalType CatalogColumnType() {
	return LogicalType::STRUCT({{"name", LogicalType::VARCHAR},
	                            {"type", LogicalType::VARCHAR},
	                            {"type_text", LogicalType::VARCHAR},
	                            {"comment", LogicalType::VARCHAR},
	                            {"nullable", LogicalType::BOOLEAN},
	                            {"is_primary_key", LogicalType::BOOLEAN}});
}

Value BooleanColumn(yyjson_val *object, const char *key) {
	auto field = yyjson_obj_get(object, key);
	return yyjson_is_bool(field) ? Value::BOOLEAN(yyjson_get_bool(field)) : Value(LogicalType::BOOLEAN);
}

JsonDocument TableResponse(ClientContext &context, DiscoveryClient &client, const string &catalog,
                           const string &schema, const string &name) {
	auto doc = CallAPI(context, client, "DescribeTableInfo", CatalogPayload(catalog, schema, name), true);
	if (doc) return doc;
	return CallAPI(context, client, "DescribeVolume", CatalogPayload(catalog, schema, name, "VolumeName"));
}

vector<Value> GetTableInfo(ClientContext &context, DiscoveryClient &client, const string &catalog,
                                   const string &schema, const string &name, const string &region) {
	auto doc = TableResponse(context, client, catalog, schema, name);
	auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
	auto volume = yyjson_obj_get(response, "Volume");
	auto table = volume ? volume : yyjson_obj_get(response, "Table");
	auto columns = yyjson_obj_get(table, "Columns");
	auto properties = yyjson_obj_get(table, "Properties");
	auto request_id = JsonString(response, "RequestId");
	if (!yyjson_is_obj(table) || JsonString(table, "Name").empty() || (volume && JsonString(table, "Name") != name) ||
	    (columns && !yyjson_is_arr(columns) && !yyjson_is_null(columns)) ||
	    (properties && !yyjson_is_arr(properties) && !yyjson_is_null(properties))) {
		throw IOException("Invalid DescribeTableInfo response (RequestId: %s)", request_id);
	}
	auto column_type = CatalogColumnType();
	vector<Value> column_values;
	for (idx_t i = 0; i < yyjson_arr_size(columns); ++i) {
		auto column = yyjson_arr_get(columns, i);
		auto column_name = StringColumn(column, "Name");
		if (column_name.IsNull()) {
			throw IOException("Invalid column in DescribeTableInfo response (RequestId: %s)", request_id);
		}
		column_values.push_back(
		    Value::STRUCT(column_type, {std::move(column_name), StringColumn(column, "Type"),
		                                StringColumn(column, "TypeText"), StringColumn(column, "Comment"),
		                                BooleanColumn(column, "Nullable"), BooleanColumn(column, "IsPrimaryKey")}));
	}
	auto location = StringColumn(table, "StorageLocation");
	vector<Value> keys, values;
	unordered_set<string> seen;
	auto add = [&](const string &key, Value value) {
		if (!key.empty() && seen.insert(key).second) {
			keys.emplace_back(key);
			values.push_back(std::move(value));
		}
	};
	for (idx_t i = 0; i < yyjson_arr_size(properties); ++i) {
		auto property = yyjson_arr_get(properties, i);
		auto key = JsonString(property, "Key");
		auto value = StringColumn(property, "Value");
		if (!volume && key == "location" && location.IsNull()) location = value;
		add(key, std::move(value));
	}
	auto type = StringColumn(table, "TableType");
	if (volume) {
		type = StringColumn(volume, "Type");
		if (JsonString(volume, "Type") == "managed") type = Value("Managed");
		if (JsonString(volume, "Type") == "external") type = Value("External");
		auto path = JsonString(volume, "StorageLocation");
		if (!path.empty() && path.back() != '/') location = Value(path + "/");
	} else {
		if (yyjson_is_str(yyjson_obj_get(table, "FormatType"))) add("format_type", StringColumn(table, "FormatType"));
		if (yyjson_is_str(yyjson_obj_get(table, "TableMode"))) add("table_mode", StringColumn(table, "TableMode"));
	}
	auto audit = yyjson_obj_get(table, "Audit");
	return {Value(catalog), Value(schema), StringColumn(table, "Name"), Value(region), std::move(type),
	         volume ? Value("Volume") : StringColumn(table, "TableFormat"), std::move(location), StringColumn(table, "Comment"),
	         volume ? Value(LogicalType::LIST(column_type)) : Value::LIST(column_type, std::move(column_values)),
	         Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values)),
	         StringColumn(audit, "Creator"), AuditTimestamp(table, "CreatedAt"),
	         StringColumn(audit, "LastModifier"), AuditTimestamp(table, "LastModifiedAt")};
}

enum class Discovery { IDENTITY, BUCKETS, LS, DU, CATALOGS, SCHEMAS, TABLES, CATALOG_INFO, SCHEMA_INFO, TABLE_INFO,
                       TABLE_INFOS, TABLE_RESPONSE, SCHEMA_RESPONSE };

struct DiscoveryBindData : TableFunctionData {
	string path;
	bool recursive = false;
	string secret;
	string region;
	vector<string> regions;
	string catalog;
	string schema;
	string table;
	vector<string> tables;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<DiscoveryBindData>(*this);
	}

	bool Equals(const FunctionData &other) const override {
		auto &data = other.Cast<DiscoveryBindData>();
		return path == data.path && recursive == data.recursive && secret == data.secret && region == data.region && catalog == data.catalog && schema == data.schema &&
		       table == data.table && tables == data.tables && regions == data.regions;
	}
};

string ReadName(const Value &value, const char *parameter) {
	if (value.IsNull() || StringValue::Get(value).empty() || StringValue::Get(value).find('\0') != string::npos) {
		throw InvalidInputException("%s must be a non-empty name", parameter);
	}
	return StringValue::Get(value);
}

struct DiscoveryState : GlobalTableFunctionState {
	unique_ptr<COSDirectory> directory;
	vector<vector<Value>> rows;
	idx_t offset = 0;
};

string ReadOption(const TableFunctionBindInput &input, const char *key) {
	auto it = input.named_parameters.find(key);
	if (it == input.named_parameters.end()) {
		return {};
	}
	if (it->second.IsNull() || StringValue::Get(it->second).empty()) {
		throw InvalidInputException("%s must be a non-empty string", key);
	}
	return StringValue::Get(it->second);
}

void BindCatalogRegions(DiscoveryBindData &data, const vector<Value> &inputs) {
	if (inputs.empty()) {
		if (data.region.empty()) {
			// TCLake public API regions: https://cloud.tencent.com/document/api/1784/115901
			data.regions = {"ap-bangkok", "ap-beijing", "ap-chongqing", "ap-guangzhou", "ap-hongkong",
			                "ap-jakarta", "ap-nanjing", "ap-seoul", "ap-shanghai", "ap-singapore",
			                "ap-tokyo", "eu-frankfurt", "na-ashburn"};
		}
		return;
	}
	if (!data.region.empty()) throw InvalidInputException("Specify the region only once");
	auto &arg = inputs[0];
	if (arg.IsNull()) throw InvalidInputException("The region or region list must not be NULL");
	if (arg.type().id() != LogicalTypeId::LIST) {
		data.region = ReadName(arg, "region");
		return;
	}
	for (const auto &item : ListValue::GetChildren(arg)) {
		if (!item.IsNull() && !StringValue::Get(item).empty()) {
			data.regions.push_back(ValidateTencentDNSLabel(StringValue::Get(item), "region"));
		}
	}
	if (data.regions.empty()) throw InvalidInputException("The region list must not be empty");
}

using ColumnNames = vector<decltype(CreateSecretInput().name)>;

template <Discovery kind>
unique_ptr<FunctionData> BindDiscovery(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       ColumnNames &names) {
	auto data = make_uniq<DiscoveryBindData>();
	data->secret = ReadOption(input, "secret");
	data->region = ReadOption(input, "region");
	if (kind == Discovery::LS || kind == Discovery::DU) {
		data->path = ReadName(input.inputs[0], "path");
		auto recursive = input.named_parameters.find("recursive");
		if (recursive != input.named_parameters.end()) data->recursive = recursive->second.GetValue<bool>();
	} else if (kind == Discovery::CATALOGS) {
		BindCatalogRegions(*data, input.inputs);
	} else if (!input.inputs.empty()) {
		data->catalog = ReadName(input.inputs[0], "catalog");
	}
	const bool batch = kind == Discovery::TABLE_INFOS;
	const bool table = kind == Discovery::TABLE_INFO || kind == Discovery::TABLE_RESPONSE;
	const bool schema = kind == Discovery::SCHEMA_INFO || kind == Discovery::SCHEMA_RESPONSE;
	const bool qualified_tables = kind == Discovery::TABLES && data->catalog.find('.') != string::npos;
	if ((input.inputs.size() == 1 && (table || schema || qualified_tables)) ||
	    (input.inputs.size() == 2 && batch)) {
		auto parts = QualifiedName::ParseComponents(data->catalog);
		auto expected = table ? 3U : 2U;
		if (data->catalog.back() == '.' ||
		    (parts.size() != expected && !(kind == Discovery::TABLES && parts.size() == 1))) {
			throw InvalidInputException("Expected %s", table ? "catalog.schema.table" : "catalog.schema");
		}
		for (auto &part : parts) {
			if (part.empty()) throw InvalidInputException("Empty component in TCLake name");
		}
		data->catalog = static_cast<const string &>(parts[0]);
		if (parts.size() > 1) data->schema = static_cast<const string &>(parts[1]);
		if (table) data->table = static_cast<const string &>(parts[2]);
	} else if (input.inputs.size() > 1) {
		data->schema = ReadName(input.inputs[1], "schema");
		if (table) data->table = ReadName(input.inputs[2], "table");
	}
	if (batch) {
		auto &names_arg = input.inputs.back();
		if (names_arg.IsNull()) throw InvalidInputException("tables must be a list of table names");
		unordered_set<string> seen;
		for (auto &value : ListValue::GetChildren(names_arg)) {
			auto name = ReadName(value, "table");
			if (!seen.insert(name).second) throw InvalidInputException("Repeated table name: %s", name);
			data->tables.push_back(std::move(name));
		}
		if (data->tables.size() > 100) throw InvalidInputException("At most 100 tables per metadata batch");
	}
	switch (kind) {
	case Discovery::IDENTITY:
		names = {"account_id", "user_id", "principal_id", "arn", "type", "request_id"};
		break;
	case Discovery::LS:
		names = {"name", "path", "type", "size", "last_modified"};
		types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::UBIGINT,
		         LogicalType::TIMESTAMP_TZ};
		return std::move(data);
	case Discovery::DU:
		names = {"directory", "file_count", "total_size"};
		types = {LogicalType::VARCHAR, LogicalType::UBIGINT, LogicalType::UBIGINT};
		return std::move(data);
	case Discovery::BUCKETS:
		names = {"name", "region", "created_at"};
		break;
	case Discovery::CATALOGS:
		names = {"region", "catalog_name", "error"};
		break;
	case Discovery::CATALOG_INFO:
		names = {"catalog_name", "region", "catalog_id", "catalog_type", "comment", "status"};
		break;
	case Discovery::SCHEMA_INFO:
		names = {"catalog_name", "schema_name", "region", "location"};
		break;
	case Discovery::SCHEMAS:
		names = {"catalog_name", "schema_name", "region"};
		break;
	case Discovery::TABLES:
		names = {"catalog_name", "schema_name", "table_name", "region"};
		break;
	case Discovery::SCHEMA_RESPONSE:
		names = {"catalog_name", "schema_name", "location", "request_id", "response"};
		break;
	case Discovery::TABLE_RESPONSE:
		names = {"catalog_name", "schema_name", "table_name", "request_id", "response"};
		break;
	case Discovery::TABLE_INFOS:
	case Discovery::TABLE_INFO:
		names = {"catalog_name", "schema_name", "table_name", "region", "table_type", "table_format", "location",
		         "comment", "columns", "properties", "created_by", "created_at", "updated_by", "updated_at"};
		types.assign(names.size(), LogicalType::VARCHAR);
		types[8] = LogicalType::LIST(CatalogColumnType());
		types[9] = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
		types[11] = types[13] = LogicalType::TIMESTAMP_TZ;
		return std::move(data);
	}
	const bool detail = kind == Discovery::CATALOG_INFO || kind == Discovery::SCHEMA_INFO;
	types.assign(names.size(), LogicalType::VARCHAR);
	if (detail) {
		names.emplace_back("created_at");
		names.emplace_back("updated_at");
		names.emplace_back("request_id");
		types.emplace_back(LogicalType::TIMESTAMP_TZ);
		types.emplace_back(LogicalType::TIMESTAMP_TZ);
		types.emplace_back(LogicalType::VARCHAR);
	}
	if (kind == Discovery::BUCKETS) {
		types.back() = LogicalType::TIMESTAMP_TZ;
	} else if (kind == Discovery::CATALOG_INFO) {
		types[5] = LogicalType::BIGINT;
	}
	return std::move(data);
}

vector<vector<Value>> ListCatalogs(ClientContext &context, const TencentCloudIdentity &identity,
                                  const vector<string> &regions, bool internal_endpoint) {
	auto fetch = [&](const string &region) {
		auto client = MakeClient("tccatalog", "2024-10-24", identity, internal_endpoint);
		client.region = region;
		vector<vector<Value>> rows;
		for (const auto &name : ListNames(context, client, "DescribeCatalogNames", "CatalogNames", "{}")) {
			rows.push_back({Value(region), Value(name), Value()});
		}
		return rows;
	};
	// A single region fails the query. A list keeps the successful regions.
	if (regions.empty()) return fetch(identity.region);
	PrepareConcurrentDiscovery(context);
	auto batches = FetchConcurrent<vector<vector<Value>>>(regions.size(), 4, [&](idx_t i) {
		try {
			return fetch(regions[i]);
		} catch (const IOException &ex) {
			return vector<vector<Value>> {{Value(regions[i]), Value(), Value(ErrorData(ex).RawMessage())}};
		}
	});
	vector<vector<Value>> rows;
	for (auto &batch : batches) for (auto &row : batch) rows.push_back(std::move(row));
	return rows;
}

vector<vector<Value>> TableMetadata(ClientContext &context, const DiscoveryClient &client,
                                    const DiscoveryBindData &data, const vector<string> &names) {
	shared_ptr<TCCatalogMetadataCache> cache;
	vector<TCCatalogMetadataCache::Key> keys;
	vector<vector<Value>> rows(names.size());
	vector<idx_t> missing;
	string scope;
	Value setting;
	if (context.TryGetCurrentSetting("tclake_metadata_cache_scope", setting) && !setting.IsNull()) {
		scope = StringUtil::Lower(setting.ToString());
		if (scope == "transaction") {
			scope += std::to_string(MetaTransaction::Get(context).global_transaction_id);
		} else if (scope != "connection") {
			throw InvalidInputException("tclake_metadata_cache_scope must be transaction or connection");
		}
		cache = context.registered_state->GetOrCreate<TCCatalogMetadataCache>("tencentcloud.table_metadata");
		auto &creds = client.credentials;
		auto identity = Value(creds.id + "#" + creds.key + "#" + creds.token).Hash();
		for (auto &name : names) {
			keys.emplace_back(identity, data.secret, client.endpoint, client.region, data.catalog, data.schema, name);
		}
		cache->Lookup(scope, keys, rows);
	}
	for (idx_t i = 0; i < names.size(); ++i) {
		if (rows[i].empty()) missing.push_back(i);
	}
	if (missing.empty()) return rows;
	if (missing.size() > 1) PrepareConcurrentDiscovery(context);
	auto concurrency = DiscoveryParallelism(context, "tencentcloud_table_info_parallelism");
	auto fetched = FetchConcurrent<vector<Value>>(missing.size(), concurrency, [&](idx_t index) {
		auto worker = client;
		return GetTableInfo(context, worker, data.catalog, data.schema, names[missing[index]], client.region);
	});
	for (idx_t i = 0; i < missing.size(); ++i) rows[missing[i]] = std::move(fetched[i]);
	// Publish only complete, successful batches. Never hold the cache lock during I/O.
	if (cache) cache->Publish(scope, keys, missing, rows);
	return rows;
}

vector<vector<Value>> BrowseCatalog(ClientContext &context, Discovery kind, const TencentCloudIdentity &identity,
                                    const DiscoveryBindData &data, bool internal_endpoint) {
	auto client = MakeClient("tccatalog", "2024-10-24", identity, internal_endpoint);
	if (kind == Discovery::CATALOG_INFO) {
		auto doc = CallAPI(context, client, "DescribeCatalog", CatalogPayload(data.catalog, "", ""));
		auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
		auto item = yyjson_obj_get(response, "Catalog");
		if (JsonString(item, "Name") != data.catalog) {
			throw IOException("Invalid DescribeCatalog response (RequestId: %s)", JsonString(response, "RequestId"));
		}
		auto status = yyjson_obj_get(item, "Status");
		return {{Value(data.catalog), Value(identity.region), StringColumn(item, "Id"), StringColumn(item, "Type"),
		         StringColumn(item, "Comment"),
		         yyjson_is_int(status) ? Value::BIGINT(yyjson_get_sint(status)) : Value(LogicalType::BIGINT),
		         AuditTimestamp(item, "CreatedAt"), AuditTimestamp(item, "LastModifiedAt"),
		         StringColumn(response, "RequestId")}};
	}
	if (kind == Discovery::SCHEMA_INFO || kind == Discovery::SCHEMA_RESPONSE) {
		auto doc = CallAPI(context, client, "DescribeSchema", CatalogPayload(data.catalog, data.schema, ""));
		auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
		auto schema = yyjson_obj_get(response, "Schema");
		if (JsonString(schema, "Name") != data.schema) throw IOException("Invalid DescribeSchema response");
		auto properties = yyjson_obj_get(schema, "Properties");
		auto location = StringColumn(schema, "Location");
		for (idx_t i = 0; i < yyjson_arr_size(properties); ++i) {
			auto property = yyjson_arr_get(properties, i);
			if (JsonString(property, "Key") == "location") location = StringColumn(property, "Value");
		}
		if (kind == Discovery::SCHEMA_INFO) {
			return {{Value(data.catalog), Value(data.schema), Value(identity.region), std::move(location),
			         AuditTimestamp(schema, "CreatedAt"), AuditTimestamp(schema, "LastModifiedAt"),
			         StringColumn(response, "RequestId")}};
		}
		return {{Value(data.catalog), Value(data.schema), std::move(location),
		         StringColumn(response, "RequestId"), RawResponse(response)}};
	}
	if (kind == Discovery::TABLE_INFOS) return TableMetadata(context, client, data, data.tables);
	if (kind == Discovery::TABLE_INFO) return TableMetadata(context, client, data, {data.table});
	if (kind == Discovery::TABLE_RESPONSE) {
		auto doc = TableResponse(context, client, data.catalog, data.schema, data.table);
		auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
		return {{Value(data.catalog), Value(data.schema), Value(data.table),
		         StringColumn(response, "RequestId"), RawResponse(response)}};
	}
	auto schemas = data.schema.empty() ? ListCatalogNames(context, client, data.catalog, "") : vector<string> {data.schema};
	vector<vector<Value>> rows;
	for (const auto &schema : schemas) {
		if (kind == Discovery::SCHEMAS) {
			rows.push_back({Value(data.catalog), Value(schema), Value(identity.region)});
			continue;
		}
		for (const auto &table : ListCatalogNames(context, client, data.catalog, schema)) {
			rows.push_back({Value(data.catalog), Value(schema), Value(table), Value(identity.region)});
		}
	}
	return rows;
}

bool InternalEndpoint(ClientContext &context) {
	Value setting;
	return context.TryGetCurrentSetting(INTERNAL_ENDPOINT_SETTING, setting) && !setting.IsNull() && setting.GetValue<bool>();
}

TencentCloudIdentity DirectoryIdentity(ClientContext &context, const DiscoveryBindData &data, const string &path) {
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw PermissionException("COS listing requires external access");
	}
	auto &manager = SecretManager::Get(context);
	auto txn = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = data.secret.empty() ? std::move(manager.LookupSecret(txn, path, "s3").secret_entry)
	                                 : manager.GetSecretByName(txn, data.secret);
	if (!entry || entry->secret->GetType() == "tencentcloud") {
		return ResolveTencentCloudIdentity(context, data.secret, data.region);
	}
	auto secret = dynamic_cast<const KeyValueSecret *>(entry->secret.get());
	if (!secret || secret->GetType() != "s3" || secret->MatchScore(path) < 0) {
		throw InvalidInputException("Expected a Tencent Cloud identity or a COS secret covering this directory");
	}
	auto get = [&](const char *key) {
		auto value = secret->TryGetValue(key);
		return value.IsNull() ? string() : value.ToString();
	};
	auto region = ValidateTencentDNSLabel(get("region"), "region");
	if (get("endpoint") != "cos." + region + ".myqcloud.com" || (!data.region.empty() && data.region != region)) {
		throw InvalidInputException("Expected a COS secret for the requested region");
	}
	// COS listing signs requests directly, outside httpfs's refresh path.
	unique_ptr<BaseSecret> refreshed;
	auto expiry = secret->TryGetValue("expiration_epoch_ms");
	if (!expiry.IsNull() && expiry.GetValue<int64_t>() <= (int64_t(std::time(nullptr)) + 60) * 1000) {
		auto input = TencentRefreshInput(*secret);
		// Only the provider that issued this scoped secret can renew it.
#ifdef TENCENTCLOUD_TYPED_KWARGS
		for (auto &provider : manager.AllSecretFunctions()) {
			if (provider.secret_type == input.type && provider.provider == input.provider) {
				refreshed = provider.function(context, input);
				break;
			}
		}
#else
		// DuckDB 1.5 does not expose the provider registry.
		if (input.type == "s3" && input.provider == "tencentcloud") refreshed = CreateTencentSecret(context, input);
#endif
		if (!refreshed) throw InvalidInputException("Load the COS credential provider to refresh this secret");
		secret = dynamic_cast<const KeyValueSecret *>(refreshed.get());
		if (!secret || secret->GetType() != "s3" || secret->GetScope() != input.scope ||
		    secret->MatchScore(path) < 0 || get("region") != region || get("endpoint") != "cos." + region + ".myqcloud.com") {
			throw InvalidInputException("Refreshed COS credentials do not match this directory");
		}
	}
	TencentCloudIdentity identity;
	identity.credentials.id = get("key_id");
	identity.credentials.key = get("secret");
	identity.credentials.token = get("session_token");
	identity.region = region;
	return identity;
}

// Pass directory references only. The optional TCLake storage owns authorization
// and resolves the reference on first access in this connection.
void RememberVolumes(ClientContext &context, const vector<vector<Value>> &rows, const string &source) {
	Value enabled;
	if (!context.TryGetCurrentSetting("tclake_auto_volume_credentials", enabled) ||
	    enabled.IsNull() || !enabled.GetValue<bool>()) return;
	auto &manager = SecretManager::Get(context);
	auto txn = CatalogTransaction::GetSystemCatalogTransaction(context);
	for (auto &row : rows) {
		// Only DescribeVolume produces NULL columns. A table's format label
		// and user-defined location property must never authorize a directory.
		if (row[5].IsNull() || StringValue::Get(row[5]) != "Volume" || row[6].IsNull() || !row[8].IsNull()) continue;
		auto ref = make_uniq<KeyValueSecret>(vector<string>{StringValue::Get(row[6])}, "tencentcloud",
		                                   "tclake_volume_reference", "__tclake_volume_reference");
		ref->secret_map = {{"catalog", row[0]}, {"schema", row[1]}, {"volume", row[2]}, {"region", row[3]}};
		if (!source.empty()) ref->secret_map["source_secret"] = Value(source);
		manager.RegisterSecret(txn, std::move(ref), OnCreateConflict::REPLACE_ON_CONFLICT,
		                       SecretPersistType::TEMPORARY, "tclake_volumes");
	}
}

template <Discovery kind>
unique_ptr<GlobalTableFunctionState> InitDiscovery(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<DiscoveryBindData>();
	auto state = make_uniq<DiscoveryState>();
	if (kind == Discovery::LS || kind == Discovery::DU) {
		state->directory = make_uniq<COSDirectory>(data.path, data.recursive, kind == Discovery::DU);
		auto &directory = *state->directory;
		directory.identity = DirectoryIdentity(context, data, directory.path);
		return std::move(state);
	}
	auto identity = ResolveTencentCloudIdentity(context, data.secret, data.region);
	const bool internal_endpoint = InternalEndpoint(context);
	if (kind == Discovery::IDENTITY) {
		state->rows = GetIdentity(context, identity, internal_endpoint);
	} else if (kind == Discovery::CATALOGS) {
		state->rows = ListCatalogs(context, identity, data.regions, internal_endpoint);
	} else if (kind == Discovery::BUCKETS) {
		state->rows = ListCOSBuckets(identity.credentials, data.region);
	} else {
		state->rows = BrowseCatalog(context, kind, identity, data, internal_endpoint);
		if (kind == Discovery::TABLE_INFO || kind == Discovery::TABLE_INFOS) {
			RememberVolumes(context, state->rows, data.secret);
		}
	}
	return std::move(state);
}

void ScanDiscovery(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<DiscoveryState>();
	while (state.directory && !state.directory->finished && state.offset == state.rows.size()) {
		if (context.IsInterrupted()) throw InterruptException();
		state.rows.clear();
		state.offset = 0;
		state.directory->NextPage(state.rows);
	}
	auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows.size() - state.offset);
#ifdef TENCENTCLOUD_TYPED_KWARGS
	output.SetChildCardinality(count);
#else
	output.SetCardinality(count);
#endif
	for (idx_t row = 0; row < count; ++row) {
		auto &values = state.rows[state.offset + row];
		for (idx_t column = 0; column < values.size(); ++column) {
			output.data[column].SetValue(row, values[column]);
		}
	}
	state.offset += count;
}

template <Discovery kind>
TableFunction DiscoveryFunction(const char *name, std::initializer_list<const char *> arguments = {}) {
	auto argument_type = [](const string &argument) {
		return argument == "tables" || argument == "regions" ? LogicalType::LIST(LogicalType::VARCHAR)
		                                                     : LogicalType::VARCHAR;
	};
#ifdef TENCENTCLOUD_TYPED_KWARGS
	FunctionSignature signature;
	for (const auto *argument : arguments) {
		signature.AddPositionalOnly(argument, argument_type(argument));
	}
	signature.WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("secret", LogicalType::VARCHAR).Add("region", LogicalType::VARCHAR);
		if (kind == Discovery::LS) options.Add("recursive", LogicalType::BOOLEAN);
	});
	TableFunction function(name, std::move(signature), ScanDiscovery, BindDiscovery<kind>, InitDiscovery<kind>);
#else
	vector<LogicalType> positional;
	for (const auto *argument : arguments) positional.push_back(argument_type(argument));
	TableFunction function(name, std::move(positional), ScanDiscovery,
	                       BindDiscovery<kind>, InitDiscovery<kind>);
	function.named_parameters["secret"] = LogicalType::VARCHAR;
	function.named_parameters["region"] = LogicalType::VARCHAR;
	if (kind == Discovery::LS) function.named_parameters["recursive"] = LogicalType::BOOLEAN;
#endif
	return function;
}
template <Discovery kind>
void RegisterQualified(ExtensionLoader &loader, const char *name, std::initializer_list<const char *> arguments) {
	TableFunctionSet functions(name);
	functions.AddFunction(DiscoveryFunction<kind>(name, {"qualified_name"}));
	functions.AddFunction(DiscoveryFunction<kind>(name, arguments));
	loader.RegisterFunction(functions);
}
} // namespace

void RegisterDiscovery(ExtensionLoader &loader) {
#ifdef TENCENTCLOUD_HTTP_TRANSPORT
	DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption(
	    "tencentcloud_network_calls_via_duckdb", "Route read-only TCLake/STS discovery through DuckDB HTTP transport",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true));
#endif
#ifdef TENCENTCLOUD_TYPED_KWARGS
	loader.GetDatabaseInstance().GetLogManager().RegisterLogType(
	    make_uniq<LogType>("TencentCloudAPI", LogLevel::LOG_INFO, TencentAPIType()));
#endif
	DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption(
	    INTERNAL_ENDPOINT_SETTING, "Use Tencent Cloud private API endpoints for identity and catalog discovery",
	    LogicalType::BOOLEAN, Value::BOOLEAN(false));
	DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption(
	    API_RETRIES_SETTING, "Maximum retries for transient read-only Tencent Cloud API errors (0-5)",
	    LogicalType::UBIGINT, Value::UBIGINT(2));
	DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption(
	    "tencentcloud_table_info_parallelism", "Maximum concurrent table metadata requests (1-16)",
	    LogicalType::UBIGINT, Value::UBIGINT(TABLE_INFO_PARALLELISM));
	RegisterQualified<Discovery::SCHEMA_RESPONSE>(loader, "tclake_get_schema_response", {"catalog", "schema"});
	loader.RegisterFunction(DiscoveryFunction<Discovery::IDENTITY>("tencentcloud_identity"));
	loader.RegisterFunction(DiscoveryFunction<Discovery::BUCKETS>("cos_buckets"));
	loader.RegisterFunction(DiscoveryFunction<Discovery::LS>("cos_ls", {"path"}));
	loader.RegisterFunction(DiscoveryFunction<Discovery::DU>("cos_du", {"path"}));
	TableFunctionSet catalogs("tclake_catalogs");
	catalogs.AddFunction(DiscoveryFunction<Discovery::CATALOGS>("tclake_catalogs"));
	catalogs.AddFunction(DiscoveryFunction<Discovery::CATALOGS>("tclake_catalogs", {"region"}));
	catalogs.AddFunction(DiscoveryFunction<Discovery::CATALOGS>("tclake_catalogs", {"regions"}));
	loader.RegisterFunction(catalogs);
	loader.RegisterFunction(DiscoveryFunction<Discovery::SCHEMAS>("tclake_schemas", {"catalog"}));
	loader.RegisterFunction(DiscoveryFunction<Discovery::CATALOG_INFO>("tclake_catalog_info", {"catalog"}));
	RegisterQualified<Discovery::SCHEMA_INFO>(loader, "tclake_schema_info", {"catalog", "schema"});
	TableFunctionSet tables("tclake_tables");
	tables.AddFunction(DiscoveryFunction<Discovery::TABLES>("tclake_tables", {"catalog"}));
	tables.AddFunction(DiscoveryFunction<Discovery::TABLES>("tclake_tables", {"catalog", "schema"}));
	loader.RegisterFunction(tables);
	TableFunctionSet metadata("tclake_table_metadata");
	metadata.AddFunction(DiscoveryFunction<Discovery::TABLE_INFO>("tclake_table_metadata", {"qualified_name"}));
	metadata.AddFunction(DiscoveryFunction<Discovery::TABLE_INFOS>("tclake_table_metadata", {"qualified_schema", "tables"}));
	metadata.AddFunction(DiscoveryFunction<Discovery::TABLE_INFO>("tclake_table_metadata", {"catalog", "schema", "table"}));
	metadata.AddFunction(DiscoveryFunction<Discovery::TABLE_INFOS>("tclake_table_metadata", {"catalog", "schema", "tables"}));
	loader.RegisterFunction(metadata);
	RegisterQualified<Discovery::TABLE_RESPONSE>(loader, "tclake_get_table_response", {"catalog", "schema", "table"});
}
} // namespace duckdb
