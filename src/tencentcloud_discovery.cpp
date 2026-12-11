#include "tencentcloud_identity.hpp"
#include "cos_buckets.hpp"
#include "tencentcloud_tls.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "tencentcloud/core/CommonClient.h"
#include "yyjson.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/error_data.hpp"
#include <cstdlib>
#include <chrono>
#include <thread>
#include <future>
#ifdef TENCENTCLOUD_TYPED_KWARGS
#include "duckdb/logging/logger.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/http/http_transport_manager.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "tencentcloud/core/Sign.h"
#include "tencentcloud/core/utils/Utils.h"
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
	std::unique_ptr<TencentCloud::CommonClient> sdk;
};

DiscoveryClient MakeClient(const char *service, const char *version, const TencentCloudIdentity &identity,
                                     bool internal_endpoint) {
	TencentCloud::HttpProfile http;
	http.SetEndpoint(string(service) + (internal_endpoint ? ".internal.tencentcloudapi.com" : ".tencentcloudapi.com"));
	http.SetConnectTimeout(3);
	http.SetReqTimeout(15);
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
	if (auto ca = TencentCABundle(curl.get())) {
		http.SetCaInfo(ca);
	}
	TencentCloud::ClientProfile profile;
	profile.SetHttpProfile(http);
	auto &credentials = identity.credentials;
	TencentCloud::Credential credential(credentials.id, credentials.key, credentials.token);
	return {service, version, http.GetEndpoint(), identity.region,
	        std::make_unique<TencentCloud::CommonClient>(service, version, credential, identity.region, profile)};
}

idx_t DiscoveryParallelism(ClientContext &context, const char *setting, idx_t default_value) {
	Value value;
	auto parallelism = default_value;
	if (context.TryGetCurrentSetting(setting, value) && !value.IsNull()) parallelism = value.GetValue<uint64_t>();
	if (parallelism < 1 || parallelism > 8) throw InvalidInputException("%s must be between 1 and 8", setting);
	return parallelism;
}

void PrepareConcurrentDiscovery(ClientContext &context) {
#ifdef TENCENTCLOUD_TYPED_KWARGS
	Value setting;
	if (!context.TryGetCurrentSetting("tencentcloud_network_calls_via_duckdb", setting) ||
	    setting.IsNull() || setting.GetValue<bool>()) {
		ExtensionHelper::AutoLoadExtension(context, "httpfs");
	}
#endif
}

// Fetch with bounded concurrency, preserving input order and joining all
// workers before propagating an error. The caller owns the client context.
template <class T, class Fetch>
vector<T> FetchConcurrent(idx_t count, idx_t concurrency, Fetch fetch) {
	vector<T> results;
	for (idx_t start = 0; start < count;) {
		auto work = MinValue<idx_t>(concurrency, count - start);
		if (work == 1) {
			results.push_back(fetch(start++));
			continue;
		}
		vector<std::future<T>> futures;
		for (idx_t i = 0; i < work; ++i) {
			futures.push_back(std::async(std::launch::async, fetch, start + i));
		}
		for (auto &future : futures) results.push_back(future.get());
		start += work;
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

#ifdef TENCENTCLOUD_TYPED_KWARGS
// The Tencent SDK has no injectable HTTP client. Use its TC3 signature
// primitives with DuckDB's transport, leaving the SDK path as a fallback.
APIAttempt DuckDBRequest(ClientContext &context, DiscoveryClient &client, const char *action, const string &payload) {
	ExtensionHelper::AutoLoadExtension(context, "httpfs");
	auto credential = client.sdk->GetCredential();
	int64_t timestamp;
	string date;
	TencentCloud::Utils::GetCurrentTimeAndUtcDate(timestamp, date);
	auto scope = date + "/" + client.service + "/tc3_request";
	string content_type = "application/json";
	auto canonical = "POST\n/\n\ncontent-type:" + content_type + "\nhost:" + client.endpoint +
	                 "\n\ncontent-type;host\n" + TencentCloud::Utils::HashSha256(payload);
	auto to_sign = "TC3-HMAC-SHA256\n" + std::to_string(timestamp) + "\n" + scope + "\n" +
	               TencentCloud::Utils::HashSha256(canonical);
	TencentCloud::Sign signer(credential.GetSecretId(), credential.GetSecretKey());
	auto signature = signer.Tc3Sign(date, client.service, to_sign);
	auto &db = DatabaseInstance::GetDatabase(context);
	HTTPHeaders headers(db);
	headers.Insert("Content-Type", content_type);
	headers.Insert("X-TC-Action", action);
	headers.Insert("X-TC-Version", client.version);
	headers.Insert("X-TC-Timestamp", std::to_string(timestamp));
	if (!client.region.empty()) headers.Insert("X-TC-Region", client.region);
	if (!credential.GetToken().empty()) headers.Insert("X-TC-Token", credential.GetToken());
	headers.Insert("Authorization", "TC3-HMAC-SHA256 Credential=" + credential.GetSecretId() + "/" + scope +
	                               ", SignedHeaders=content-type;host, Signature=" + signature);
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
#ifdef TENCENTCLOUD_TYPED_KWARGS
	Value via_duckdb;
	if (!context.TryGetCurrentSetting("tencentcloud_network_calls_via_duckdb", via_duckdb) ||
	    via_duckdb.IsNull() || via_duckdb.GetValue<bool>()) {
		return DuckDBRequest(context, client, action, payload);
	}
#endif
	auto outcome = client.sdk->MakeRequestJson(action, payload);
	if (outcome.IsSuccess()) return {"", "", outcome.GetResult().Body()};
	auto error = outcome.GetError();
	auto code = error.GetErrorCode();
	auto message = error.GetErrorMessage();
	string body;
	auto start = message.find(", ");
	if (code == "ServiceNetworkError" && start != string::npos) body = message.substr(start + 2);
	return {std::move(code), std::move(message), std::move(body)};
}

// CommonClient makes a single synchronous HTTP request. Retry only these
// read-only discovery operations, never a permission or validation failure.
bool RetryableAPIError(const string &code, const string &message) {
	if (code == "NetworkError" || code == "InternalError" ||
	    StringUtil::StartsWith(code, "InternalError.") || code == "RequestLimitExceeded" ||
	    StringUtil::StartsWith(code, "RequestLimitExceeded.") || code == "RequestTimeout") {
		return true;
	}
	// SDK non-200 responses include the HTTP status. Do not retry arbitrary 4xx
	// responses or override an explicit service error code.
	return code == "ServiceNetworkError" &&
	       (StringUtil::StartsWith(message, "status=429,") ||
	        StringUtil::StartsWith(message, "status=500,") ||
	        StringUtil::StartsWith(message, "status=502,") ||
	        StringUtil::StartsWith(message, "status=503,") ||
	        StringUtil::StartsWith(message, "status=504,"));
}

JsonDocument CallAPI(ClientContext &context, DiscoveryClient &client, const char *action, const string &payload) {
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
		                  ? (100ULL << (attempt - 1)) : 0;
#ifdef TENCENTCLOUD_TYPED_KWARGS
		LogAPI(context, action, request, code, start_time, attempt, delay);
#endif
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

vector<vector<Value>> ListCatalogs(ClientContext &context, const TencentCloudIdentity &identity, bool internal_endpoint) {
	auto client = MakeClient("dlc", "2021-01-25", identity, internal_endpoint);
	vector<vector<Value>> rows;
	for (auto catalog_type : {"LAKEHOUSE", "VOLUME"}) {
		auto start = rows.size();
		unordered_set<string> seen_ids;
		try {
			idx_t offset = 0;
			while (true) {
				auto payload = "{\"Type\":\"" + string(catalog_type) + "\",\"Limit\":100,\"Offset\":" + std::to_string(offset) + "}";
				auto doc = CallAPI(context, client, "DescribeCatalogs", payload);
				auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
				auto catalogs = yyjson_obj_get(response, "Catalogs");
				auto total = yyjson_obj_get(response, "Total");
				auto size = yyjson_arr_size(catalogs);
				if (!yyjson_is_uint(total) || (!yyjson_is_arr(catalogs) && !yyjson_is_null(catalogs)) ||
				    (size == 0 && offset < yyjson_get_uint(total))) {
					throw IOException("Invalid DescribeCatalogs page (RequestId: %s)", JsonString(response, "RequestId"));
				}
				for (idx_t index = 0; index < size; ++index) {
					auto item = yyjson_arr_get(catalogs, index);
					auto id = StringColumn(item, "Id");
					auto name = StringColumn(item, "Name");
					auto type = StringColumn(item, "Type");
					if (id.IsNull() || name.IsNull() || type.IsNull() || StringValue::Get(type) != catalog_type ||
					    !seen_ids.insert(StringValue::Get(id)).second) {
						throw IOException("Invalid DescribeCatalogs entry (RequestId: %s)", JsonString(response, "RequestId"));
					}
					auto status = yyjson_obj_get(item, "Status");
					rows.push_back({Value(identity.region), std::move(id), std::move(name), std::move(type),
					                StringColumn(item, "Comment"),
					                yyjson_is_int(status) ? Value::BIGINT(yyjson_get_sint(status)) : Value(LogicalType::BIGINT),
					                StringColumn(item, "CreateTime"), StringColumn(item, "UpdateTime"), Value()});
				}
				offset += size;
				if (offset >= yyjson_get_uint(total)) break;
			}
		} catch (const IOException &error) {
			if (context.IsInterrupted()) throw InterruptException();
			rows.resize(start);
			rows.push_back({Value(identity.region), Value(), Value(), Value(catalog_type), Value(),
			                Value(LogicalType::BIGINT), Value(), Value(), Value(ErrorData(error).RawMessage())});
		}
	}
	return rows;
}

string CatalogPayload(const string &catalog, const string &schema, const string &table, optional_idx offset) {
	std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(yyjson_mut_doc_new(nullptr),
	                                                                    yyjson_mut_doc_free);
	auto object = doc ? yyjson_mut_obj(doc.get()) : nullptr;
	if (!object || !yyjson_mut_obj_add_str(doc.get(), object, "CatalogName", catalog.c_str()) ||
	    (!schema.empty() && !yyjson_mut_obj_add_str(doc.get(), object, "SchemaName", schema.c_str())) ||
	    (!table.empty() && !yyjson_mut_obj_add_str(doc.get(), object, "TableName", table.c_str())) ||
	    (offset.IsValid() && (!yyjson_mut_obj_add_uint(doc.get(), object, "Limit", 100) ||
	                          !yyjson_mut_obj_add_uint(doc.get(), object, "Offset", offset.GetIndex())))) {
		throw IOException("Could not construct TCLake catalog request");
	}
	yyjson_mut_doc_set_root(doc.get(), object);
	std::unique_ptr<char, decltype(&std::free)> payload(yyjson_mut_write(doc.get(), 0, nullptr), std::free);
	if (!payload) {
		throw IOException("Could not encode TCLake catalog request");
	}
	return payload.get();
}

string SchemaPayload(const string &catalog, const string &schema) {
	std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
	auto object = doc ? yyjson_mut_obj(doc.get()) : nullptr;
	if (!object || !yyjson_mut_obj_add_str(doc.get(), object, "DatasourceConnectionName", catalog.c_str()) ||
	    !yyjson_mut_obj_add_str(doc.get(), object, "Name", schema.c_str()) ||
	    !yyjson_mut_obj_add_str(doc.get(), object, "SchemaName", schema.c_str())) {
		throw IOException("Could not construct DMS schema request");
	}
	yyjson_mut_doc_set_root(doc.get(), object);
	std::unique_ptr<char, decltype(&std::free)> payload(yyjson_mut_write(doc.get(), 0, nullptr), std::free);
	if (!payload) throw IOException("Could not encode DMS schema request");
	return payload.get();
}

vector<string> ListCatalogNames(ClientContext &context, DiscoveryClient &client, const string &catalog, const string &schema) {
	auto action = schema.empty() ? "DescribeSchemaNamesPage" : "DescribeCatalogTableNamesPage";
	auto field = schema.empty() ? "SchemaNames" : "TableNames";
	vector<string> names;
	unordered_set<string> seen_names;
	while (true) {
		auto doc = CallAPI(context, client, action, CatalogPayload(catalog, schema, "", optional_idx(names.size())));
		auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
		auto entries = yyjson_obj_get(response, field);
		auto total = yyjson_obj_get(response, "TotalCount");
		auto count = yyjson_arr_size(entries);
		if (!yyjson_is_uint(total) || (entries && !yyjson_is_arr(entries) && !yyjson_is_null(entries)) ||
		    (count == 0 && names.size() < yyjson_get_uint(total))) {
			throw IOException("Invalid %s page (RequestId: %s)", action, JsonString(response, "RequestId"));
		}
		for (idx_t i = 0; i < count; ++i) {
			auto name = JsonString(yyjson_arr_get(entries, i), "Name");
			if (name.empty() || !seen_names.insert(name).second) {
				throw IOException("Invalid or repeated name in %s page (RequestId: %s)", action,
				                  JsonString(response, "RequestId"));
			}
			names.push_back(std::move(name));
		}
		if (names.size() >= yyjson_get_uint(total)) {
			return names;
		}
	}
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

// Expose the Hive storage descriptor without returning arbitrary catalog
// properties (which can include connection secrets).
bool IsHiveProperty(const string &key) {
	static const unordered_set<string> known = {
	    "table-type", "table_type", "input-format", "output-format", "serde-lib", "provider",
	    "spark.sql.sources.provider", "spark.sql.partitionProvider", "spark.sql.sources.schema.numPartCols",
	    "spark.sql.sources.schema.numBuckets", "bucket-cols",
	    "projection.enabled", "transactional", "transactional_properties", "storage_handler",
	    "skip.header.line.count", "skip.footer.line.count", "write.format.default",
	    "parquet.compression", "avro.output.codec", "write.compression", "write_compression",
	    "compressionType", "compression_level",
	    "separatorChar", "quoteChar", "escapeChar", "field.delim", "escape.delim", "serialization.format",
	    "serialization.null.format", "serialization.encoding", "serialization.escape.crlf",
	    "serialization.last.column.takes.rest", "use.null.for.invalid.data", "timestamp.formats",
	    "ignore.malformed.json", "case.insensitive",
	    "serde.parameter.separatorChar", "serde.parameter.quoteChar", "serde.parameter.escapeChar",
	    "serde.parameter.field.delim", "serde.parameter.escape.delim", "serde.parameter.serialization.format",
	    "serde.parameter.serialization.null.format", "serde.parameter.serialization.encoding",
	    "serde.parameter.serialization.escape.crlf", "serde.parameter.serialization.last.column.takes.rest",
	    "serde.parameter.use.null.for.invalid.data", "serde.parameter.timestamp.formats", "serde.parameter.path",
	    "serde.parameter.ignore.malformed.json", "serde.parameter.case.insensitive"};
	return known.count(key) > 0;
}

vector<vector<Value>> GetTableInfo(ClientContext &context, DiscoveryClient &client, const string &catalog, const string &schema,
                                   const string &name, const string &region) {
	auto doc = CallAPI(context, client, "DescribeCatalogTableInfo", CatalogPayload(catalog, schema, name, optional_idx()));
	auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
	auto table = yyjson_obj_get(response, "Table");
	auto columns = yyjson_obj_get(table, "Columns");
	auto properties = yyjson_obj_get(table, "Properties");
	auto request_id = JsonString(response, "RequestId");
	if (!yyjson_is_obj(table) || JsonString(table, "Name").empty() ||
	    (columns && !yyjson_is_arr(columns) && !yyjson_is_null(columns)) ||
	    (properties && !yyjson_is_arr(properties) && !yyjson_is_null(properties))) {
		throw IOException("Invalid DescribeCatalogTableInfo response (RequestId: %s)", request_id);
	}
	auto column_type = CatalogColumnType();
	vector<Value> column_values;
	for (idx_t i = 0; i < yyjson_arr_size(columns); ++i) {
		auto column = yyjson_arr_get(columns, i);
		auto column_name = StringColumn(column, "Name");
		if (column_name.IsNull()) {
			throw IOException("Invalid column in DescribeCatalogTableInfo response (RequestId: %s)", request_id);
		}
		column_values.push_back(
		    Value::STRUCT(column_type, {std::move(column_name), StringColumn(column, "Type"),
		                                StringColumn(column, "TypeText"), StringColumn(column, "Comment"),
		                                BooleanColumn(column, "Nullable"), BooleanColumn(column, "IsPrimaryKey")}));
	}
	Value location;
	Value metadata_location;
	Value manifest_location;
	vector<Value> property_keys;
	vector<Value> property_values;
	unordered_set<string> seen_properties;
	bool unsupported_serde_options = false;
	for (idx_t i = 0; i < yyjson_arr_size(properties); ++i) {
		auto property = yyjson_arr_get(properties, i);
		auto key = JsonString(property, "Key");
		if (IsHiveProperty(key)) {
			auto value = StringColumn(property, "Value");
			if (value.IsNull() || !seen_properties.insert(key).second) {
				throw IOException("Invalid or duplicate Hive property in DescribeCatalogTableInfo (RequestId: %s)", request_id);
			}
			property_keys.emplace_back(key);
			property_values.emplace_back(std::move(value));
		} else if (StringUtil::StartsWith(key, "serde.parameter.")) {
			unsupported_serde_options = true;
		}
		if (key == "location") {
			location = StringColumn(property, "Value");
		} else if (key == "metadata_location") {
			metadata_location = StringColumn(property, "Value");
		} else if (key == "lance.manifest-location") {
			manifest_location = StringColumn(property, "Value");
		}
	}
	auto partitioning = yyjson_obj_get(table, "Partitioning");
	if (partitioning && !yyjson_is_null(partitioning) && !yyjson_is_arr(partitioning)) {
		throw IOException("Invalid partition metadata (RequestId: %s)", request_id);
	}
	vector<Value> partition_keys;
	bool unsupported_partitioning = false;
	unordered_set<string> seen_partition_keys;
	for (idx_t i = 0; i < yyjson_arr_size(partitioning); ++i) {
		auto entry = yyjson_arr_get(partitioning, i);
		auto name = JsonString(yyjson_obj_get(entry, "IdentityPartitioning"), "FieldName");
		if (JsonString(entry, "Strategy") != "identity" || name.empty() || !seen_partition_keys.insert(name).second) {
			unsupported_partitioning = true;
			continue;
		}
		partition_keys.emplace_back(name);
	}
	return {{Value(catalog), Value(schema), StringColumn(table, "Name"), Value(region),
	         StringColumn(table, "TableFormat"), StringColumn(table, "TableType"), StringColumn(table, "Comment"),
	         std::move(location), std::move(metadata_location), std::move(manifest_location),
	         Value::LIST(column_type, std::move(column_values)), StringColumn(response, "RequestId"),
	         Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(property_keys), std::move(property_values)),
	         Value::LIST(LogicalType::VARCHAR, std::move(partition_keys)), Value::BOOLEAN(unsupported_partitioning),
	         Value::BOOLEAN(unsupported_serde_options), RawResponse(response)}};
}

string PartitionPayload(const string &catalog, const string &schema, const string &table, idx_t offset) {
	std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(yyjson_mut_doc_new(nullptr),
	                                                                    yyjson_mut_doc_free);
	auto object = doc ? yyjson_mut_obj(doc.get()) : nullptr;
	if (!object || !yyjson_mut_obj_add_str(doc.get(), object, "DatasourceConnectionName", catalog.c_str()) ||
	    !yyjson_mut_obj_add_str(doc.get(), object, "DatabaseName", schema.c_str()) ||
	    !yyjson_mut_obj_add_str(doc.get(), object, "TableName", table.c_str()) ||
	    !yyjson_mut_obj_add_uint(doc.get(), object, "Offset", offset) ||
	    !yyjson_mut_obj_add_uint(doc.get(), object, "Limit", 100)) {
		throw IOException("Could not construct DMS partition request");
	}
	yyjson_mut_doc_set_root(doc.get(), object);
	std::unique_ptr<char, decltype(&std::free)> payload(yyjson_mut_write(doc.get(), 0, nullptr), std::free);
	if (!payload) {
		throw IOException("Could not encode DMS partition request");
	}
	return payload.get();
}

struct PartitionPage {
	vector<vector<Value>> rows;
	idx_t total;
	string request_id;
};

PartitionPage GetPartitionPage(ClientContext &context, DiscoveryClient &client, const string &catalog,
                               const string &schema, const string &table, idx_t offset) {
	vector<vector<Value>> rows;
	auto doc = CallAPI(context, client, "DescribeDMSPartitions", PartitionPayload(catalog, schema, table, offset));
	auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
	auto entries = yyjson_obj_get(response, "Partitions");
	auto total = yyjson_obj_get(response, "Total");
	auto count = yyjson_arr_size(entries);
	auto request_id = JsonString(response, "RequestId");
	if (!yyjson_is_uint(total) || (entries && !yyjson_is_arr(entries) && !yyjson_is_null(entries)) ||
	    (count == 0 && offset < yyjson_get_uint(total)) || count > 100) {
		throw IOException("Invalid DMS partition page (RequestId: %s)", request_id);
	}
	for (idx_t i = 0; i < count; i++) {
		auto partition = yyjson_arr_get(entries, i);
		auto name = JsonString(partition, "Name");
		auto sds = yyjson_obj_get(partition, "Sds");
		auto values = yyjson_obj_get(partition, "Values");
		if (name.empty() || !yyjson_is_arr(values) ||
		    JsonString(partition, "DatabaseName") != schema || JsonString(partition, "TableName") != table ||
		    JsonString(sds, "Location").empty()) {
			throw IOException("Invalid DMS partition metadata (RequestId: %s)", request_id);
		}
		vector<Value> partition_values;
		for (idx_t j = 0; j < yyjson_arr_size(values); j++) {
			auto value = yyjson_arr_get(values, j);
			if (!yyjson_is_str(value)) {
				throw IOException("Invalid DMS partition value (RequestId: %s)", request_id);
			}
			partition_values.emplace_back(yyjson_get_str(value));
		}
		vector<Value> serde_keys;
		vector<Value> serde_values;
		unordered_set<string> seen_serde;
		bool unsupported = false;
		auto serde = yyjson_obj_get(sds, "SerdeParams");
		if (serde && !yyjson_is_null(serde) && !yyjson_is_arr(serde)) {
			throw IOException("Invalid DMS partition SerDe parameters (RequestId: %s)", request_id);
		}
		for (idx_t j = 0; j < yyjson_arr_size(serde); j++) {
			auto item = yyjson_arr_get(serde, j);
			auto key = JsonString(item, "Key");
			auto value = StringColumn(item, "Value");
			if (!IsHiveProperty("serde.parameter." + key) || value.IsNull() || !seen_serde.insert(key).second) {
				unsupported = true;
				continue;
			}
			serde_keys.emplace_back(key);
			serde_values.emplace_back(std::move(value));
		}
		rows.push_back({Value(name), Value::LIST(LogicalType::VARCHAR, std::move(partition_values)),
		                StringColumn(sds, "Location"), StringColumn(sds, "InputFormat"),
		                StringColumn(sds, "SerdeLib"), BooleanColumn(sds, "StoredAsSubDirectories"),
		                Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(serde_keys), std::move(serde_values)),
		                Value::BOOLEAN(unsupported), RawResponse(partition)});
	}
	return {std::move(rows), yyjson_get_uint(total), std::move(request_id)};
}

vector<vector<Value>> GetPartitions(ClientContext &context, DiscoveryClient &client, const string &catalog,
                                  const string &schema, const string &table, const TencentCloudIdentity &identity,
                                  bool internal_endpoint) {
	auto concurrency = DiscoveryParallelism(context, "tencentcloud_partition_page_parallelism", 1);
	auto first = GetPartitionPage(context, client, catalog, schema, table, 0);
	auto total = first.total;
	vector<vector<Value>> rows;
	unordered_set<string> seen;
	auto append = [&](PartitionPage page) {
		if (page.total != total || page.rows.size() > total - rows.size()) {
			throw IOException("DMS partition metadata changed during paging (RequestId: %s)", page.request_id);
		}
		for (auto &row : page.rows) {
			if (!seen.insert(row[0].ToString()).second) {
				throw IOException("Repeated DMS partition (RequestId: %s)", page.request_id);
			}
			rows.push_back(std::move(row));
		}
	};
	append(std::move(first));
	// Only use fixed offsets when the first page actually filled its limit.
	// A service returning shorter pages is handled by sequential pagination.
	if (concurrency > 1 && rows.size() == 100 && rows.size() < total) {
		PrepareConcurrentDiscovery(context);
		auto page_count = (total - rows.size() - 1) / 100 + 1;
		auto pages = FetchConcurrent<PartitionPage>(page_count, concurrency, [&](idx_t index) {
			auto worker = MakeClient("dlc", "2021-01-25", identity, internal_endpoint);
			auto offset = (index + 1) * 100;
			auto page = GetPartitionPage(context, worker, catalog, schema, table, offset);
			if (page.total != total || page.rows.size() != MinValue<idx_t>(100, total - offset)) {
				throw IOException("DMS partition page changed during parallel paging (RequestId: %s)", page.request_id);
			}
			return page;
		});
		for (auto &page : pages) append(std::move(page));
	} else {
		while (rows.size() < total) append(GetPartitionPage(context, client, catalog, schema, table, rows.size()));
	}
	return rows;
}

enum class Discovery { IDENTITY, BUCKETS, CATALOGS, SCHEMAS, TABLES, TABLE_INFO, TABLE_INFOS, TABLE_RESPONSE, SCHEMA_RESPONSE, PARTITIONS };

struct DiscoveryBindData : TableFunctionData {
	string secret;
	string region;
	string catalog;
	string schema;
	string table;
	vector<string> tables;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<DiscoveryBindData>(*this);
	}

	bool Equals(const FunctionData &other) const override {
		auto &data = other.Cast<DiscoveryBindData>();
		return secret == data.secret && region == data.region && catalog == data.catalog && schema == data.schema &&
		       table == data.table && tables == data.tables;
	}
};

string ReadName(const Value &value, const char *parameter) {
	if (value.IsNull() || StringValue::Get(value).empty() || StringValue::Get(value).find('\0') != string::npos) {
		throw InvalidInputException("%s must be a non-empty name", parameter);
	}
	return StringValue::Get(value);
}

struct DiscoveryState : GlobalTableFunctionState {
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

using ColumnNames = vector<decltype(CreateSecretInput().name)>;

template <Discovery kind>
unique_ptr<FunctionData> BindDiscovery(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       ColumnNames &names) {
	auto data = make_uniq<DiscoveryBindData>();
	data->secret = ReadOption(input, "secret");
	data->region = ReadOption(input, "region");
	if (!input.inputs.empty()) {
		data->catalog = ReadName(input.inputs[0], "catalog");
	}
	if (input.inputs.size() > 1) {
		data->schema = ReadName(input.inputs[1], "schema");
	}
	if (input.inputs.size() > 2) {
		if (kind == Discovery::TABLE_INFOS) {
			if (input.inputs[2].IsNull()) throw InvalidInputException("tables must be a list of table names");
			unordered_set<string> seen;
			for (auto &value : ListValue::GetChildren(input.inputs[2])) {
				auto name = ReadName(value, "table");
				if (!seen.insert(name).second) throw InvalidInputException("Repeated table name: %s", name);
				data->tables.push_back(std::move(name));
			}
			if (data->tables.size() > 100) throw InvalidInputException("At most 100 tables per metadata batch");
		} else {
			data->table = ReadName(input.inputs[2], "table");
		}
	}
	switch (kind) {
	case Discovery::IDENTITY:
		names = {"account_id", "user_id", "principal_id", "arn", "type", "request_id"};
		break;
	case Discovery::BUCKETS:
		names = {"name", "region", "created_at"};
		break;
	case Discovery::CATALOGS:
		names = {"region", "catalog_id", "name", "type", "comment", "status", "created_at", "updated_at", "error"};
		break;
	case Discovery::SCHEMAS:
		names = {"catalog_name", "schema_name", "region", "error"};
		break;
	case Discovery::TABLES:
		names = {"catalog_name", "schema_name", "table_name", "region", "error"};
		break;
	case Discovery::PARTITIONS:
		names = {"partition_name", "values", "location", "input_format", "serde_lib", "stored_as_subdirectories", "serde_properties", "unsupported_serde_options", "response"};
		break;
	case Discovery::SCHEMA_RESPONSE:
		names = {"catalog_name", "schema_name", "location", "request_id", "response"};
		break;
	case Discovery::TABLE_RESPONSE:
		names = {"catalog_name", "schema_name", "table_name", "request_id", "response"};
		break;
	case Discovery::TABLE_INFOS:
	case Discovery::TABLE_INFO:
		names = {"catalog_name",      "schema_name",       "table_name", "region",
		         "table_format",      "table_type",        "comment",    "location",
		         "metadata_location", "manifest_location", "columns",    "request_id",
		         "hive_properties", "partition_keys", "unsupported_partitioning", "unsupported_serde_options", "response"};
		break;
	}
	types.assign(names.size(), LogicalType::VARCHAR);
	if (kind == Discovery::BUCKETS) {
		types.back() = LogicalType::TIMESTAMP_TZ;
	} else if (kind == Discovery::CATALOGS) {
		types[5] = LogicalType::BIGINT;
	} else if (kind == Discovery::TABLE_INFO || kind == Discovery::TABLE_INFOS) {
		types[10] = LogicalType::LIST(CatalogColumnType());
		types[12] = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
		types[13] = LogicalType::LIST(LogicalType::VARCHAR);
		types[14] = LogicalType::BOOLEAN;
		types[15] = LogicalType::BOOLEAN;
	} else if (kind == Discovery::PARTITIONS) {
		types[1] = LogicalType::LIST(LogicalType::VARCHAR);
		types[5] = LogicalType::BOOLEAN;
		types[6] = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
		types[7] = LogicalType::BOOLEAN;
	}
	return std::move(data);
}

vector<vector<Value>> BrowseCatalog(ClientContext &context, Discovery kind, const TencentCloudIdentity &identity,
                                    const DiscoveryBindData &data, bool internal_endpoint) {
	auto client = MakeClient("dlc", "2021-01-25", identity, internal_endpoint);
	if (kind == Discovery::SCHEMA_RESPONSE) {
		auto doc = CallAPI(context, client, "DescribeDMSDatabase", SchemaPayload(data.catalog, data.schema));
		auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
		return {{Value(data.catalog), Value(data.schema), StringColumn(response, "Location"),
		         StringColumn(response, "RequestId"), RawResponse(response)}};
	}
	if (kind == Discovery::TABLE_INFOS) {
		auto concurrency = DiscoveryParallelism(context, "tencentcloud_table_info_parallelism", 4);
		PrepareConcurrentDiscovery(context);
		auto batches = FetchConcurrent<vector<vector<Value>>>(data.tables.size(), concurrency, [&](idx_t index) {
			auto worker = MakeClient("dlc", "2021-01-25", identity, internal_endpoint);
			return GetTableInfo(context, worker, data.catalog, data.schema, data.tables[index], identity.region);
		});
		vector<vector<Value>> rows;
		for (auto &batch : batches) for (auto &row : batch) rows.push_back(std::move(row));
		return rows;
	}
	if (kind == Discovery::TABLE_RESPONSE) {
		auto doc = CallAPI(context, client, "DescribeCatalogTableInfo",
		                   CatalogPayload(data.catalog, data.schema, data.table, optional_idx()));
		auto response = yyjson_obj_get(yyjson_doc_get_root(doc.get()), "Response");
		return {{Value(data.catalog), Value(data.schema), Value(data.table),
		         StringColumn(response, "RequestId"), RawResponse(response)}};
	}
	if (kind == Discovery::TABLE_INFO) {
		return GetTableInfo(context, client, data.catalog, data.schema, data.table, identity.region);
	}
	if (kind == Discovery::PARTITIONS) {
		return GetPartitions(context, client, data.catalog, data.schema, data.table, identity, internal_endpoint);
	}
	vector<vector<Value>> rows;
	vector<string> schemas;
	try {
		schemas = data.schema.empty() ? ListCatalogNames(context, client, data.catalog, "") : vector<string> {data.schema};
	} catch (const IOException &error) {
		if (context.IsInterrupted()) throw InterruptException();
		auto message = Value(ErrorData(error).RawMessage());
		if (kind == Discovery::SCHEMAS) return {{Value(data.catalog), Value(), Value(identity.region), std::move(message)}};
		return {{Value(data.catalog), Value(), Value(), Value(identity.region), std::move(message)}};
	}
	for (const auto &schema : schemas) {
		if (kind == Discovery::SCHEMAS) {
			rows.push_back({Value(data.catalog), Value(schema), Value(identity.region), Value()});
			continue;
		}
		try {
			for (const auto &table : ListCatalogNames(context, client, data.catalog, schema)) {
				rows.push_back({Value(data.catalog), Value(schema), Value(table), Value(identity.region), Value()});
			}
		} catch (const IOException &error) {
			if (context.IsInterrupted()) throw InterruptException();
			rows.push_back({Value(data.catalog), Value(schema), Value(), Value(identity.region), Value(ErrorData(error).RawMessage())});
		}
	}
	return rows;
}

template <Discovery kind>
unique_ptr<GlobalTableFunctionState> InitDiscovery(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<DiscoveryBindData>();
	auto identity = ResolveTencentCloudIdentity(context, data.secret, data.region);
	auto state = make_uniq<DiscoveryState>();
	Value endpoint_setting;
	const bool internal_endpoint = context.TryGetCurrentSetting(INTERNAL_ENDPOINT_SETTING, endpoint_setting) &&
	                               !endpoint_setting.IsNull() && endpoint_setting.GetValue<bool>();
	if (kind == Discovery::IDENTITY) {
		state->rows = GetIdentity(context, identity, internal_endpoint);
	} else if (kind == Discovery::BUCKETS) {
		state->rows = ListCOSBuckets(identity.credentials, data.region);
	} else if (kind == Discovery::CATALOGS) {
		state->rows = ListCatalogs(context, identity, internal_endpoint);
	} else {
		state->rows = BrowseCatalog(context, kind, identity, data, internal_endpoint);
	}
	return std::move(state);
}

void ScanDiscovery(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<DiscoveryState>();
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
#ifdef TENCENTCLOUD_TYPED_KWARGS
	FunctionSignature signature;
	for (const auto *argument : arguments) {
		signature.AddPositionalOnly(argument, (kind == Discovery::TABLE_INFOS && string(argument) == "tables")
		    ? LogicalType::LIST(LogicalType::VARCHAR) : LogicalType::VARCHAR);
	}
	signature.WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("secret", LogicalType::VARCHAR).Add("region", LogicalType::VARCHAR);
	});
	TableFunction function(name, std::move(signature), ScanDiscovery, BindDiscovery<kind>, InitDiscovery<kind>);
#else
	vector<LogicalType> positional(arguments.size(), LogicalType::VARCHAR);
	if (kind == Discovery::TABLE_INFOS) positional.back() = LogicalType::LIST(LogicalType::VARCHAR);
	TableFunction function(name, std::move(positional), ScanDiscovery,
	                       BindDiscovery<kind>, InitDiscovery<kind>);
	function.named_parameters["secret"] = LogicalType::VARCHAR;
	function.named_parameters["region"] = LogicalType::VARCHAR;
#endif
	return function;
}
} // namespace

void RegisterDiscovery(ExtensionLoader &loader) {
#ifdef TENCENTCLOUD_TYPED_KWARGS
	DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption(
	    "tencentcloud_network_calls_via_duckdb", "Route read-only DLC/STS discovery through DuckDB HTTP transport",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true));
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
	    "tencentcloud_table_info_parallelism", "Maximum concurrent table metadata requests (1-8)",
	    LogicalType::UBIGINT, Value::UBIGINT(4));
	DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption(
	    "tencentcloud_partition_page_parallelism", "Maximum concurrent fixed-size partition pages (1-8)",
	    LogicalType::UBIGINT, Value::UBIGINT(1));
	loader.RegisterFunction(
	    DiscoveryFunction<Discovery::SCHEMA_RESPONSE>("tclake_get_schema_response", {"catalog", "schema"}));
	loader.RegisterFunction(
	    DiscoveryFunction<Discovery::TABLE_INFOS>("tclake_table_infos", {"catalog", "schema", "tables"}));
	loader.RegisterFunction(DiscoveryFunction<Discovery::IDENTITY>("tencentcloud_identity"));
	loader.RegisterFunction(DiscoveryFunction<Discovery::BUCKETS>("cos_buckets"));
	loader.RegisterFunction(DiscoveryFunction<Discovery::CATALOGS>("tclake_catalogs"));
	loader.RegisterFunction(DiscoveryFunction<Discovery::SCHEMAS>("tclake_schemas", {"catalog"}));
	TableFunctionSet tables("tclake_tables");
	tables.AddFunction(DiscoveryFunction<Discovery::TABLES>("tclake_tables", {"catalog"}));
	tables.AddFunction(DiscoveryFunction<Discovery::TABLES>("tclake_tables", {"catalog", "schema"}));
	loader.RegisterFunction(tables);
	loader.RegisterFunction(
	    DiscoveryFunction<Discovery::TABLE_INFO>("tclake_table_info", {"catalog", "schema", "table"}));
	loader.RegisterFunction(
	    DiscoveryFunction<Discovery::TABLE_RESPONSE>("tclake_get_table_response", {"catalog", "schema", "table"}));
	loader.RegisterFunction(
	    DiscoveryFunction<Discovery::PARTITIONS>("tclake_table_partitions", {"catalog", "schema", "table"}));
}
} // namespace duckdb
