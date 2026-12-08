#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/string_util.hpp"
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

// Aggregates that export a state type holding their constant arguments. Each returns sum(v) plus, for every constant c,
// 10 * c where c is a number and 1000 times a code for the type the bind callback received c under (1 DECIMAL,
// 2 DOUBLE, 3 VARCHAR, 9 other), so a result shows which constants the callback was handed. An argument that is no
// constant is not held. The bind callbacks:
// - PLAIN holds the constants as received, whatever they are.
// - STRICT is PLAIN for what a call binds to a DOUBLE parameter: a number, or the VARCHAR of a constant string. A
//   constant of any other type is an internal error.
// - SPECIALIZED is PLAIN and sets the type of every argument but the first to DOUBLE.
// - RECODED holds a DOUBLE as a DECIMAL(18,3) and every other constant as a DOUBLE: never under the type received.
// - TYPED is PLAIN for a constant that has the type of its argument, and raises an error for every other one.
enum class ConstSumKind : uint8_t { PLAIN, STRICT, SPECIALIZED, RECODED, TYPED };

struct ConstSumBindData : public FunctionData {
	ConstSumBindData(int64_t offset_p, unordered_map<idx_t, Value> held_p) : offset(offset_p), held(std::move(held_p)) {
	}

	//! What finalize adds to the sum
	int64_t offset;
	//! The constants the state type holds, by argument
	unordered_map<idx_t, Value> held;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<ConstSumBindData>(offset, held);
	}
	bool Equals(const FunctionData &other_p) const override {
		return offset == other_p.Cast<ConstSumBindData>().offset;
	}
};

template <ConstSumKind KIND>
unique_ptr<FunctionData> ConstSumBind(BindAggregateFunctionInput &input) {
	auto &arguments = input.GetArguments();
	auto &argument_types = input.GetBoundFunction().GetArguments();
	int64_t offset = 0;
	unordered_map<idx_t, Value> held;
	for (idx_t arg_idx = 1; arg_idx < arguments.size(); arg_idx++) {
		if (KIND == ConstSumKind::SPECIALIZED) {
			argument_types[arg_idx] = LogicalType::DOUBLE;
		}
		if (!arguments[arg_idx]->IsFoldable()) {
			continue;
		}
		auto constant = input.GetConstant(arg_idx);
		auto &type = constant.type();
		if (KIND == ConstSumKind::STRICT && !type.IsNumeric() && type.id() != LogicalTypeId::VARCHAR) {
			throw InternalException("const_sum: the strict bind callback received a %s constant", type.ToString());
		}
		if (KIND == ConstSumKind::TYPED && type != argument_types[arg_idx]) {
			// not an internal error: a build that aborts on one could not run the case that reaches this
			throw InvalidInputException("const_sum: the typed bind callback received a %s constant for a %s argument",
			                            type.ToString(), argument_types[arg_idx].ToString());
		}
		if (constant.IsNull()) {
			continue;
		}
		const auto number = constant.DefaultTryCastAs(LogicalType::DOUBLE);
		if (number) {
			offset += static_cast<int64_t>(10 * number->GetValue<double>());
		}
		switch (type.id()) {
		case LogicalTypeId::DECIMAL:
			offset += 1000;
			break;
		case LogicalTypeId::DOUBLE:
			offset += 2000;
			break;
		case LogicalTypeId::VARCHAR:
			offset += 3000;
			break;
		default:
			offset += 9000;
			break;
		}
		if (KIND == ConstSumKind::RECODED) {
			constant = constant.DefaultCastAs(type.id() == LogicalTypeId::DOUBLE ? LogicalType::DECIMAL(18, 3)
			                                                                     : LogicalType::DOUBLE);
		}
		held.emplace(arg_idx, std::move(constant));
	}
	return make_uniq<ConstSumBindData>(offset, std::move(held));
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
	auto targets = target.Values<int64_t *>();
	for (idx_t i = 0; i < count; i++) {
		*targets[i].GetValue() += *sources[i].GetValue();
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
		layout.constant_parameters = input.bind_data->Cast<ConstSumBindData>().held;
	}
	return layout;
}

//! <name>(BIGINT, <constant types>...)
template <ConstSumKind KIND = ConstSumKind::PLAIN>
AggregateFunction ConstSumFunction(const string &name, const vector<LogicalType> &constant_types) {
	vector<LogicalType> arguments {LogicalType::BIGINT};
	arguments.insert(arguments.end(), constant_types.begin(), constant_types.end());
	AggregateFunction fn(Identifier(name), arguments, LogicalType::BIGINT, ConstSumSize, ConstSumInit, ConstSumUpdate,
	                     ConstSumCombine, ConstSumFinalize, FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr,
	                     ConstSumBind<KIND>);
	fn.SetStructStateExport(ConstSumStateType);
	return fn;
}

void RegisterConstSum(Connection &con, AggregateFunctionSet functions) {
	CreateAggregateFunctionInfo info(std::move(functions));
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

//! to_aggregate_state over the state of <name>(v, <arguments>), the signature in the pairs of a state type: the
//! arguments after v under the given types, with the given constants
string ConstSumFromSignature(const string &name, const string &arguments,
                             const vector<pair<string, string>> &recorded) {
	string pairs = "{'type': 'BIGINT', 'value': NULL::VARIANT}";
	for (auto &entry : recorded) {
		pairs += ", {'type': '" + entry.first + "', 'value': " + entry.second + "::VARIANT}";
	}
	return "SELECT finalize(to_aggregate_state(" + name + "(v, " + arguments + ") EXPORT_STATE, '" + name + "', [" +
	       pairs + "])) FROM (VALUES (1), (2), (3)) t(v)";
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

//! Stores the state of <call> in the table packed
void PackState(Connection &con, const string &call) {
	REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE packed AS SELECT {'st': " + call +
	                          " EXPORT_STATE} AS w FROM (VALUES (1), (2), (3)) t(v)"));
}

//! Finalizes the stored state natively and beside the SQL text of its type
void RequireFinalizePacked(Connection &con, int64_t expected) {
	for (auto mode : {"none", "explain_sql_strict"}) {
		REQUIRE_NO_FAIL(con.Query(string("SET debug_verify_statement = '") + mode + "'"));
		RequireBigint(con, "SELECT finalize((CASE WHEN i > 0 THEN w END).st) FROM packed, range(1, 2) r(i)", expected);
	}
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_statement = 'none'"));
}

void RequireFinalize(Connection &con, const string &call, int64_t expected) {
	PackState(con, call);
	RequireFinalizePacked(con, expected);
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

// The cases below need aggregates with a bind callback and a state layout, which SQL cannot register, and no aggregate
// in the tree has a callback of one of these shapes: the shape is named with each case.
//
// That a constant no call hands over is refused before the bind callback is also reached in SQL, with a VARCHAR[]
// under the DOUBLE[] of quantile_cont. strict_const_sum is here because review asked for a test aggregate with a
// restrictive bind callback: it raises an internal error where a quantile happens to raise an error of its own. No
// aggregate in the tree holds two constants, none has a second overload that takes a VARCHAR for the argument its
// first one takes a DOUBLE for, and none declares a template inside a STRUCT.
TEST_CASE("to_aggregate_state hands a bind callback only a constant a call can hand it", "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(
	    con, AggregateFunctionSet(ConstSumFunction<ConstSumKind::STRICT>("strict_const_sum", {LogicalType::DOUBLE})));

	// a call binds a DECIMAL and a DOUBLE to the DOUBLE parameter, and the callback is handed either as it is
	RequireBigint(con, "SELECT strict_const_sum(v, 0.5) FROM (VALUES (1), (2), (3)) t(v)", 1011);
	RequireBigint(con, "SELECT strict_const_sum(v, 0.5::DOUBLE) FROM (VALUES (1), (2), (3)) t(v)", 2011);
	// a string literal binds to every parameter, and the callback is handed its VARCHAR
	RequireBigint(con, "SELECT strict_const_sum(v, '0.5') FROM (VALUES (1), (2), (3)) t(v)", 3011);
	// a BOOLEAN and a VARCHAR[] bind to no DOUBLE parameter: these never reach the callback
	RequireBinderError(con, "SELECT strict_const_sum(v, true) FROM (VALUES (1), (2), (3)) t(v)", "No function matches");
	RequireBinderError(con, "SELECT strict_const_sum(v, ['0.5']) FROM (VALUES (1), (2), (3)) t(v)",
	                   "No function matches");

	// the signature of a state type holds the constant under the type the callback received: it is handed back
	RequireBigint(con, ConstSumFromSignature("strict_const_sum", "0.5", {{"DOUBLE", "0.5"}}), 1011);
	RequireBigint(con, ConstSumFromSignature("strict_const_sum", "0.5", {{"DOUBLE", "0.5::DOUBLE"}}), 2011);
	RequireBigint(con, ConstSumFromSignature("strict_const_sum", "0.5", {{"DOUBLE", "'0.5'"}}), 3011);
	// A constant that only casts to DOUBLE binds in the fourth argument, where the callback is handed the DOUBLE.
	// In the signature it is refused before the callback is handed it
	RequireBigint(con,
	              "SELECT finalize(to_aggregate_state(strict_const_sum(v, 0.5) EXPORT_STATE, 'strict_const_sum', "
	              "['BIGINT', 'DOUBLE'], [NULL, true::VARIANT])) FROM (VALUES (1), (2), (3)) t(v)",
	              2016);
	RequireBinderError(con, ConstSumFromSignature("strict_const_sum", "0.5", {{"DOUBLE", "true"}}),
	                   "to_aggregate_state: no call hands the constants of the signature to strict_const_sum(BIGINT, "
	                   "DOUBLE): strict_const_sum(BIGINT, BOOLEAN) does not select it");

	// every constant of the signature is an argument of that call, not only the first one
	RegisterConstSum(con, AggregateFunctionSet(ConstSumFunction<ConstSumKind::STRICT>(
	                          "two_const_sum", {LogicalType::DOUBLE, LogicalType::DOUBLE})));
	RequireFinalize(con, "two_const_sum(v, 0.5, 0.25::DOUBLE)", 3013);
	RequireBinderError(con,
	                   ConstSumFromSignature("two_const_sum", "0.5, 0.25", {{"DOUBLE", "0.5"}, {"DOUBLE", "true"}}),
	                   "two_const_sum(BIGINT, DECIMAL(2,1), BOOLEAN) does not select it");
	RequireBinderError(con,
	                   ConstSumFromSignature("two_const_sum", "0.5, 0.25", {{"DOUBLE", "true"}, {"DOUBLE", "0.25"}}),
	                   "two_const_sum(BIGINT, BOOLEAN, DECIMAL(3,2)) does not select it");

	// The constants are the arguments of one call. Each INTEGER on its own binds to the DOUBLE overload of
	// both_const_sum beside a DOUBLE, and a call with both binds to the BIGINT overload
	AggregateFunctionSet both(Identifier("both_const_sum"));
	both.AddFunction(
	    ConstSumFunction<ConstSumKind::STRICT>("both_const_sum", {LogicalType::DOUBLE, LogicalType::DOUBLE}));
	both.AddFunction(ConstSumFunction("both_const_sum", {LogicalType::BIGINT, LogicalType::BIGINT}));
	RegisterConstSum(con, std::move(both));
	RequireFinalize(con, "both_const_sum(v, 1, 2.5)", 10041);
	RequireBinderError(con, ConstSumFromSignature("both_const_sum", "0.5, 0.25", {{"DOUBLE", "1"}, {"DOUBLE", "2"}}),
	                   "both_const_sum(BIGINT, INTEGER_LITERAL, INTEGER_LITERAL) does not select it");

	// The call is selected over every overload of the aggregate, and it has to select the overload of the signature:
	// its callback is the one that is handed the constant. overloaded_const_sum has the same overload and one that
	// takes a VARCHAR, with a callback of its own. A call with a string binds to that one, so the callback of the
	// DOUBLE overload is not handed the VARCHAR that strict_const_sum is handed
	AggregateFunctionSet overloaded(Identifier("overloaded_const_sum"));
	overloaded.AddFunction(ConstSumFunction<ConstSumKind::STRICT>("overloaded_const_sum", {LogicalType::DOUBLE}));
	overloaded.AddFunction(ConstSumFunction("overloaded_const_sum", {LogicalType::VARCHAR}));
	RegisterConstSum(con, std::move(overloaded));
	RequireBigint(con, "SELECT overloaded_const_sum(v, '0.5') FROM (VALUES (1), (2), (3)) t(v)", 3011);
	RequireBigint(con, ConstSumFromSignature("overloaded_const_sum", "0.5", {{"DOUBLE", "0.5"}}), 1011);
	RequireBigint(con, ConstSumFromSignature("overloaded_const_sum", "'0.5'", {{"VARCHAR", "'0.5'"}}), 3011);
	RequireBinderError(con, ConstSumFromSignature("overloaded_const_sum", "0.5", {{"DOUBLE", "'0.5'"}}),
	                   "to_aggregate_state: no call hands the constants of the signature to overloaded_const_sum("
	                   "BIGINT, DOUBLE): overloaded_const_sum(BIGINT, STRING_LITERAL) does not select it");

	// The binder does not deduce a template inside a named STRUCT, and raises for a call whose argument such a
	// parameter takes. No call with a STRUCT binds to the VARCHAR overload beside it, so a signature that holds one is
	// refused as one that selects another overload is
	AggregateFunctionSet beside_struct(Identifier("beside_struct_const_sum"));
	beside_struct.AddFunction(ConstSumFunction("beside_struct_const_sum", {LogicalType::VARCHAR}));
	beside_struct.AddFunction(
	    ConstSumFunction("beside_struct_const_sum", {LogicalType::STRUCT({{"a", LogicalType::TEMPLATE("T")}})}));
	RegisterConstSum(con, std::move(beside_struct));
	auto call = con.Query("SELECT beside_struct_const_sum(v, {'a': 1}) FROM (VALUES (1), (2), (3)) t(v)");
	REQUIRE_FAIL(call);
	REQUIRE(call->GetErrorType() == ExceptionType::NOT_IMPLEMENTED);
	RequireFinalize(con, "beside_struct_const_sum(v, 'x'::VARCHAR)", 3006);
	RequireBinderError(con, ConstSumFromSignature("beside_struct_const_sum", "'x'::VARCHAR", {{"VARCHAR", "{'a': 1}"}}),
	                   "beside_struct_const_sum(BIGINT, STRUCT(a INTEGER)) does not select it");
}

// The SQL text of no state type in the tree holds a value that binds only as a literal, or one whose two forms bind to
// different overloads: the quantiles hold a DECIMAL or a DOUBLE, approx_quantile a FLOAT, lttb a BIGINT under its
// BIGINT parameter and string_agg a VARCHAR under its VARCHAR parameter.
TEST_CASE("The SQL text of a state type that holds the value of a literal binds", "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(con, AggregateFunctionSet(ConstSumFunction("double_const_sum", {LogicalType::DOUBLE})));
	RegisterConstSum(con, AggregateFunctionSet(ConstSumFunction("tiny_const_sum", {LogicalType::TINYINT})));

	// A call hands the bind callback a literal under the type of its value: a string literal as a VARCHAR and an
	// integer literal as an INTEGER, whatever the type of the parameter. With a type they do not bind
	RequireBinderError(con, "SELECT double_const_sum(v, '0.5'::VARCHAR) FROM (VALUES (1), (2), (3)) t(v)",
	                   "No function matches");
	RequireBinderError(con, "SELECT tiny_const_sum(v, 1::INTEGER) FROM (VALUES (1), (2), (3)) t(v)",
	                   "No function matches");
	// the state type holds the VARCHAR and the INTEGER, and so does its SQL text
	RequireFinalize(con, "double_const_sum(v, '0.5')", 3011);
	RequireFinalize(con, "tiny_const_sum(v, 1)", 9016);
	RequireFinalize(con, "tiny_const_sum(v, -1)", 8996);
	RequireFinalize(con, "double_const_sum(v, 1)", 9016);
	// an integer that no call binds to the parameter is refused: it casts to a BOOLEAN, and no integer literal is one
	RegisterConstSum(con, AggregateFunctionSet(ConstSumFunction("bool_const_sum", {LogicalType::BOOLEAN})));
	RequireBinderError(con, "SELECT bool_const_sum(v, 1) FROM (VALUES (1), (2), (3)) t(v)", "No function matches");
	RequireBinderError(con, ConstSumFromSignature("bool_const_sum", "true", {{"BOOLEAN", "1"}}),
	                   "to_aggregate_state: no call hands the constants of the signature to bool_const_sum(BIGINT, "
	                   "BOOLEAN): bool_const_sum(BIGINT, INTEGER_LITERAL) does not select it");

	// A constant is an argument of its type where the parameter takes that type: a TINYINT binds to the SMALLINT
	// overload of ranked_const_sum, and an integer literal of its value is taken by both overloads equally well
	AggregateFunctionSet ranked(Identifier("ranked_const_sum"));
	ranked.AddFunction(ConstSumFunction("ranked_const_sum", {LogicalType::SMALLINT}));
	ranked.AddFunction(ConstSumFunction("ranked_const_sum", {LogicalType::UTINYINT}));
	RegisterConstSum(con, std::move(ranked));
	RequireBinderError(con, "SELECT ranked_const_sum(v, 5) FROM (VALUES (1), (2), (3)) t(v)",
	                   "Could not choose a best candidate function");
	RequireFinalize(con, "ranked_const_sum(v, 5::TINYINT)", 9056);

	// Each constant on its own: the TINYINT is an argument of its type and the INTEGER is the value of a literal.
	// Neither both types nor two literals select the first overload
	AggregateFunctionSet mixed(Identifier("mixed_const_sum"));
	mixed.AddFunction(ConstSumFunction("mixed_const_sum", {LogicalType::SMALLINT, LogicalType::TINYINT}));
	mixed.AddFunction(ConstSumFunction("mixed_const_sum", {LogicalType::UTINYINT, LogicalType::SMALLINT}));
	RegisterConstSum(con, std::move(mixed));
	RequireFinalize(con, "mixed_const_sum(v, 5::TINYINT, 1)", 18066);
}

// No aggregate in the tree that holds a constant has a second overload that takes the type the state type holds the
// constant under, and none holds an ENUM or a list of VARIANTs.
TEST_CASE("The SQL text of a state type binds where the state type does not keep the type of a constant",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')"));
	const auto mood = con.Query("SELECT 'ok'::mood")->Collection().GetValue(0, 0).type();

	// A state type holds an ENUM as a VARCHAR, and finalize hands the bind callback that VARCHAR. A call with a VARCHAR
	// binds to the second overload: the constant is no argument of a call of the first one, and it is the parameter of
	// its state type
	AggregateFunctionSet enum_or_varchar(Identifier("enum_or_varchar_const_sum"));
	enum_or_varchar.AddFunction(ConstSumFunction("enum_or_varchar_const_sum", {mood}));
	enum_or_varchar.AddFunction(ConstSumFunction("enum_or_varchar_const_sum", {LogicalType::VARCHAR}));
	RegisterConstSum(con, std::move(enum_or_varchar));
	RequireBigint(con, "SELECT enum_or_varchar_const_sum(v, 'ok'::mood) FROM (VALUES (1), (2), (3)) t(v)", 9006);
	RequireFinalize(con, "enum_or_varchar_const_sum(v, 'ok'::mood)", 3006);

	// A list of VARIANTs comes back as a list of the type of its values where they have one, and as it was otherwise.
	// A VARIANT[] parameter does not take an INTEGER[] without an explicit cast
	RegisterConstSum(
	    con, AggregateFunctionSet(ConstSumFunction("variants_const_sum", {LogicalType::LIST(LogicalType::VARIANT())})));
	RequireFinalize(con, "variants_const_sum(v, [1::VARIANT, 2::VARIANT])", 9006);
	RequireFinalize(con, "variants_const_sum(v, [1::VARIANT, 'x'::VARIANT])", 9006);
	// a list with a NULL comes back as a list of VARIANTs, whatever list it was
	RegisterConstSum(
	    con, AggregateFunctionSet(ConstSumFunction("doubles_const_sum", {LogicalType::LIST(LogicalType::DOUBLE)})));
	RequireFinalize(con, "doubles_const_sum(v, [0.5::DOUBLE, NULL])", 9006);
	RegisterConstSum(con, AggregateFunctionSet(ConstSumFunction("held_any_const_sum", {LogicalType::ANY})));
	RequireFinalize(con, "held_any_const_sum(v, [1::VARIANT, 'x'::VARIANT])", 9006);
	RequireFinalize(con, "held_any_const_sum(v, [0.5::DOUBLE, NULL])", 9006);
}

// No aggregate in the tree that holds a constant has two overloads that an integer literal and an INTEGER rank
// differently.
TEST_CASE("The SQL text of a state type binds whichever form its constant had in the call",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);

	// A parameter can take the type of a constant and still rank it behind another overload: an integer literal costs
	// less to a FLOAT than to a DECIMAL, an INTEGER costs more. Both calls hold the INTEGER 1, each binds to another
	// overload, and the text of either state type binds
	AggregateFunctionSet literal_ranked(Identifier("literal_ranked_const_sum"));
	literal_ranked.AddFunction(ConstSumFunction("literal_ranked_const_sum", {LogicalType::FLOAT}));
	literal_ranked.AddFunction(ConstSumFunction("literal_ranked_const_sum", {LogicalType::DECIMAL(18, 3)}));
	RegisterConstSum(con, std::move(literal_ranked));
	RequireFinalize(con, "literal_ranked_const_sum(v, 1)", 9016);
	RequireFinalize(con, "literal_ranked_const_sum(v, 1::INTEGER)", 9016);
	// with two such constants every combination of the forms is a call: here two INTEGERs and two literals are each
	// taken by both overloads equally well
	AggregateFunctionSet crossed(Identifier("crossed_const_sum"));
	crossed.AddFunction(ConstSumFunction("crossed_const_sum", {LogicalType::FLOAT, LogicalType::DECIMAL(18, 3)}));
	crossed.AddFunction(ConstSumFunction("crossed_const_sum", {LogicalType::DECIMAL(18, 3), LogicalType::FLOAT}));
	RegisterConstSum(con, std::move(crossed));
	RequireBinderError(con, "SELECT crossed_const_sum(v, 1, 1) FROM (VALUES (1), (2), (3)) t(v)",
	                   "Could not choose a best candidate function");
	RequireFinalize(con, "crossed_const_sum(v, 1, 1::INTEGER)", 18026);
}

// No aggregate in the tree has an overload that declares a template beside the one a signature selects.
TEST_CASE("The SQL text of a state type binds within another decimal width beside a templated overload",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);

	// The constants of a state type were bound within the decimal width of the call. Within another one they do not
	// unify under the template of the overload the call did not bind to, and the call itself is an error there
	AggregateFunctionSet beside(Identifier("beside_same_const_sum"));
	beside.AddFunction(ConstSumFunction("beside_same_const_sum", {LogicalType::DOUBLE, LogicalType::DOUBLE}));
	beside.AddFunction(
	    ConstSumFunction("beside_same_const_sum", {LogicalType::TEMPLATE("T"), LogicalType::TEMPLATE("T")}));
	RegisterConstSum(con, std::move(beside));
	REQUIRE_NO_FAIL(con.Query("SET max_decimal_width = 38"));
	PackState(con, "beside_same_const_sum(v, 0::DECIMAL(38,0), 0::DECIMAL(38,38))");
	for (auto width : {"38", "39", "50", "76"}) {
		REQUIRE_NO_FAIL(con.Query(string("SET max_decimal_width = ") + width));
		RequireFinalizePacked(con, 2006);
	}
	REQUIRE_NO_FAIL(con.Query("SET max_decimal_width = 50"));
	REQUIRE_FAIL(con.Query("SELECT beside_same_const_sum(v, 0::DECIMAL(38,0), 0::DECIMAL(38,38)) FROM packed, "
	                       "range(3) r(v)"));
	REQUIRE_NO_FAIL(con.Query("RESET max_decimal_width"));
}

// No aggregate in the tree that holds a constant declares a template.
TEST_CASE("to_aggregate_state binds a templated aggregate with the templates of its signature",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(con, AggregateFunctionSet(ConstSumFunction(
	                          "same_const_sum", {LogicalType::TEMPLATE("T"), LogicalType::TEMPLATE("T")})));

	// A call deduces T from all of its arguments, and the state type holds each constant as the call handed it over.
	// The constants deduce another T on their own, or none: an INTEGER and a TINYINT, where the call had T = TINYINT,
	// and a VARCHAR and an INTEGER, where the call had a string literal and T = INTEGER
	RequireFinalize(con, "same_const_sum(v, 5, 1::TINYINT)", 18066);
	RequireFinalize(con, "same_const_sum(v, '5', 1)", 12066);
	// the same with one constant beside a column
	RequireFinalize(con, "same_const_sum(v, v::TINYINT, 5)", 9056);
	RequireBigint(
	    con, ConstSumFromSignature("same_const_sum", "v::TINYINT, 5", {{"TINYINT", "NULL"}, {"TINYINT", "5"}}), 9056);
	// T is the one of the signature. It is not deduced again and not compared with the constants: the bind callback
	// is handed two DECIMALs with T = DOUBLE, as finalize hands them over for a state type with these parameters
	RequireFinalize(con, "same_const_sum(v, 0.5, 0.25)", 2013);
	RequireBigint(con, ConstSumFromSignature("same_const_sum", "0.5, 0.25", {{"DOUBLE", "0.5"}, {"DOUBLE", "0.25"}}),
	              2013);

	// Two DECIMALs unify to another type within another decimal width, or to none. The state type of a call bound at
	// 38 digits holds T = DECIMAL(38,0). Its plan is deserialized without a width limit, and its SQL text can be read
	// at any width: both bind the T of the signature
	REQUIRE_NO_FAIL(con.Query("SET max_decimal_width = 38"));
	PackState(con, "same_const_sum(v, 0::DECIMAL(38,0), 0::DECIMAL(38,38))");
	const auto from_signature =
	    ConstSumFromSignature("same_const_sum", "0::DECIMAL(38,0), 0::DECIMAL(38,38)",
	                          {{"DECIMAL(38,0)", "0::DECIMAL(38,0)"}, {"DECIMAL(38,0)", "0::DECIMAL(38,38)"}});
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_serializer = true"));
	RequireFinalizePacked(con, 2006);
	RequireBigint(con, from_signature, 2006);
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_serializer = false"));
	REQUIRE_NO_FAIL(con.Query("SET max_decimal_width = 50"));
	REQUIRE_FAIL(con.Query("SELECT same_const_sum(v, 0::DECIMAL(38,0), 0::DECIMAL(38,38)) FROM packed, range(3) r(v)"));
	RequireFinalizePacked(con, 2006);
	REQUIRE_NO_FAIL(con.Query("RESET max_decimal_width"));
	RequireFinalizePacked(con, 2006);
	RequireBigint(con, from_signature, 2006);

	// A bind callback can change the type of a templated argument: two VARCHARs under DOUBLE, and a BOOLEAN beside a
	// column under DOUBLE, are the constants of a state type
	RegisterConstSum(con, AggregateFunctionSet(ConstSumFunction<ConstSumKind::SPECIALIZED>(
	                          "specialized_same_const_sum", {LogicalType::TEMPLATE("T"), LogicalType::TEMPLATE("T")})));
	RequireFinalize(con, "specialized_same_const_sum(v, '0.5'::VARCHAR, '0.25'::VARCHAR)", 6013);
	RequireFinalize(con, "specialized_same_const_sum(v, v > 1, true)", 9016);
}

// No aggregate in the tree holds a constant for a parameter it declares ANY.
TEST_CASE("An aggregate state keeps the constant of an ANY parameter under the type it was bound with",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(
	    con, AggregateFunctionSet(ConstSumFunction<ConstSumKind::SPECIALIZED>("any_const_sum", {LogicalType::ANY})));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT * FROM (VALUES (1), (2), (3)) t(v)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE states AS SELECT {'st': any_const_sum(v, 0.5) EXPORT_STATE} AS w, "
	                          "{'st': any_const_sum(v, 0.5::DOUBLE) EXPORT_STATE} AS d FROM numbers"));

	// both state types have the signature [BIGINT, DOUBLE]
	RequireBigint(con, "SELECT any_const_sum(v, 0.5) FROM numbers", 1011);
	RequireBigint(con, "SELECT any_const_sum(v, 0.5::DOUBLE) FROM numbers", 2011);
	// finalize, combine and combine_aggr bind the aggregate from the constant the state type holds
	for (idx_t pass = 0; pass < 2; pass++) {
		RequireBigint(con, "SELECT finalize(w.st) FROM states", 1011);
		RequireBigint(con, "SELECT finalize(d.st) FROM states", 2011);
		RequireBigint(con, "SELECT finalize(combine(w.st, w.st)) FROM states", 1017);
		RequireBigint(con, "SELECT finalize(combine_aggr(w.st)) FROM states", 1011);
		RequireBigint(con, "SELECT finalize((CASE WHEN v > 0 THEN w END).st) FROM states, numbers LIMIT 1", 1011);
		// and so does the SQL text of the state type, which the second pass runs beside each statement
		REQUIRE_NO_FAIL(con.Query("SET debug_verify_statement = 'explain_sql_strict'"));
	}
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_statement = 'none'"));

	// The parameter is declared ANY, so a call hands the callback every constant: the DOUBLE of the signature is what
	// the callback specialized to, not what it takes. A BOOLEAN does not bind to a DOUBLE parameter
	RequireFinalize(con, "any_const_sum(v, true)", 9016);
	RequireBigint(con, ConstSumFromSignature("any_const_sum", "true", {{"DOUBLE", "true"}}), 9016);
	// the fourth argument casts to the DOUBLE of the signature
	RequireBigint(con,
	              "SELECT finalize(to_aggregate_state(any_const_sum(v, 0.5) EXPORT_STATE, 'any_const_sum', "
	              "['BIGINT', 'DOUBLE'], [NULL, 0.5::VARIANT])) FROM numbers",
	              2011);

	// A second overload that takes the constant keeps it from the bind callback of the ANY overload as well: a call
	// with a VARCHAR binds to the VARCHAR overload
	AggregateFunctionSet overloaded(Identifier("any_or_varchar_const_sum"));
	overloaded.AddFunction(ConstSumFunction<ConstSumKind::SPECIALIZED>("any_or_varchar_const_sum", {LogicalType::ANY}));
	overloaded.AddFunction(ConstSumFunction("any_or_varchar_const_sum", {LogicalType::VARCHAR}));
	RegisterConstSum(con, std::move(overloaded));
	RequireFinalize(con, "any_or_varchar_const_sum(v, 0.5)", 1011);
	RequireBinderError(con, ConstSumFromSignature("any_or_varchar_const_sum", "0.5", {{"DOUBLE", "'0.5'"}}),
	                   "any_or_varchar_const_sum(BIGINT, ANY): any_or_varchar_const_sum(BIGINT, STRING_LITERAL) does "
	                   "not select it");
}

// approx_quantile holds a FLOAT and lttb a BIGINT whatever they are handed, so the text of their state types binds and
// SQL shows this refusal with a pair written by hand only. No aggregate in the tree holds its constant under another
// type each time it is bound.
TEST_CASE("The SQL text of a state type is refused where the aggregate does not hold its constant again",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(
	    con, AggregateFunctionSet(ConstSumFunction<ConstSumKind::RECODED>("recoded_const_sum", {LogicalType::DOUBLE})));

	// the call is handed a DECIMAL and its state type holds a DOUBLE, which finalize, combine and combine_aggr hand
	// the bind callback
	RequireBigint(con, "SELECT recoded_const_sum(v, 0.5) FROM (VALUES (1), (2), (3)) t(v)", 1011);
	PackState(con, "recoded_const_sum(v, 0.5)");
	RequireBigint(con, "SELECT finalize(w.st) FROM packed", 2011);
	RequireBigint(con, "SELECT finalize(combine(w.st, w.st)) FROM packed", 2017);
	RequireBigint(con, "SELECT finalize(combine_aggr(w.st)) FROM packed", 2011);
	// Bound with that DOUBLE, the aggregate holds a DECIMAL(18,3). The signature is not the parameters of the state
	// type it binds, so the text is refused. A call hands the callback a DOUBLE, so it is refused after the callback
	const string held =
	    "the state type of recoded_const_sum holds the DECIMAL(18,3) 0.500 for argument 2, not the DOUBLE 0.5";
	RequireBinderError(con, ConstSumFromSignature("recoded_const_sum", "0.5", {{"DOUBLE", "0.5::DOUBLE"}}), held);
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_statement = 'explain_sql_strict'"));
	RequireBinderError(con, "SELECT finalize((CASE WHEN i > 0 THEN w END).st) FROM packed, range(1, 2) r(i)", held);
}

// No aggregate in the tree that holds a constant declares a template, so none has a bind callback that relies on the
// constant of a templated parameter having the type of the template.
TEST_CASE("to_aggregate_state hands the bind callback the constant of a templated parameter as it is written",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(con, AggregateFunctionSet(
	                          ConstSumFunction<ConstSumKind::TYPED>("typed_const_sum", {LogicalType::TEMPLATE("T")})));

	// a call deduces T from its one argument, so its bind callback is handed a constant of the type T, and so is the
	// bind of the text of its state type
	RequireFinalize(con, "typed_const_sum(v, 0.5)", 1011);
	RequireFinalize(con, "typed_const_sum(v, '0.5')", 3011);
	RequireFinalize(con, "typed_const_sum(v, 5)", 9056);
	// The signature gives T, and its constant is not compared with it: deducing T from the constants again refuses
	// the text of state types of f(BIGINT, T, T), see same_const_sum. So a signature written by hand that gives T
	// another type than its constant has reaches the bind callback with that constant, which no call does. This
	// callback raises an error of its own for it
	for (auto constant : {"0.5", "'0.5'", "true"}) {
		auto result = con.Query(ConstSumFromSignature("typed_const_sum", "0.5::DOUBLE", {{"DOUBLE", constant}}));
		REQUIRE_FAIL(result);
		REQUIRE(result->GetErrorType() == ExceptionType::INVALID_INPUT);
		REQUIRE(StringUtil::Contains(result->GetError(), "the typed bind callback received a"));
	}
}
