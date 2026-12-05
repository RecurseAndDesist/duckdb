//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/query_optimizers.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/bitset.hpp"
#include "duckdb/common/enums/optimizer_type.hpp"

namespace duckdb {

//! The optimizers of one query: which ones are disabled for it, and which ones it was told are enabled.
//! Used by the binders of the query and by the planners of the statements nested in it (PREPARE, EXECUTE).
//! A plan that leaves its planner takes a copy along (LogicalPlanStatement, Binder::AdoptQueryOptimizers).
//! The settings are not a part of it: enable_optimizer and disabled_optimizers are read whenever the query asks
struct QueryOptimizers {
	//! The sets are indexed by OptimizerType. Every optimizer of the list in optimizer_type.cpp fits: see the
	//! assertion there. A value that is not in the list is not an optimizer (OptimizerTypeIsValid)
	static constexpr idx_t CAPACITY = 128;
	using OptimizerSet = bitset<CAPACITY>;

	//! Disabled for this query only (Binder::DisableOptimizer), in addition to the disabled_optimizers setting
	OptimizerSet disabled;
	//! The optimizers the query asked about and was told are enabled. The plan may depend on that answer
	OptimizerSet used;

	//! For a plan whose planner is not known. Nothing is disabled for it, and nothing can be: the plan may
	//! depend on any optimizer
	static QueryOptimizers Unknown() {
		QueryOptimizers result;
		result.used.set();
		return result;
	}
};

} // namespace duckdb
