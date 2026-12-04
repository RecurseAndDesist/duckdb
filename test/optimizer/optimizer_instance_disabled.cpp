#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/binder.hpp"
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

//! Plans the query through a Planner whose binder has the given optimizers disabled before the statement is bound.
//! The plan is optimized by an Optimizer over that binder if asked, and is the bound plan otherwise
unique_ptr<LogicalOperator> BinderDisabledPlan(Connection &con, const string &query,
                                               const vector<OptimizerType> &disabled, bool optimize) {
	Parser parser(*con.context);
	parser.ParseQuery(query);
	Planner planner(*con.context);
	for (auto type : disabled) {
		planner.binder->DisableOptimizer(type);
	}
	planner.CreatePlan(std::move(parser.statements[0]));
	if (!optimize) {
		return std::move(planner.plan);
	}
	Optimizer optimizer(*planner.binder, *con.context);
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

TEST_CASE("The Optimizers of a binder share the optimizers disabled on it", "[optimizer]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i::BIGINT a, (i % 100)::BIGINT b FROM range(10000) t(i)"));
	const string filter_query = "SELECT a FROM t WHERE b = 42";
	const string distinct_query = "SELECT count(DISTINCT a), count(DISTINCT b) FROM t";
	auto &config = DBConfig::GetConfig(*con.context);

	con.BeginTransaction();

	// disabled on the binder before the statement is bound: the Optimizer over that binder skips the pass
	auto plan = BinderDisabledPlan(con, filter_query, {OptimizerType::FILTER_PUSHDOWN}, true);
	REQUIRE(InstanceDisabledHasOperator(*plan, LogicalOperatorType::LOGICAL_FILTER));
	plan = BinderDisabledPlan(con, distinct_query, {OptimizerType::DISTINCT_AGGREGATE_REWRITE}, true);
	REQUIRE(InstanceDisabledAggregatesDistinct(*plan));
	plan = BinderDisabledPlan(con, filter_query, {OptimizerType::DISTINCT_AGGREGATE_REWRITE}, true);
	REQUIRE(!InstanceDisabledHasOperator(*plan, LogicalOperatorType::LOGICAL_FILTER));

	// Planner::Optimize runs an Optimizer over the binder of the Planner
	{
		Parser parser(*con.context);
		parser.ParseQuery(filter_query);
		Planner planner(*con.context);
		planner.binder->DisableOptimizer(OptimizerType::FILTER_PUSHDOWN);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.Optimize();
		REQUIRE(InstanceDisabledHasOperator(*planner.plan, LogicalOperatorType::LOGICAL_FILTER));
	}

	// there is one set per query: the binder, its child binders and every Optimizer over them answer from it
	{
		Planner planner(*con.context);
		Optimizer first(*planner.binder, *con.context);
		Optimizer second(*planner.binder, *con.context);
		auto child_binder = Binder::CreateBinder(*con.context, planner.binder.get());
		REQUIRE(!first.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN));
		first.DisableOptimizer(OptimizerType::FILTER_PUSHDOWN);
		REQUIRE(planner.binder->OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN));
		REQUIRE(child_binder->OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN));
		REQUIRE(second.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN));
		REQUIRE(!second.OptimizerDisabled(OptimizerType::DELIMINATOR));
		child_binder->DisableOptimizer(OptimizerType::DELIMINATOR);
		REQUIRE(planner.binder->OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN));
		REQUIRE(second.OptimizerDisabled(OptimizerType::DELIMINATOR));

		// the binder of another query, the settings and the database's set do not see it
		Planner other_planner(*con.context);
		REQUIRE(!other_planner.binder->OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN));
		REQUIRE(!Optimizer::OptimizerDisabled(*con.context, OptimizerType::FILTER_PUSHDOWN));
		REQUIRE(config.GetDisabledOptimizers().empty());
	}

	// the binder answers for the settings as well
	config.SetDisabledOptimizers({OptimizerType::DISTINCT_AGGREGATE_REWRITE});
	{
		Planner planner(*con.context);
		REQUIRE(planner.binder->OptimizerDisabled(OptimizerType::DISTINCT_AGGREGATE_REWRITE));
		REQUIRE(!planner.binder->OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN));
	}
	config.SetDisabledOptimizers({});

	con.Rollback();
}
