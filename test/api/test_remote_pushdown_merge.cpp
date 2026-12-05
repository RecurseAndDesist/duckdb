#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/chrono.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

//! The query nodes pushed into the remote catalog
vector<string> pushed_nodes;
//! The local expressions the remote catalog was asked to accept
vector<string> checked_expressions;

//! A local catalog that accepts query node pushdown, rejects MAP values, and answers every pushed node with
//! a single "pushed" row
class TestPushdownCatalog : public DuckCatalog {
public:
	explicit TestPushdownCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;
	using DuckCatalog::SupportsPushdown;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	bool SupportsPushdown(const ParsedExpression &expression) override {
		auto sql = expression.ToString();
		checked_expressions.push_back(sql);
		return !StringUtil::Contains(StringUtil::Lower(sql), "map");
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override {
		pushed_nodes.push_back(node->ToString());
		auto result = make_uniq<SelectNode>();
		result->select_list.push_back(ConstantExpression::String("pushed"));
		result->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(result);
		return make_uniq<SubqueryRef>(std::move(select));
	}
};

struct TestPushdownStorageExtension : StorageExtension {
	TestPushdownStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, TestPushdownCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

//! Whether the pre-bind hook disables the remote pushdown for the statements it sees
bool disable_pushdown_before_bind = false;

void DisablePushdownPreBind(PlannerExtensionInput &input, SQLStatement &) {
	if (disable_pushdown_before_bind) {
		input.binder.DisableOptimizer(OptimizerType::REMOTE_PUSHDOWN);
	}
}

string GenerateValuesQuery(idx_t rows) {
	string sql = "SELECT count(*) FROM (VALUES ";
	for (idx_t i = 0; i < rows; i++) {
		if (i > 0) {
			sql += ", ";
		}
		auto row = to_string(i);
		sql += "(" + row + ", NULL, 'v-" + row + "')";
	}
	sql += ") v(a, b, c)";
	return sql;
}

double PrepareSeconds(Connection &con, const string &sql) {
	auto start = steady_clock::now();
	auto prepared = con.Prepare(sql);
	auto end = steady_clock::now();
	REQUIRE(!prepared->HasError());
	return duration_cast<duration<double>>(end - start).count();
}

} // namespace

TEST_CASE("Every VALUES cell and select list entry is checked by the remote catalog", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));

	// a MAP constant in any row of a VALUES list blocks pushdown
	pushed_nodes.clear();
	auto result =
	    con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, NULL), (2, NULL), (3, NULL), (4, MAP {1: 2})) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {20}));
	result = con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, MAP {1: 2}), (2, NULL), (3, NULL), (4, NULL)) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {20}));
	REQUIRE(pushed_nodes.empty());

	// without it the query is pushed, and every cell was offered to the remote catalog
	checked_expressions.clear();
	result = con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, NULL), (2, NULL), (3, NULL), (4, 5)) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	for (auto &cell : {"1", "2", "3", "4", "5"}) {
		REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), cell) == 1);
	}
	REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), "NULL") == 3);

	// the same holds for constants in a select list followed by a remote subquery
	pushed_nodes.clear();
	result = con.Query("SELECT 1, 2, MAP {1: 2}, (SELECT count(*) FROM s.tbl)");
	REQUIRE(CHECK_COLUMN(result, 3, {5}));
	REQUIRE(pushed_nodes.empty());

	pushed_nodes.clear();
	result = con.Query("SELECT 1, 2, 3, (SELECT count(*) FROM s.tbl)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);

	// multi-row INSERT ... VALUES into a remote table
	pushed_nodes.clear();
	checked_expressions.clear();
	result = con.Query("INSERT INTO s.tbl VALUES (1), (2), (3), (4)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	for (auto &cell : {"1", "2", "3", "4"}) {
		REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), cell) == 1);
	}

	pushed_nodes.clear();
	REQUIRE_NO_FAIL(con.Query("DETACH s"));
	result = con.Query("SELECT count(*) FROM (VALUES (1), (2)) t(x)");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE(pushed_nodes.empty());
}

// C++ because Binder::DisableOptimizer has no SQL surface, and because the remote catalog is defined here
TEST_CASE("A statement whose binder has the remote pushdown disabled is not pushed", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	PlannerExtension extension;
	extension.pre_bind_function = DisablePushdownPreBind;
	PlannerExtension::Register(config, extension);
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));
	const string query = "SELECT 1, 2, 3, (SELECT count(*) FROM s.tbl)";

	// the pushdown rewrites the statement before it is bound, through an Optimizer that Planner::CreatePlan creates
	// over the binder of the Planner. The statement of a PREPARE is pushed by the Planner nested in it
	for (auto &statement : {query, "PREPARE prepared AS " + query}) {
		auto plan_statement = [&](bool disable_pushdown) {
			Parser parser(*con.context);
			parser.ParseQuery(statement);
			Planner planner(*con.context);
			if (disable_pushdown) {
				planner.binder->DisableOptimizer(OptimizerType::REMOTE_PUSHDOWN);
			}
			planner.CreatePlan(std::move(parser.statements[0]));
		};
		con.BeginTransaction();
		pushed_nodes.clear();
		plan_statement(false);
		REQUIRE(pushed_nodes.size() == 1);
		pushed_nodes.clear();
		plan_statement(true);
		REQUIRE(pushed_nodes.empty());

		// the setting is untouched, and the next statement is pushed
		REQUIRE(DBConfig::GetConfig(*con.context).GetDisabledOptimizers().empty());
		plan_statement(false);
		REQUIRE(pushed_nodes.size() == 1);
		con.Rollback();
	}

	// a pre-bind planner extension is called after the pushdown. Its call is refused: the statement was pushed
	pushed_nodes.clear();
	disable_pushdown_before_bind = true;
	auto result = con.Query(query);
	disable_pushdown_before_bind = false;
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "can no longer be disabled for this query"));
	REQUIRE(pushed_nodes.size() == 1);
	// the same for the statement of an EXPLAIN
	pushed_nodes.clear();
	REQUIRE_NO_FAIL(con.Query("EXPLAIN " + query));
	REQUIRE(pushed_nodes.size() == 1);
	pushed_nodes.clear();
	disable_pushdown_before_bind = true;
	result = con.Query("EXPLAIN " + query);
	disable_pushdown_before_bind = false;
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "can no longer be disabled for this query"));
	REQUIRE(pushed_nodes.size() == 1);

	// the pushdown is asked about for the statements that it looks at. The extension's call is accepted for every
	// other statement, also while the remote catalog is attached, and the statement of a PREPARE or an EXECUTE is
	// then planned without the pushdown
	pushed_nodes.clear();
	disable_pushdown_before_bind = true;
	REQUIRE_NO_FAIL(con.Query("SET explain_output = 'all'"));
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
	REQUIRE_NO_FAIL(con.Query("PREPARE not_pushed AS " + query));
	result = con.Query("EXECUTE not_pushed");
	REQUIRE(CHECK_COLUMN(result, 3, {5}));
	REQUIRE(pushed_nodes.empty());
	// a SELECT is looked at, whether or not it reads the remote catalog
	result = con.Query("SELECT 42");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "can no longer be disabled for this query"));
	disable_pushdown_before_bind = false;
	REQUIRE_NO_FAIL(con.Query("DEALLOCATE not_pushed"));

	// under the setting the statement is not pushed
	pushed_nodes.clear();
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	result = con.Query(query);
	REQUIRE(CHECK_COLUMN(result, 3, {5}));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = ''"));
	REQUIRE(pushed_nodes.empty());

	// without a remote catalog no statement is pushed, and the extension's call is accepted. So is the call for the
	// DETACH itself
	disable_pushdown_before_bind = true;
	REQUIRE_NO_FAIL(con.Query("DETACH s"));
	result = con.Query("SELECT 1, 2, 3, (SELECT count(*) FROM range(5))");
	disable_pushdown_before_bind = false;
	REQUIRE(CHECK_COLUMN(result, 3, {5}));
	REQUIRE(pushed_nodes.empty());
}

TEST_CASE("Planning a long VALUES list with a remote catalog attached is linear", "[api][.]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	auto sql = GenerateValuesQuery(50000);
	auto local_time = PrepareSeconds(con, sql);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	auto remote_time = PrepareSeconds(con, sql);
	// the pushdown analysis must not dominate planning
	REQUIRE(remote_time < local_time * 3 + 1);
}
