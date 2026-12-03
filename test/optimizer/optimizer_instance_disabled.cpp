#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/planner.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

bool InstanceDisabledHasOperator(const LogicalOperator &op, LogicalOperatorType type) {
	if (op.type == type) {
		return true;
	}
	for (auto &child : op.children) {
		if (InstanceDisabledHasOperator(*child, type)) {
			return true;
		}
	}
	return false;
}

class InstanceDisabledDistinctFinder : public LogicalOperatorVisitor {
public:
	bool found = false;

protected:
	unique_ptr<Expression> VisitReplace(BoundAggregateExpression &expr, unique_ptr<Expression> *) override {
		if (expr.IsDistinct()) {
			found = true;
		}
		return nullptr;
	}
};

bool InstanceDisabledAggregatesDistinct(LogicalOperator &plan) {
	InstanceDisabledDistinctFinder finder;
	finder.VisitOperator(plan);
	return finder.found;
}

//! Plans and optimizes the query with an Optimizer of its own, with the given optimizers disabled for it
unique_ptr<LogicalOperator> InstanceDisabledOptimize(Connection &con, const string &query,
                                                     const vector<OptimizerType> &disabled) {
	Parser parser(*con.context);
	parser.ParseQuery(query);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	for (auto type : disabled) {
		optimizer.DisableOptimizer(type);
		REQUIRE(optimizer.OptimizerDisabled(type));
	}
	return optimizer.Optimize(std::move(planner.plan));
}

} // namespace

TEST_CASE("An optimizer disabled for one Optimizer stays enabled for the database", "[optimizer]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i::BIGINT a, (i % 100)::BIGINT b FROM range(10000) t(i)"));
	const string filter_query = "SELECT a FROM t WHERE b = 42";
	const string distinct_query = "SELECT count(DISTINCT a), count(DISTINCT b) FROM t";
	auto &config = DBConfig::GetConfig(*con.context);

	con.BeginTransaction();

	// a pass that Optimizer::RunOptimizer skips: the filter stays above the scan
	auto plan = InstanceDisabledOptimize(con, filter_query, {});
	REQUIRE(!InstanceDisabledHasOperator(*plan, LogicalOperatorType::LOGICAL_FILTER));
	plan = InstanceDisabledOptimize(con, filter_query, {OptimizerType::FILTER_PUSHDOWN});
	REQUIRE(InstanceDisabledHasOperator(*plan, LogicalOperatorType::LOGICAL_FILTER));

	// a pass that is not run through Optimizer::RunOptimizer: the rewriter of DISTINCT aggregates is told whether it
	// is disabled, and leaves the aggregates DISTINCT
	plan = InstanceDisabledOptimize(con, distinct_query, {});
	REQUIRE(!InstanceDisabledAggregatesDistinct(*plan));
	plan = InstanceDisabledOptimize(con, distinct_query, {OptimizerType::DISTINCT_AGGREGATE_REWRITE});
	REQUIRE(InstanceDisabledAggregatesDistinct(*plan));

	// the database's set is untouched, and an Optimizer created afterwards runs every pass
	REQUIRE(config.GetDisabledOptimizers().empty());
	REQUIRE(!Optimizer::OptimizerDisabled(*con.context, OptimizerType::FILTER_PUSHDOWN));
	plan = InstanceDisabledOptimize(con, filter_query, {});
	REQUIRE(!InstanceDisabledHasOperator(*plan, LogicalOperatorType::LOGICAL_FILTER));
	plan = InstanceDisabledOptimize(con, distinct_query, {});
	REQUIRE(!InstanceDisabledAggregatesDistinct(*plan));

	// the two sets add up: one pass disabled for the database, another for the Optimizer
	config.SetDisabledOptimizers({OptimizerType::DISTINCT_AGGREGATE_REWRITE});
	plan = InstanceDisabledOptimize(con, distinct_query, {OptimizerType::FILTER_PUSHDOWN});
	REQUIRE(InstanceDisabledAggregatesDistinct(*plan));
	plan = InstanceDisabledOptimize(con, filter_query, {OptimizerType::FILTER_PUSHDOWN});
	REQUIRE(InstanceDisabledHasOperator(*plan, LogicalOperatorType::LOGICAL_FILTER));
	plan = InstanceDisabledOptimize(con, filter_query, {});
	REQUIRE(!InstanceDisabledHasOperator(*plan, LogicalOperatorType::LOGICAL_FILTER));
	config.SetDisabledOptimizers({});

	con.Rollback();
}
