//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/statement/logical_plan_statement.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/query_optimizers.hpp"

namespace duckdb {

class Binder;

class LogicalPlanStatement : public SQLStatement {
public:
	static constexpr const StatementType TYPE = StatementType::LOGICAL_PLAN_STATEMENT;

public:
	//! A plan whose planner is not known. It is optimized under the settings alone: what its planner had disabled
	//! for it is lost. And no optimizer can be disabled for the query that binds it, because the plan may depend
	//! on any of them. A Binder::DisableOptimizer call before the statement is bound succeeds, and the bind of the
	//! statement then fails. Once the statement is bound, every call throws. A planner extension that disables
	//! optimizers has to leave statements of this type alone
	explicit LogicalPlanStatement(unique_ptr<LogicalOperator> plan_p)
	    : SQLStatement(StatementType::LOGICAL_PLAN_STATEMENT), plan(std::move(plan_p)),
	      optimizers(QueryOptimizers::Unknown()) {};
	//! A plan with the optimizers of the query that planned it. They are read here, from the binder of its
	//! planner. To be constructed after the last Optimizer of that planner ran on the plan: a statement that is
	//! constructed earlier misses the passes that ran afterwards, and the binder that binds it accepts a disable
	//! of a pass that has already rewritten the plan
	DUCKDB_API LogicalPlanStatement(unique_ptr<LogicalOperator> plan_p, const Binder &planner);

	unique_ptr<LogicalOperator> plan;
	//! What was disabled for the plan when it was planned, and which optimizers it may rely on. The binder that
	//! binds the statement continues with both (Binder::AdoptQueryOptimizers): what was disabled for the plan
	//! stays disabled, in addition to the settings and to what is disabled on that binder, and the optimizers
	//! the plan may rely on cannot be disabled anymore. With unchanged settings the plan is then optimized as
	//! its own planner would have optimized it. The record does not hold the settings: a disabled_optimizers
	//! that changes while the plan is held changes how it is optimized, as it does for a statement in flight.
	//! The record belongs to the plan as it was handed over: a plan that is taken out of the statement, changed
	//! by its planner and put back is not described by it
	const QueryOptimizers optimizers;

public:
	unique_ptr<SQLStatement> Copy() const override {
		throw NotImplementedException("PLAN_STATEMENT");
	}
	string ToString() const override {
		throw NotImplementedException("PLAN STATEMENT");
	}
};

} // namespace duckdb
