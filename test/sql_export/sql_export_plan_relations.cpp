#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "sql_export_test_helpers.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/window_function.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/bound_expression_sql_exporter.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/logical_plan_sql_exporter.hpp"
#include "duckdb/planner/sql_export_helpers.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/planner/planner.hpp"
#include <stdexcept>
#include <type_traits>
#include "logical_plan_sql_export_test_helpers.hpp"

using namespace duckdb;

namespace logical_plan_sql_export_test {

static const Value &GetPlanIssueFact(const LogicalPlanVerificationIssue &issue, const string &name) {
	for (auto &fact : issue.facts) {
		if (fact.first == name) {
			return fact.second;
		}
	}
	throw InternalException("Missing logical plan SQL export issue fact");
}

static void SQLExportCompressionNameProbe(DataChunk &input, ExpressionState &, Vector &result) {
	result.Reference(Value::BIGINT(99), count_t(input.size()));
}

TEST_CASE("Logical plan SQL export identifies rejected output types", "[sql_export][logical_plan_sql_export]") {
	DuckDB db(nullptr);
	Connection connection(db);

	SECTION("unrepresentable output") {
		LogicalType type = LogicalType::POINTER;
		auto plan = make_uniq<LogicalEmptyResult>(
		    vector<LogicalType> {type}, vector<ColumnBinding> {ColumnBinding(TableIndex(1), ProjectionIndex(0))});
		plan->ResolveOperatorTypes();
		auto result = LogicalPlanSQLExporter::Export(*connection.context, *plan);
		RequirePlanExportIssue(result, LogicalPlanVerificationIssueCode::UNSUPPORTED_EXPORT_FEATURE);
		auto &issue = result.GetIssues()[0];
		REQUIRE(issue.construct == LogicalPlanVerificationConstructIdentity::ExportFeature("output_type"));
		REQUIRE(GetPlanIssueFact(issue, "column_index") == Value::UBIGINT(0));
		REQUIRE(GetPlanIssueFact(issue, "logical_type") == Value(type.ToString()));
		REQUIRE(GetPlanIssueFact(issue, "varchar_collations") == Value(SQLExportHelpers::TypeCollationSignature(type)));
	}
}

TEST_CASE("Logical plan SQL export preserves qualified identities through binary copies",
          "[sql_export][logical_plan_sql_export][serialization]") {
	unique_ptr<QueryNode> owned_query;
	{
		DuckDB db;
		Connection connection(db);
		REQUIRE_NO_FAIL(connection.Query("SET debug_verify_serializer=false"));
		connection.BeginTransaction();
		auto plan = OptimizeLogicalPlanExportQuery(connection, "SELECT abs(i) FROM (VALUES (-7), (2)) t(i)");
		REQUIRE(plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(plan->expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
		auto expression_copy = plan->expressions[0]->Copy();
		plan->expressions[0] = std::move(expression_copy);
		REQUIRE_NO_FAIL(connection.Query("SET debug_verify_serializer=true"));
		auto live = LogicalPlanSQLExporter::Export(*connection.context, *plan);
		REQUIRE(live.IsSuccess());
		owned_query = live.GetValue().query->Copy();
		auto restored = plan->Copy(*connection.context);
		auto copied = LogicalPlanSQLExporter::Export(*connection.context, *restored);
		REQUIRE(copied.IsSuccess());
		REQUIRE_NO_FAIL(connection.Query(copied.GetValue().query->ToString()));
		Planner::VerifyPlan(*connection.context, plan);
		REQUIRE(LogicalPlanSQLExporter::Export(*connection.context, *plan).IsSuccess());
		connection.Rollback();
	}
	DuckDB receiving_db;
	Connection receiving_connection(receiving_db);
	auto result = receiving_connection.Query(owned_query->ToString());
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
	REQUIRE(result->Collection().GetValue(0, 0) == Value::INTEGER(7));
	REQUIRE(result->Collection().GetValue(0, 1) == Value::INTEGER(2));
}

TEST_CASE("Logical plan field types follow expression SQL type admission", "[sql_export][logical_plan_sql_export]") {
	DuckDB db;
	Connection connection(db);
	auto types = LogicalType::AllTypes();
	types.push_back(LogicalType::SQLNULL);
	types.push_back(LogicalType::POINTER);
	types.push_back(LogicalType::ANY);
	const ColumnBinding binding(TableIndex(74), ProjectionIndex(0));
	for (auto &type : types) {
		for (auto &candidate : vector<LogicalType> {type, LogicalType::LIST(type)}) {
			INFO(static_cast<uint32_t>(type.id()));
			BoundColumnRefExpression expression(candidate, binding);
			BoundExpressionSQLExportContext context;
			context.resolve_binding = [&](const ColumnBinding &) -> optional<ResolvedSQLColumnReference> {
				return ResolvedSQLColumnReference {{Identifier("c0")}, candidate};
			};
			auto expression_result = BoundExpressionSQLExporter::Export(expression, context);
			SQLExportExtensionOperator op("sql_type_admission", {binding}, {candidate}, {TableIndex(74)});
			op.export_sql = [](SQLExportExtensionOperator &input, LogicalPlanSQLExportContext &,
			                   const LogicalPlanVerificationPath &path) {
				auto query = make_uniq<SelectNode>();
				for (idx_t i = 0; i < input.types.size(); i++) {
					query->select_list.push_back(ConstantExpression::Null());
				}
				return input.ExportQuery(std::move(query), path);
			};
			auto result = LogicalPlanSQLExporter::Export(*connection.context, op);
			REQUIRE(result.IsValid());
			REQUIRE(result.IsSuccess() == expression_result.IsSuccess());
		}
	}
}

TEST_CASE("Logical plan SQL export applies requested output names", "[sql_export][logical_plan_sql_export]") {
	DuckDB db(nullptr);
	Connection connection(db);
	auto plan = OptimizeLogicalPlanExportQuery(connection, "SELECT 1 AS a, 2 AS b");
	LogicalPlanSQLExportOptions options;
	options.output_names = vector<Identifier> {"same", "same"};
	auto exported = LogicalPlanSQLExporter::Export(*connection.context, *plan, options);
	REQUIRE(exported.IsSuccess());
	auto result = connection.Query(exported.GetValue().query->ToString());
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->GetNames() == vector<Identifier> {"same", "same"});
	REQUIRE(result->GetTypes() == vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER});
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(CHECK_COLUMN(result, 1, {2}));

	REQUIRE_NO_FAIL(connection.Query("CREATE TABLE explain_names(i INTEGER)"));
	auto prepared =
	    connection.Prepare("EXPLAIN (SQL) SELECT i AS \"same name\", i::BIGINT AS \"same name\" FROM explain_names");
	REQUIRE(!prepared->HasError());
	vector<Value> parameters;
	auto execute_explain = [&]() {
		return prepared->Execute(parameters);
	};
	auto first = execute_explain();
	REQUIRE_NO_FAIL(*first);
	REQUIRE(first->GetNames() == vector<Identifier> {"explain_key", "explain_value"});
	REQUIRE(first->GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::VARCHAR});
	REQUIRE(first->RowCount() == 1);
	REQUIRE(first->Collection().GetValue(0, 0) == Value("sql"));
	auto sql = first->Collection().GetValue(1, 0).GetValue<string>();
	REQUIRE(StringUtil::Contains(sql, "\nFROM"));
	auto explained = connection.Query(sql);
	REQUIRE_NO_FAIL(*explained);
	REQUIRE(explained->GetNames() == vector<Identifier> {"same name", "same name"});
	REQUIRE(explained->GetTypes() == vector<LogicalType> {LogicalType::INTEGER, LogicalType::BIGINT});
	auto repeated = execute_explain();
	REQUIRE_NO_FAIL(*repeated);
	REQUIRE(repeated->Collection().GetValue(1, 0) == Value(sql));
	REQUIRE_NO_FAIL(connection.Query("DROP TABLE explain_names"));
	REQUIRE(prepared->Execute()->HasError());
	REQUIRE_NO_FAIL(connection.Query("CREATE TABLE explain_names(i VARCHAR)"));
	auto rebound = execute_explain();
	REQUIRE_NO_FAIL(*rebound);
	auto rebound_query = connection.Query(rebound->Collection().GetValue(1, 0).GetValue<string>());
	REQUIRE_NO_FAIL(*rebound_query);
	REQUIRE(rebound_query->GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::BIGINT});
	Parser parser(*connection.context);
	parser.ParseQuery("EXPLAIN (SQL) SELECT 42");
	auto copied = parser.statements[0]->Copy();
	REQUIRE(copied->ToString() == "EXPLAIN (SQL) SELECT 42");
}

TEST_CASE("Logical plan SQL export preserves empty filter projection maps", "[sql_export][logical_plan_sql_export]") {
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("CREATE TABLE filter_input(x INTEGER,y VARCHAR,z INTEGER);"
	                                 "INSERT INTO filter_input VALUES(1,'a',10),(2,'b',20),(3,NULL,30)"));
	for (auto projection :
	     vector<vector<ProjectionIndex>> {{},
	                                      {ProjectionIndex(2), ProjectionIndex(0)},
	                                      {ProjectionIndex(1), ProjectionIndex(1), ProjectionIndex(0)}}) {
		connection.BeginTransaction();
		auto filter = make_uniq<LogicalFilter>();
		filter->children.push_back(OptimizeLogicalPlanExportQuery(connection, "SELECT * FROM filter_input WHERE x>1"));
		filter->projection_map = projection;
		filter->ResolveOperatorTypes();
		auto exported = LogicalPlanSQLExporter::Export(*connection.context, *filter);
		REQUIRE(exported.IsSuccess());
		auto copied = filter->Copy(*connection.context);
		auto copied_export = LogicalPlanSQLExporter::Export(*connection.context, *copied);
		REQUIRE(copied_export.IsSuccess());
		auto text = exported.GetValue().query->ToString();
		REQUIRE(text == copied_export.GetValue().query->ToString());
		REQUIRE_NO_FAIL(connection.Query("SET debug_disable_optimizer=true"));
		auto native = connection.Query(make_uniq<LogicalPlanStatement>(std::move(filter)));
		REQUIRE_NO_FAIL(*native);
		REQUIRE(native->RowCount() == 2);
		REQUIRE_NO_FAIL(connection.Query("SET debug_disable_optimizer=false"));
		auto generated = connection.Query(text);
		REQUIRE_NO_FAIL(*generated);
		REQUIRE(generated->GetTypes() == native->GetTypes());
		REQUIRE(SQLExportRows(*generated, true) == SQLExportRows(*native, true));
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(exported.GetValue().query);
		auto ast = connection.Query(std::move(statement));
		REQUIRE_NO_FAIL(*ast);
		REQUIRE(ast->GetTypes() == native->GetTypes());
		REQUIRE(SQLExportRows(*ast, true) == SQLExportRows(*native, true));
		connection.Rollback();
	}
}

TEST_CASE("Window SQL RANGE offsets survive copies and serialization, and a lowered frame is refused",
          "[sql_export][logical_plan_sql_export][window_sql_export][serialization]") {
	DuckDB db(nullptr);
	Connection connection(db);
	connection.BeginTransaction();
	const vector<string> queries {
	    "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 0 PRECEDING AND CURRENT ROW) FROM (VALUES (1),(2)) t(x)",
	    "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN INTERVAL 1 DAY PRECEDING AND CURRENT ROW) "
	    "FROM (VALUES (DATE '2024-02-28'),(DATE '2024-02-29')) t(x)",
	    "SELECT count(*) OVER (ORDER BY CAST(x AS TIMESTAMP) RANGE BETWEEN INTERVAL 1 DAY PRECEDING AND CURRENT ROW) "
	    "FROM (VALUES (DATE '2024-02-28'),(DATE '2024-02-29')) t(x)",
	    "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND CURRENT ROW) FROM (VALUES (1),(2)) t(x)"};
	// the ordering key keeps its type, the endpoints have the frame type. The window holds the cast of the DATE to the
	// TIMESTAMP frame apart from the key
	const vector<LogicalType> key_types {LogicalType::INTEGER, LogicalType::DATE, LogicalType::TIMESTAMP,
	                                     LogicalType::INTEGER};
	const vector<LogicalType> frame_types {LogicalType::INTEGER, LogicalType::TIMESTAMP, LogicalType::TIMESTAMP,
	                                       LogicalType::INTEGER};
	for (idx_t i = 0; i < queries.size(); i++) {
		for (idx_t route = 0; route < 3; route++) {
			CAPTURE(i, route);
			auto plan = OptimizeLogicalPlanExportQuery(connection, queries[i]);
			auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
			REQUIRE(op);
			if (route == 1) {
				op->expressions[0] = op->expressions[0]->Copy();
			} else if (route == 2) {
				plan = plan->Copy(*connection.context);
				op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
			}
			auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
			REQUIRE(window.HasRangeOffsets());
			REQUIRE(window.OrderBy()[0].expression->GetReturnType() == key_types[i]);
			REQUIRE(window.RangeStart()->GetReturnType() == frame_types[i]);
			REQUIRE((window.RangeOrder() != nullptr) == (key_types[i] != frame_types[i]));
			auto exported = LogicalPlanSQLExporter::Export(*connection.context, *plan);
			REQUIRE(exported.IsSuccess());
			// the lowered frame holds the endpoint in place of the offset, as a plan written before v2.1.0 does
			window.LowerRangeFrame();
			REQUIRE(!window.HasRangeOffsets());
			REQUIRE(!window.RangeOrder());
			REQUIRE(window.OrderBy()[0].expression->GetReturnType() == frame_types[i]);
			REQUIRE(window.StartExpr()->GetReturnType() == frame_types[i]);
			auto lowered = plan->Copy(*connection.context);
			auto without_offset = LogicalPlanSQLExporter::Export(*connection.context, *lowered);
			REQUIRE(without_offset.HasError());
			REQUIRE(without_offset.GetIssues()[0].construct->identifier == "window_range_offset");
		}
		// a serializer that targets v2.0.0 writes the lowered frame, which is what that version reads
		CAPTURE(i);
		auto plan = OptimizeLogicalPlanExportQuery(connection, queries[i]);
		Allocator allocator;
		MemoryStream stream(allocator);
		SerializationOptions options;
		options.storage_compatibility = StorageCompatibility::FromString("v2.0.0");
		BinarySerializer::Serialize(*plan, stream, options);
		stream.Rewind();
		bound_parameter_map_t parameters;
		auto legacy = BinaryDeserializer::Deserialize<LogicalOperator>(stream, *connection.context, parameters);
		auto op = FindLogicalPlanExportOperator(*legacy, LogicalOperatorType::LOGICAL_WINDOW);
		REQUIRE(op);
		auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
		REQUIRE(!window.HasRangeOffsets());
		REQUIRE(window.OrderBy()[0].expression->GetReturnType() == frame_types[i]);
		REQUIRE(window.StartExpr()->GetReturnType() == frame_types[i]);
		REQUIRE(LogicalPlanSQLExporter::Export(*connection.context, *legacy).HasError());
		// the plan this build holds is not changed by writing it
		op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
		REQUIRE(op->expressions[0]->Cast<BoundWindowExpression>().HasRangeOffsets());
	}
	connection.Rollback();
}

//! Records the ids of the fields an object writes itself, which are the fields its reader has to know
class WrittenFieldIds : public Serializer {
public:
	explicit WrittenFieldIds(SerializationOptions options_p) {
		options = std::move(options_p);
	}

	bool Wrote(field_id_t field_id) const {
		return fields.count(field_id) > 0;
	}

protected:
	void OnPropertyBegin(const field_id_t field_id, const char *) override {
		if (depth == 0) {
			fields.insert(field_id);
		}
	}
	void OnPropertyEnd() override {
	}
	void OnOptionalPropertyBegin(const field_id_t field_id, const char *, bool present) override {
		if (present && depth == 0) {
			fields.insert(field_id);
		}
	}
	void OnOptionalPropertyEnd(bool) override {
	}
	void OnObjectBegin() override {
		depth++;
	}
	void OnObjectEnd() override {
		depth--;
	}
	void OnListBegin(idx_t) override {
	}
	void OnListEnd() override {
	}
	void OnNullableBegin(bool) override {
	}
	void OnNullableEnd() override {
	}
	void WriteNull() override {
	}
	void WriteValue(bool) override {
	}
	void WriteValue(uint8_t) override {
	}
	void WriteValue(int8_t) override {
	}
	void WriteValue(uint16_t) override {
	}
	void WriteValue(int16_t) override {
	}
	void WriteValue(uint32_t) override {
	}
	void WriteValue(int32_t) override {
	}
	void WriteValue(uint64_t) override {
	}
	void WriteValue(int64_t) override {
	}
	void WriteValue(hugeint_t) override {
	}
	void WriteValue(uhugeint_t) override {
	}
	void WriteValue(float) override {
	}
	void WriteValue(double) override {
	}
	void WriteValue(const string_t) override {
	}
	void WriteValue(const string &) override {
	}
	void WriteValue(const char *) override {
	}
	void WriteDataPtr(const_data_ptr_t, idx_t) override {
	}

private:
	idx_t depth = 0;
	set<field_id_t> fields;
};

TEST_CASE("Window expressions written for v2.0.0 hold no RANGE frame endpoint fields",
          "[sql_export][logical_plan_sql_export][window_sql_export][serialization]") {
	// no statement writes a plan for an older reader with its default values: json_serialize_plan targets the
	// latest version, and the serializer verification reads with this build's reader, which knows the fields
	DuckDB db(nullptr);
	Connection connection(db);
	connection.BeginTransaction();
	const vector<string> queries {
	    "SELECT row_number() OVER () FROM (VALUES (1),(2)) t(x)",
	    "SELECT sum(x) OVER (ORDER BY x ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM (VALUES (1),(2)) t(x)",
	    "SELECT sum(x) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND CURRENT ROW) FROM (VALUES (1),(2)) t(x)",
	    "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND 2::BIGINT FOLLOWING) FROM (VALUES (1),(2)) "
	    "t(x)",
	    // the window holds the cast of the key to the DOUBLE and to the TIMESTAMP frame
	    "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND 2::DOUBLE FOLLOWING) "
	    "FROM (VALUES (1::BIGINT),(2)) t(x)",
	    "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN INTERVAL 1 DAY PRECEDING AND CURRENT ROW) "
	    "FROM (VALUES (DATE '2024-02-28'),(DATE '2024-02-29')) t(x)"};
	const vector<field_id_t> range_fields {221, 222, 223};
	idx_t with_range_order = 0;
	for (auto &query : queries) {
		auto plan = OptimizeLogicalPlanExportQuery(connection, query);
		auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
		REQUIRE(op);
		auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
		with_range_order += window.RangeOrder() ? 1 : 0;
		for (auto serialize_default_values : {false, true}) {
			CAPTURE(query, serialize_default_values);
			SerializationOptions options;
			options.serialize_default_values = serialize_default_values;
			// a reader before v2.1.0 ends a window after the fields it knows, whether a later one holds a value or not
			options.storage_compatibility = StorageCompatibility::FromString("v2.0.0");
			WrittenFieldIds legacy(options);
			window.Serialize(legacy);
			REQUIRE(legacy.Wrote(203));
			for (auto field_id : range_fields) {
				REQUIRE(!legacy.Wrote(field_id));
			}
			options.storage_compatibility = StorageCompatibility::Latest();
			WrittenFieldIds latest(options);
			window.Serialize(latest);
			REQUIRE(latest.Wrote(221) == (serialize_default_values || window.RangeStart()));
			REQUIRE(latest.Wrote(222) == (serialize_default_values || window.RangeEnd()));
			REQUIRE(latest.Wrote(223) == (serialize_default_values || window.RangeOrder()));
		}
	}
	REQUIRE(with_range_order == 3);
	connection.Rollback();
}

//! Replaces the references to one operand of a RANGE frame expression
static void ReplaceRangeReference(unique_ptr<Expression> &expr, idx_t index,
                                  const std::function<unique_ptr<Expression>()> &replacement) {
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_REF) {
		if (expr->Cast<BoundReferenceExpression>().Index() == index) {
			expr = replacement();
		}
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<Expression> &child) { ReplaceRangeReference(child, index, replacement); });
}

TEST_CASE("A window whose RANGE frame cannot be lowered is refused when read",
          "[sql_export][logical_plan_sql_export][window_sql_export][serialization]") {
	// SQL cannot reach these windows: the binder builds none of them. They are plans that another writer built, and
	// each one breaks an assumption of BoundWindowExpression::LowerRangeFrame or of the window operator, which would
	// otherwise fail with an internal error after the plan was accepted
	DuckDB db(nullptr);
	Connection connection(db);
	connection.BeginTransaction();
	auto &context = *connection.context;
	// an INTEGER key in a BIGINT frame: the cast is held back in range_order
	const string held_back = "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND 2::BIGINT FOLLOWING) "
	                         "FROM (VALUES (1),(2)) t(x)";
	// a BIGINT key in a DOUBLE frame, whose start takes the BIGINT: the cast merges keys
	const string with_key = "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND 2::DOUBLE FOLLOWING) "
	                        "FROM (VALUES (1::BIGINT),(2)) t(x)";
	// a BIGINT key in a DOUBLE frame, whose endpoints take the key as a DOUBLE
	const string double_key = "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1::DOUBLE PRECEDING AND 2::DOUBLE "
	                          "FOLLOWING) FROM (VALUES (1::BIGINT),(2)) t(x)";
	// a DATE key in a TIMESTAMP frame, whose endpoint takes the DATE
	const string date_key = "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN INTERVAL 1 DAY PRECEDING AND CURRENT ROW) "
	                        "FROM (VALUES (DATE '2024-02-28'),(DATE '2024-02-29')) t(x)";
	// an INTEGER key in an INTEGER frame: no cast
	const string no_cast = "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND 2 FOLLOWING) "
	                       "FROM (VALUES (1),(2)) t(x)";
	// a NULL offset folds its endpoint, which is then a NULL of the BIGINT frame over no operand
	const string folded = "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN NULL::BIGINT PRECEDING AND 2 FOLLOWING) "
	                      "FROM (VALUES (1),(2)) t(x)";
	// a BIGINT key in a BIGINT frame: no cast
	const string wide = "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN CURRENT ROW AND 1::BIGINT FOLLOWING) "
	                    "FROM (VALUES (127::BIGINT),(5)) t(x)";
	// a volatile key, which physical planning evaluates once and replaces in the endpoints of the lowered frame
	const string volatile_key = "SELECT count(*) OVER (ORDER BY x + (random() * 0)::INTEGER RANGE BETWEEN 1 PRECEDING "
	                            "AND 2::BIGINT FOLLOWING) FROM (VALUES (1),(2)) t(x)";
	struct Defect {
		string name;
		string query;
		std::function<void(BoundWindowExpression &)> apply;
	};
	const auto reference = [](const LogicalType &type, idx_t index) {
		return [=]() -> unique_ptr<Expression> {
			return make_uniq<BoundReferenceExpression>(type, index);
		};
	};
	vector<Defect> defects;
	defects.emplace_back(
	    Defect {"an endpoint and no offset to compute it from", held_back, [](BoundWindowExpression &window) {
		            window.StartExprMutable().reset();
	            }});
	defects.emplace_back(
	    Defect {"an endpoint of a boundary that has none", held_back, [](BoundWindowExpression &window) {
		            window.EndExprMutable().reset();
		            window.WindowEndMutable() = WindowBoundary::CURRENT_ROW_RANGE;
	            }});
	defects.emplace_back(Defect {"an endpoint of a ROWS boundary", held_back, [](BoundWindowExpression &window) {
		                             window.WindowStartMutable() = WindowBoundary::EXPR_PRECEDING_ROWS;
		                             window.WindowEndMutable() = WindowBoundary::EXPR_FOLLOWING_ROWS;
	                             }});
	defects.emplace_back(Defect {"no ordering key to offset from", held_back, [](BoundWindowExpression &window) {
		                             window.OrderByMutable().clear();
	                             }});
	defects.emplace_back(Defect {"two ordering keys", held_back, [](BoundWindowExpression &window) {
		                             auto &orders = window.OrderByMutable();
		                             auto second = orders[0].expression->Copy();
		                             orders.emplace_back(orders[0].type, orders[0].null_order, std::move(second));
	                             }});
	defects.emplace_back(
	    Defect {"the cast of the key of a frame without endpoints", held_back, [](BoundWindowExpression &window) {
		            window.RangeStartMutable().reset();
		            window.RangeEndMutable().reset();
	            }});
	defects.emplace_back(Defect {"a half lowered frame: one offset has its endpoint, the other is taken for one",
	                             held_back, [](BoundWindowExpression &window) {
		                             window.RangeEndMutable().reset();
	                             }});
	defects.emplace_back(Defect {
	    "a key of another type than the endpoints were bound over", held_back, [](BoundWindowExpression &window) {
		    window.OrderByMutable()[0].expression = make_uniq<BoundConstantExpression>(Value::BIGINT(1));
	    }});
	defects.emplace_back(Defect {"an offset of another type than the endpoint was bound over", held_back,
	                             [](BoundWindowExpression &window) {
		                             window.StartExprMutable() = make_uniq<BoundConstantExpression>(Value::BIGINT(1));
	                             }});
	defects.emplace_back(Defect {"a second reference to the offset, which the endpoint holds once", held_back,
	                             [&](BoundWindowExpression &window) {
		                             ReplaceRangeReference(window.RangeStartMutable(), 0,
		                                                   reference(LogicalType::INTEGER, 1));
	                             }});
	defects.emplace_back(
	    Defect {"a reference to an operand that does not exist", held_back, [&](BoundWindowExpression &window) {
		            ReplaceRangeReference(window.RangeStartMutable(), 1, reference(LogicalType::INTEGER, 2));
	            }});
	defects.emplace_back(
	    Defect {"the cast of the key refers to the offset", held_back, [&](BoundWindowExpression &window) {
		            ReplaceRangeReference(window.RangeOrderMutable(), 0, reference(LogicalType::INTEGER, 1));
	            }});
	defects.emplace_back(
	    Defect {"a column reference in an endpoint", held_back, [](BoundWindowExpression &window) {
		            ReplaceRangeReference(window.RangeStartMutable(), 0, []() -> unique_ptr<Expression> {
			            return make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
			                                                       ColumnBinding(TableIndex(0), ProjectionIndex(0)));
		            });
	            }});
	defects.emplace_back(
	    Defect {"an endpoint of another type than the frame", held_back, [](BoundWindowExpression &window) {
		            auto &start = window.RangeStartMutable();
		            REQUIRE(BoundCastExpression::IsCast(*start));
		            auto &cast = start->Cast<BoundFunctionExpression>();
		            auto child = std::move(BoundCastExpression::ChildMutable(cast));
		            start = std::move(child);
	            }});
	defects.emplace_back(Defect {"endpoints of two types", held_back, [&](BoundWindowExpression &window) {
		                             auto &end = window.RangeEndMutable();
		                             end = BoundCastExpression::AddCastToType(context, std::move(end),
		                                                                      LogicalType::HUGEINT);
	                             }});
	defects.emplace_back(
	    Defect {"a held back cast that is not a cast of the key", held_back, [](BoundWindowExpression &window) {
		            window.RangeOrderMutable() = make_uniq<BoundConstantExpression>(Value::BIGINT(1));
	            }});
	defects.emplace_back(
	    Defect {"a key of another type than the frame without its cast", with_key, [](BoundWindowExpression &window) {
		            window.RangeOrderMutable().reset();
	            }});
	defects.emplace_back(
	    Defect {"an ordering key without its expression", held_back, [](BoundWindowExpression &window) {
		            window.OrderByMutable()[0].expression.reset();
	            }});
	defects.emplace_back(Defect {"a lowered frame without its endpoint", held_back, [](BoundWindowExpression &window) {
		                             window.LowerRangeFrame();
		                             window.StartExprMutable().reset();
	                             }});
	defects.emplace_back(Defect {"a lowered frame whose endpoint has another type than its ordering key", held_back,
	                             [](BoundWindowExpression &window) {
		                             window.LowerRangeFrame();
		                             window.StartExprMutable() = make_uniq<BoundConstantExpression>(Value::INTEGER(1));
	                             }});

	// what the window operator looks the endpoints up by: the sense of the ordering key and its physical type
	const auto without_sense = [](BoundWindowExpression &window) {
		window.OrderByMutable()[0].type = OrderType::INVALID;
	};
	const auto to_boolean = [&](unique_ptr<Expression> &expr) {
		expr = BoundCastExpression::AddCastToType(context, std::move(expr), LogicalType::BOOLEAN);
	};
	const auto constant = [](const Value &value) {
		return [=]() -> unique_ptr<Expression> {
			return make_uniq<BoundConstantExpression>(value);
		};
	};
	defects.emplace_back(Defect {"an ordering key without a sense", held_back, without_sense});
	defects.emplace_back(
	    Defect {"a lowered frame whose ordering key has no sense", held_back, [&](BoundWindowExpression &window) {
		            window.LowerRangeFrame();
		            without_sense(window);
	            }});
	// a frame that is well formed in every other respect: one cast of the key, and each endpoint under one cast
	defects.emplace_back(
	    Defect {"a frame type the window operator cannot look up", held_back, [&](BoundWindowExpression &window) {
		            window.RangeOrderMutable() = make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0U);
		            to_boolean(window.RangeOrderMutable());
		            for (auto endpoint : {&window.RangeStartMutable(), &window.RangeEndMutable()}) {
			            if (BoundCastExpression::IsCast(**endpoint)) {
				            auto &cast = (*endpoint)->Cast<BoundFunctionExpression>();
				            auto call = std::move(BoundCastExpression::ChildMutable(cast));
				            *endpoint = std::move(call);
			            }
			            REQUIRE(!BoundCastExpression::IsCast(**endpoint));
			            to_boolean(*endpoint);
		            }
	            }});
	defects.emplace_back(Defect {"a lowered frame of a type the window operator cannot look up", held_back,
	                             [&](BoundWindowExpression &window) {
		                             window.LowerRangeFrame();
		                             to_boolean(window.OrderByMutable()[0].expression);
		                             to_boolean(window.StartExprMutable());
		                             to_boolean(window.EndExprMutable());
	                             }});
	// an endpoint is the offset from the key, or NULL for a NULL offset: the exported text is written from the offset
	defects.emplace_back(
	    Defect {"an endpoint that does not refer to the key", held_back, [&](BoundWindowExpression &window) {
		            ReplaceRangeReference(window.RangeStartMutable(), 0, constant(Value::INTEGER(1)));
	            }});
	defects.emplace_back(
	    Defect {"an endpoint that does not refer to its offset", held_back, [&](BoundWindowExpression &window) {
		            ReplaceRangeReference(window.RangeStartMutable(), 1, constant(Value::INTEGER(1)));
	            }});
	defects.emplace_back(
	    Defect {"an endpoint that refers to its offset twice", held_back, [&](BoundWindowExpression &window) {
		            vector<unique_ptr<Expression>> operands;
		            operands.emplace_back(window.RangeStart()->Copy());
		            operands.emplace_back(window.RangeStart()->Copy());
		            FunctionBinder function_binder(context);
		            window.RangeStartMutable() = function_binder.BindScalarFunction(
		                Identifier::DefaultSchema(), Identifier("+"), std::move(operands), true);
		            REQUIRE(window.RangeStart()->GetReturnType() == LogicalType::BIGINT);
	            }});
	defects.emplace_back(
	    Defect {"a NULL endpoint over an offset that is not NULL", held_back, [&](BoundWindowExpression &window) {
		            window.RangeStartMutable() = constant(Value(LogicalType::BIGINT))();
	            }});
	defects.emplace_back(Defect {"a constant endpoint that is not NULL", folded, [&](BoundWindowExpression &window) {
		                             window.RangeStartMutable() = constant(Value::BIGINT(0))();
	                             }});
	defects.emplace_back(
	    Defect {"the cast of the key does not refer to it", with_key, [&](BoundWindowExpression &window) {
		            ReplaceRangeReference(window.RangeOrderMutable(), 0, constant(Value::BIGINT(1)));
	            }});
	// what relates the parts of a frame to each other: the two boundaries, and the sense of the ordering key to the
	// arithmetic of the endpoints
	defects.emplace_back(
	    Defect {"a function of the key that is not its cast", with_key, [&](BoundWindowExpression &window) {
		            vector<unique_ptr<Expression>> operands;
		            operands.emplace_back(std::move(window.RangeOrderMutable()));
		            FunctionBinder function_binder(context);
		            window.RangeOrderMutable() = function_binder.BindScalarFunction(
		                Identifier::DefaultSchema(), Identifier("-"), std::move(operands), true);
		            REQUIRE(window.RangeOrder()->GetReturnType() == LogicalType::DOUBLE);
	            }});
	for (auto boundary : {WindowBoundary::EXPR_FOLLOWING_ROWS, WindowBoundary::EXPR_FOLLOWING_GROUPS}) {
		defects.emplace_back(Defect {"an offset in rows or groups next to the offset of a RANGE frame", held_back,
		                             [boundary](BoundWindowExpression &window) {
			                             window.RangeEndMutable().reset();
			                             window.WindowEndMutable() = boundary;
		                             }});
	}
	// the boundary next to a RANGE offset is one a RANGE frame has at that end: a current row in rows or groups gives
	// the frame that unit in its text, and a frame does not start after its partition or end before it
	for (auto boundary :
	     {WindowBoundary::CURRENT_ROW_ROWS, WindowBoundary::CURRENT_ROW_GROUPS, WindowBoundary::UNBOUNDED_FOLLOWING}) {
		defects.emplace_back(Defect {"a start that a RANGE frame does not have next to its offset", held_back,
		                             [boundary](BoundWindowExpression &window) {
			                             window.RangeStartMutable().reset();
			                             window.StartExprMutable().reset();
			                             window.WindowStartMutable() = boundary;
		                             }});
	}
	for (auto boundary :
	     {WindowBoundary::CURRENT_ROW_ROWS, WindowBoundary::CURRENT_ROW_GROUPS, WindowBoundary::UNBOUNDED_PRECEDING}) {
		defects.emplace_back(Defect {"an end that a RANGE frame does not have next to its offset", held_back,
		                             [boundary](BoundWindowExpression &window) {
			                             window.RangeEndMutable().reset();
			                             window.EndExprMutable().reset();
			                             window.WindowEndMutable() = boundary;
		                             }});
	}
	// the endpoint is the key minus or plus the offset, in that order and each below one cast at most. The offset
	// minus the key, and an endpoint over a function of one operand, have the references, the types and the function
	// name of a valid endpoint
	const auto endpoint_operands = [](unique_ptr<Expression> &endpoint) -> vector<unique_ptr<Expression>> & {
		optional_ptr<Expression> call = endpoint.get();
		while (BoundCastExpression::IsCast(*call)) {
			call = BoundCastExpression::ChildMutable(call->Cast<BoundFunctionExpression>()).get();
		}
		auto &operands = call->Cast<BoundFunctionExpression>().GetChildrenMutable();
		REQUIRE(operands.size() == 2);
		return operands;
	};
	const auto start_operands = [&](BoundWindowExpression &window) -> vector<unique_ptr<Expression>> & {
		return endpoint_operands(window.RangeStartMutable());
	};
	defects.emplace_back(
	    Defect {"an endpoint that takes the offset before the key", no_cast, [&](BoundWindowExpression &window) {
		            auto &operands = start_operands(window);
		            REQUIRE(operands[0]->GetReturnType() == operands[1]->GetReturnType());
		            std::swap(operands[0], operands[1]);
	            }});
	for (idx_t operand = 0; operand < 2; operand++) {
		defects.emplace_back(Defect {"an endpoint that takes a function of the key or of the offset", no_cast,
		                             [&, operand](BoundWindowExpression &window) {
			                             auto &taken = start_operands(window)[operand];
			                             const auto type = taken->GetReturnType();
			                             vector<unique_ptr<Expression>> negated;
			                             negated.emplace_back(std::move(taken));
			                             FunctionBinder function_binder(context);
			                             taken = function_binder.BindScalarFunction(
			                                 Identifier::DefaultSchema(), Identifier("-"), std::move(negated), true);
			                             REQUIRE(taken->GetReturnType() == type);
		                             }});
	}
	// a cast that the binder does not put there. The exporter writes the frame from the key and the offsets, and the
	// text binds the endpoint without it: a narrowing cast raises or, as a TRY_CAST, makes the endpoint NULL
	for (idx_t operand = 0; operand < 2; operand++) {
		defects.emplace_back(Defect {"an endpoint that takes the key or the offset under a second cast", no_cast,
		                             [&, operand](BoundWindowExpression &window) {
			                             auto &taken = start_operands(window)[operand];
			                             const auto type = taken->GetReturnType();
			                             taken = BoundCastExpression::AddCastToType(context, std::move(taken),
			                                                                        LogicalType::TINYINT);
			                             taken = BoundCastExpression::AddCastToType(context, std::move(taken), type);
			                             REQUIRE(BoundCastExpression::IsCast(*taken));
		                             }});
	}
	defects.emplace_back(Defect {"an endpoint under a second cast", held_back, [&](BoundWindowExpression &window) {
		                             auto &start = window.RangeStartMutable();
		                             REQUIRE(BoundCastExpression::IsCast(*start));
		                             const auto type = start->GetReturnType();
		                             start = BoundCastExpression::AddCastToType(context, std::move(start),
		                                                                        LogicalType::TINYINT);
		                             start = BoundCastExpression::AddCastToType(context, std::move(start), type);
	                             }});
	defects.emplace_back(
	    Defect {"an endpoint that takes the key under a TRY_CAST", held_back, [&](BoundWindowExpression &window) {
		            auto &key = endpoint_operands(window.RangeEndMutable())[0];
		            REQUIRE(BoundCastExpression::IsCast(*key));
		            const auto type = key->GetReturnType();
		            auto &cast = key->Cast<BoundFunctionExpression>();
		            auto operand = std::move(BoundCastExpression::ChildMutable(cast));
		            key = BoundCastExpression::AddCastToType(context, std::move(operand), type, true);
		            REQUIRE(BoundCastExpression::IsTryCast(key->Cast<BoundFunctionExpression>()));
	            }});
	defects.emplace_back(
	    Defect {"a TRY_CAST of the key to the frame type", held_back, [&](BoundWindowExpression &window) {
		            auto &order = window.RangeOrderMutable();
		            const auto type = order->GetReturnType();
		            auto &cast = order->Cast<BoundFunctionExpression>();
		            auto operand = std::move(BoundCastExpression::ChildMutable(cast));
		            order = BoundCastExpression::AddCastToType(context, std::move(operand), type, true);
		            REQUIRE(BoundCastExpression::IsTryCast(order->Cast<BoundFunctionExpression>()));
	            }});
	// the cast of the key is a cast of the reference to it, of a frame that holds offsets
	defects.emplace_back(
	    Defect {"a reference to the key in place of its cast", no_cast, [](BoundWindowExpression &window) {
		            window.RangeOrderMutable() = make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0U);
	            }});
	defects.emplace_back(
	    Defect {"the cast of a key of another type than the ordering key", no_cast, [&](BoundWindowExpression &window) {
		            window.RangeOrderMutable() = BoundCastExpression::AddCastToType(
		                context, make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0U), LogicalType::INTEGER);
		            REQUIRE(BoundCastExpression::IsCast(*window.RangeOrder()));
	            }});
	const auto integer_boundaries = [](BoundWindowExpression &window) {
		window.RangeStartMutable().reset();
		window.RangeEndMutable().reset();
		window.StartExprMutable() = make_uniq<BoundConstantExpression>(Value::INTEGER(1));
		window.EndExprMutable() = make_uniq<BoundConstantExpression>(Value::INTEGER(1));
	};
	defects.emplace_back(
	    Defect {"a lowered frame that still holds the cast of its key", held_back, [&](BoundWindowExpression &window) {
		            integer_boundaries(window);
		            REQUIRE(window.RangeOrder());
	            }});
	defects.emplace_back(
	    Defect {"the cast of the key of a frame without offsets", held_back, [&](BoundWindowExpression &window) {
		            integer_boundaries(window);
		            window.StartExprMutable().reset();
		            window.EndExprMutable().reset();
		            window.WindowStartMutable() = WindowBoundary::UNBOUNDED_PRECEDING;
		            window.WindowEndMutable() = WindowBoundary::CURRENT_ROW_RANGE;
		            REQUIRE(window.RangeOrder());
	            }});
	const auto flip_sense = [](BoundWindowExpression &window) {
		auto &sense = window.OrderByMutable()[0].type;
		sense = sense == OrderType::ASCENDING ? OrderType::DESCENDING : OrderType::ASCENDING;
	};
	defects.emplace_back(
	    Defect {"an ordering key of the other sense than its endpoints were bound for", held_back, flip_sense});
	defects.emplace_back(
	    Defect {"an ordering key of the other sense under a cast that can fail", date_key, flip_sense});

	// The window holds what its key, its offsets and its boundaries bind, and nothing that only has the shape of it.
	// A cast with another number of operands than one: the check reads no operand of an expression that it has not
	// compared, and lowering finds none to dereference
	defects.emplace_back(
	    Defect {"a cast of the key with a second operand", with_key, [](BoundWindowExpression &window) {
		            auto &cast = window.RangeOrderMutable()->Cast<BoundFunctionExpression>();
		            cast.GetChildrenMutable().push_back(make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 1U));
	            }});
	defects.emplace_back(
	    Defect {"a cast of the key without an operand", with_key, [](BoundWindowExpression &window) {
		            window.RangeOrderMutable()->Cast<BoundFunctionExpression>().GetChildrenMutable().clear();
	            }});
	defects.emplace_back(Defect {"an endpoint that takes the key under a cast without an operand", held_back,
	                             [&](BoundWindowExpression &window) {
		                             auto &key = endpoint_operands(window.RangeEndMutable())[0];
		                             REQUIRE(BoundCastExpression::IsCast(*key));
		                             key->Cast<BoundFunctionExpression>().GetChildrenMutable().clear();
	                             }});
	defects.emplace_back(Defect {"an endpoint cast without an operand", held_back, [](BoundWindowExpression &window) {
		                             auto &start = window.RangeStartMutable();
		                             REQUIRE(BoundCastExpression::IsCast(*start));
		                             start->Cast<BoundFunctionExpression>().GetChildrenMutable().clear();
	                             }});
	// One cast on the key and on each operand, to a type the binder does not take them in: TINYINT arithmetic over a
	// BIGINT key overflows at 127 + 1, and the text written from the key and the offset binds BIGINT arithmetic
	defects.emplace_back(Defect {
	    "a narrowing cast on the key and on the operands", wide, [&](BoundWindowExpression &window) {
		    REQUIRE(!window.RangeOrder());
		    const auto narrow = [&](idx_t operand) {
			    return BoundCastExpression::AddCastToType(
			        context, make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, operand), LogicalType::TINYINT);
		    };
		    window.RangeOrderMutable() = narrow(0);
		    vector<unique_ptr<Expression>> operands;
		    operands.emplace_back(narrow(0));
		    operands.emplace_back(narrow(1));
		    FunctionBinder function_binder(context);
		    window.RangeEndMutable() = function_binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier("+"),
		                                                                  std::move(operands), true);
		    REQUIRE(window.RangeEnd()->GetReturnType() == LogicalType::TINYINT);
	    }});
	// widening casts that the binder does not put there either: BIGINT arithmetic over an INTEGER key and offset does
	// not overflow where the INTEGER arithmetic of the text does
	defects.emplace_back(Defect {
	    "a widening cast on the key and on the operands", no_cast, [&](BoundWindowExpression &window) {
		    REQUIRE(!window.RangeOrder());
		    const auto widen = [&](idx_t operand) {
			    return BoundCastExpression::AddCastToType(
			        context, make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, operand), LogicalType::BIGINT);
		    };
		    window.RangeOrderMutable() = widen(0);
		    for (auto endpoint : {&window.RangeStartMutable(), &window.RangeEndMutable()}) {
			    const auto name = endpoint == &window.RangeStartMutable() ? "-" : "+";
			    vector<unique_ptr<Expression>> operands;
			    operands.emplace_back(widen(0));
			    operands.emplace_back(widen(1));
			    FunctionBinder function_binder(context);
			    *endpoint = function_binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier(name),
			                                                   std::move(operands), true);
			    REQUIRE((*endpoint)->GetReturnType() == LogicalType::BIGINT);
		    }
	    }});
	// a NULL offset is held as the constant it is: the binder folds it, and so does the optimizer
	defects.emplace_back(
	    Defect {"a NULL endpoint over an offset that only folds to NULL", folded, [&](BoundWindowExpression &window) {
		            window.StartExprMutable() = BoundCastExpression::AddCastToType(
		                context, make_uniq<BoundConstantExpression>(Value(LogicalType::INTEGER)), LogicalType::BIGINT);
		            REQUIRE(window.StartExpr()->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
	            }});
	// a function that is read names the types it was bound for apart from its operands
	defects.emplace_back(Defect {"a cast of the key that was bound for another type than its operand", with_key,
	                             [&](BoundWindowExpression &window) {
		                             auto cast = BoundCastExpression::AddCastToType(
		                                 context, make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0U),
		                                 LogicalType::DOUBLE);
		                             BoundCastExpression::ChildMutable(cast->Cast<BoundFunctionExpression>()) =
		                                 make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0U);
		                             window.RangeOrderMutable() = std::move(cast);
	                             }});
	// the boundary next to a RANGE offset, in a frame whose type the other boundary does not decide
	for (auto boundary : {WindowBoundary::CURRENT_ROW_ROWS, WindowBoundary::CURRENT_ROW_GROUPS,
	                      WindowBoundary::UNBOUNDED_PRECEDING, WindowBoundary::EXPR_FOLLOWING_ROWS}) {
		defects.emplace_back(Defect {"an end of another unit in a frame of the type of its key", no_cast,
		                             [boundary](BoundWindowExpression &window) {
			                             window.RangeEndMutable().reset();
			                             if (boundary != WindowBoundary::EXPR_FOLLOWING_ROWS) {
				                             window.EndExprMutable().reset();
			                             }
			                             window.WindowEndMutable() = boundary;
		                             }});
	}
	// a frame is lowered as a whole, also where the offset that has no endpoint has the type of the key
	defects.emplace_back(Defect {"a start that holds its endpoint next to an end that holds its offset", no_cast,
	                             [](BoundWindowExpression &window) {
		                             window.RangeStartMutable().reset();
	                             }});
	defects.emplace_back(Defect {"an end that holds its endpoint next to a start that holds its offset", no_cast,
	                             [](BoundWindowExpression &window) {
		                             window.RangeEndMutable().reset();
	                             }});
	defects.emplace_back(Defect {"a lowered frame whose end has another type than its ordering key", held_back,
	                             [](BoundWindowExpression &window) {
		                             window.LowerRangeFrame();
		                             window.EndExprMutable() = make_uniq<BoundConstantExpression>(Value::INTEGER(1));
	                             }});
	// an endpoint is the call of the function that the operands bind: its type is the type of that function, and the
	// function is the one for the types of its operands
	defects.emplace_back(
	    Defect {"an endpoint whose type is not the type of its function", no_cast, [](BoundWindowExpression &window) {
		            window.RangeEndMutable()->SetReturnType(LogicalType::BIGINT);
	            }});
	defects.emplace_back(Defect {"an endpoint that calls the function of other types than its operands have", wide,
	                             [&](BoundWindowExpression &window) {
		                             vector<unique_ptr<Expression>> dates;
		                             dates.emplace_back(make_uniq<BoundReferenceExpression>(LogicalType::DATE, 0U));
		                             dates.emplace_back(make_uniq<BoundReferenceExpression>(LogicalType::DATE, 1U));
		                             FunctionBinder function_binder(context);
		                             auto call = function_binder.BindScalarFunction(
		                                 Identifier::DefaultSchema(), Identifier("-"), std::move(dates), true);
		                             REQUIRE(call->GetReturnType() == LogicalType::BIGINT);
		                             auto &operands = call->Cast<BoundFunctionExpression>().GetChildrenMutable();
		                             operands[0] = make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0U);
		                             operands[1] = make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 1U);
		                             window.RangeEndMutable() = std::move(call);
		                             window.WindowEndMutable() = WindowBoundary::EXPR_PRECEDING_RANGE;
		                             window.WindowStartMutable() = WindowBoundary::UNBOUNDED_PRECEDING;
	                             }});
	// a frame runs forward, as the parser has it: its text does not parse otherwise
	defects.emplace_back(
	    Defect {"a frame from the current row to an offset before it", no_cast, [](BoundWindowExpression &window) {
		            window.RangeEndMutable() = std::move(window.RangeStartMutable());
		            window.EndExprMutable() = std::move(window.StartExprMutable());
		            window.WindowEndMutable() = WindowBoundary::EXPR_PRECEDING_RANGE;
		            window.WindowStartMutable() = WindowBoundary::CURRENT_ROW_RANGE;
	            }});
	defects.emplace_back(Defect {"a frame from an offset after the current row to the current row", no_cast,
	                             [](BoundWindowExpression &window) {
		                             window.RangeStartMutable() = std::move(window.RangeEndMutable());
		                             window.StartExprMutable() = std::move(window.EndExprMutable());
		                             window.WindowStartMutable() = WindowBoundary::EXPR_FOLLOWING_RANGE;
		                             window.WindowEndMutable() = WindowBoundary::CURRENT_ROW_RANGE;
	                             }});
	defects.emplace_back(Defect {"a frame from an offset after the current row to an offset before it", no_cast,
	                             [](BoundWindowExpression &window) {
		                             std::swap(window.WindowStartMutable(), window.WindowEndMutable());
		                             std::swap(window.StartExprMutable(), window.EndExprMutable());
		                             std::swap(window.RangeStartMutable(), window.RangeEndMutable());
	                             }});
	defects.emplace_back(Defect {"a lowered frame from the current row to an offset before it", no_cast,
	                             [](BoundWindowExpression &window) {
		                             window.LowerRangeFrame();
		                             window.EndExprMutable() = std::move(window.StartExprMutable());
		                             window.WindowEndMutable() = WindowBoundary::EXPR_PRECEDING_RANGE;
		                             window.WindowStartMutable() = WindowBoundary::CURRENT_ROW_RANGE;
	                             }});
	// the key and the offsets read columns: a reference in them is an operand of no endpoint
	defects.emplace_back(Defect {"an offset that is a reference", no_cast, [](BoundWindowExpression &window) {
		                             window.StartExprMutable() =
		                                 make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 7U);
	                             }});
	defects.emplace_back(Defect {
	    "an offset that holds a reference", no_cast, [&](BoundWindowExpression &window) {
		    vector<unique_ptr<Expression>> operands;
		    operands.emplace_back(make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 1U));
		    FunctionBinder function_binder(context);
		    window.EndExprMutable() =
		        function_binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier("abs"), std::move(operands));
		    REQUIRE(window.EndExpr()->GetReturnType() == LogicalType::INTEGER);
	    }});
	defects.emplace_back(Defect {"a key that is a reference", no_cast, [](BoundWindowExpression &window) {
		                             window.OrderByMutable()[0].expression =
		                                 make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0U);
	                             }});
	defects.emplace_back(
	    Defect {"an endpoint of a lowered frame that holds a reference", no_cast, [](BoundWindowExpression &window) {
		            window.LowerRangeFrame();
		            window.StartExprMutable() = make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0U);
	            }});
	// physical planning evaluates a volatile key once and replaces its copy in the volatile endpoints of a lowered
	// frame: an endpoint that calls another volatile function holds no copy to replace
	const auto random_endpoint = [&](const LogicalType &type) {
		FunctionBinder function_binder(context);
		vector<unique_ptr<Expression>> no_operands;
		auto call = function_binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier("random"),
		                                               std::move(no_operands));
		REQUIRE(call->IsVolatile());
		return BoundCastExpression::AddCastToType(context, std::move(call), type);
	};
	defects.emplace_back(Defect {"a lowered frame over a volatile key whose volatile endpoint does not hold the key",
	                             volatile_key, [&](BoundWindowExpression &window) {
		                             window.LowerRangeFrame();
		                             REQUIRE(window.OrderBy()[0].expression->IsVolatile());
		                             window.StartExprMutable() = random_endpoint(window.StartExpr()->GetReturnType());
	                             }});

	const auto read = [&](LogicalOperator &plan) {
		Allocator allocator;
		MemoryStream stream(allocator);
		SerializationOptions options;
		options.storage_compatibility = StorageCompatibility::Latest();
		BinarySerializer::Serialize(plan, stream, options);
		stream.Rewind();
		bound_parameter_map_t parameters;
		return BinaryDeserializer::Deserialize<LogicalOperator>(stream, context, parameters);
	};
	// the windows the binder builds are read, as they are and lowered
	for (auto &query : {held_back, with_key, double_key, date_key, no_cast, folded, wide, volatile_key}) {
		for (auto lowered : {false, true}) {
			CAPTURE(query, lowered);
			auto plan = OptimizeLogicalPlanExportQuery(connection, query);
			auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
			REQUIRE(op);
			auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
			REQUIRE(window.HasRangeOffsets());
			REQUIRE((window.RangeOrder() != nullptr) == (query != no_cast && query != wide));
			if (lowered) {
				window.LowerRangeFrame();
			}
			REQUIRE(window.RangeFrameIsValid(context));
			REQUIRE_NOTHROW(read(*plan));
		}
	}
	{
		// the endpoint of a NULL offset is a constant and holds no copy of a volatile key: such a frame is read
		auto plan = OptimizeLogicalPlanExportQuery(connection, volatile_key);
		auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
		REQUIRE(op);
		auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
		window.LowerRangeFrame();
		window.StartExprMutable() = make_uniq<BoundConstantExpression>(Value(window.StartExpr()->GetReturnType()));
		REQUIRE(window.RangeFrameIsValid(context));
		REQUIRE_NOTHROW(read(*plan));
	}
	for (auto &defect : defects) {
		CAPTURE(defect.name);
		auto plan = OptimizeLogicalPlanExportQuery(connection, defect.query);
		auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
		REQUIRE(op);
		auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
		REQUIRE(window.RangeFrameIsValid(context));
		defect.apply(window);
		// a refusal, and no internal error about a part that is missing
		REQUIRE_NOTHROW(window.RangeFrameIsValid(context));
		REQUIRE(!window.RangeFrameIsValid(context));
		REQUIRE_THROWS_WITH(
		    read(*plan), Catch::Matchers::Contains("Window RANGE frame endpoints do not match the frame boundaries"));
	}
	// The window is checked against what the session that reads it binds. A session that binds another endpoint for
	// the key and the offset refuses the plan: under a DECIMAL limit of 38 digits the frame of a DECIMAL(38,0) key
	// keeps that width, and has one digit more without the limit
	auto plan = OptimizeLogicalPlanExportQuery(connection,
	                                           "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND CURRENT "
	                                           "ROW) FROM (VALUES (1::DECIMAL(38,0)), (2)) t(x)");
	REQUIRE_NOTHROW(read(*plan));
	REQUIRE_NO_FAIL(connection.Query("SET max_decimal_width=38"));
	REQUIRE_THROWS_WITH(read(*plan),
	                    Catch::Matchers::Contains("Window RANGE frame endpoints do not match the frame boundaries"));
	REQUIRE_NO_FAIL(connection.Query("RESET max_decimal_width"));
	REQUIRE_NOTHROW(read(*plan));
	connection.Rollback();
}

TEST_CASE("The endpoints of a RANGE frame count for what the window is and are compared",
          "[sql_export][logical_plan_sql_export][window_sql_export]") {
	// SQL cannot reach these: no + or - in the tree is volatile or inconsistent, no rule asks a window with boundary
	// expressions whether it can throw, and no rule compares two windows of one operator that differ only in their
	// endpoints. The members are Expression overrides and are read through that interface
	DuckDB db(nullptr);
	Connection connection(db);
	connection.BeginTransaction();
	const string query = "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) "
	                     "FROM (VALUES (1),(2)) t(x)";
	auto plan = OptimizeLogicalPlanExportQuery(connection, query);
	auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
	// the children are a column and two constants. The endpoint arithmetic is checked for overflow
	REQUIRE(!window.OrderBy()[0].expression->CanThrow());
	REQUIRE(!window.StartExpr()->CanThrow());
	REQUIRE(!window.EndExpr()->CanThrow());
	REQUIRE(window.RangeStart()->CanThrow());
	REQUIRE(window.CanThrow());
	REQUIRE(!window.IsVolatile());
	REQUIRE(window.IsConsistent());

	// x - 1 and x + 1 over the same children
	auto copy = window.Copy();
	REQUIRE(window.Equals(*copy));
	auto &other = copy->Cast<BoundWindowExpression>();
	REQUIRE(!Expression::Equals(window.RangeStart(), window.RangeEnd()));
	other.RangeStartMutable() = window.RangeEnd()->Copy();
	REQUIRE(Expression::Equals(window.StartExpr(), other.StartExpr()));
	REQUIRE(window.OrderBy()[0].Equals(other.OrderBy()[0]));
	REQUIRE(!window.Equals(other));

	// one cast of the key to the DOUBLE frame, and no cast over the same ordering key and endpoints
	auto key_plan = OptimizeLogicalPlanExportQuery(
	    connection, "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND 1::DOUBLE FOLLOWING) "
	                "FROM (VALUES (1::BIGINT),(2)) t(x)");
	auto key_op = FindLogicalPlanExportOperator(*key_plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(key_op);
	auto &key_window = key_op->expressions[0]->Cast<BoundWindowExpression>();
	REQUIRE(key_window.RangeOrder());
	REQUIRE(key_window.OrderBy()[0].expression->GetReturnType() == LogicalType::BIGINT);
	auto key_copy = key_window.Copy();
	REQUIRE(key_window.Equals(*key_copy));
	auto &other_key = key_copy->Cast<BoundWindowExpression>();
	other_key.RangeOrderMutable().reset();
	REQUIRE(key_window.OrderBy()[0].Equals(other_key.OrderBy()[0]));
	REQUIRE(!key_window.Equals(other_key));

	// a volatile endpoint
	auto volatile_plan = OptimizeLogicalPlanExportQuery(connection, "SELECT (random() * 10)::INTEGER FROM range(2)");
	auto projection = FindLogicalPlanExportOperator(*volatile_plan, LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(projection);
	REQUIRE(projection->expressions[0]->IsVolatile());
	REQUIRE(projection->expressions[0]->GetReturnType() == window.RangeEnd()->GetReturnType());
	other.RangeEndMutable() = projection->expressions[0]->Copy();
	REQUIRE(other.IsVolatile());
	REQUIRE(!other.IsConsistent());
	connection.Rollback();
}

TEST_CASE("Lowering a RANGE frame keeps the statistics that describe its ordering key",
          "[sql_export][logical_plan_sql_export][window_sql_export]") {
	// SQL cannot reach these: the statistics of an ordering key are read by the sort layout, which takes only whether
	// the key can be NULL. Statistics of another type than their expression are a defect all the same
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(
	    connection.Query("CREATE TABLE range_stats AS SELECT i::INTEGER AS x, i::BIGINT AS b FROM range(10) r(i)"));
	connection.BeginTransaction();
	// the cast of the INTEGER key is held back: the statistics of the key do not describe the BIGINT
	auto plan = OptimizeLogicalPlanExportQuery(connection, "SELECT count(*) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING "
	                                                       "AND 2::BIGINT FOLLOWING) FROM range_stats");
	auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
	auto &order = window.OrderByMutable()[0];
	REQUIRE(order.stats);
	REQUIRE(order.stats->GetType() == LogicalType::INTEGER);
	REQUIRE(NumericStats::HasMinMax(*order.stats));
	const auto can_have_null = order.stats->CanHaveNull();
	window.LowerRangeFrame();
	REQUIRE(order.expression->GetReturnType() == LogicalType::BIGINT);
	REQUIRE(order.stats->GetType() == LogicalType::BIGINT);
	REQUIRE(!NumericStats::HasMinMax(*order.stats));
	REQUIRE(order.stats->CanHaveNull() == can_have_null);

	// a cast that merges keys is held apart from the ordering key as well
	plan = OptimizeLogicalPlanExportQuery(connection, "SELECT count(*) OVER (ORDER BY b RANGE BETWEEN 1 PRECEDING AND "
	                                                  "2::DOUBLE FOLLOWING) FROM range_stats");
	op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	auto &cast_window = op->expressions[0]->Cast<BoundWindowExpression>();
	auto &cast_order = cast_window.OrderByMutable()[0];
	REQUIRE(cast_window.RangeOrder());
	REQUIRE(cast_order.stats);
	REQUIRE(cast_order.stats->GetType() == LogicalType::BIGINT);
	REQUIRE(NumericStats::HasMinMax(*cast_order.stats));
	cast_window.LowerRangeFrame();
	REQUIRE(cast_order.expression->GetReturnType() == LogicalType::DOUBLE);
	REQUIRE(cast_order.stats->GetType() == LogicalType::DOUBLE);
	REQUIRE(!NumericStats::HasMinMax(*cast_order.stats));
	connection.Rollback();
}

TEST_CASE("Window SQL export writes the RANGE offset the window holds",
          "[sql_export][logical_plan_sql_export][window_sql_export]") {
	DuckDB db(nullptr);
	Connection connection(db);
	connection.BeginTransaction();
	auto plan = OptimizeLogicalPlanExportQuery(
	    connection, "SELECT sum(x) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND CURRENT ROW) "
	                "FROM (VALUES (1),(2),(4)) t(x)");
	auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
	// the offset is a child of the window: the endpoint arithmetic refers to it by position
	REQUIRE(window.StartExpr()->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);
	window.StartExprMutable() = make_uniq<BoundConstantExpression>(Value::INTEGER(2));
	auto changed = LogicalPlanSQLExporter::Export(*connection.context, *plan);
	REQUIRE(changed.IsSuccess());
	auto text = changed.GetValue().query->ToString();
	REQUIRE(text.find("CAST(2 AS INTEGER) PRECEDING") != string::npos);
	auto generated = connection.Query(text);
	auto original = connection.Query("SELECT sum(x) OVER (ORDER BY x RANGE BETWEEN 2 PRECEDING AND CURRENT ROW) "
	                                 "FROM (VALUES (1),(2),(4)) t(x)");
	REQUIRE_NO_FAIL(*generated);
	REQUIRE_NO_FAIL(*original);
	REQUIRE(SQLExportRows(*generated, false) == SQLExportRows(*original, false));

	// a constant offset over a DECIMAL key keeps the type it was written in: the endpoint arithmetic fits it
	plan = OptimizeLogicalPlanExportQuery(connection,
	                                      "SELECT sum(x) OVER (ORDER BY x RANGE BETWEEN 1 PRECEDING AND CURRENT ROW) "
	                                      "FROM (VALUES (1.0),(2.0),(4.0)) t(x)");
	op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	auto &decimal_window = op->expressions[0]->Cast<BoundWindowExpression>();
	REQUIRE(decimal_window.StartExpr()->GetReturnType() == LogicalType::INTEGER);
	REQUIRE(decimal_window.RangeStart()->GetReturnType().id() == LogicalTypeId::DECIMAL);
	auto exported = LogicalPlanSQLExporter::Export(*connection.context, *plan);
	REQUIRE(exported.IsSuccess());
	REQUIRE(exported.GetValue().query->ToString().find("CAST(1 AS INTEGER) PRECEDING") != string::npos);
	connection.Rollback();
}

TEST_CASE("Window SQL export retains logical signatures and context boundaries",
          "[sql_export][logical_plan_sql_export][window_sql_export]") {
	DuckDB db(nullptr);
	Connection connection(db);
	connection.BeginTransaction();
	auto plan = OptimizeLogicalPlanExportQuery(connection, "SELECT lead(x) OVER (ORDER BY x) FROM (VALUES(1),(2))t(x)");
	auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
	auto &function = *window.WindowFunctionMutable();
	const vector<LogicalType> arguments {LogicalType::INTEGER, LogicalType::BIGINT, LogicalType::INTEGER};
	REQUIRE(function.GetLogicalArguments() == arguments);
	REQUIRE(function.GetLogicalReturnType() == LogicalType::INTEGER);
	auto copy = plan->Copy(*connection.context);
	auto copied_op = FindLogicalPlanExportOperator(*copy, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(copied_op);
	auto &copied = *copied_op->expressions[0]->Cast<BoundWindowExpression>().WindowFunction();
	REQUIRE(copied.GetLogicalArguments() == arguments);
	REQUIRE(copied.GetLogicalReturnType() == LogicalType::INTEGER);
	auto binding = window.GetChildren()[0]->Cast<BoundColumnRefExpression>().Binding();
	BoundExpressionSQLExportContext context;
	context.resolve_binding = [binding](const ColumnBinding &candidate) -> optional<ResolvedSQLColumnReference> {
		if (candidate == binding) {
			return ResolvedSQLColumnReference {{Identifier("x")}, LogicalType::INTEGER};
		}
		return {};
	};
	auto standalone = BoundExpressionSQLExporter::Export(window, context);
	REQUIRE(standalone.HasError());
	REQUIRE(standalone.GetIssues()[0].code == LogicalPlanVerificationIssueCode::UNSUPPORTED_EXPRESSION);
	LogicalPlanVerificationPath path;
	path.components.push_back({LogicalPlanVerificationPathComponentType::OPERATOR_EXPRESSION, 0});
	auto exported = BoundExpressionSQLExporter::ExportWindowAtPath(window, context, path);
	REQUIRE(exported.IsSuccess());
	auto text = exported.GetValue()->ToString();
	auto result = connection.Query("SELECT " + text + " FROM (VALUES(1),(2))t(x)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {2, Value()}));
	connection.Rollback();
}

TEST_CASE("Window SQL export writes a lowered RANGE frame only over a NULL key",
          "[sql_export][logical_plan_sql_export][window_sql_export][serialization]") {
	// SQL cannot reach the export of a plan that was read: EXPLAIN (SQL) and the statement verifier export the plan
	// the session holds, also under storage_compatibility_version='v2.0.0'. A plan read back from that target holds
	// endpoints in place of offsets over a key that is not NULL
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("SET threads=1"));
	const auto read_v200 = [&](LogicalOperator &plan) {
		Allocator allocator;
		MemoryStream stream(allocator);
		SerializationOptions options;
		options.storage_compatibility = StorageCompatibility::FromString("v2.0.0");
		BinarySerializer::Serialize(plan, stream, options);
		stream.Rewind();
		bound_parameter_map_t parameters;
		return BinaryDeserializer::Deserialize<LogicalOperator>(stream, *connection.context, parameters);
	};
	// two DECIMAL keys that are one DOUBLE: a DOUBLE offset would make them peers, and each row would count two
	const vector<string> keys {"(VALUES (9007199254740992::DECIMAL(18,0)), (9007199254740993::DECIMAL(18,0))) t(k)",
	                           "(VALUES (9007199254740992::BIGINT), (9007199254740993::BIGINT)) t(k)"};
	const vector<string> frames {"NULL::DECIMAL(18,0) PRECEDING AND CURRENT ROW",
	                             "NULL::DECIMAL(18,0) PRECEDING AND NULL::DECIMAL(18,0) FOLLOWING",
	                             "NULL::BIGINT PRECEDING AND CURRENT ROW"};
	for (auto &key : keys) {
		for (auto &frame : frames) {
			const auto query =
			    "SELECT k, count(*) OVER (ORDER BY k RANGE BETWEEN " + frame + ") FROM " + key + " ORDER BY k";
			CAPTURE(query);
			auto native = connection.Query(query);
			REQUIRE_NO_FAIL(*native);
			connection.BeginTransaction();
			auto plan = OptimizeLogicalPlanExportQuery(connection, query);
			// the plan the session holds has the offsets and is exported from them
			auto held = LogicalPlanSQLExporter::Export(*connection.context, *plan);
			REQUIRE(held.IsSuccess());
			auto legacy = read_v200(*plan);
			auto op = FindLogicalPlanExportOperator(*legacy, LogicalOperatorType::LOGICAL_WINDOW);
			REQUIRE(op);
			auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
			REQUIRE(!window.HasRangeOffsets());
			auto refused = LogicalPlanSQLExporter::Export(*connection.context, *legacy);
			REQUIRE(refused.HasError());
			REQUIRE(refused.GetIssues()[0].message.find("The RANGE endpoint does not retain its SQL offset") !=
			        string::npos);
			// the plan that was read returns the rows of the statement
			auto direct = connection.Query(make_uniq<LogicalPlanStatement>(std::move(legacy)));
			REQUIRE_NO_FAIL(*direct);
			REQUIRE(SQLExportRows(*direct, true) == SQLExportRows(*native, true));
			connection.Rollback();
			auto text = connection.Query(held.GetValue().query->ToString());
			REQUIRE_NO_FAIL(*text);
			REQUIRE(SQLExportRows(*text, true) == SQLExportRows(*native, true));
		}
	}
	// over a NULL key the lowered frame is written with NULL offsets, the DECIMAL one as a DOUBLE, from the plan the
	// session holds and from the plan that was read
	for (string key : {"NULL::DECIMAL(18,0)", "NULL::BIGINT", "NULL::DATE"}) {
		const string offset = key == "NULL::DATE" ? "x" : "1";
		const auto query = "SELECT x, count(*) OVER (ORDER BY " + key + " RANGE BETWEEN " + offset +
		                   " PRECEDING AND CURRENT ROW) FROM (VALUES (1), (2), (3)) t(x) ORDER BY x";
		CAPTURE(query);
		auto native = connection.Query(query);
		REQUIRE_NO_FAIL(*native);
		for (auto read : {false, true}) {
			CAPTURE(read);
			connection.BeginTransaction();
			auto plan = OptimizeLogicalPlanExportQuery(connection, query);
			if (read) {
				plan = read_v200(*plan);
			}
			auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
			REQUIRE(op);
			REQUIRE(!op->expressions[0]->Cast<BoundWindowExpression>().HasRangeOffsets());
			auto exported = LogicalPlanSQLExporter::Export(*connection.context, *plan);
			REQUIRE(exported.IsSuccess());
			const auto text = exported.GetValue().query->ToString();
			REQUIRE((text.find("CAST(NULL AS DOUBLE) PRECEDING") != string::npos) == (key == "NULL::DECIMAL(18,0)"));
			connection.Rollback();
			auto result = connection.Query(text);
			REQUIRE_NO_FAIL(*result);
			REQUIRE(SQLExportRows(*result, true) == SQLExportRows(*native, true));
		}
	}
}

TEST_CASE("Window SQL export decides on a RANGE frame without a client context",
          "[sql_export][logical_plan_sql_export][window_sql_export]") {
	// SQL cannot reach an export without a client context: EXPLAIN (SQL) and the statement verifier have one. Whether
	// a frame with offsets is written is decided from the window alone, so the two exports agree
	DuckDB db(nullptr);
	Connection connection(db);
	connection.BeginTransaction();
	struct Frame {
		string over;
		bool exported;
	};
	const vector<Frame> frames {
	    // a column or a constant key: the frame is written with any offset
	    {"ORDER BY a RANGE BETWEEN b PRECEDING AND CURRENT ROW", true},
	    {"ORDER BY a RANGE BETWEEN CURRENT ROW AND b + 1 FOLLOWING", true},
	    {"ORDER BY 7 RANGE BETWEEN b PRECEDING AND CURRENT ROW", true},
	    // a computed key: only with offsets whose evaluation cannot be observed
	    {"ORDER BY a + 1 RANGE BETWEEN 1 PRECEDING AND 2 FOLLOWING", true},
	    {"ORDER BY a + 1 RANGE BETWEEN b PRECEDING AND CURRENT ROW", false},
	    {"ORDER BY a + 1 RANGE BETWEEN 1 PRECEDING AND b FOLLOWING", false},
	    {"ORDER BY a + 1 RANGE BETWEEN UNBOUNDED PRECEDING AND b FOLLOWING", false},
	};
	for (auto &frame : frames) {
		CAPTURE(frame.over);
		auto plan = OptimizeLogicalPlanExportQuery(connection, "SELECT count(*) OVER (" + frame.over +
		                                                           ") FROM (VALUES (1, 0), (2, 1), (3, 1)) t(a, b)");
		auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
		REQUIRE(op);
		auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
		REQUIRE(window.HasRangeOffsets());
		column_binding_map_t<ResolvedSQLColumnReference> columns;
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
		    window, [&](const BoundColumnRefExpression &column) {
			    if (!columns.count(column.Binding())) {
				    const auto name = "c" + to_string(columns.size());
				    columns.emplace(column.Binding(),
				                    ResolvedSQLColumnReference {{Identifier(name)}, column.GetReturnType()});
			    }
		    });
		BoundExpressionSQLExportContext context;
		REQUIRE(!context.client_context);
		context.resolve_binding = [&](const ColumnBinding &candidate) -> optional<ResolvedSQLColumnReference> {
			auto entry = columns.find(candidate);
			if (entry == columns.end()) {
				return {};
			}
			return entry->second;
		};
		LogicalPlanVerificationPath path;
		path.components.push_back({LogicalPlanVerificationPathComponentType::OPERATOR_EXPRESSION, 0});
		auto exported = BoundExpressionSQLExporter::ExportWindowAtPath(window, context, path);
		REQUIRE(exported.IsSuccess() == frame.exported);
		if (!frame.exported) {
			REQUIRE(exported.GetIssues().size() == 1);
			REQUIRE(exported.GetIssues()[0].code == LogicalPlanVerificationIssueCode::UNSUPPORTED_EXPORT_FEATURE);
			REQUIRE(exported.GetIssues()[0].message.find("The RANGE frame has a computed ordering key") !=
			        string::npos);
		}
		// the export of the plan, which has the client context, decides the same
		REQUIRE(LogicalPlanSQLExporter::Export(*connection.context, *plan).IsSuccess() == frame.exported);
	}
	// A NULL constant is no key of a frame that holds its offsets: the binder and the expression rewriter lower such
	// a frame, so only a plan of another writer holds one. Its text is lowered when it is bound, and is refused
	auto plan = OptimizeLogicalPlanExportQuery(connection,
	                                           "SELECT count(*) OVER (ORDER BY 7 RANGE BETWEEN b PRECEDING AND CURRENT "
	                                           "ROW) FROM (VALUES (1, 0), (2, 1), (3, 1)) t(a, b)");
	auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
	REQUIRE(window.HasRangeOffsets());
	REQUIRE(LogicalPlanSQLExporter::Export(*connection.context, *plan).IsSuccess());
	auto &key = window.OrderByMutable()[0].expression;
	REQUIRE(key->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);
	key = make_uniq<BoundConstantExpression>(Value(key->GetReturnType()));
	auto refused = LogicalPlanSQLExporter::Export(*connection.context, *plan);
	REQUIRE(refused.HasError());
	REQUIRE(refused.GetIssues()[0].message.find("The RANGE frame has a computed ordering key") != string::npos);

	// A boundary that holds its endpoint in place of the offset has no offset to ask, also next to a boundary that
	// holds one. The binder lowers a frame as a whole, so this is a plan of another writer as well
	plan =
	    OptimizeLogicalPlanExportQuery(connection, "SELECT count(*) OVER (ORDER BY a + 1 RANGE BETWEEN NULL::INTEGER "
	                                               "PRECEDING AND 2 FOLLOWING) FROM (VALUES (1, 0), (2, 1)) t(a, b)");
	op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	auto &half_lowered = op->expressions[0]->Cast<BoundWindowExpression>();
	REQUIRE(half_lowered.RangeStart());
	REQUIRE(half_lowered.RangeEnd());
	half_lowered.RangeStartMutable().reset();
	REQUIRE(half_lowered.HasRangeOffsets());
	REQUIRE_NOTHROW(LogicalPlanSQLExporter::Export(*connection.context, *plan));
	refused = LogicalPlanSQLExporter::Export(*connection.context, *plan);
	REQUIRE(refused.HasError());
	REQUIRE(refused.GetIssues()[0].message.find("The RANGE endpoint does not retain its SQL offset") != string::npos);

	// The offset under its cast is the second operand of the endpoint function, which is below the cast of the
	// endpoint to the frame type. The binder puts no cast that can raise on such an offset, so this is a plan of
	// another writer too
	plan = OptimizeLogicalPlanExportQuery(connection, "SELECT count(*) OVER (ORDER BY a + 1 RANGE BETWEEN 1 PRECEDING "
	                                                  "AND 2::BIGINT FOLLOWING) FROM (VALUES (1, 0), (2, 1)) t(a, b)");
	op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(op);
	REQUIRE(LogicalPlanSQLExporter::Export(*connection.context, *plan).IsSuccess());
	auto &cast_endpoint = op->expressions[0]->Cast<BoundWindowExpression>().RangeStartMutable();
	REQUIRE(BoundCastExpression::IsCast(*cast_endpoint));
	auto &endpoint_call = BoundCastExpression::ChildMutable(cast_endpoint->Cast<BoundFunctionExpression>());
	auto &offset_operand = endpoint_call->Cast<BoundFunctionExpression>().GetChildrenMutable()[1];
	REQUIRE(!offset_operand->CanThrow());
	const auto offset_type = offset_operand->GetReturnType();
	offset_operand =
	    BoundCastExpression::AddCastToType(*connection.context, std::move(offset_operand), LogicalType::TINYINT);
	offset_operand = BoundCastExpression::AddCastToType(*connection.context, std::move(offset_operand), offset_type);
	REQUIRE(offset_operand->CanThrow());
	refused = LogicalPlanSQLExporter::Export(*connection.context, *plan);
	REQUIRE(refused.HasError());
	REQUIRE(refused.GetIssues()[0].message.find("The RANGE frame has a computed ordering key") != string::npos);
	connection.Rollback();
}

TEST_CASE("The readers of a RANGE ordering take the key the window operator sorts by",
          "[sql_export][logical_plan_sql_export][window_sql_export][serialization]") {
	// SQL does not show which key a rule takes: the window orders by the BIGINT and holds its cast to the DOUBLE frame
	// apart from it. The window operator sorts by the cast key, and LoweredOrderKey is that key for a rule that reads
	// the ordering before the frame is lowered
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("CREATE TABLE range_keys AS SELECT * FROM (VALUES (1::BIGINT), (2)) t(k)"));
	const string query = "SELECT k FROM range_keys QUALIFY row_number() OVER (ORDER BY k RANGE BETWEEN 1::DOUBLE "
	                     "PRECEDING AND CURRENT ROW) = 1";
	for (auto &disabled : {"", "top_n_window_elimination"}) {
		CAPTURE(disabled);
		REQUIRE_NO_FAIL(connection.Query("SET disabled_optimizers='" + string(disabled) + "'"));
		connection.BeginTransaction();
		auto &context = *connection.context;
		Parser parser(context);
		parser.ParseQuery(query);
		Planner planner(context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto plan = std::move(planner.plan);
		auto op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_WINDOW);
		REQUIRE(op);
		auto &window = op->expressions[0]->Cast<BoundWindowExpression>();
		REQUIRE(window.RangeOrder());
		REQUIRE(window.OrderBy()[0].expression->GetReturnType() == LogicalType::BIGINT);
		REQUIRE(window.LoweredOrderKey()->GetReturnType() == LogicalType::DOUBLE);
		REQUIRE(window.RangeFrameIsValid(context));
		auto lowered = window.Copy();
		auto &lowered_window = lowered->Cast<BoundWindowExpression>();
		lowered_window.LowerRangeFrame();
		CHECK(window.LoweredOrderKey()->Equals(*lowered_window.OrderBy()[0].expression));
		plan->ResolveOperatorTypes();
		auto result = connection.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		CAPTURE(result->ToString());
		CHECK(CHECK_COLUMN(result, 0, {1}));
		connection.Rollback();
	}
}

TEST_CASE("Copied UNION SQL outlives its plan and original exported AST",
          "[sql_export][logical_plan_sql_export][set_operation_sql_export]") {
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("SET threads=1; CREATE SEQUENCE seq"));
	connection.BeginTransaction();
	auto plan = OptimizeLogicalPlanExportQuery(connection,
	                                           "SELECT x,nextval('seq') y FROM (SELECT nextval('seq') x FROM range(2) "
	                                           "UNION ALL SELECT 0 WHERE false LIMIT 1)t");
	auto exported = LogicalPlanSQLExporter::Export(*connection.context, *plan);
	REQUIRE(exported.IsSuccess());
	auto statement = make_uniq<SelectStatement>();
	statement->node = exported.GetValue().query->Copy();
	plan.reset();
	exported.GetValue().query.reset();
	auto result = connection.Query(std::move(statement));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 1);
	REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(1));
	REQUIRE(result->Collection().GetValue(1, 0) == Value::BIGINT(3));
	connection.Rollback();
}

TEST_CASE("Logical plan SQL export rejects nonrepeatable seeded sampling",
          "[sql_export][logical_plan_sql_export][sample_sql_export]") {
	DuckDB db(nullptr);
	Connection connection(db);
	connection.BeginTransaction();
	auto plan = OptimizeLogicalPlanExportQuery(connection, "SELECT * FROM range(10000) USING SAMPLE 31 (reservoir,42)");
	auto sample_op = FindLogicalPlanExportOperator(*plan, LogicalOperatorType::LOGICAL_SAMPLE);
	REQUIRE(sample_op);
	auto &sample = sample_op->Cast<LogicalSample>();
	sample.sample_options->repeatable = false;
	for (bool binary : {false, true}) {
		CAPTURE(binary);
		auto copy = binary ? sample.Copy(*connection.context) : nullptr;
		auto exported = LogicalPlanSQLExporter::Export(*connection.context, copy ? *copy : sample);
		REQUIRE(exported.HasError());
		REQUIRE(exported.IsValid());
		REQUIRE(exported.GetIssues()[0].phase == LogicalPlanVerificationPhase::PLAN_EXPORT);
		REQUIRE(exported.GetIssues()[0].code == LogicalPlanVerificationIssueCode::UNSUPPORTED_EXPORT_FEATURE);
		REQUIRE(exported.GetIssues()[0].construct ==
		        LogicalPlanVerificationConstructIdentity::ExportFeature("sample_repeatability"));
	}
	connection.Rollback();
}

TEST_CASE("Logical plan SQL export discards extracted scan order hints",
          "[sql_export][logical_plan_sql_export][sample_sql_export][table_source_sql]") {
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("CREATE TABLE sample_source AS SELECT i FROM range(10000) t(i)"));
	connection.BeginTransaction();

	auto ordered_plan =
	    OptimizeLogicalPlanExportQuery(connection, "SELECT i FROM sample_source ORDER BY i DESC LIMIT 5");
	auto &ordered_get =
	    FindLogicalPlanExportOperator(*ordered_plan, LogicalOperatorType::LOGICAL_GET)->Cast<LogicalGet>();
	REQUIRE(ordered_get.row_group_order_options);
	for (bool binary : {false, true}) {
		auto copy = binary ? ordered_get.Copy(*connection.context) : nullptr;
		auto ordered_export = LogicalPlanSQLExporter::Export(*connection.context, copy ? *copy : ordered_get);
		INFO((ordered_export.HasError() ? ordered_export.GetIssues()[0].message : string()));
		REQUIRE(ordered_export.IsSuccess());
		auto expected = connection.Query("SELECT i FROM sample_source");
		auto actual = connection.Query(ordered_export.GetValue().query->ToString());
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(SQLExportRows(*actual, true) == SQLExportRows(*expected, true));
	}
	connection.Rollback();
}

TEST_CASE("Logical plan SQL export retains sampling errors and partial consumption",
          "[sql_export][logical_plan_sql_export][sample_sql_export]") {
	for (const auto &clause : {"31 (reservoir,42)", "50% (bernoulli,42)", "50% (system,42)"}) {
		for (idx_t consumption = 0; consumption < 3; consumption++) {
			for (bool late_error : {false, true}) {
				auto sql = string("SELECT * FROM (SELECT i,nextval('seq') v,") +
				           (late_error ? "CASE WHEN i<8192 THEN i ELSE error('sample input reached') END" : "i") +
				           " e FROM range(10000)t(i)) USING SAMPLE " + clause + (consumption == 1 ? " LIMIT 1" : "");
				vector<string> expected_rows;
				Value expected_sequence;
				bool expected_error = false;
				for (auto route : {0, 3, 4}) {
					if (route == 4 && (consumption != 0 || late_error)) {
						continue;
					}
					CAPTURE(clause, consumption, late_error, route);
					DuckDB db(nullptr);
					Connection connection(db);
					REQUIRE_NO_FAIL(connection.Query("SET threads=1; "
					                                 "SET max_streaming_buffer_size='1b'; CREATE SEQUENCE seq"));
					connection.BeginTransaction();
					auto plan = OptimizeLogicalPlanExportQuery(connection, sql);
					auto exported = LogicalPlanSQLExporter::Export(*connection.context, *plan);
					REQUIRE(exported.IsSuccess());
					QueryParameters parameters;
					unique_ptr<QueryResult> result;
					if (route == 0) {
						result = SubmitSQLExportResult(*connection.context, sql, parameters);
					} else if (route == 3) {
						result = SubmitSQLExportResult(*connection.context, exported.GetValue().query->ToString(),
						                               parameters);
					} else {
						auto statement = make_uniq<SelectStatement>();
						statement->node = std::move(exported.GetValue().query);
						result = SubmitSQLExportResult(*connection.context, std::move(statement), parameters);
					}
					unique_ptr<QueryResultStream<>> stream;
					if (!result->HasError()) {
						stream = make_uniq<QueryResultStream<>>(std::move(result));
					}
					vector<string> rows;
					while (stream && !stream->HasError()) {
						auto chunk = stream->Fetch();
						if (!chunk) {
							break;
						}
						for (idx_t row = 0; row < chunk->size(); row++) {
							rows.push_back(chunk->GetValue(0, row).ToString() + ":" +
							               chunk->GetValue(1, row).ToString() + ":" +
							               chunk->GetValue(2, row).ToString());
						}
						if (consumption == 2) {
							break;
						}
					}
					auto has_error = (stream ? stream->HasError() : result->HasError());
					if (has_error) {
						REQUIRE(late_error);
						REQUIRE(StringUtil::Contains((stream ? stream->GetError() : result->GetError()),
						                             "sample input reached"));
					}
					stream.reset();
					result.reset();
					connection.Rollback();
					auto sequence = connection.Query("SELECT currval('seq')");
					REQUIRE_NO_FAIL(*sequence);
					if (route == 0) {
						expected_rows = std::move(rows);
						expected_sequence = sequence->Collection().GetValue(0, 0);
						expected_error = has_error;
					} else {
						REQUIRE(rows == expected_rows);
						REQUIRE(has_error == expected_error);
						REQUIRE(sequence->Collection().GetValue(0, 0) == expected_sequence);
					}
				}
			}
		}
	}
}

TEST_CASE("SQL export preserves ordinary functions with compression-like names",
          "[sql_export][logical_plan_sql_export][compressed_materialization]") {
	DuckDB db(nullptr);
	Connection connection(db);
	ExtensionLoader loader(*db.instance, "sql_export_compression_name_probe");
	loader.UseDefaultSchema();
	for (auto name : {"__internal_compress_integral_probe", "__internal_decompress_integral_probe"}) {
		loader.RegisterFunction(
		    ScalarFunction(name, {LogicalType::BIGINT}, LogicalType::BIGINT, SQLExportCompressionNameProbe));
	}
	connection.BeginTransaction();
	for (auto name : {"__internal_compress_integral_probe", "__internal_decompress_integral_probe"}) {
		for (bool binary_copy : {false, true}) {
			CAPTURE(name, binary_copy);
			auto sql = string("SELECT ") + name + "(i) FROM range(2)t(i)";
			auto plan = OptimizeLogicalPlanExportQuery(connection, sql);
			if (binary_copy) {
				plan = plan->Copy(*connection.context);
			}
			auto exported = LogicalPlanSQLExporter::Export(*connection.context, *plan);
			INFO((exported.HasError() ? exported.GetIssues()[0].message : string()));
			REQUIRE(exported.IsSuccess());
			auto generated_sql = exported.GetValue().query->ToString();
			REQUIRE(StringUtil::Contains(generated_sql, name));
			auto direct = connection.Query(sql);
			auto generated = connection.Query(generated_sql);
			REQUIRE_NO_FAIL(*direct);
			REQUIRE_NO_FAIL(*generated);
			REQUIRE(CHECK_COLUMN(direct, 0, {99, 99}));
			REQUIRE(generated->GetTypes() == direct->GetTypes());
			REQUIRE(SQLExportRows(*generated, true) == SQLExportRows(*direct, true));
		}
	}
	connection.Rollback();
}

} // namespace logical_plan_sql_export_test
