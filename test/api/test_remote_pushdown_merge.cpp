#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/chrono.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/remote_pushdown_optimizer.hpp"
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
//! Whether the remote catalog says that it executes whole statements
bool executes_statements = false;
//! The statements the remote catalog was then asked to execute as a whole. It declines every one of them
vector<StatementType> checked_statements;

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
		if (capability == RemoteCapability::EXECUTE_STATEMENT) {
			return executes_statements;
		}
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	bool SupportsPushdown(const ParsedExpression &expression) override {
		auto sql = expression.ToString();
		checked_expressions.push_back(sql);
		return !StringUtil::Contains(StringUtil::Lower(sql), "map");
	}

	bool SupportsPushdown(const SQLStatement &statement) override {
		checked_statements.push_back(statement.type);
		return false;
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

// C++ because the remote catalog is defined here
TEST_CASE("The remote pushdown looks at every statement that it can rewrite", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));
	executes_statements = true;
	auto run = [&](const string &statement) {
		INFO(statement);
		pushed_nodes.clear();
		checked_statements.clear();
		REQUIRE_NO_FAIL(con.Query(statement));
	};

	// a statement with a query node is pushed as that node, and so is the statement of an EXPLAIN
	for (auto &statement :
	     {"SELECT count(*) FROM s.tbl", "INSERT INTO s.tbl VALUES (7)", "DELETE FROM s.tbl WHERE i = 7",
	      "UPDATE s.tbl SET i = 8 WHERE i = 7",
	      "MERGE INTO s.tbl USING (SELECT 1 AS i) src ON tbl.i = src.i WHEN MATCHED THEN DELETE",
	      "CREATE TABLE from_remote AS SELECT count(*) AS c FROM s.tbl", "EXPLAIN DELETE FROM s.tbl WHERE i = 7"}) {
		run(statement);
		REQUIRE(pushed_nodes.size() == 1);
		REQUIRE(checked_statements.empty());
	}
	// a CREATE, DROP or ALTER of an entry in the remote catalog is offered to that catalog as a whole: for every
	// type of entry that can live there
	const vector<pair<string, StatementType>> offered {
	    {"CREATE SCHEMA s.created_schema", StatementType::CREATE_STATEMENT},
	    {"CREATE TABLE s.created(i INTEGER)", StatementType::CREATE_STATEMENT},
	    {"CREATE VIEW s.created_view AS SELECT 1 AS one", StatementType::CREATE_STATEMENT},
	    {"CREATE INDEX created_index ON s.created(i)", StatementType::CREATE_STATEMENT},
	    {"CREATE SEQUENCE s.created_sequence", StatementType::CREATE_STATEMENT},
	    {"CREATE TYPE s.created_type AS ENUM ('offered')", StatementType::CREATE_STATEMENT},
	    {"CREATE MACRO s.created_macro(a) AS a + 1", StatementType::CREATE_STATEMENT},
	    {"CREATE MACRO s.created_table_macro() AS TABLE SELECT 1 AS one", StatementType::CREATE_STATEMENT},
	    {"ALTER TABLE s.created ADD COLUMN j INTEGER", StatementType::ALTER_STATEMENT},
	    {"ALTER VIEW s.created_view RENAME TO renamed_view", StatementType::ALTER_STATEMENT},
	    {"COMMENT ON TABLE s.created IS 'offered'", StatementType::ALTER_STATEMENT},
	    {"COMMENT ON COLUMN s.created.i IS 'offered'", StatementType::ALTER_STATEMENT},
	    {"EXPLAIN DROP VIEW s.renamed_view", StatementType::DROP_STATEMENT},
	    {"DROP MACRO TABLE s.created_table_macro", StatementType::DROP_STATEMENT},
	    {"DROP MACRO s.created_macro", StatementType::DROP_STATEMENT},
	    {"DROP TYPE s.created_type", StatementType::DROP_STATEMENT},
	    {"DROP INDEX s.created_index", StatementType::DROP_STATEMENT},
	    {"DROP VIEW s.renamed_view", StatementType::DROP_STATEMENT},
	    {"DROP TABLE s.created", StatementType::DROP_STATEMENT},
	    {"DROP SEQUENCE s.created_sequence", StatementType::DROP_STATEMENT},
	    {"DROP SCHEMA s.created_schema", StatementType::DROP_STATEMENT}};
	for (auto &statement : offered) {
		run(statement.first);
		REQUIRE(pushed_nodes.empty());
		REQUIRE(checked_statements == vector<StatementType> {statement.second});
	}
	// nothing of any other statement reaches the catalog: a prepared statement is not an entry of a catalog, and
	// the name of a database is local
	for (auto &statement :
	     {"PREPARE prepared AS SELECT 1", "EXECUTE prepared", "EXPLAIN EXECUTE prepared", "DEALLOCATE prepared",
	      "ATTACH ':memory:' AS other", "ALTER DATABASE other SET ALIAS TO renamed", "DETACH renamed",
	      "SET explain_output = 'all'", "BEGIN", "COMMIT"}) {
		run(statement);
		REQUIRE(pushed_nodes.empty());
		REQUIRE(checked_statements.empty());
	}
	// Rewrite returns such a statement as it is, also to a caller that did not ask RewritesStatement first
	con.BeginTransaction();
	for (auto &query : {"DEALLOCATE prepared", "EXPLAIN DEALLOCATE prepared", "ALTER DATABASE s SET ALIAS TO renamed",
	                    "SET explain_output = 'all'", "EXECUTE prepared"}) {
		INFO(query);
		Parser parser(*con.context);
		parser.ParseQuery(query);
		auto &statement = parser.statements[0];
		REQUIRE(!RemotePushdownOptimizer::RewritesStatement(*statement));
		auto text = statement->ToString();
		auto binder = Binder::CreateBinder(*con.context);
		RemotePushdownOptimizer optimizer(*binder);
		REQUIRE_NOTHROW(optimizer.Rewrite(statement));
		REQUIRE(statement->ToString() == text);
		REQUIRE(pushed_nodes.empty());
		REQUIRE(checked_statements.empty());
	}
	con.Rollback();
	executes_statements = false;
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

	// the pushdown is asked about for the statements that it looks at, whether or not they read the remote catalog
	// and whether or not anything is pushed. The extension's call is refused for each of them
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE local_table(i BIGINT)"));
	disable_pushdown_before_bind = true;
	for (auto &statement :
	     {"SELECT 42", "INSERT INTO local_table VALUES (7)", "DELETE FROM local_table WHERE i = 7",
	      "UPDATE local_table SET i = 8 WHERE i = 7",
	      "MERGE INTO local_table USING (SELECT 1 AS i) src ON local_table.i = src.i WHEN MATCHED THEN DELETE",
	      "CREATE TABLE other_table(i BIGINT)", "CREATE VIEW local_view AS SELECT 42", "CREATE SCHEMA local_schema",
	      "ALTER TABLE local_table ADD COLUMN j INTEGER", "COMMENT ON TABLE local_table IS 'local'",
	      "ALTER SEQUENCE local_sequence OWNED BY local_table", "DROP TABLE local_table",
	      "EXPLAIN DELETE FROM local_table WHERE i = 7"}) {
		INFO(statement);
		result = con.Query(statement);
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "can no longer be disabled for this query"));
	}
	// the call is accepted for every other statement, also while the remote catalog is attached, and the statement
	// of a PREPARE or an EXECUTE is then planned without the pushdown. A prepared statement and a secret are not
	// entries of a catalog, and the name of a database is local
	pushed_nodes.clear();
	const vector<string> not_looked_at {"SET explain_output = 'all'",
	                                    "BEGIN",
	                                    "COMMIT",
	                                    "CREATE SECRET local_secret (TYPE http, BEARER_TOKEN 'local')",
	                                    "PREPARE not_pushed AS " + query,
	                                    "EXPLAIN EXECUTE not_pushed",
	                                    "EXPLAIN PREPARE explained AS " + query,
	                                    "ATTACH ':memory:' AS other",
	                                    "ALTER DATABASE other SET ALIAS TO renamed",
	                                    "DETACH renamed"};
	for (auto &statement : not_looked_at) {
		INFO(statement);
		REQUIRE_NO_FAIL(con.Query(statement));
	}
	result = con.Query("EXECUTE not_pushed");
	REQUIRE(CHECK_COLUMN(result, 3, {5}));
	REQUIRE_NO_FAIL(con.Query("DEALLOCATE not_pushed"));
	REQUIRE(pushed_nodes.empty());
	disable_pushdown_before_bind = false;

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
