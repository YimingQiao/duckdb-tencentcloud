#pragma once

#include "duckdb/common/mutex.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/client_context_state.hpp"

#include <list>
#include <map>
#include <tuple>

namespace duckdb {

// Per connection, shared by single and batched lookups. Raw response
// functions always go to the service. Keep credential material out of keys.
class TCCatalogMetadataCache : public ClientContextState {
public:
	using Key = std::tuple<hash_t, string, string, string, string, string, string>;
	void Lookup(const string &current_scope, const vector<Key> &keys, vector<vector<Value>> &rows) {
		lock_guard<mutex> guard(lock);
		if (scope != current_scope) {
			entries.clear();
			recent.clear();
			scope = current_scope;
		}
		for (idx_t i = 0; i < keys.size(); ++i) {
			auto hit = entries.find(keys[i]);
			if (hit == entries.end()) continue;
			recent.splice(recent.begin(), recent, hit->second.position);
			rows[i] = hit->second.row;
		}
	}

	void Publish(const string &current_scope, const vector<Key> &keys, const vector<idx_t> &missing,
	             const vector<vector<Value>> &rows) {
		lock_guard<mutex> guard(lock);
		if (scope != current_scope) return;
		for (auto i : missing) Put(keys[i], rows[i]);
	}

private:
	static constexpr idx_t CAPACITY = 2048;
	using Positions = std::list<Key>;
	struct Entry {
		vector<Value> row;
		Positions::iterator position;
	};
	mutex lock;
	string scope;
	Positions recent;
	std::map<Key, Entry> entries;

	void Put(const Key &key, const vector<Value> &row) {
		if (entries.count(key)) return;
		recent.push_front(key);
		entries.emplace(key, Entry {row, recent.begin()});
		if (entries.size() > CAPACITY) {
			entries.erase(recent.back());
			recent.pop_back();
		}
	}
};

} // namespace duckdb
