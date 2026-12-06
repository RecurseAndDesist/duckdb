#include "catch.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "test_helpers.hpp"
#include "duckdb/planner/sql_export_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/planner/bound_expression_sql_exporter.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include <cmath>
#include <cstring>
#include "bound_expression_sql_export_test_helpers.hpp"

using namespace duckdb;

namespace bound_expression_sql_export_test {

TEST_CASE("SQL export retains logical SUM identity across specialization and serialization",
          "[sql_export][bound_expression_sql_export][optimizer]") {
	for (bool decimal : {false, true}) {
		CAPTURE(decimal);
		DuckDB db;
		Connection connection(db);
		auto type = decimal ? LogicalType::DECIMAL(9, 2) : LogicalType::INTEGER;
		auto result_type = decimal ? LogicalType::DECIMAL(38, 2) : LogicalType::HUGEINT;
		REQUIRE_NO_FAIL(connection.Query("CREATE TABLE aggregate_values(i " + type.ToString() + ")"));
		REQUIRE_NO_FAIL(connection.Query(decimal ? "INSERT INTO aggregate_values VALUES (1.25), (2.50)"
		                                         : "INSERT INTO aggregate_values VALUES (1), (2), (2), (NULL)"));
		REQUIRE_NO_FAIL(connection.Query("SET disabled_optimizers='compressed_materialization'"));
		connection.BeginTransaction();
		auto plan = OptimizeExportQuery(connection, "SELECT sum(i) FROM aggregate_values");
		auto expression = FindExpression(*plan, [](const Expression &candidate) {
			return candidate.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE;
		});
		REQUIRE(expression);
		auto &aggregate = expression->Cast<BoundAggregateExpression>();
		if (!decimal) {
			auto &entry = Catalog::GetEntry<AggregateFunctionCatalogEntry>(
			    *connection.context, QualifiedName("system", "main", "sum_no_overflow"));
			auto implementation = entry.functions.GetFunctionByArguments(*connection.context, {type});
			REQUIRE(aggregate.Function().GetCallbacks() == implementation->GetCallbacks());
			REQUIRE(aggregate.Function().GetCallbacks() != aggregate.Function().GetDefinition()->GetCallbacks());
		}
		auto &column = aggregate.GetChildren()[0]->Cast<BoundColumnRefExpression>();
		auto context = ResolveBinding(column.Binding(), {Identifier("i")}, column.GetReturnType());
		auto restored = BinaryRoundTrip(*connection.context, aggregate);
		for (auto candidate : vector<reference<const Expression>> {*expression, *restored}) {
			auto &bound = candidate.get().Cast<BoundAggregateExpression>();
			REQUIRE(bound.Function().GetName() == "sum_no_overflow");
			REQUIRE(bound.Function().GetDefinition());
			REQUIRE(bound.Function().GetDefinition()->GetName() == "sum");
			REQUIRE(bound.Function().GetLogicalArguments() == vector<LogicalType> {type});
			REQUIRE(bound.Function().GetLogicalReturnType() == result_type);
			REQUIRE(bound.GetReturnType() == result_type);
			auto exported = BoundExpressionSQLExporter::Export(bound, context);
			REQUIRE(exported.IsSuccess());
			if (decimal) {
				auto &cast = exported.GetValue()->Cast<CastExpression>();
				REQUIRE(cast.GetTargetType()->Equals(*TypeExpression::FromLogicalType(result_type)));
				REQUIRE(cast.Child().Cast<FunctionExpression>().FunctionName() == "sum");
			} else {
				REQUIRE(exported.GetValue()->Cast<FunctionExpression>().FunctionName() == "sum");
			}
		}
		connection.Rollback();
	}
}

TEST_CASE("Aggregate SQL clauses retain logical result annotations",
          "[sql_export][bound_expression_sql_export][aggregate_call_sql_export]") {
	DuckDB db;
	Connection connection(db);
	REQUIRE_NO_FAIL(
	    connection.Query("CREATE TABLE clause_values(v VARCHAR); INSERT INTO clause_values VALUES ('A'),('a')"));
	connection.BeginTransaction();
	LogicalPlanVerificationPath path;
	path.root = LogicalPlanVerificationPathRoot::STANDALONE_EXPRESSION;
	auto plan = BindExportQuery(connection, "SELECT last(v) FROM clause_values");
	auto expression = FindExpression(*plan, [](const Expression &candidate) {
		return candidate.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE;
	});
	REQUIRE(expression);
	for (bool binary : {false, true}) {
		auto copy = binary ? BinaryRoundTrip(*connection.context, *expression) : expression->Copy();
		auto &aggregate = copy->Cast<BoundAggregateExpression>();
		auto &column = aggregate.GetChildren()[0]->Cast<BoundColumnRefExpression>();
		auto context = ResolveBinding(column.Binding(), {Identifier("v")}, column.GetReturnType());
		auto call = BoundExpressionSQLExporter::ExportAggregateCallAtPath(aggregate, context, path);
		REQUIRE(call.IsSuccess());
		REQUIRE(call.GetValue()->GetExpressionClass() == ExpressionClass::FUNCTION);
		REQUIRE(call.GetValue()->GetQualifiedName() == QualifiedName("system", "main", "last"));
		auto direct = connection.Query("SELECT (" + call.GetValue()->ToString() + ")='A' FROM clause_values");
		REQUIRE_NO_FAIL(*direct);
		REQUIRE(direct->Collection().GetValue(0, 0) == Value::BOOLEAN(false));
		aggregate.SetReturnType(LogicalType::VARCHAR_COLLATION("nocase"));
		auto rejected = BoundExpressionSQLExporter::ExportAggregateCallAtPath(aggregate, context, path);
		REQUIRE(rejected.HasError());
		REQUIRE(rejected.GetIssues()[0].construct ==
		        LogicalPlanVerificationConstructIdentity::ExportFeature("aggregate_call_result_type"));
		auto ordinary = BoundExpressionSQLExporter::Export(aggregate, context);
		REQUIRE(ordinary.IsSuccess());
		auto annotated = connection.Query("SELECT (" + ordinary.GetValue()->ToString() + ")='A' FROM clause_values");
		REQUIRE_NO_FAIL(*annotated);
		REQUIRE(annotated->Collection().GetValue(0, 0) == Value::BOOLEAN(true));
	}
	const ColumnBinding binding(TableIndex(1), ProjectionIndex(0));
	for (const auto &type :
	     {LogicalType::VARCHAR_COLLATION("nocase"), LogicalType::LIST(LogicalType::VARCHAR_COLLATION("nocase")),
	      LogicalType::STRUCT({{Identifier("v"), LogicalType::VARCHAR_COLLATION("nocase")}})}) {
		auto &entry = Catalog::GetEntry<AggregateFunctionCatalogEntry>(*connection.context,
		                                                               QualifiedName("system", "main", "last"));
		auto definition = entry.functions.GetFunctionByArguments(*connection.context, {type});
		vector<unique_ptr<Expression>> arguments;
		arguments.push_back(make_uniq<BoundColumnRefExpression>(type, binding));
		FunctionBinder binder(*connection.context);
		auto aggregate = binder.BindAggregateFunction(definition, std::move(arguments));
		auto context = ResolveBinding(binding, {Identifier("v")}, type);
		for (idx_t generation = 0; generation < 3; generation++) {
			auto call = BoundExpressionSQLExporter::ExportAggregateCallAtPath(*aggregate, context, path);
			REQUIRE(call.IsSuccess());
			REQUIRE(call.GetValue()->GetExpressionClass() == ExpressionClass::FUNCTION);
			REQUIRE(aggregate->GetReturnType().EqualsIncludingCollation(type));
			REQUIRE(aggregate->Function().GetLogicalReturnType().EqualsIncludingCollation(type));
			aggregate =
			    unique_ptr_cast<Expression, BoundAggregateExpression>(BinaryRoundTrip(*connection.context, *aggregate));
		}
	}
	connection.Rollback();
}

// The exporter writes the constants an aggregate records in its state layout. The record is keyed by argument index
// and comes from the aggregate, and it is read only of an aggregate with a bind callback, since no other consumes an
// argument. No aggregate in the tree records an index it has no argument for or records a constant without a bind
// callback, and SQL cannot register an aggregate with a state layout, so both cases need a registration.
static AggregateStateLayout RecordedCountLayout(AggregateLayoutInput &input) {
	AggregateStateInput state_input(input.function, input.bind_data.get());
	AggregateStateLayout layout(LogicalType::BIGINT, AlignValue(input.function.GetStateSizeCallback()(state_input)));
	layout.constant_parameters.emplace(0, Value::BIGINT(7));
	return layout;
}

static unique_ptr<FunctionData> BindRecordedCount(BindAggregateFunctionInput &) {
	return nullptr;
}

TEST_CASE("SQL export skips a recorded aggregate constant that the call has no argument for",
          "[sql_export][bound_expression_sql_export][extension]") {
	DuckDB db(nullptr);
	Connection connection(db);
	ExtensionLoader loader(*db.instance, "sql_export_recorded_constant");
	auto function = CountStarFun::GetFunction();
	function.SetName(Identifier("recorded_count"));
	function.SetBindCallback(BindRecordedCount);
	function.SetStructStateExport(RecordedCountLayout);
	loader.RegisterFunction(CreateAggregateFunctionInfo(std::move(function)));
	for (const string sql :
	     {"SELECT recorded_count() FROM range(3)",
	      "SELECT recorded_count() OVER (ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) FROM range(3)"}) {
		CAPTURE(sql);
		auto text = connection.Query("EXPLAIN (SQL) " + sql);
		REQUIRE_NO_FAIL(*text);
		REQUIRE(text->Collection().GetValue(1, 0).ToString().find("recorded_count()") != string::npos);
		REQUIRE_NO_FAIL(connection.Query("SET debug_verify_statement='explain_sql_strict'"));
		auto result = connection.Query(sql);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(3));
		REQUIRE_NO_FAIL(connection.Query("RESET debug_verify_statement"));
	}
}

TEST_CASE("SQL export writes the argument of the plan for an aggregate without a bind callback",
          "[sql_export][bound_expression_sql_export][extension]") {
	DuckDB db(nullptr);
	Connection connection(db);
	ExtensionLoader loader(*db.instance, "sql_export_recorded_constant");
	// the layout records a constant for the argument, which no bind callback consumed: the call keeps its argument
	auto function = CountStarFun::GetFunction();
	function.SetName(Identifier("recorded_count"));
	function.GetSignature().AddParameter(LogicalType::BIGINT);
	function.SetStructStateExport(RecordedCountLayout);
	loader.RegisterFunction(CreateAggregateFunctionInfo(std::move(function)));
	for (const string sql :
	     {"SELECT recorded_count(i) FROM range(3) t(i)", "SELECT recorded_count(i) OVER (ROWS BETWEEN UNBOUNDED "
	                                                     "PRECEDING AND UNBOUNDED FOLLOWING) FROM range(3) t(i)"}) {
		CAPTURE(sql);
		auto text = connection.Query("EXPLAIN (SQL) " + sql);
		REQUIRE_NO_FAIL(*text);
		auto exported = text->Collection().GetValue(1, 0).ToString();
		REQUIRE(exported.find("recorded_count(") != string::npos);
		REQUIRE(exported.find("CAST(7 AS BIGINT)") == string::npos);
	}
}

// An ordered aggregate that exports its state buffers its arguments, so there the recorded constant is written only
// where it is buffered as the argument of the plan is. No aggregate in the tree records a constant that is not
// distinct from the buffered one and still another value, as 0.0 is for -0.0, so the case needs a registration.
static AggregateStateLayout RecordedZeroLayout(AggregateLayoutInput &input) {
	auto layout = RecordedCountLayout(input);
	layout.constant_parameters[0] = Value::DOUBLE(0.0);
	return layout;
}

TEST_CASE("SQL export writes the buffered argument of an ordered aggregate state where the recorded constant differs",
          "[sql_export][bound_expression_sql_export][extension]") {
	DuckDB db(nullptr);
	Connection connection(db);
	ExtensionLoader loader(*db.instance, "sql_export_recorded_constant");
	auto function = CountStarFun::GetFunction();
	function.SetName(Identifier("recorded_count"));
	function.GetSignature().AddParameter(LogicalType::DOUBLE);
	function.SetBindCallback(BindRecordedCount);
	function.SetStructStateExport(RecordedZeroLayout);
	loader.RegisterFunction(CreateAggregateFunctionInfo(std::move(function)));
	auto text = connection.Query(
	    "EXPLAIN (SQL) SELECT recorded_count('-0.0'::DOUBLE ORDER BY i) EXPORT_STATE FROM range(3) t(i)");
	REQUIRE_NO_FAIL(*text);
	REQUIRE(text->Collection().GetValue(1, 0).ToString().find("main.recorded_count(CAST('-0.0' AS DOUBLE)") !=
	        string::npos);
	// Protection: the call that does not export its state holds the recorded constant
	text = connection.Query("EXPLAIN (SQL) SELECT recorded_count('-0.0'::DOUBLE ORDER BY i) FROM range(3) t(i)");
	REQUIRE_NO_FAIL(*text);
	REQUIRE(text->Collection().GetValue(1, 0).ToString().find("main.recorded_count(CAST(0.0 AS DOUBLE)") !=
	        string::npos);
}

// The plan asks an aggregate for its state layout only where it uses the layout, so an aggregate whose layout is not
// implemented for a binding still runs. The exporter asks every aggregate that has a bind callback. No aggregate in
// the tree has a layout callback that throws, so the case needs a registration.
static AggregateStateLayout UnimplementedLayout(AggregateLayoutInput &) {
	throw NotImplementedException("layout_limited_count has no state layout");
}

static AggregateStateLayout FailingLayout(AggregateLayoutInput &) {
	throw InvalidInputException("layout_failing_count cannot build its state layout");
}

TEST_CASE("SQL export fails for an aggregate whose state layout is not implemented",
          "[sql_export][bound_expression_sql_export][extension]") {
	DuckDB db(nullptr);
	Connection connection(db);
	ExtensionLoader loader(*db.instance, "sql_export_unimplemented_layout");
	auto function = CountStarFun::GetFunction();
	function.SetName(Identifier("layout_limited_count"));
	function.SetBindCallback(BindRecordedCount);
	function.SetStructStateExport(UnimplementedLayout);
	loader.RegisterFunction(CreateAggregateFunctionInfo(std::move(function)));
	// a frame of one row is computed without the state layout
	const vector<pair<string, int64_t>> statements {
	    {"SELECT layout_limited_count() FROM range(3)", 3},
	    {"SELECT layout_limited_count() OVER (ORDER BY i ROWS BETWEEN CURRENT ROW AND CURRENT ROW) FROM range(3) t(i)",
	     1}};
	for (auto &statement : statements) {
		auto &sql = statement.first;
		CAPTURE(sql);
		auto native = connection.Query(sql);
		REQUIRE_NO_FAIL(*native);
		REQUIRE(native->Collection().GetValue(0, 0) == Value::BIGINT(statement.second));
		// a statement that cannot be exported runs natively under explain_sql and fails under explain_sql_strict
		REQUIRE_NO_FAIL(connection.Query("SET debug_verify_statement='explain_sql'"));
		auto fallback = connection.Query(sql);
		REQUIRE_NO_FAIL(*fallback);
		REQUIRE(fallback->Collection().GetValue(0, 0) == Value::BIGINT(statement.second));
		REQUIRE_NO_FAIL(connection.Query("SET debug_verify_statement='explain_sql_strict'"));
		REQUIRE_FAIL(connection.Query(sql));
		REQUIRE_NO_FAIL(connection.Query("RESET debug_verify_statement"));
		// the export fails as unsupported, with the reason of the aggregate
		auto text = connection.Query("EXPLAIN (SQL) " + sql);
		REQUIRE(text->HasError());
		REQUIRE(text->GetErrorObject().Type() == ExceptionType::NOT_IMPLEMENTED);
		REQUIRE(
		    text->GetError().find("EXPLAIN (SQL) cannot render this query: layout_limited_count has no state layout") !=
		    string::npos);
	}
	// any other exception of the callback is no unsupported feature of the export: it is raised, also under
	// explain_sql, which does not run the statement natively then
	auto failing = CountStarFun::GetFunction();
	failing.SetName(Identifier("layout_failing_count"));
	failing.SetBindCallback(BindRecordedCount);
	failing.SetStructStateExport(FailingLayout);
	loader.RegisterFunction(CreateAggregateFunctionInfo(std::move(failing)));
	const string failing_sql = "SELECT layout_failing_count() FROM range(3)";
	REQUIRE_NO_FAIL(connection.Query(failing_sql));
	for (const string prefix : {"EXPLAIN (SQL) ", "SET debug_verify_statement='explain_sql'; "}) {
		CAPTURE(prefix);
		auto raised = connection.Query(prefix + failing_sql);
		REQUIRE(raised->HasError());
		REQUIRE(raised->GetErrorObject().Type() == ExceptionType::INVALID_INPUT);
		REQUIRE(raised->GetError().find("layout_failing_count cannot build its state layout") != string::npos);
	}
}

} // namespace bound_expression_sql_export_test
