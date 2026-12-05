#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator_extension.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

// These tests are C++ because Binder::DisableOptimizer has no SQL surface: it is called by the code that plans a
// statement. Here that is a planner extension, an optimizer extension and the owner of a Planner. What the
// statements return and their plans are read through SQL where SQL shows them.

namespace {

enum class DisableAt : uint8_t { NEVER, PRE_BIND, POST_BIND, PRE_OPTIMIZE };

//! What the extension hooks of these tests disable for the statements they see
struct DisableRequest {
	DisableAt at = DisableAt::NEVER;
	set<OptimizerType> types;
	//! Only for statements of this type, as the pre-bind hook sees them. INVALID_STATEMENT: for every statement
	StatementType statement_type = StatementType::INVALID_STATEMENT;
	//! Only for a bound plan with a join, as the post-bind hook sees it
	bool joins_only = false;
	//! The pre-bind hook defers a SELECT with parameters until their values are supplied
	bool defer_parameters = false;
	//! The pre-bind hook fails with a BinderException of its own
	bool fail = false;
};

DisableRequest request;

void DisableOptimizers(Binder &binder) {
	for (auto type : request.types) {
		binder.DisableOptimizer(type);
	}
}

void DisablePreBind(PlannerExtensionInput &input, SQLStatement &statement) {
	if (request.defer_parameters && statement.type == StatementType::SELECT_STATEMENT &&
	    !statement.named_param_map.empty() && input.binder.GetParameters()->GetParameterData().empty()) {
		throw ParameterNotResolvedException();
	}
	if (request.fail) {
		throw BinderException("error of the planner extension");
	}
	if (request.at != DisableAt::PRE_BIND) {
		return;
	}
	if (request.statement_type != StatementType::INVALID_STATEMENT && statement.type != request.statement_type) {
		return;
	}
	DisableOptimizers(input.binder);
}

bool ContainsJoin(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return true;
	}
	for (auto &child : op.children) {
		if (ContainsJoin(*child)) {
			return true;
		}
	}
	return false;
}

void DisablePostBind(PlannerExtensionInput &input, BoundStatement &statement) {
	if (request.at != DisableAt::POST_BIND) {
		return;
	}
	if (request.joins_only && !ContainsJoin(*statement.plan)) {
		return;
	}
	DisableOptimizers(input.binder);
}

void DisablePreOptimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &) {
	if (request.at == DisableAt::PRE_OPTIMIZE) {
		DisableOptimizers(input.optimizer.binder);
	}
}

//! The plans that the Optimizer has handed to its extensions since the last reset, in the order of its runs. This
//! is how a plan is read where an EXPLAIN does not show it, and how a run of the Optimizer is noticed: there is
//! none for an EXECUTE that uses the plan of its PREPARE again
vector<string> optimized_plans;

void RecordOptimizedPlan(OptimizerExtensionInput &, unique_ptr<LogicalOperator> &plan) {
	optimized_plans.push_back(plan->ToString());
}

//! The error of a DisableOptimizer call for an optimizer that the query has used
const string REFUSED = "can no longer be disabled for this query";

ExceptionMatcher<Catch::Matchers::StdString::ContainsMatcher> Refused() {
	return ExceptionMatches(ExceptionType::BINDER, Catch::Contains(REFUSED));
}

void RegisterDisablingExtensions(DBConfig &config) {
	PlannerExtension planner_extension;
	planner_extension.pre_bind_function = DisablePreBind;
	planner_extension.post_bind_function = DisablePostBind;
	PlannerExtension::Register(config, planner_extension);
	OptimizerExtension optimizer_extension;
	optimizer_extension.pre_optimize_function = DisablePreOptimize;
	optimizer_extension.optimize_function = RecordOptimizedPlan;
	OptimizerExtension::Register(config, std::move(optimizer_extension));
}

//! The result of the query as text, or its error
string Run(Connection &con, const string &query) {
	auto result = con.Query(query);
	return result->HasError() ? "ERROR: " + result->GetError() : result->ToString();
}

//! The unoptimized, the optimized and the physical plan of the query, as JSON
string Plans(Connection &con, const string &query) {
	return Run(con, "EXPLAIN (FORMAT JSON) " + query);
}

//! Runs the query with the optimizers disabled for it by an extension hook
string RunDisabled(Connection &con, const string &query, DisableAt at, set<OptimizerType> types,
                   StatementType statement_type = StatementType::INVALID_STATEMENT) {
	request.at = at;
	request.types = std::move(types);
	request.statement_type = statement_type;
	auto result = Run(con, query);
	request = DisableRequest();
	return result;
}

//! Runs the query with the optimizers disabled by the disabled_optimizers setting
string RunWithSetting(Connection &con, const string &query, set<OptimizerType> types) {
	auto &config = DBConfig::GetConfig(*con.context);
	config.SetDisabledOptimizers(std::move(types));
	auto result = Run(con, query);
	config.SetDisabledOptimizers({});
	return result;
}

void CreateTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("SET explain_output = 'all'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i::BIGINT a, (i % 7)::BIGINT b FROM range(40) r(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE u AS SELECT (i * 3)::BIGINT a, (i % 2)::BIGINT b FROM range(8) r(i)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO u VALUES (NULL, 1), (3, 5), (100, NULL)"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE l AS SELECT i::BIGINT a, [i, i + 1, NULL]::BIGINT[] xs FROM range(9) r(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE guarded(id INTEGER, s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO guarded VALUES (1, '[1, 2]'), (2, 'not a list')"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW right_view AS SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO right_macro() AS TABLE SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW unnest_view AS SELECT l.a, x FROM l, LATERAL (SELECT unnest(l.xs) AS x)"));
}

struct DisabledCase {
	OptimizerType type;
	string query;
};

const string GUARDED_UNNEST =
    "SELECT id, v FROM guarded, UNNEST(CAST(s AS INTEGER[])) AS u(v) WHERE s LIKE '[%' ORDER BY ALL";

//! Statements whose plan depends on the optimizer. The first four optimizers are asked about while the statement is
//! planned, before its plan reaches the Optimizer
vector<DisabledCase> DisabledCases() {
	return {
	    // a RIGHT join is bound as a LEFT join with swapped children: at the top, in a view, in a table macro, in a
	    // CTE and in a subquery
	    {OptimizerType::BUILD_SIDE_PROBE_SIDE, "SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a ORDER BY ALL"},
	    {OptimizerType::BUILD_SIDE_PROBE_SIDE, "SELECT * FROM right_view ORDER BY ALL"},
	    {OptimizerType::BUILD_SIDE_PROBE_SIDE, "SELECT * FROM right_macro() ORDER BY ALL"},
	    {OptimizerType::BUILD_SIDE_PROBE_SIDE,
	     "WITH c AS (SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a) SELECT count(*), count(b), sum(a) FROM c"},
	    {OptimizerType::BUILD_SIDE_PROBE_SIDE,
	     "SELECT a FROM t WHERE a IN (SELECT t.a + u.b FROM u RIGHT JOIN t ON t.a = u.a) ORDER BY ALL"},
	    // an inner lateral join over an unnest is planned as an UNNEST over its left side ...
	    {OptimizerType::UNNEST_REWRITER,
	     "SELECT l.a, x FROM l, LATERAL (SELECT unnest(l.xs) AS x) WHERE l.a > 5 ORDER BY ALL"},
	    {OptimizerType::UNNEST_REWRITER, "SELECT * FROM unnest_view WHERE a > 5 ORDER BY ALL"},
	    // ... which relies on the filter pushdown to move a filter on the left side below the UNNEST
	    {OptimizerType::FILTER_PUSHDOWN,
	     "SELECT l.a, x FROM l, LATERAL (SELECT unnest(l.xs) AS x) WHERE l.a > 5 ORDER BY ALL"},
	    {OptimizerType::FILTER_PUSHDOWN, "SELECT * FROM unnest_view WHERE a > 5 ORDER BY ALL"},
	    // the domain of a correlated subquery is eliminated while its dependent join is planned
	    {OptimizerType::DELIMINATOR, "SELECT a FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.a = t.a) ORDER BY ALL"},
	    {OptimizerType::DELIMINATOR,
	     "SELECT a, (SELECT sum(u.b) FROM u WHERE u.a = t.a) FROM t WHERE a < 20 ORDER BY ALL"},
	    // an optimizer that only the Optimizer asks about
	    {OptimizerType::DISTINCT_AGGREGATE_REWRITE, "SELECT count(DISTINCT a), count(DISTINCT b) FROM t"},
	};
}

//! Whether the optimizer is asked about while a statement is planned, with the default settings
bool AskedWhilePlanning(OptimizerType type) {
	return type != OptimizerType::DISTINCT_AGGREGATE_REWRITE;
}

//! A statement whose plan depends on an optimizer that only the Optimizer asks about, and whose rows do not
const string DISTINCT_COUNTS = "SELECT count(DISTINCT a), count(DISTINCT b) FROM t";

} // namespace

TEST_CASE("An optimizer disabled on a binder is disabled for the query of that binder only", "[optimizer]") {
	DuckDB db;
	Connection con(db);
	CreateTables(con);
	auto &context = *con.context;
	auto &config = DBConfig::GetConfig(context);
	const auto pushdown = OptimizerType::FILTER_PUSHDOWN;
	const auto deliminator = OptimizerType::DELIMINATOR;

	con.BeginTransaction();

	// there is one set per query: its binders and the Optimizers over them answer from it
	{
		Planner planner(context);
		auto child_binder = Binder::CreateBinder(context, planner.binder.get());
		planner.binder->DisableOptimizer(pushdown);
		child_binder->DisableOptimizer(deliminator);
		Optimizer first(*planner.binder, context);
		Optimizer second(*child_binder, context);
		for (auto type : {pushdown, deliminator}) {
			REQUIRE(planner.binder->OptimizerDisabled(type));
			REQUIRE(child_binder->OptimizerDisabled(type));
			REQUIRE(first.OptimizerDisabled(type));
			REQUIRE(second.OptimizerDisabled(type));
		}
		REQUIRE(!first.OptimizerDisabled(OptimizerType::JOIN_ORDER));

		// the binder of another query, the settings and the database's set do not see it
		Planner other_planner(context);
		REQUIRE(!other_planner.binder->OptimizerDisabled(pushdown));
		REQUIRE(!Optimizer::OptimizerDisabled(context, pushdown));
		REQUIRE(config.GetDisabledOptimizers().empty());
	}

	// the binder answers for the settings as well
	config.SetDisabledOptimizers({deliminator});
	{
		Planner planner(context);
		REQUIRE(planner.binder->OptimizerDisabled(deliminator));
		REQUIRE(!planner.binder->OptimizerDisabled(pushdown));
	}
	config.SetDisabledOptimizers({});

	// an answer that was given stays: an optimizer the query was told is enabled cannot be disabled for it anymore
	{
		Planner planner(context);
		REQUIRE(!planner.binder->OptimizerDisabled(pushdown));
		REQUIRE_THROWS_MATCHES(planner.binder->DisableOptimizer(pushdown), std::exception, Refused());
		REQUIRE(!planner.binder->OptimizerDisabled(pushdown));
		// another optimizer can, and again after the query was told that it is disabled
		planner.binder->DisableOptimizer(deliminator);
		REQUIRE(planner.binder->OptimizerDisabled(deliminator));
		planner.binder->DisableOptimizer(deliminator);
		REQUIRE(planner.binder->OptimizerDisabled(deliminator));
	}
	// an optimizer that the settings disabled when the query asked can
	config.SetDisabledOptimizers({pushdown});
	{
		Planner planner(context);
		REQUIRE(planner.binder->OptimizerDisabled(pushdown));
		config.SetDisabledOptimizers({});
		planner.binder->DisableOptimizer(pushdown);
		REQUIRE(planner.binder->OptimizerDisabled(pushdown));
	}
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer = false"));
	{
		Planner planner(context);
		REQUIRE(planner.binder->OptimizerDisabled(pushdown));
		planner.binder->DisableOptimizer(pushdown);
	}
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer = true"));

	// every optimizer can be disabled, and nothing else
	{
		Planner planner(context);
		for (auto &name : ListAllOptimizers()) {
			auto type = OptimizerTypeFromString(name);
			planner.binder->DisableOptimizer(type);
			REQUIRE(planner.binder->OptimizerDisabled(type));
		}
		// QueryOptimizers::CAPACITY is the first value that the sets of the query do not hold. Asked after INVALID,
		// whose answer is recorded in the first bit of the record: an ask that reached beyond the disabled set
		// would read that bit
		for (auto type : {OptimizerType::INVALID, static_cast<OptimizerType>(QueryOptimizers::CAPACITY),
		                  static_cast<OptimizerType>(100), static_cast<OptimizerType>(100000)}) {
			REQUIRE_THROWS_MATCHES(planner.binder->DisableOptimizer(type), std::exception,
			                       ExceptionMatches(ExceptionType::BINDER, Catch::Contains("is not an optimizer")));
			REQUIRE(!planner.binder->OptimizerDisabled(type));
		}
		// the largest optimizer fits
		idx_t largest = 0;
		for (auto &name : ListAllOptimizers()) {
			largest = MaxValue<idx_t>(largest, static_cast<idx_t>(OptimizerTypeFromString(name)));
		}
		REQUIRE(largest < QueryOptimizers::CAPACITY);
		// the capacity is asserted at compile time against the list of optimizers. Every enumerator of OptimizerType
		// is in that list, so the assertion covers the enum: EnumUtil is generated from the enum and knows them all
		for (idx_t value = 1; value < 8 * QueryOptimizers::CAPACITY; value++) {
			auto type = static_cast<OptimizerType>(value);
			bool is_enumerator = true;
			try {
				EnumUtil::ToChars(type);
			} catch (std::exception &) {
				is_enumerator = false;
			}
			INFO(value);
			REQUIRE(is_enumerator == OptimizerTypeIsValid(type));
		}
	}

	// the owner of a Planner disables before the statement is planned. Planner::Optimize and an Optimizer of the
	// caller over the binder give the plan of the setting, and the next Planner is not affected
	for (auto &test : DisabledCases()) {
		INFO(EnumUtil::ToString(test.type) + ": " + test.query);
		auto plan = [&](bool disable, bool own_optimizer) {
			Parser parser(context);
			parser.ParseQuery(test.query);
			Planner planner(context);
			if (disable) {
				planner.binder->DisableOptimizer(test.type);
			}
			planner.CreatePlan(std::move(parser.statements[0]));
			auto bound = planner.plan->ToString();
			if (own_optimizer) {
				Optimizer optimizer(*planner.binder, context);
				planner.plan = optimizer.Optimize(std::move(planner.plan));
			} else {
				planner.Optimize();
			}
			if (disable) {
				// the statement is planned: the optimizers it used can no longer be disabled
				REQUIRE_THROWS_MATCHES(planner.binder->DisableOptimizer(OptimizerType::JOIN_ORDER), std::exception,
				                       Refused());
			}
			return bound + planner.plan->ToString();
		};
		auto enabled = plan(false, false);
		auto disabled = plan(true, false);
		REQUIRE(disabled != enabled);
		REQUIRE(plan(true, true) == disabled);
		REQUIRE(plan(false, true) == enabled);
		config.SetDisabledOptimizers({test.type});
		auto setting = plan(false, false);
		config.SetDisabledOptimizers({});
		REQUIRE(disabled == setting);
	}

	con.Rollback();
}

TEST_CASE("A planner extension disables an optimizer for the statement it is called for", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);
	auto &config = DBConfig::GetConfig(*con.context);

	// with and without the rewrite of delim joins to CTEs, which decides where the DELIMINATOR is asked about
	for (auto &delim_join_as_cte : {"true", "false"}) {
		REQUIRE_NO_FAIL(con.Query(string("SET delim_join_as_cte = ") + delim_join_as_cte));
		for (auto &test : DisabledCases()) {
			INFO(EnumUtil::ToString(test.type) + ", delim_join_as_cte " + delim_join_as_cte + ": " + test.query);
			auto rows = Run(con, test.query);
			auto plans = Plans(con, test.query);
			REQUIRE(rows.find("ERROR") == string::npos);

			// disabled in the pre-bind hook, the statement has the plans it has under the setting and the same rows
			auto disabled_rows = RunDisabled(con, test.query, DisableAt::PRE_BIND, {test.type});
			auto disabled_plans =
			    RunDisabled(con, "EXPLAIN (FORMAT JSON) " + test.query, DisableAt::PRE_BIND, {test.type});
			REQUIRE(disabled_plans == RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + test.query, {test.type}));
			REQUIRE(disabled_plans != plans);
			REQUIRE(disabled_rows == RunWithSetting(con, test.query, {test.type}));
			REQUIRE(disabled_rows == rows);

			// the setting is untouched and the next statement is planned with the optimizer
			REQUIRE(config.GetDisabledOptimizers().empty());
			REQUIRE(Plans(con, test.query) == plans);
		}
	}
	REQUIRE_NO_FAIL(con.Query("RESET delim_join_as_cte"));

	// several optimizers for one statement
	const string right_join = "SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a WHERE t.b = 3 ORDER BY ALL";
	set<OptimizerType> both {OptimizerType::BUILD_SIDE_PROBE_SIDE, OptimizerType::FILTER_PUSHDOWN};
	auto disabled_plans = RunDisabled(con, "EXPLAIN (FORMAT JSON) " + right_join, DisableAt::PRE_BIND, both);
	REQUIRE(disabled_plans == RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + right_join, both));
	REQUIRE(disabled_plans !=
	        RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + right_join, {OptimizerType::FILTER_PUSHDOWN}));
	REQUIRE(RunDisabled(con, right_join, DisableAt::PRE_BIND, both) == Run(con, right_join));

	// what is disabled for the statement adds to the setting: the plans are those of the union, and neither those
	// of the setting nor those of the statement's set alone
	const string filtered_counts =
	    "EXPLAIN (FORMAT JSON) SELECT count(DISTINCT a), count(DISTINCT b) FROM t WHERE b < 5";
	const auto rewrite = OptimizerType::DISTINCT_AGGREGATE_REWRITE;
	const auto pushdown = OptimizerType::FILTER_PUSHDOWN;
	config.SetDisabledOptimizers({pushdown});
	disabled_plans = RunDisabled(con, filtered_counts, DisableAt::PRE_BIND, {rewrite});
	config.SetDisabledOptimizers({});
	REQUIRE(disabled_plans == RunWithSetting(con, filtered_counts, {rewrite, pushdown}));
	REQUIRE(disabled_plans != RunWithSetting(con, filtered_counts, {rewrite}));
	REQUIRE(disabled_plans != RunWithSetting(con, filtered_counts, {pushdown}));
}

TEST_CASE("An optimizer that a query has used cannot be disabled for it anymore", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);

	// the lateral unnest is planned over its left rows because the filter pushdown follows: the filter guards the
	// cast. Disabled before the statement is planned, the join is kept. Disabled afterwards, the statement is
	// refused instead of evaluating the cast for the row that the filter removes
	auto result = con.Query(GUARDED_UNNEST);
	REQUIRE(CHECK_COLUMN(result, 0, {1, 1}));
	REQUIRE(CHECK_COLUMN(result, 1, {1, 2}));
	auto rows = result->ToString();
	REQUIRE(RunDisabled(con, GUARDED_UNNEST, DisableAt::PRE_BIND, {OptimizerType::FILTER_PUSHDOWN}) == rows);
	REQUIRE(RunWithSetting(con, GUARDED_UNNEST, {OptimizerType::FILTER_PUSHDOWN}) == rows);
	for (auto type : {OptimizerType::FILTER_PUSHDOWN, OptimizerType::UNNEST_REWRITER}) {
		// the post-bind hook runs before the lateral join is planned, the hook of the Optimizer after it
		REQUIRE(RunDisabled(con, GUARDED_UNNEST, DisableAt::POST_BIND, {type}) == rows);
		REQUIRE(RunDisabled(con, GUARDED_UNNEST, DisableAt::PRE_OPTIMIZE, {type}).find(REFUSED) != string::npos);
	}
	REQUIRE(Run(con, GUARDED_UNNEST) == rows);

	// a statement without such a join did not ask before the Optimizer: its hook disables the pushdown
	const string filter = "SELECT a FROM t WHERE b = 3 ORDER BY ALL";
	auto disabled_plans =
	    RunDisabled(con, "EXPLAIN (FORMAT JSON) " + filter, DisableAt::PRE_OPTIMIZE, {OptimizerType::FILTER_PUSHDOWN});
	REQUIRE(disabled_plans == RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + filter, {OptimizerType::FILTER_PUSHDOWN}));
	REQUIRE(disabled_plans != Plans(con, filter));
	// the hook itself runs as an optimizer
	REQUIRE(RunDisabled(con, filter, DisableAt::PRE_OPTIMIZE, {OptimizerType::EXTENSION}).find(REFUSED) !=
	        string::npos);

	// a statement asks about the deliminator when one of its delim joins is rewritten to a CTE. Without that
	// rewrite, and for a statement without a delim join, the Optimizer is the first to ask, after its hook
	const string exists = "SELECT a FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.a = t.a) ORDER BY ALL";
	REQUIRE(RunDisabled(con, exists, DisableAt::PRE_OPTIMIZE, {OptimizerType::DELIMINATOR}).find(REFUSED) !=
	        string::npos);
	disabled_plans =
	    RunDisabled(con, "EXPLAIN (FORMAT JSON) " + filter, DisableAt::PRE_OPTIMIZE, {OptimizerType::DELIMINATOR});
	REQUIRE(disabled_plans.find("ERROR") == string::npos);
	REQUIRE(disabled_plans == RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + filter, {OptimizerType::DELIMINATOR}));
	REQUIRE_NO_FAIL(con.Query("SET delim_join_as_cte = false"));
	disabled_plans =
	    RunDisabled(con, "EXPLAIN (FORMAT JSON) " + exists, DisableAt::PRE_OPTIMIZE, {OptimizerType::DELIMINATOR});
	REQUIRE(disabled_plans == RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + exists, {OptimizerType::DELIMINATOR}));
	REQUIRE(disabled_plans != Plans(con, exists));
	REQUIRE(RunDisabled(con, exists, DisableAt::PRE_OPTIMIZE, {OptimizerType::DELIMINATOR}) == Run(con, exists));
	REQUIRE_NO_FAIL(con.Query("RESET delim_join_as_cte"));

	// the RIGHT join is swapped while the statement is bound, the other rewrites follow the post-bind hook
	const string right_join = "SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a ORDER BY ALL";
	REQUIRE(RunDisabled(con, right_join, DisableAt::POST_BIND, {OptimizerType::BUILD_SIDE_PROBE_SIDE}).find(REFUSED) !=
	        string::npos);
	REQUIRE(RunDisabled(con, filter, DisableAt::POST_BIND, {OptimizerType::BUILD_SIDE_PROBE_SIDE}) == Run(con, filter));
	for (auto &test : DisabledCases()) {
		if (test.type == OptimizerType::BUILD_SIDE_PROBE_SIDE) {
			continue;
		}
		INFO(EnumUtil::ToString(test.type) + ": " + test.query);
		auto post_bind_plans =
		    RunDisabled(con, "EXPLAIN (FORMAT JSON) " + test.query, DisableAt::POST_BIND, {test.type});
		REQUIRE(post_bind_plans.find("ERROR") == string::npos);
		REQUIRE(post_bind_plans == RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + test.query, {test.type}));
	}
}

TEST_CASE("The statement of a PREPARE and an EXECUTE is planned with the optimizers disabled for the query",
          "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);

	for (auto &test : DisabledCases()) {
		INFO(EnumUtil::ToString(test.type) + ": " + test.query);
		REQUIRE_NO_FAIL(con.Query("PREPARE prepared AS " + test.query));
		auto rows = Run(con, "EXECUTE prepared");
		auto plans = Plans(con, "EXECUTE prepared");
		auto setting_plans = RunWithSetting(con, "EXPLAIN (FORMAT JSON) EXECUTE prepared", {test.type});
		REQUIRE(setting_plans != plans);
		REQUIRE(rows == Run(con, test.query));

		// PREPARE and EXECUTE plan their statement through a Planner of their own, for which the planner extension
		// is called again. Disabled for the query (the EXECUTE, the EXPLAIN around it), the optimizer is disabled
		// for the nested statement
		REQUIRE(RunDisabled(con, "EXPLAIN (FORMAT JSON) EXECUTE prepared", DisableAt::PRE_BIND, {test.type},
		                    StatementType::EXPLAIN_STATEMENT) == setting_plans);
		REQUIRE(RunDisabled(con, "EXECUTE prepared", DisableAt::PRE_BIND, {test.type},
		                    StatementType::EXECUTE_STATEMENT) == rows);
		// disabled for the nested statement (the SELECT), it is disabled for the query that the Optimizer runs on
		REQUIRE(RunDisabled(con, "EXPLAIN (FORMAT JSON) EXECUTE prepared", DisableAt::PRE_BIND, {test.type},
		                    StatementType::SELECT_STATEMENT) == setting_plans);
		REQUIRE(RunDisabled(con, "EXECUTE prepared", DisableAt::PRE_BIND, {test.type},
		                    StatementType::SELECT_STATEMENT) == rows);
		// the same for the statement of a PREPARE
		auto prepare_plans = Plans(con, "PREPARE other AS " + test.query);
		auto prepare_setting_plans =
		    RunWithSetting(con, "EXPLAIN (FORMAT JSON) PREPARE other AS " + test.query, {test.type});
		// the Optimizer does not see the statement of a PREPARE that reads a table: every EXECUTE plans it again
		REQUIRE((prepare_setting_plans != prepare_plans) == AskedWhilePlanning(test.type));
		for (auto statement_type : {StatementType::EXPLAIN_STATEMENT, StatementType::SELECT_STATEMENT}) {
			REQUIRE(RunDisabled(con, "EXPLAIN (FORMAT JSON) PREPARE other AS " + test.query, DisableAt::PRE_BIND,
			                    {test.type}, statement_type) == prepare_setting_plans);
		}

		// the next EXECUTE is planned with the optimizer
		REQUIRE(Plans(con, "EXECUTE prepared") == plans);
		REQUIRE_NO_FAIL(con.Query("DEALLOCATE prepared"));
	}

	// an EXECUTE that uses the plan of its PREPARE again does not run the Optimizer, under the setting and with a
	// set of its own alike: what was disabled for the PREPARE holds, and what is disabled for the EXECUTE does not
	// reach the stored plan. A statement without parameters that reads no table is such a statement
	const set<OptimizerType> rewrite {OptimizerType::DISTINCT_AGGREGATE_REWRITE};
	const string constant = "SELECT count(DISTINCT a), count(DISTINCT b) FROM (VALUES (1, 2), (1, 3), (4, 3)) v(a, b)";
	// the plans that the Optimizer produces while the statement runs
	auto optimized = [&](const std::function<string()> &run) {
		optimized_plans.clear();
		auto result = run();
		REQUIRE(result.find("ERROR") == string::npos);
		return optimized_plans;
	};
	auto prepare_plans = optimized([&]() { return Run(con, "PREPARE stored AS " + constant); });
	REQUIRE(prepare_plans.size() == 1);
	auto rows = Run(con, "EXECUTE stored");
	REQUIRE_NO_FAIL(con.Query("DEALLOCATE stored"));
	auto setting_plans = optimized([&]() { return RunWithSetting(con, "PREPARE stored AS " + constant, rewrite); });
	REQUIRE(setting_plans != prepare_plans);
	REQUIRE(Run(con, "EXECUTE stored") == rows);
	REQUIRE_NO_FAIL(con.Query("DEALLOCATE stored"));
	auto disabled_prepare_plans = optimized([&]() {
		return RunDisabled(con, "PREPARE stored AS " + constant, DisableAt::PRE_BIND, rewrite,
		                   StatementType::SELECT_STATEMENT);
	});
	REQUIRE(disabled_prepare_plans == setting_plans);
	REQUIRE(optimized([&]() { return Run(con, "EXECUTE stored"); }).empty());
	REQUIRE(optimized([&]() { return RunDisabled(con, "EXECUTE stored", DisableAt::PRE_BIND, rewrite); }).empty());
	REQUIRE(optimized([&]() { return RunWithSetting(con, "EXECUTE stored", rewrite); }).empty());
	REQUIRE(Run(con, "EXECUTE stored") == rows);
	// a statement that reads a table is planned again by every EXECUTE
	REQUIRE_NO_FAIL(con.Query("PREPARE planned_again AS " + DISTINCT_COUNTS));
	REQUIRE(optimized([&]() { return Run(con, "EXECUTE planned_again"); }).size() == 1);

	// the planner of the nested statement asks for the query. The lateral unnest of the nested statement was planned
	// with the filter pushdown enabled, so the binder of the PREPARE or the EXECUTE around it refuses to disable it
	auto &context = *con.context;
	REQUIRE_NO_FAIL(con.Query("PREPARE guarded_unnest AS " + GUARDED_UNNEST));
	REQUIRE_NO_FAIL(con.Query("PREPARE filter AS SELECT a FROM t WHERE b = 3"));
	con.BeginTransaction();
	for (auto &query : {"PREPARE other AS " + GUARDED_UNNEST, string("EXECUTE guarded_unnest")}) {
		Parser parser(context);
		parser.ParseQuery(query);
		Planner planner(context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE_THROWS_MATCHES(planner.binder->DisableOptimizer(OptimizerType::FILTER_PUSHDOWN), std::exception,
		                       Refused());
	}
	// a nested statement without such a join did not ask
	for (auto &query : {"PREPARE other AS SELECT a FROM t WHERE b = 3", "EXECUTE filter"}) {
		Parser parser(context);
		parser.ParseQuery(query);
		Planner planner(context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.binder->DisableOptimizer(OptimizerType::FILTER_PUSHDOWN);
		REQUIRE(planner.binder->OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN));
	}
	// a statement that is nested twice asks for the outermost one
	{
		Parser parser(context);
		parser.ParseQuery("PREPARE other AS " + GUARDED_UNNEST);
		auto prepare = make_uniq<PrepareStatement>();
		prepare->name = Identifier("outermost");
		prepare->statement = std::move(parser.statements[0]);
		Planner planner(context);
		planner.CreatePlan(std::move(prepare));
		REQUIRE_THROWS_MATCHES(planner.binder->DisableOptimizer(OptimizerType::FILTER_PUSHDOWN), std::exception,
		                       Refused());
	}
	con.Rollback();
}

TEST_CASE("A late call is refused only for the optimizers that the plan of the query depends on", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE m AS SELECT * FROM (VALUES (1, 5, 1), (1, 5, 1), (1, 6, 0), (2, 7, 1), "
	                          "(2, 8, 1), (2, 8, 0), (2, 8, 0), (NULL, NULL, 1)) v(g, x, w)"));

	// the call is accepted, and the statement has the plans and the rows that it has under the setting
	auto accepted = [&](const string &query, DisableAt at, OptimizerType type) {
		INFO(EnumUtil::ToString(type) + ": " + query);
		auto plans = RunDisabled(con, "EXPLAIN (FORMAT JSON) " + query, at, {type});
		REQUIRE(plans.find("ERROR") == string::npos);
		REQUIRE(plans == RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + query, {type}));
		auto rows = RunDisabled(con, query, at, {type});
		REQUIRE(rows.find("ERROR") == string::npos);
		REQUIRE(rows == RunWithSetting(con, query, {type}));
	};
	auto refused = [&](const string &query, DisableAt at, OptimizerType type) {
		INFO(EnumUtil::ToString(type) + ": " + query);
		REQUIRE(RunDisabled(con, query, at, {type}).find(REFUSED) != string::npos);
	};
	const auto late = DisableAt::PRE_OPTIMIZE;

	// a statement without a delim join does not ask about the deliminator before the Optimizer
	for (auto &query : {"SELECT 1", "SELECT a FROM t WHERE b = 3 ORDER BY ALL"}) {
		accepted(query, late, OptimizerType::DELIMINATOR);
	}
	refused("SELECT a FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.a = t.a) ORDER BY ALL", late,
	        OptimizerType::DELIMINATOR);

	// an inner lateral join asks about the unnest rewriter and the filter pushdown if it is planned as an UNNEST over
	// its left rows with them: not without an unnest, and not with a right side that the rewrite leaves alone
	for (auto type : {OptimizerType::UNNEST_REWRITER, OptimizerType::FILTER_PUSHDOWN}) {
		accepted("SELECT * FROM t, LATERAL (SELECT t.a + 1) s WHERE t.b = 3 ORDER BY ALL", late, type);
		accepted("SELECT l.a, x FROM l, LATERAL (SELECT unnest(l.xs) AS x LIMIT 2) WHERE l.a > 5 ORDER BY ALL", late,
		         type);
		refused("SELECT l.a, x FROM l, LATERAL (SELECT unnest(l.xs) AS x) WHERE l.a > 5 ORDER BY ALL", late, type);
	}
	// the rewrite needs both optimizers and asks about them together. With one of them disabled the join is kept and
	// the plan does not depend on the other one, which can still be disabled: in either order, with the first one
	// disabled by the setting or for the query
	const string lateral_unnest = "SELECT l.a, x FROM l, LATERAL (SELECT unnest(l.xs) AS x) WHERE l.a > 5 ORDER BY ALL";
	const set<OptimizerType> both {OptimizerType::UNNEST_REWRITER, OptimizerType::FILTER_PUSHDOWN};
	auto &context = *con.context;
	auto &config = DBConfig::GetConfig(context);
	auto both_plans = RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + lateral_unnest, both);
	for (auto first : both) {
		auto second =
		    first == OptimizerType::UNNEST_REWRITER ? OptimizerType::FILTER_PUSHDOWN : OptimizerType::UNNEST_REWRITER;
		INFO(EnumUtil::ToString(first) + " before " + EnumUtil::ToString(second));
		config.SetDisabledOptimizers({first});
		auto plans = RunDisabled(con, "EXPLAIN (FORMAT JSON) " + lateral_unnest, late, {second});
		config.SetDisabledOptimizers({});
		REQUIRE(plans == both_plans);

		con.BeginTransaction();
		Parser parser(context);
		parser.ParseQuery(lateral_unnest);
		Planner planner(context);
		planner.binder->DisableOptimizer(first);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.binder->DisableOptimizer(second);
		REQUIRE(planner.binder->OptimizerDisabled(second));
		con.Rollback();
	}

	// the Optimizer lowers mode, entropy and histogram before it calls its extensions. The lowering moves a FILTER
	// of an ungrouped aggregate into the input, which is a part of the filter pushdown and uses the expression
	// rewriter. Without a FILTER and with groups it asks about neither
	const vector<pair<string, string>> aggregates {
	    {"mode(x)", "mode(x) FILTER (WHERE w = 1)"},
	    {"round(entropy(x), 6)", "round(entropy(x) FILTER (WHERE w = 1), 6)"},
	    {"histogram(x)", "histogram(x) FILTER (WHERE w = 1)"}};
	for (auto &aggregate : aggregates) {
		auto &plain = aggregate.first;
		auto &filtered = aggregate.second;
		for (auto type : {OptimizerType::FILTER_PUSHDOWN, OptimizerType::EXPRESSION_REWRITER}) {
			refused("SELECT " + filtered + " FROM m", late, type);
			accepted("SELECT " + filtered + " FROM m", DisableAt::PRE_BIND, type);
			accepted("SELECT " + filtered + " FROM m", DisableAt::POST_BIND, type);
		}
		// the FILTER stays where it is without the pushdown
		REQUIRE(RunWithSetting(con, "EXPLAIN (FORMAT JSON) SELECT " + filtered + " FROM m",
		                       {OptimizerType::FILTER_PUSHDOWN}) != Plans(con, "SELECT " + filtered + " FROM m"));
		accepted("SELECT " + plain + " FROM m", late, OptimizerType::FILTER_PUSHDOWN);
		accepted("SELECT g, " + plain + " FROM m GROUP BY g ORDER BY g", late, OptimizerType::FILTER_PUSHDOWN);
		accepted("SELECT g, " + filtered + " FROM m GROUP BY g ORDER BY g", late, OptimizerType::FILTER_PUSHDOWN);
	}
	// nor over an input with an effect, which cannot be filtered. The plans are compared without running the
	// statement, whose rows depend on the sequence
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE seq"));
	const string effect = "SELECT mode(x) FILTER (WHERE x > 1) FROM (SELECT nextval('seq') AS x FROM range(3)) s";
	for (auto type : {OptimizerType::FILTER_PUSHDOWN, OptimizerType::EXPRESSION_REWRITER}) {
		INFO(EnumUtil::ToString(type) + ": " + effect);
		auto plans = RunDisabled(con, "EXPLAIN (FORMAT JSON) " + effect, late, {type});
		REQUIRE(plans.find("ERROR") == string::npos);
		REQUIRE(plans == RunWithSetting(con, "EXPLAIN (FORMAT JSON) " + effect, {type}));
	}
}

namespace {

//! An operator extension that binds every statement it is offered
BoundStatement BindAnyStatement(ClientContext &context, Binder &binder, OperatorExtensionInfo *, SQLStatement &) {
	Parser parser(context);
	parser.ParseQuery("SELECT 'bound by the operator extension'");
	return binder.Bind(*parser.statements[0]);
}

class BindingOperatorExtension : public OperatorExtension {
public:
	BindingOperatorExtension() {
		Bind = BindAnyStatement;
	}
	std::string GetName() override {
		return "binding_operator_extension";
	}
	unique_ptr<LogicalExtensionOperator> Deserialize(Deserializer &) override {
		throw InternalException("BindingOperatorExtension has no operator");
	}
};

} // namespace

TEST_CASE("A refused call fails the statement and is not offered to the operator extensions", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	OperatorExtension::Register(db_config, make_shared_ptr<BindingOperatorExtension>());
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);
	auto &context = *con.context;

	// the operator extensions are offered a statement that the binder cannot bind
	const string by_extension = "bound by the operator extension";
	REQUIRE(Run(con, "SELECT * FROM no_such_table").find(by_extension) != string::npos);
	// a call that a planner extension makes before the bind, and that is refused, is not such a statement: the
	// error is reported, and the statement is not planned without what the extension asked for
	const string filter = "SELECT a FROM t WHERE b = 3 ORDER BY ALL";
	auto error = RunDisabled(con, filter, DisableAt::PRE_BIND, {static_cast<OptimizerType>(100)});
	REQUIRE(error.find("is not an optimizer") != string::npos);
	REQUIRE(error.find(by_extension) == string::npos);
	// so is one that is refused after the bind
	error = RunDisabled(con, filter, DisableAt::PRE_OPTIMIZE, {OptimizerType::EXTENSION});
	REQUIRE(error.find(REFUSED) != string::npos);

	// the same for a refusal that is raised while the statement is bound.
	// The statement of a PREPARE is planned inside the bind of the PREPARE, by a Planner whose hooks are called there
	error = RunDisabled(con, "PREPARE nested AS " + filter, DisableAt::PRE_BIND, {static_cast<OptimizerType>(100)},
	                    StatementType::SELECT_STATEMENT);
	REQUIRE(error.find("is not an optimizer") != string::npos);
	REQUIRE(error.find(by_extension) == string::npos);
	// the bind of a LogicalPlanStatement refuses what was disabled for the query before
	con.BeginTransaction();
	Parser parser(context);
	parser.ParseQuery(filter);
	Planner planner(context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	auto plan_statement = make_uniq<LogicalPlanStatement>(std::move(planner.plan));
	request.at = DisableAt::PRE_BIND;
	request.types = {OptimizerType::JOIN_ORDER};
	auto result = con.Query(std::move(plan_statement));
	request = DisableRequest();
	con.Rollback();
	REQUIRE(result->HasError());
	REQUIRE(result->GetError().find("cannot be disabled for this query") != string::npos);
	REQUIRE(result->GetError().find("LogicalPlanStatement") != string::npos);
	// a post-bind hook that acts on a plan with a join is refused for the swapped RIGHT join. It would not act on
	// the statement that the operator extension binds, which has no join
	const string right_join = "SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a ORDER BY ALL";
	request.joins_only = true;
	error = RunDisabled(con, right_join, DisableAt::POST_BIND, {OptimizerType::BUILD_SIDE_PROBE_SIDE});
	REQUIRE(error.find(REFUSED) != string::npos);
	REQUIRE(error.find(by_extension) == string::npos);

	// any other BinderException of a planner extension is offered to the operator extensions, as before
	request.fail = true;
	auto offered = Run(con, filter);
	request = DisableRequest();
	REQUIRE(offered.find(by_extension) != string::npos);
	REQUIRE(Run(con, filter).find("ERROR") == string::npos);
}

TEST_CASE("A pre-bind planner extension defers a statement until its parameters are supplied", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);

	// the extension raises a ParameterNotResolvedException for a SELECT without the values of its parameters. The
	// Planner treats it like the binder's own: the statement is prepared without a plan, and planned by the EXECUTE
	request.defer_parameters = true;
	REQUIRE_NO_FAIL(con.Query("PREPARE deferred AS SELECT $1::INTEGER"));
	auto result = con.Query("EXECUTE deferred(42)");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	auto prepared = con.Prepare("SELECT $1::INTEGER + 1");
	REQUIRE(!prepared->HasError());
	result = prepared->Execute(41);
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	request = DisableRequest();
}

TEST_CASE("A refused call leaves the transaction of the statement usable", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);

	// the refusal is a BinderException: raised while the statement is planned, before anything of it has run. A
	// transaction that survives the errors of the parser and the binder survives it
	REQUIRE_NO_FAIL(con.Query("SET default_transaction_invalidation_policy = 'SYNTACTIC_ERRORS_DO_NOT_INVALIDATE'"));
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO guarded VALUES (3, '[3]')"));
	auto error = RunDisabled(con, GUARDED_UNNEST, DisableAt::PRE_OPTIMIZE, {OptimizerType::FILTER_PUSHDOWN});
	REQUIRE(error.find("Binder Error") != string::npos);
	REQUIRE(error.find(REFUSED) != string::npos);
	error = RunDisabled(con, GUARDED_UNNEST, DisableAt::PRE_BIND, {static_cast<OptimizerType>(100)});
	REQUIRE(error.find("Binder Error") != string::npos);
	REQUIRE(error.find("is not an optimizer") != string::npos);
	// the transaction goes on and commits
	auto result = con.Query(GUARDED_UNNEST);
	REQUIRE(CHECK_COLUMN(result, 0, {1, 1, 3}));
	REQUIRE(CHECK_COLUMN(result, 1, {1, 2, 3}));
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
	result = con.Query("SELECT count(*) FROM guarded");
	REQUIRE(CHECK_COLUMN(result, 0, {3}));
}

TEST_CASE("No optimizer is disabled for a plan statement whose planner is not known", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);
	auto &context = *con.context;

	// the error names the statement
	const string unknown_planner = "its plan was handed on as a LogicalPlanStatement";
	auto unknown = ExceptionMatches(ExceptionType::BINDER, Catch::Contains(unknown_planner));
	auto planned = [&](const string &query) {
		Parser parser(context);
		parser.ParseQuery(query);
		Planner planner(context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		return make_uniq<LogicalPlanStatement>(std::move(planner.plan));
	};
	auto run = [&](const string &query, DisableAt at, set<OptimizerType> types) {
		con.BeginTransaction();
		auto statement = planned(query);
		request.at = at;
		request.types = std::move(types);
		auto result = con.Query(std::move(statement));
		request = DisableRequest();
		con.Rollback();
		return result->HasError() ? "ERROR: " + result->GetError() : result->ToString();
	};

	// the plan may depend on any optimizer: the lateral unnest was planned over its left rows, with the filter
	// pushdown enabled. Nothing can be disabled for the query that binds the statement, at any hook, also what
	// this plan does not depend on. A planner extension has to leave such statements alone
	const string filter = "SELECT a FROM t WHERE b = 3 ORDER BY ALL";
	for (auto at : {DisableAt::PRE_BIND, DisableAt::POST_BIND, DisableAt::PRE_OPTIMIZE}) {
		REQUIRE(run(GUARDED_UNNEST, at, {OptimizerType::FILTER_PUSHDOWN}).find(unknown_planner) != string::npos);
		REQUIRE(run(filter, at, {OptimizerType::COMPRESSED_MATERIALIZATION}).find(unknown_planner) != string::npos);
	}
	// an extension that acts on the statements it knows does not see the plan statement, which runs as before
	con.BeginTransaction();
	auto statement = planned(GUARDED_UNNEST);
	request.at = DisableAt::PRE_BIND;
	request.types = {OptimizerType::COMPRESSED_MATERIALIZATION};
	request.statement_type = StatementType::SELECT_STATEMENT;
	auto result = con.Query(std::move(statement));
	request = DisableRequest();
	REQUIRE(CHECK_COLUMN(result, 0, {1, 1}));
	REQUIRE(CHECK_COLUMN(result, 1, {1, 2}));

	// the same for the owner of the Planner that binds the statement, before and after
	{
		Planner planner(context);
		planner.CreatePlan(planned(filter));
		REQUIRE_THROWS_MATCHES(planner.binder->DisableOptimizer(OptimizerType::JOIN_ORDER), std::exception, unknown);
	}
	{
		Planner planner(context);
		planner.binder->DisableOptimizer(OptimizerType::JOIN_ORDER);
		REQUIRE_THROWS_MATCHES(planner.CreatePlan(planned(filter)), std::exception, unknown);
	}
	// a statement that is refused keeps its plan
	{
		auto binder = Binder::CreateBinder(context);
		binder->DisableOptimizer(OptimizerType::JOIN_ORDER);
		auto plan_statement = planned(filter);
		SQLStatement &statement = *plan_statement;
		REQUIRE_THROWS_MATCHES(binder->Bind(statement), std::exception, unknown);
		REQUIRE(plan_statement->plan);
	}
	con.Rollback();
}

TEST_CASE("The optimizers of a query travel with a plan that is handed to another planner", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);
	auto &context = *con.context;
	auto &config = DBConfig::GetConfig(context);

	// how a plan leaves the Planner that planned it
	struct HandOn {
		//! Disabled on the binder of the Planner before the statement is planned
		set<OptimizerType> disabled;
		//! Whether the owner of the Planner runs an Optimizer of its own on the plan
		bool optimize;
		//! Whether the statement carries the optimizers of the query
		bool with_optimizers;
	};
	auto planned = [&](const string &query, const HandOn &hand_on) {
		Parser parser(context);
		parser.ParseQuery(query);
		Planner planner(context);
		for (auto type : hand_on.disabled) {
			planner.binder->DisableOptimizer(type);
		}
		planner.CreatePlan(std::move(parser.statements[0]));
		if (hand_on.optimize) {
			Optimizer optimizer(*planner.binder, context);
			planner.plan = optimizer.Optimize(std::move(planner.plan));
		}
		planner.plan->ResolveOperatorTypes();
		if (!hand_on.with_optimizers) {
			return make_uniq<LogicalPlanStatement>(std::move(planner.plan));
		}
		// the statement reads the optimizers from the binder, now that the plan leaves its planner
		return make_uniq<LogicalPlanStatement>(std::move(planner.plan), *planner.binder);
	};
	// the plan reaches another planner as a statement, whose extension hooks may disable optimizers for it. The
	// setting holds from the first planner on
	auto run = [&](const string &query, const HandOn &hand_on, DisableAt at = DisableAt::NEVER,
	               set<OptimizerType> types = {}, set<OptimizerType> setting = {}) {
		config.SetDisabledOptimizers(std::move(setting));
		con.BeginTransaction();
		auto statement = planned(query, hand_on);
		request.at = at;
		request.types = std::move(types);
		optimized_plans.clear();
		auto result = con.Query(std::move(statement));
		request = DisableRequest();
		con.Rollback();
		config.SetDisabledOptimizers({});
		return result->HasError() ? "ERROR: " + result->GetError() : result->ToString();
	};
	// the plan that the Optimizer of the second planner produces for the statement
	auto run_plan = [&](const string &query, const HandOn &hand_on, DisableAt at = DisableAt::NEVER,
	                    set<OptimizerType> types = {}, set<OptimizerType> setting = {}) {
		auto rows = run(query, hand_on, at, std::move(types), std::move(setting));
		REQUIRE(rows.find("ERROR") == string::npos);
		REQUIRE(optimized_plans.size() == 1);
		return optimized_plans.back();
	};
	const set<OptimizerType> rewrite {OptimizerType::DISTINCT_AGGREGATE_REWRITE};
	const auto hook_positions = {DisableAt::PRE_BIND, DisableAt::POST_BIND, DisableAt::PRE_OPTIMIZE};

	// what was disabled for the plan is disabled for the planner that binds it: the plan is that of the setting,
	// whether the first planner has optimized the plan or not
	auto rows = run(DISTINCT_COUNTS, {{}, false, true});
	REQUIRE(rows.find("ERROR") == string::npos);
	for (auto optimize : {false, true}) {
		auto plain_plan = run_plan(DISTINCT_COUNTS, {{}, optimize, true});
		auto setting_plan = run_plan(DISTINCT_COUNTS, {{}, optimize, true}, DisableAt::NEVER, {}, rewrite);
		REQUIRE(setting_plan != plain_plan);
		REQUIRE(run_plan(DISTINCT_COUNTS, {rewrite, optimize, true}) == setting_plan);
		REQUIRE(run(DISTINCT_COUNTS, {rewrite, optimize, true}) == rows);
		// a statement that does not carry the optimizers has the plan of an unknown planner: what was disabled for
		// it is lost, and the settings alone decide how it is optimized
		REQUIRE(run_plan(DISTINCT_COUNTS, {rewrite, optimize, false}) != setting_plan);
		REQUIRE(run_plan(DISTINCT_COUNTS, {rewrite, optimize, false}, DisableAt::NEVER, {}, rewrite) == setting_plan);
		if (!optimize) {
			REQUIRE(run_plan(DISTINCT_COUNTS, {rewrite, optimize, false}) == plain_plan);
		}
	}

	// the planner that binds the plan can disable what the plan does not depend on, with the result of the setting
	const string right_join = "SELECT t.a, u.b FROM u RIGHT JOIN t ON t.a = u.a ORDER BY ALL";
	const set<OptimizerType> harmless {OptimizerType::COMPRESSED_MATERIALIZATION, OptimizerType::JOIN_ORDER};
	auto right_join_rows = run(right_join, {{}, false, true}, DisableAt::NEVER, {}, harmless);
	REQUIRE(right_join_rows.find("ERROR") == string::npos);
	auto setting_plan = run_plan(DISTINCT_COUNTS, {{}, false, true}, DisableAt::NEVER, {}, rewrite);
	for (auto at : hook_positions) {
		REQUIRE(run(right_join, {{}, false, true}, at, harmless) == right_join_rows);
		REQUIRE(run_plan(DISTINCT_COUNTS, {{}, false, true}, at, rewrite) == setting_plan);
		// the RIGHT join was swapped when the plan was bound
		REQUIRE(run(right_join, {{}, false, true}, at, {OptimizerType::BUILD_SIDE_PROBE_SIDE}).find(REFUSED) !=
		        string::npos);
		// the statement holds the optimizers as they are when the plan leaves its planner: the Optimizer of the
		// first planner has asked about every pass by then, so nothing can be disabled for a plan that it has
		// optimized
		REQUIRE(run(right_join, {{}, true, true}, at, harmless).find(REFUSED) != string::npos);
		REQUIRE(run(DISTINCT_COUNTS, {{}, true, true}, at, rewrite).find(REFUSED) != string::npos);
		// the lateral unnest was planned over its left rows, with the filter pushdown enabled
		REQUIRE(run(GUARDED_UNNEST, {{}, false, true}, at, {OptimizerType::FILTER_PUSHDOWN}).find(REFUSED) !=
		        string::npos);
		// the error for a statement without the optimizers of its query names what is missing
		REQUIRE(run(right_join, {{}, false, false}, at, harmless).find("does not carry the optimizers") !=
		        string::npos);
	}
	auto guarded_rows = run(GUARDED_UNNEST, {{}, false, true}, DisableAt::PRE_BIND, harmless);
	REQUIRE(guarded_rows.find("ERROR") == string::npos);
	REQUIRE(guarded_rows == run(GUARDED_UNNEST, {{}, false, true}));
	REQUIRE(guarded_rows == run(GUARDED_UNNEST, {{}, false, false}));

	// the same for the owner of the second Planner
	con.BeginTransaction();
	{
		Planner planner(context);
		planner.binder->DisableOptimizer(OptimizerType::FILTER_PUSHDOWN);
		REQUIRE_THROWS_MATCHES(planner.CreatePlan(planned(GUARDED_UNNEST, {{}, false, true})), std::exception,
		                       Refused());
	}
	{
		Planner planner(context);
		planner.binder->DisableOptimizer(OptimizerType::JOIN_ORDER);
		planner.CreatePlan(planned(GUARDED_UNNEST, {rewrite, false, true}));
		REQUIRE(planner.binder->OptimizerDisabled(OptimizerType::JOIN_ORDER));
		REQUIRE(planner.binder->OptimizerDisabled(OptimizerType::DISTINCT_AGGREGATE_REWRITE));
		REQUIRE_THROWS_MATCHES(planner.binder->DisableOptimizer(OptimizerType::FILTER_PUSHDOWN), std::exception,
		                       Refused());
	}
	// a planner that has bound a statement without the optimizers hands the plan on with them. The next planner is
	// refused with the error of the first statement: it is about the plan, not about the statement that is bound
	{
		Planner first(context);
		first.CreatePlan(planned(right_join, {{}, false, false}));
		first.plan->ResolveOperatorTypes();
		auto handed_on = make_uniq<LogicalPlanStatement>(std::move(first.plan), *first.binder);
		Planner second(context);
		second.binder->DisableOptimizer(OptimizerType::JOIN_ORDER);
		REQUIRE_THROWS_MATCHES(
		    second.CreatePlan(std::move(handed_on)), std::exception,
		    ExceptionMatches(ExceptionType::BINDER,
		                     Catch::Contains("its plan was handed on as a LogicalPlanStatement that does not carry")));
	}
	// a statement that is refused keeps its plan
	{
		auto binder = Binder::CreateBinder(context);
		binder->DisableOptimizer(OptimizerType::FILTER_PUSHDOWN);
		auto plan_statement = planned(GUARDED_UNNEST, {{}, false, true});
		SQLStatement &statement = *plan_statement;
		REQUIRE_THROWS_MATCHES(binder->Bind(statement), std::exception, Refused());
		REQUIRE(plan_statement->plan);
	}
	con.Rollback();
}

TEST_CASE("A binder that adopts the optimizers of a query continues that query", "[optimizer]") {
	DBConfig db_config;
	RegisterDisablingExtensions(db_config);
	DuckDB db(nullptr, &db_config);
	Connection con(db);
	CreateTables(con);
	auto &context = *con.context;
	const auto pushdown = OptimizerType::FILTER_PUSHDOWN;
	const auto rewrite = OptimizerType::DISTINCT_AGGREGATE_REWRITE;

	con.BeginTransaction();
	// the lateral unnest is planned over its left rows, with the filter pushdown enabled and the rewrite disabled
	Parser parser(context);
	parser.ParseQuery(GUARDED_UNNEST);
	Planner planner(context);
	planner.binder->DisableOptimizer(rewrite);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &planned = planner.binder->GetQueryOptimizers();
	REQUIRE(planned.used[static_cast<idx_t>(pushdown)]);
	REQUIRE(planned.disabled[static_cast<idx_t>(rewrite)]);

	// a binder that did not plan the plan knows what the plan depends on once it has adopted the optimizers. Both
	// sets are unions: it keeps what it has disabled and what it was told itself
	{
		auto binder = Binder::CreateBinder(context);
		binder->DisableOptimizer(OptimizerType::JOIN_ORDER);
		REQUIRE(!binder->OptimizerDisabled(OptimizerType::TOP_N));
		REQUIRE(!planned.used[static_cast<idx_t>(OptimizerType::TOP_N)]);
		binder->AdoptQueryOptimizers(*planner.binder);
		REQUIRE(binder->OptimizerDisabled(rewrite));
		REQUIRE(binder->OptimizerDisabled(OptimizerType::JOIN_ORDER));
		REQUIRE(!binder->OptimizerDisabled(pushdown));
		REQUIRE_THROWS_MATCHES(binder->DisableOptimizer(pushdown), std::exception, Refused());
		REQUIRE_THROWS_MATCHES(binder->DisableOptimizer(OptimizerType::TOP_N), std::exception, Refused());
		binder->DisableOptimizer(OptimizerType::COMPRESSED_MATERIALIZATION);
		// it has a copy: the binder that planned does not see what the other one disables
		REQUIRE(!planned.disabled[static_cast<idx_t>(OptimizerType::JOIN_ORDER)]);
	}
	// what the binder has disabled must not be what the plan depends on ...
	{
		auto binder = Binder::CreateBinder(context);
		binder->DisableOptimizer(pushdown);
		REQUIRE_THROWS_MATCHES(binder->AdoptQueryOptimizers(*planner.binder), std::exception, Refused());
		// a refused call changes nothing
		REQUIRE(!binder->OptimizerDisabled(rewrite));
	}
	// ... and what was disabled for the plan must not be what the binder was told is enabled
	{
		auto binder = Binder::CreateBinder(context);
		REQUIRE(!binder->OptimizerDisabled(rewrite));
		REQUIRE_THROWS_MATCHES(binder->AdoptQueryOptimizers(*planner.binder), std::exception, Refused());
		binder->DisableOptimizer(pushdown);
	}
	// the record is read when it is adopted: what the first binder is asked afterwards is not seen
	{
		auto binder = Binder::CreateBinder(context);
		binder->AdoptQueryOptimizers(*planner.binder);
		REQUIRE(!planner.binder->OptimizerDisabled(OptimizerType::LIMIT_PUSHDOWN));
		binder->DisableOptimizer(OptimizerType::LIMIT_PUSHDOWN);
	}

	// an Optimizer over such a binder refuses the call of its extension like the Optimizer of the first planner does
	{
		auto binder = Binder::CreateBinder(context);
		binder->AdoptQueryOptimizers(*planner.binder);
		// the plan has its table indexes from the first binder
		for (idx_t i = 0; i < 100; i++) {
			binder->GenerateTableIndex();
		}
		Optimizer optimizer(*binder, context);
		request.at = DisableAt::PRE_OPTIMIZE;
		request.types = {pushdown};
		REQUIRE_THROWS_MATCHES(optimizer.Optimize(planner.plan->Copy(context)), std::exception, Refused());
		request.types = {OptimizerType::COMPRESSED_MATERIALIZATION};
		auto plan = optimizer.Optimize(std::move(planner.plan));
		request = DisableRequest();
		plan->ResolveOperatorTypes();
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan), *binder));
		REQUIRE(CHECK_COLUMN(result, 0, {1, 1}));
		REQUIRE(CHECK_COLUMN(result, 1, {1, 2}));
	}
	con.Rollback();
}
