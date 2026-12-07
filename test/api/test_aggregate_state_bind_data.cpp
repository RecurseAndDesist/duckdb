#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/vector.hpp"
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

// Aggregates that export a state type holding their constant argument. Each returns sum(v) + 10 * c, and all but the
// last add 1000 times a code for the type the bind callback received c under (1 DECIMAL, 2 DOUBLE, 3 VARCHAR,
// 9 other), so a result shows which constant the callback was handed. The bind callbacks:
// - STRICT is written for the numeric constants a call binds to a DOUBLE parameter and holds the constant as received.
//   A constant of any other type is an internal error.
// - PLAIN holds the constant as received, whatever it is.
// - SPECIALIZED is PLAIN for a parameter declared ANY, which it specializes to DOUBLE.
// - RECODED specializes to DOUBLE as well and holds a number as a VARCHAR and a VARCHAR as a DOUBLE: bound from the
//   constant its state type holds, it never holds that constant under the same type again.
enum class ConstSumKind : uint8_t { STRICT, PLAIN, SPECIALIZED, RECODED };

struct ConstSumBindData : public FunctionData {
	ConstSumBindData(int64_t offset_p, Value held_p) : offset(offset_p), held(std::move(held_p)) {
	}

	//! What finalize adds to the sum
	int64_t offset;
	//! The constant the state type holds, NULL for none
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
	if (KIND == ConstSumKind::STRICT) {
		if (!constant.type().IsNumeric()) {
			throw InternalException("const_sum: the strict bind callback received a %s constant",
			                        constant.type().ToString());
		}
	} else if (KIND != ConstSumKind::PLAIN) {
		input.GetBoundFunction().GetArguments()[1] = LogicalType::DOUBLE;
	}
	if (constant.IsNull()) {
		return make_uniq<ConstSumBindData>(0, Value());
	}
	auto offset = static_cast<int64_t>(10 * constant.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>());
	auto held = constant;
	if (KIND == ConstSumKind::RECODED) {
		held = constant.type().id() == LogicalTypeId::VARCHAR ? constant.DefaultCastAs(LogicalType::DOUBLE)
		                                                      : Value(constant.ToString());
	} else {
		switch (constant.type().id()) {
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
	UnifiedVectorFormat sdata;
	state_vector.ToUnifiedFormat(sdata);
	auto states = UnifiedVectorFormat::GetData<int64_t *>(sdata);

	UnifiedVectorFormat vdata;
	inputs[0].ToUnifiedFormat(vdata);
	auto vals = UnifiedVectorFormat::GetData<int64_t>(vdata);
	for (idx_t i = 0; i < count; i++) {
		auto vidx = vdata.sel->get_index(i);
		if (vdata.validity.RowIsValid(vidx)) {
			*states[sdata.sel->get_index(i)] += vals[vidx];
		}
	}
}

void ConstSumCombine(Vector &source, Vector &target, AggregateInputData &, idx_t count) {
	UnifiedVectorFormat sdata;
	source.ToUnifiedFormat(sdata);
	auto sources = UnifiedVectorFormat::GetData<int64_t *>(sdata);
	auto targets = FlatVector::GetDataMutable<int64_t *>(target);
	for (idx_t i = 0; i < count; i++) {
		*targets[i] += *sources[sdata.sel->get_index(i)];
	}
}

void ConstSumFinalize(Vector &state_vector, AggregateFinalizeInputData &input, Vector &result, idx_t count,
                      idx_t offset) {
	UnifiedVectorFormat sdata;
	state_vector.ToUnifiedFormat(sdata);
	auto states = UnifiedVectorFormat::GetData<int64_t *>(sdata);
	auto res = FlatVector::GetDataMutable<int64_t>(result);
	auto &bind = input.bind_data->Cast<ConstSumBindData>();
	for (idx_t i = 0; i < count; i++) {
		res[offset + i] = *states[sdata.sel->get_index(i)] + bind.offset;
	}
}

AggregateStateLayout ConstSumStateType(AggregateLayoutInput &input) {
	AggregateStateLayout layout(LogicalType::BIGINT, sizeof(int64_t));
	if (input.bind_data) {
		auto &held = input.bind_data->Cast<ConstSumBindData>().held;
		if (!held.IsNull()) {
			layout.constant_parameters.emplace(1, held);
		}
	}
	return layout;
}

template <ConstSumKind KIND>
AggregateFunction ConstSumFunction(const string &name, const LogicalType &constant_type) {
	AggregateFunction fn(Identifier(name), {LogicalType::BIGINT, constant_type}, LogicalType::BIGINT, ConstSumSize,
	                     ConstSumInit, ConstSumUpdate, ConstSumCombine, ConstSumFinalize,
	                     FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, ConstSumBind<KIND>);
	fn.SetStructStateExport(ConstSumStateType);
	return fn;
}

void RegisterConstSum(Connection &con, AggregateFunctionSet functions) {
	CreateAggregateFunctionInfo info(std::move(functions));
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

//! finalize of to_aggregate_state over the state of <name>(v, constant), the signature in the pairs of a state type
string ConstSumFromPairs(const string &name, const string &constant, const string &recorded) {
	return "SELECT finalize(to_aggregate_state(" + name + "(v, " + constant + ") EXPORT_STATE, '" + name +
	       "', [{'type': 'BIGINT', 'value': NULL::VARIANT}, {'type': 'DOUBLE', 'value': " + recorded +
	       "::VARIANT}])) FROM (VALUES (1), (2), (3)) t(v)";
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

// The three cases below need aggregates with a bind callback and a state layout, which SQL cannot register, and no
// aggregate in the tree has a callback of one of these shapes.
TEST_CASE("to_aggregate_state hands a bind callback only a constant a call can hand it", "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(
	    con, AggregateFunctionSet(ConstSumFunction<ConstSumKind::STRICT>("strict_const_sum", LogicalType::DOUBLE)));

	// a call binds a DECIMAL and a DOUBLE to the DOUBLE parameter, and the callback is handed either as it is
	RequireBigint(con, "SELECT strict_const_sum(v, 0.5) FROM (VALUES (1), (2), (3)) t(v)", 1011);
	RequireBigint(con, "SELECT strict_const_sum(v, 0.5::DOUBLE) FROM (VALUES (1), (2), (3)) t(v)", 2011);
	// and neither a VARCHAR nor a BOOLEAN: these never reach the callback
	RequireBinderError(con, "SELECT strict_const_sum(v, '0.5'::VARCHAR) FROM (VALUES (1), (2), (3)) t(v)",
	                   "No function matches");
	RequireBinderError(con, "SELECT strict_const_sum(v, true) FROM (VALUES (1), (2), (3)) t(v)", "No function matches");

	// the signature of a state type holds the constant under the type the callback received: it is handed back
	RequireBigint(con, ConstSumFromPairs("strict_const_sum", "0.5", "0.5"), 1011);
	RequireBigint(con, ConstSumFromPairs("strict_const_sum", "0.5::DOUBLE", "0.5::DOUBLE"), 2011);
	// A constant that only casts to DOUBLE binds in the fourth argument, where the callback is handed the DOUBLE.
	// In the signature it is refused before the callback is handed it
	RequireBigint(con,
	              "SELECT finalize(to_aggregate_state(strict_const_sum(v, 0.5) EXPORT_STATE, 'strict_const_sum', "
	              "['BIGINT', 'DOUBLE'], [NULL, '0.5'::VARIANT])) FROM (VALUES (1), (2), (3)) t(v)",
	              2011);
	RequireBinderError(con, ConstSumFromPairs("strict_const_sum", "0.5", "'0.5'"),
	                   "to_aggregate_state: signature argument 2 holds a constant of type VARCHAR, which no call of "
	                   "strict_const_sum binds to its DOUBLE argument without a cast");
	RequireBinderError(con, ConstSumFromPairs("strict_const_sum", "0.5", "true"),
	                   "to_aggregate_state: signature argument 2 holds a constant of type BOOLEAN, which no call of "
	                   "strict_const_sum binds to its DOUBLE argument without a cast");

	// The type is matched against the overload the signature selects: its callback is the one that is handed the
	// constant. overloaded_const_sum has the same overload and one that takes a VARCHAR, with a callback of its own.
	// A call with a VARCHAR binds to that one, and the callback of the DOUBLE overload still never sees a VARCHAR
	AggregateFunctionSet overloaded(Identifier("overloaded_const_sum"));
	overloaded.AddFunction(ConstSumFunction<ConstSumKind::STRICT>("overloaded_const_sum", LogicalType::DOUBLE));
	overloaded.AddFunction(ConstSumFunction<ConstSumKind::PLAIN>("overloaded_const_sum", LogicalType::VARCHAR));
	RegisterConstSum(con, std::move(overloaded));
	RequireBigint(con, "SELECT overloaded_const_sum(v, '0.5'::VARCHAR) FROM (VALUES (1), (2), (3)) t(v)", 3011);
	RequireBigint(con, ConstSumFromPairs("overloaded_const_sum", "0.5", "0.5"), 1011);
	RequireBinderError(con, ConstSumFromPairs("overloaded_const_sum", "0.5", "'0.5'"),
	                   "to_aggregate_state: signature argument 2 holds a constant of type VARCHAR, which no call of "
	                   "overloaded_const_sum binds to its DOUBLE argument without a cast");
}

TEST_CASE("An aggregate state keeps the constant of an ANY parameter under the type it was bound with",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(
	    con, AggregateFunctionSet(ConstSumFunction<ConstSumKind::SPECIALIZED>("any_const_sum", LogicalType::ANY)));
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

	RequireBigint(con, ConstSumFromPairs("any_const_sum", "0.5", "0.5"), 1011);
	RequireBigint(con, ConstSumFromPairs("any_const_sum", "0.5", "0.5::DOUBLE"), 2011);
	// the parameter is declared ANY, so a call hands the callback a VARCHAR too: the DOUBLE of the signature is what
	// the callback specialized to, not what it takes
	RequireBigint(con, "SELECT any_const_sum(v, '0.5'::VARCHAR) FROM numbers", 3011);
	RequireBigint(con, ConstSumFromPairs("any_const_sum", "'0.5'::VARCHAR", "'0.5'"), 3011);
	// the fourth argument casts to the DOUBLE of the signature
	RequireBigint(con,
	              "SELECT finalize(to_aggregate_state(any_const_sum(v, 0.5) EXPORT_STATE, 'any_const_sum', "
	              "['BIGINT', 'DOUBLE'], [NULL, 0.5::VARIANT])) FROM numbers",
	              2011);
}

TEST_CASE("to_aggregate_state refuses a signature whose constant the state type holds under another type",
          "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterConstSum(
	    con, AggregateFunctionSet(ConstSumFunction<ConstSumKind::RECODED>("recoded_const_sum", LogicalType::ANY)));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT * FROM (VALUES (1), (2), (3)) t(v)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE states AS SELECT recoded_const_sum(v, 0.5) EXPORT_STATE AS st "
	                          "FROM numbers"));

	// the state type holds the VARCHAR '0.5', and the aggregate binds from it
	RequireBigint(con, "SELECT recoded_const_sum(v, 0.5) FROM numbers", 11);
	RequireBigint(con, "SELECT finalize(st) FROM states", 11);
	RequireBigint(con, "SELECT finalize(combine(st, st)) FROM states", 17);
	RequireBigint(con, "SELECT finalize(combine_aggr(st)) FROM states", 11);
	// bound from the VARCHAR, the state type holds a DOUBLE: the signature is not the parameters of a state type
	RequireBinderError(con, ConstSumFromPairs("recoded_const_sum", "0.5", "'0.5'"),
	                   "to_aggregate_state: the state type of recoded_const_sum holds the DOUBLE 0.5 for argument 2, "
	                   "not the VARCHAR 0.5");
	RequireBinderError(con, ConstSumFromPairs("recoded_const_sum", "0.5", "0.5"),
	                   "to_aggregate_state: the state type of recoded_const_sum holds the VARCHAR 0.5 for argument 2, "
	                   "not the DECIMAL(2,1) 0.5");
	// the constant binds in the fourth argument
	RequireBigint(con,
	              "SELECT finalize(to_aggregate_state(st, 'recoded_const_sum', ['BIGINT', 'DOUBLE'], "
	              "[NULL, 0.5::VARIANT])) FROM states",
	              11);
}
