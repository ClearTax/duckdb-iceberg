#include "catalog/iceberg_commit_times.hpp"

#include "duckdb/common/deque.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/common/unordered_map.hpp"

namespace duckdb {

namespace {

struct CommitTimesState {
	mutex lock;
	unordered_map<string, timestamp_t> published;
	//! The recorded locations, oldest first, to evict beyond MAX_ENTRIES
	deque<string> order;
};

CommitTimesState &GetState() {
	static NoDestructor<CommitTimesState> state;
	return *state;
}

} // namespace

void IcebergCommitTimes::Record(const string &metadata_location, timestamp_t published) {
	if (metadata_location.empty()) {
		return;
	}
	auto &state = GetState();
	lock_guard<mutex> guard(state.lock);
	auto inserted = state.published.emplace(metadata_location, published);
	if (!inserted.second) {
		inserted.first->second = published;
		return;
	}
	state.order.push_back(metadata_location);
	while (state.order.size() > MAX_ENTRIES) {
		state.published.erase(state.order.front());
		state.order.pop_front();
	}
}

optional<timestamp_t> IcebergCommitTimes::Lookup(const string &metadata_location) {
	if (metadata_location.empty()) {
		return nullopt;
	}
	auto &state = GetState();
	lock_guard<mutex> guard(state.lock);
	auto entry = state.published.find(metadata_location);
	if (entry == state.published.end()) {
		return nullopt;
	}
	return entry->second;
}

} // namespace duckdb
