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
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/binder_exception.hpp"

namespace duckdb {

//! The optimizers of one query: which ones are disabled for it, and which ones it was told are enabled.
//! Used by the binders of the query and by the planners of the statements nested in it (PREPARE, EXECUTE).
//! A plan that leaves its planner takes a copy along (LogicalPlanStatement, Binder::AdoptQueryOptimizers).
//! The settings are not a part of it: enable_optimizer and disabled_optimizers are read whenever the query asks
struct QueryOptimizers {
	//! The sets are indexed by OptimizerType. Every optimizer of the list in optimizer_type.cpp fits: see the
	//! assertion there. A value that is not in the list is not an optimizer (OptimizerTypeIsValid)
	static constexpr idx_t CAPACITY = OPTIMIZER_TYPE_CAPACITY;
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

//! The refusal to disable an optimizer for a query: by Binder::DisableOptimizer, and by the bind of a
//! LogicalPlanStatement for what is disabled already. A BinderException with an error subtype of its own, which
//! an ErrorData keeps. The Planner reports it wherever it is raised while a statement is bound, and does not offer
//! the statement to the operator extensions in its place: a statement that the binder cannot bind is theirs, a
//! statement that must not be planned with an optimizer is not
class DisableOptimizerException : public BinderException {
public:
	static constexpr const char *ERROR_SUBTYPE = "DISABLE_OPTIMIZER_REFUSED";

	template <typename... ARGS>
	explicit DisableOptimizerException(const string &msg, ARGS &&...params)
	    : BinderException(Exception::InitializeExtraInfo(ERROR_SUBTYPE, QueryLocation()),
	                      ConstructMessage(msg, std::forward<ARGS>(params)...)) {
	}

	//! Whether the error is such a refusal
	static bool IsRefusal(const ErrorData &error) {
		auto &extra_info = error.ExtraInfo();
		auto entry = extra_info.find("error_subtype");
		return entry != extra_info.end() && entry->second == ERROR_SUBTYPE;
	}
};

} // namespace duckdb
