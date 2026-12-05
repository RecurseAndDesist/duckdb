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

class LogicalPlanStatement : public SQLStatement {
public:
	static constexpr const StatementType TYPE = StatementType::LOGICAL_PLAN_STATEMENT;

public:
	//! A plan whose planner is not known. Its optimizers are those of the settings, and none can be disabled for it
	explicit LogicalPlanStatement(unique_ptr<LogicalOperator> plan_p)
	    : LogicalPlanStatement(std::move(plan_p), QueryOptimizers::Unknown()) {};
	//! A plan with the optimizers of the query that planned it (Binder::GetQueryOptimizers of its planner)
	LogicalPlanStatement(unique_ptr<LogicalOperator> plan_p, const QueryOptimizers &optimizers_p)
	    : SQLStatement(StatementType::LOGICAL_PLAN_STATEMENT), plan(std::move(plan_p)), optimizers(optimizers_p) {};

	unique_ptr<LogicalOperator> plan;
	//! What was disabled for the plan when it was planned, and what it may rely on. The binder that binds the
	//! statement continues with both, so the plan is optimized as it would have been by its own planner
	QueryOptimizers optimizers;

public:
	unique_ptr<SQLStatement> Copy() const override {
		throw NotImplementedException("PLAN_STATEMENT");
	}
	string ToString() const override {
		throw NotImplementedException("PLAN STATEMENT");
	}
};

} // namespace duckdb
