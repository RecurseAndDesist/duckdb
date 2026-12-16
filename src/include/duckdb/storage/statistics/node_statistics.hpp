//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/statistics/node_statistics.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

//! The distinct count includes tuples with NULL components, as in GROUP BY.
struct ColumnSetDistinctCount {
	//! Distinct top-level scan column indexes in increasing order.
	vector<idx_t> columns;
	idx_t distinct_count;
	bool all_non_null;
};

//! All supplied column sets describe the same scan input.
struct ColumnSetStatistics {
	vector<ColumnSetDistinctCount> distinct_counts;
	optional<idx_t> row_count;
};

class NodeStatistics {
public:
	NodeStatistics() : has_estimated_cardinality(false), has_max_cardinality(false) {
	}
	explicit NodeStatistics(idx_t estimated_cardinality)
	    : has_estimated_cardinality(true), estimated_cardinality(estimated_cardinality), has_max_cardinality(false) {
	}
	NodeStatistics(idx_t estimated_cardinality, idx_t max_cardinality)
	    : has_estimated_cardinality(true), estimated_cardinality(estimated_cardinality), has_max_cardinality(true),
	      max_cardinality(max_cardinality) {
	}

	//! Whether or not the node has an estimated cardinality specified
	bool has_estimated_cardinality;
	//! The estimated cardinality at the specified node
	idx_t estimated_cardinality;
	//! Whether or not the node has a maximum cardinality specified
	bool has_max_cardinality;
	//! The max possible cardinality at the specified node
	idx_t max_cardinality;
	//! Column indexes in the scan schema. These estimates describe the complete input.
	ColumnSetStatistics column_sets;
};

} // namespace duckdb
