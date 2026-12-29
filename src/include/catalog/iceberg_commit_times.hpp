//===----------------------------------------------------------------------===//
//                         DuckDB
//
// catalog/iceberg_commit_times.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/timestamp.hpp"

namespace duckdb {

//! When this process published each metadata file it committed, in microseconds.
//!
//! An Iceberg table's last-updated-ms has millisecond precision, so a transaction cannot tell from it whether a
//! commit in the millisecond it began came before or after it. For the commits this process published, the exact
//! time is known: a transaction compares those with its start and falls back to last-updated-ms for other writers.
//! Metadata locations are unique (they hold a UUID), so the record is process-wide. It keeps the newest entries.
class IcebergCommitTimes {
public:
	static constexpr idx_t MAX_ENTRIES = 16384;

public:
	//! Records that the metadata file at 'metadata_location' became current at 'published'
	static void Record(const string &metadata_location, timestamp_t published);
	//! When this process published 'metadata_location', if it did
	static optional<timestamp_t> Lookup(const string &metadata_location);
};

} // namespace duckdb
