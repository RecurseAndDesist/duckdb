#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include <algorithm>

namespace duckdb {

TableIndex GetMaxTableIndex(LogicalOperator &op) {
	TableIndex result(0);
	for (auto &child : op.children) {
		auto max_child_index = GetMaxTableIndex(*child);
		result = MaxValue<TableIndex>(result, max_child_index);
	}
	auto indexes = op.GetTableIndex();
	for (auto &index : indexes) {
		result = MaxValue<TableIndex>(result, index);
	}
	return result;
}

LogicalPlanStatement::LogicalPlanStatement(unique_ptr<LogicalOperator> plan_p, const Binder &planner)
    : SQLStatement(StatementType::LOGICAL_PLAN_STATEMENT), plan(std::move(plan_p)),
      optimizers(planner.GetQueryOptimizers()) {
}

BoundStatement Binder::Bind(LogicalPlanStatement &stmt) {
	if (parent) {
		throw InternalException("LogicalPlanStatement should be bound in root binder");
	}
	// the plan is optimized with the optimizers of the query that planned it. This can refuse what was disabled
	// on this binder, so it comes before the plan is taken out of the statement
	AdoptQueryOptimizers(stmt.optimizers);

	BoundStatement result;
	result.types = stmt.plan->types;
	for (idx_t i = 0; i < result.types.size(); i++) {
		result.names.emplace_back(StringUtil::Format("col%d", i));
	}
	result.plan = std::move(stmt.plan);

	auto &properties = GetStatementProperties();
	properties.return_type = StatementReturnType::QUERY_RESULT; // TODO could also be something else

	global_binder_state->bound_tables = GetMaxTableIndex(*result.plan).index + 1;
	return result;
}

} // namespace duckdb
