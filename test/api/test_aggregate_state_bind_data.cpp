#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/planner/expression.hpp"

using namespace duckdb;

// A custom aggregate whose per-group initial value comes from bind data. offset_sum(v, k) returns
// k + sum(v) for each group. The offset k is a constant argument, folded at bind time and stored in
// bind data. State init reads it back to seed every group's state, and state size dereferences the bind
// data. This exercises that the state size and state init callbacks receive the bind data the bind
// callback produced. A call site that threaded the wrong or no bind data would seed a wrong offset (a
// wrong result) or hit the null check in size (a query error), so the wiring is checked, not assumed.

namespace {

struct OffsetSumBindData : public FunctionData {
	explicit OffsetSumBindData(int64_t offset_p) : offset(offset_p) {
	}

	int64_t offset;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<OffsetSumBindData>(offset);
	}
	bool Equals(const FunctionData &other_p) const override {
		return offset == other_p.Cast<OffsetSumBindData>().offset;
	}
};

struct OffsetSumState {
	int64_t sum;
	int64_t offset_seen;
};

unique_ptr<FunctionData> OffsetSumBind(BindAggregateFunctionInput &input) {
	auto &arguments = input.GetArguments();
	D_ASSERT(arguments.size() == 2);
	if (!arguments[1]->IsFoldable()) {
		throw BinderException("offset_sum: the offset argument must be constant");
	}
	Value offset_val = ExpressionExecutor::EvaluateScalar(input.GetClientContext(), *arguments[1]);
	return make_uniq<OffsetSumBindData>(offset_val.GetValue<int64_t>());
}

// Reads the bind data: a call site that threads no bind data trips this in every build.
idx_t OffsetSumSize(AggregateStateInput &input) {
	if (!input.bind_data) {
		throw InternalException("offset_sum: state size callback received no bind data");
	}
	return sizeof(OffsetSumState);
}

// Batched init: seeds each state's offset from the bind data.
void OffsetSumInit(AggregateStateInput &input, data_ptr_t *states, idx_t count) {
	auto &bind = input.bind_data->Cast<OffsetSumBindData>();
	for (idx_t i = 0; i < count; i++) {
		auto &state = *reinterpret_cast<OffsetSumState *>(states[i]);
		state.sum = 0;
		state.offset_seen = bind.offset;
	}
}

void OffsetSumUpdate(Vector inputs[], AggregateInputData &, idx_t input_count, Vector &state_vector, idx_t count) {
	D_ASSERT(input_count == 2);
	UnifiedVectorFormat sdata;
	state_vector.ToUnifiedFormat(sdata);
	auto states = UnifiedVectorFormat::GetData<OffsetSumState *>(sdata);

	UnifiedVectorFormat vdata;
	inputs[0].ToUnifiedFormat(vdata);
	auto vals = UnifiedVectorFormat::GetData<int64_t>(vdata);
	for (idx_t i = 0; i < count; i++) {
		auto vidx = vdata.sel->get_index(i);
		if (!vdata.validity.RowIsValid(vidx)) {
			continue;
		}
		auto &state = *states[sdata.sel->get_index(i)];
		state.sum += vals[vidx];
	}
}

void OffsetSumCombine(Vector &source, Vector &target, AggregateInputData &, idx_t count) {
	UnifiedVectorFormat sdata;
	source.ToUnifiedFormat(sdata);
	auto sources = UnifiedVectorFormat::GetData<OffsetSumState *>(sdata);
	auto targets = FlatVector::GetDataMutable<OffsetSumState *>(target);
	for (idx_t i = 0; i < count; i++) {
		auto &s = *sources[sdata.sel->get_index(i)];
		auto &t = *targets[i];
		// offset_seen is identical across partials (same bind data); only the running sum merges
		t.sum += s.sum;
	}
}

void OffsetSumFinalize(Vector &state_vector, AggregateFinalizeInputData &, Vector &result, idx_t count, idx_t offset) {
	UnifiedVectorFormat sdata;
	state_vector.ToUnifiedFormat(sdata);
	auto states = UnifiedVectorFormat::GetData<OffsetSumState *>(sdata);
	auto res = FlatVector::GetDataMutable<int64_t>(result);
	for (idx_t i = 0; i < count; i++) {
		auto &state = *states[sdata.sel->get_index(i)];
		res[offset + i] = state.sum + state.offset_seen;
	}
}

void RegisterOffsetSum(Connection &con) {
	AggregateFunction fn("offset_sum", {LogicalType::BIGINT, LogicalType::BIGINT}, LogicalType::BIGINT, OffsetSumSize,
	                     OffsetSumInit, OffsetSumUpdate, OffsetSumCombine, OffsetSumFinalize,
	                     FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, OffsetSumBind);
	CreateAggregateFunctionInfo info(fn);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

void RegisterOffsetSumWithoutCombine(Connection &con) {
	AggregateFunction fn("offset_sum_no_combine", {LogicalType::BIGINT, LogicalType::BIGINT}, LogicalType::BIGINT,
	                     OffsetSumSize, OffsetSumInit, OffsetSumUpdate, nullptr, OffsetSumFinalize,
	                     FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, OffsetSumBind);
	fn.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	CreateAggregateFunctionInfo info(fn);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

// Aggregates whose state type holds the constant of their second argument. const_sum(v, c) returns sum(v) plus 1000
// times a code for the type the bind callback received c under (1 DECIMAL, 2 DOUBLE, 3 VARCHAR, 9 other), so a result
// shows which constant the callback was handed. The bind callbacks:
// - STRICT holds the constant as received and raises an internal error for a constant that no call binds to a DOUBLE
//   parameter: anything but a number or the VARCHAR of a constant string.
// - SPECIALIZED holds the constant as received and sets the type of its argument to DOUBLE.
// - LISTED holds the constant c as the list [c], and takes a list back as the constant it holds.
enum class ConstSumKind : uint8_t { STRICT, SPECIALIZED, LISTED };

struct ConstSumBindData : public FunctionData {
	ConstSumBindData(int64_t offset_p, const Value &held_p) : offset(offset_p), held(held_p) {
	}

	//! What finalize adds to the sum
	int64_t offset;
	//! The constant the state type holds
	Value held;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<ConstSumBindData>(offset, held);
	}
	bool Equals(const FunctionData &other_p) const override {
		return offset == other_p.Cast<ConstSumBindData>().offset;
	}
};

template <ConstSumKind KIND>
unique_ptr<FunctionData> ConstSumBind(BindAggregateFunctionInput &input) {
	auto constant = input.GetConstant(1);
	if (KIND == ConstSumKind::SPECIALIZED) {
		input.GetBoundFunction().GetArguments()[1] = LogicalType::DOUBLE;
	}
	if (KIND == ConstSumKind::LISTED && constant.type().id() == LogicalTypeId::LIST) {
		constant = ListValue::GetChildren(constant)[0];
	}
	auto &type = constant.type();
	if (KIND == ConstSumKind::STRICT && !type.IsNumeric() && type.id() != LogicalTypeId::VARCHAR) {
		throw InternalException("const_sum: the strict bind callback received a %s constant", type.ToString());
	}
	int64_t offset = 9000;
	switch (type.id()) {
	case LogicalTypeId::DECIMAL:
		offset = 1000;
		break;
	case LogicalTypeId::DOUBLE:
		offset = 2000;
		break;
	case LogicalTypeId::VARCHAR:
		offset = 3000;
		break;
	default:
		break;
	}
	if (KIND == ConstSumKind::LISTED) {
		constant = Value::LIST(type, {constant});
	}
	return make_uniq<ConstSumBindData>(offset, constant);
}

idx_t ConstSumSize(AggregateStateInput &) {
	return sizeof(int64_t);
}

void ConstSumInit(AggregateStateInput &, data_ptr_t *states, idx_t count) {
	for (idx_t i = 0; i < count; i++) {
		*reinterpret_cast<int64_t *>(states[i]) = 0;
	}
}

void ConstSumUpdate(Vector inputs[], AggregateInputData &, idx_t, Vector &state_vector, idx_t count) {
	auto states = state_vector.Values<int64_t *>();
	auto values = inputs[0].Values<int64_t>();
	for (idx_t i = 0; i < count; i++) {
		const auto value = values[i];
		if (value.IsValid()) {
			*states[i].GetValue() += value.GetValue();
		}
	}
}

void ConstSumCombine(Vector &source, Vector &target, AggregateInputData &, idx_t count) {
	auto sources = source.Values<int64_t *>();
	auto targets = FlatVector::GetDataMutable<int64_t *>(target);
	for (idx_t i = 0; i < count; i++) {
		*targets[i] += *sources[i].GetValue();
	}
}

void ConstSumFinalize(Vector &state_vector, AggregateFinalizeInputData &input, Vector &result, idx_t count,
                      idx_t offset) {
	auto states = state_vector.Values<int64_t *>();
	auto writer = FlatVector::Writer<int64_t>(result, count, offset);
	auto &bind = input.bind_data->Cast<ConstSumBindData>();
	for (idx_t i = 0; i < count; i++) {
		writer.WriteValue(*states[i].GetValue() + bind.offset);
	}
}

AggregateStateLayout ConstSumStateType(AggregateLayoutInput &input) {
	AggregateStateLayout layout(LogicalType::BIGINT, sizeof(int64_t));
	if (input.bind_data) {
		layout.constant_parameters.emplace(1, input.bind_data->Cast<ConstSumBindData>().held);
	}
	return layout;
}

//! Registers <name>(BIGINT, <constant type>)
template <ConstSumKind KIND>
void RegisterConstSum(Connection &con, const string &name, const LogicalType &constant_type) {
	AggregateFunction fn(Identifier(name), {LogicalType::BIGINT, constant_type}, LogicalType::BIGINT, ConstSumSize,
	                     ConstSumInit, ConstSumUpdate, ConstSumCombine, ConstSumFinalize,
	                     FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, ConstSumBind<KIND>);
	fn.SetStructStateExport(ConstSumStateType);
	CreateAggregateFunctionInfo info(fn);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

//! Finalizes the state of <name>(v, 0.5) over the values 1, 2 and 3 as the state of <name>(BIGINT, DOUBLE) with the
//! given fourth argument of to_aggregate_state
string ConstSumFromText(const string &name, const string &constants) {
	return "SELECT finalize(to_aggregate_state(" + name + "(v, 0.5) EXPORT_STATE, '" + name +
	       "', ['BIGINT', 'DOUBLE'], " + constants + ")) FROM numbers";
}

void RequireBigint(Connection &con, const string &query, int64_t expected) {
	auto result = con.Query(query);
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(expected));
}

void RequireBinderError(Connection &con, const string &query, const string &message) {
	auto result = con.Query(query);
	REQUIRE_FAIL(result);
	REQUIRE(result->GetErrorType() == ExceptionType::BINDER);
	REQUIRE(StringUtil::Contains(result->GetError(), message));
}

//! The error of the cast of a constant parameter to the argument type of the signature
void RequireCastError(Connection &con, const string &query) {
	auto result = con.Query(query);
	REQUIRE_FAIL(result);
	REQUIRE(result->GetErrorType() == ExceptionType::INVALID_INPUT);
	REQUIRE(StringUtil::Contains(result->GetError(), "Failed to cast value"));
}

} // namespace

TEST_CASE("Aggregate state size and init callbacks receive bind data", "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterOffsetSum(con);

	// Ungrouped aggregation: the single state is seeded from the bound offset via init.
	{
		auto result = con.Query("SELECT offset_sum(v, 100) FROM (VALUES (1),(2),(3)) t(v)");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(106));
	}

	// Grouped aggregation: every group's state must be seeded with the same bound offset.
	{
		auto result = con.Query("SELECT k, offset_sum(v, 10) FROM (VALUES ('a', 1), ('a', 2), ('b', 5)) t(k, v) "
		                        "GROUP BY k ORDER BY k");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(1, 0) == Value::BIGINT(13)); // a: 10 + (1 + 2)
		REQUIRE(result->Collection().GetValue(1, 1) == Value::BIGINT(15)); // b: 10 + 5
	}

	// Windowed aggregation exercises the window state size and init call sites.
	{
		auto result = con.Query("SELECT offset_sum(v, 1000) OVER () FROM (VALUES (1),(2),(3)) t(v)");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(1006));
	}

	// A different offset must produce a different result: proves init reads the value, not a constant.
	{
		auto result = con.Query("SELECT offset_sum(v, 0) FROM (VALUES (1),(2),(3)) t(v)");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(6));
	}

	// NULL values are skipped, but the offset still seeds the state.
	{
		auto result = con.Query("SELECT offset_sum(v, 7) FROM (VALUES (1), (NULL), (2)) t(v)");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(10)); // 7 + (1 + 2)
	}
}

TEST_CASE("USING KEY UNION falls back for an aggregate without combine", "[api][aggregate_function][recursive_cte]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterOffsetSumWithoutCombine(con);

	auto result = con.Query("WITH RECURSIVE t(k, v) USING KEY (k, offset_sum_no_combine(v, 0) AS v) AS ("
	                        "VALUES (1::BIGINT, 1::BIGINT) UNION SELECT k, v + 1 FROM t WHERE v < 4) TABLE t");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 1);
	REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(1));
	REQUIRE(result->Collection().GetValue(1, 0) == Value::BIGINT(7));
}

// The cases below need an aggregate with a bind callback and a state layout of its own, which SQL cannot register, and
// no aggregate in the tree has a bind callback of one of these shapes: the shape is named with each case.
//
// No aggregate in the tree raises an internal error for a constant of a type that no call binds to its parameter.
TEST_CASE("to_aggregate_state hands a bind callback only a constant that a call hands it",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum<ConstSumKind::STRICT>(con, "strict_const_sum", LogicalType::DOUBLE);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT * FROM (VALUES (1), (2), (3)) t(v)"));

	// a call hands the callback a DECIMAL, a DOUBLE and the VARCHAR of a string literal as they are
	RequireBigint(con, "SELECT strict_const_sum(v, 0.5) FROM numbers", 1006);
	RequireBigint(con, "SELECT strict_const_sum(v, 0.5::DOUBLE) FROM numbers", 2006);
	RequireBigint(con, "SELECT strict_const_sum(v, '0.5') FROM numbers", 3006);
	// a BOOLEAN and a VARCHAR[] bind to no DOUBLE parameter and never reach it
	RequireBinderError(con, "SELECT strict_const_sum(v, true) FROM numbers", "No function matches");
	RequireBinderError(con, "SELECT strict_const_sum(v, ['0.5']) FROM numbers", "No function matches");

	// a VARIANT of the constant parameters keeps its type where such a call binds: the callback is handed what the
	// call hands it
	RequireBigint(con, ConstSumFromText("strict_const_sum", "list_value(NULL::VARIANT, 0.5::VARIANT)"), 1006);
	RequireBigint(con, ConstSumFromText("strict_const_sum", "list_value(NULL::VARIANT, 0.5::DOUBLE::VARIANT)"), 2006);
	RequireBigint(con, ConstSumFromText("strict_const_sum", "list_value(NULL::VARIANT, '0.5'::VARIANT)"), 3006);
	// What binds to no DOUBLE parameter never reaches the callback under its type. It is cast to the DOUBLE of the
	// signature, and what does not cast is the error of that cast
	RequireBigint(con, ConstSumFromText("strict_const_sum", "list_value(NULL::VARIANT, true::VARIANT)"), 2006);
	for (auto constant : {"['0.5']", "[0.5]", "DATE '2020-01-01'", "{'a': 0.5}"}) {
		RequireCastError(
		    con, ConstSumFromText("strict_const_sum", string("list_value(NULL::VARIANT, ") + constant + "::VARIANT)"));
	}
	// a constant that is no VARIANT is cast as well
	RequireBigint(con, ConstSumFromText("strict_const_sum", "[NULL, 0.5]"), 2006);
	RequireBigint(con, ConstSumFromText("strict_const_sum", "[NULL, true]"), 2006);
	RequireBigint(con, ConstSumFromText("strict_const_sum", "[NULL, '0.5']"), 2006);
}

// No aggregate in the tree holds a constant for a parameter it declares ANY.
TEST_CASE("An aggregate state keeps the constant of an ANY parameter under the type it was bound with",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum<ConstSumKind::SPECIALIZED>(con, "any_const_sum", LogicalType::ANY);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT * FROM (VALUES (1), (2), (3)) t(v)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE states AS SELECT {'st': any_const_sum(v, 0.5) EXPORT_STATE} AS w, "
	                          "{'st': any_const_sum(v, 0.5::DOUBLE) EXPORT_STATE} AS d FROM numbers"));

	// both state types have the signature [BIGINT, DOUBLE]
	RequireBigint(con, "SELECT any_const_sum(v, 0.5) FROM numbers", 1006);
	RequireBigint(con, "SELECT any_const_sum(v, 0.5::DOUBLE) FROM numbers", 2006);
	// finalize, combine and combine_aggr bind the aggregate from the constant the state type holds
	for (idx_t pass = 0; pass < 2; pass++) {
		RequireBigint(con, "SELECT finalize(w.st) FROM states", 1006);
		RequireBigint(con, "SELECT finalize(d.st) FROM states", 2006);
		RequireBigint(con, "SELECT finalize(combine(w.st, w.st)) FROM states", 1012);
		RequireBigint(con, "SELECT finalize(combine_aggr(w.st)) FROM states", 1006);
		RequireBigint(con, "SELECT finalize((CASE WHEN v > 0 THEN w END).st) FROM states, numbers LIMIT 1", 1006);
		// and so does the SQL text of the state type, which the second pass runs beside each statement
		REQUIRE_NO_FAIL(con.Query("SET debug_verify_statement = 'explain_sql_strict'"));
	}
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_statement = 'none'"));

	// the text of the two state types, and a constant of the other type cast to the DOUBLE of the signature
	RequireBigint(con, ConstSumFromText("any_const_sum", "list_value(NULL::VARIANT, 0.5::VARIANT)"), 1006);
	RequireBigint(con, ConstSumFromText("any_const_sum", "list_value(NULL::VARIANT, 0.5::DOUBLE::VARIANT)"), 2006);
	RequireBigint(con, ConstSumFromText("any_const_sum", "[NULL, 0.5]"), 2006);
	// the parameter is declared ANY, so a call hands the callback every constant: the DOUBLE of the signature is what
	// the callback specialized to, not what it takes
	RequireBigint(con, "SELECT any_const_sum(v, true) FROM numbers", 9006);
	RequireBigint(con, ConstSumFromText("any_const_sum", "list_value(NULL::VARIANT, true::VARIANT)"), 9006);
}

// No aggregate in the tree holds its constant under a type that its parameter does not take.
TEST_CASE("The SQL text of a state type does not hand a bind callback a constant that no call binds",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum<ConstSumKind::LISTED>(con, "listed_const_sum", LogicalType::DOUBLE);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT * FROM (VALUES (1), (2), (3)) t(v)"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE states AS SELECT {'st': listed_const_sum(v, 0.5) EXPORT_STATE} AS w FROM numbers"));

	// the state type holds [0.5] for the DOUBLE parameter, and finalize, combine and combine_aggr hand it back
	RequireBigint(con, "SELECT listed_const_sum(v, 0.5) FROM numbers", 1006);
	RequireBigint(con, "SELECT finalize(w.st) FROM states", 1006);
	RequireBigint(con, "SELECT finalize(combine(w.st, w.st)) FROM states", 1012);
	RequireBigint(con, "SELECT finalize(combine_aggr(w.st)) FROM states", 1006);
	RequireBigint(con, "SELECT finalize((CASE WHEN v > 0 THEN w END).st) FROM states, numbers LIMIT 1", 1006);
	// No call binds a list to the DOUBLE parameter, so the callback takes the list only from a state type. The text
	// of this state type holds the list in a VARIANT: it is cast to the DOUBLE of the signature, which fails
	RequireBinderError(con, "SELECT listed_const_sum(v, [0.5]) FROM numbers", "No function matches");
	RequireCastError(con, ConstSumFromText("listed_const_sum", "list_value(NULL::VARIANT, [0.5]::VARIANT)"));
	// the constant the call was written with binds
	RequireBigint(con, ConstSumFromText("listed_const_sum", "list_value(NULL::VARIANT, 0.5::VARIANT)"), 1006);
}
