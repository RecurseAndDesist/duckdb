#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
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

//! Whether the RIGHT join of the statement is planned as a LEFT join with its children swapped
bool BinderDisabledRightJoinIsLeft(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return op.Cast<LogicalComparisonJoin>().join_type == JoinType::LEFT;
	}
	for (auto &child : op.children) {
		if (BinderDisabledRightJoinIsLeft(*child)) {
			return true;
		}
	}
	return false;
}

//! Whether the correlated subquery of the statement is planned without a materialized domain of the outer rows
bool BinderDisabledNoDomain(LogicalOperator &op) {
	return !InstanceDisabledHasOperator(op, LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
}

struct BindTimeRewrite {
	OptimizerType type;
	string query;
	//! Whether the bound plan shows the rewrite
	bool (*rewritten)(LogicalOperator &plan);
};

vector<BindTimeRewrite> BindTimeRewrites() {
	const string right_join = "SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a";
	const string lateral_unnest = "SELECT l.a, x FROM l, LATERAL (SELECT unnest(l.xs) AS x) WHERE l.a > 5";
	const string exists_subquery = "SELECT a FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.a = t.a)";
	return {
	    // a RIGHT join is bound as a LEFT join with swapped children
	    {OptimizerType::BUILD_SIDE_PROBE_SIDE, right_join, BinderDisabledRightJoinIsLeft},
	    // an inner lateral join over an unnest is bound as an UNNEST over its left side ...
	    {OptimizerType::UNNEST_REWRITER, lateral_unnest, BinderDisabledNoDomain},
	    // ... which relies on the filter pushdown to move the filter on the left side below the UNNEST
	    {OptimizerType::FILTER_PUSHDOWN, lateral_unnest, BinderDisabledNoDomain},
	    // the domain of a correlated subquery is eliminated while its dependent join is planned
	    {OptimizerType::DELIMINATOR, exists_subquery, BinderDisabledNoDomain},
	};
}

void CreateBindTimeTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i::BIGINT a, (i % 100)::BIGINT b FROM range(10000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE u AS SELECT i::BIGINT a, (i % 10)::BIGINT b FROM range(100) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE l AS SELECT i::BIGINT a, [i, i + 1]::BIGINT[] xs FROM range(50) t(i)"));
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

TEST_CASE("An optimizer disabled on a binder is disabled while its statement is bound", "[optimizer]") {
	DuckDB db;
	Connection con(db);
	Connection other_con(db);
	CreateBindTimeTables(con);
	auto &config = DBConfig::GetConfig(*con.context);

	con.BeginTransaction();
	other_con.BeginTransaction();

	for (auto &rewrite : BindTimeRewrites()) {
		// the bound plan shows the rewrite, and does not with the optimizer disabled on the binder
		INFO(EnumUtil::ToString(rewrite.type) + ": " + rewrite.query);
		auto bound = BinderDisabledPlan(con, rewrite.query, {}, false);
		REQUIRE(rewrite.rewritten(*bound));
		auto disabled_bound = BinderDisabledPlan(con, rewrite.query, {rewrite.type}, false);
		REQUIRE(!rewrite.rewritten(*disabled_bound));
		auto disabled_optimized = BinderDisabledPlan(con, rewrite.query, {rewrite.type}, true);

		// disabled on the Optimizer after the statement was bound, the rewrite was applied already
		auto late = InstanceDisabledOptimize(con, rewrite.query, {rewrite.type});
		REQUIRE(late->ToString() != disabled_optimized->ToString());

		// while that binder exists the setting is untouched, and another connection binds with the rewrite
		{
			Planner planner(*con.context);
			planner.binder->DisableOptimizer(rewrite.type);
			REQUIRE(config.GetDisabledOptimizers().empty());
			REQUIRE(!Optimizer::OptimizerDisabled(*con.context, rewrite.type));
			auto result = other_con.Query("SELECT current_setting('disabled_optimizers')");
			REQUIRE(CHECK_COLUMN(result, 0, {""}));
			auto other_bound = BinderDisabledPlan(other_con, rewrite.query, {}, false);
			REQUIRE(rewrite.rewritten(*other_bound));
		}
		// and so does the next statement of this connection
		auto next_bound = BinderDisabledPlan(con, rewrite.query, {}, false);
		REQUIRE(rewrite.rewritten(*next_bound));
		REQUIRE(next_bound->ToString() == bound->ToString());

		// the plans are those of the disabled_optimizers setting, bound and optimized
		config.SetDisabledOptimizers({rewrite.type});
		auto setting_bound = BinderDisabledPlan(con, rewrite.query, {}, false);
		auto setting_optimized = BinderDisabledPlan(con, rewrite.query, {}, true);
		config.SetDisabledOptimizers({});
		REQUIRE(disabled_bound->ToString() == setting_bound->ToString());
		REQUIRE(disabled_optimized->ToString() == setting_optimized->ToString());
	}

	other_con.Rollback();
	con.Rollback();
}

TEST_CASE("An optimizer disabled on a binder is disabled for the statement of a PREPARE and an EXECUTE",
          "[optimizer]") {
	DuckDB db;
	Connection con(db);
	CreateBindTimeTables(con);
	auto &config = DBConfig::GetConfig(*con.context);

	for (auto &rewrite : BindTimeRewrites()) {
		REQUIRE_NO_FAIL(con.Query("PREPARE p AS " + rewrite.query));
		con.BeginTransaction();
		// PREPARE and EXECUTE plan their statement through a Planner of their own
		for (auto &statement : {"PREPARE q AS " + rewrite.query, string("EXECUTE p")}) {
			INFO(EnumUtil::ToString(rewrite.type) + ": " + statement);
			auto bound = BinderDisabledPlan(con, statement, {}, false);
			REQUIRE(rewrite.rewritten(*bound));
			auto disabled_bound = BinderDisabledPlan(con, statement, {rewrite.type}, false);
			REQUIRE(!rewrite.rewritten(*disabled_bound));
			REQUIRE(config.GetDisabledOptimizers().empty());
		}
		con.Rollback();
		REQUIRE_NO_FAIL(con.Query("DEALLOCATE p"));
	}
}
