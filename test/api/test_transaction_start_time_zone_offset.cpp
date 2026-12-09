#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

using namespace duckdb;

// A TIME WITH TIME ZONE that is made without a date has the UTC offset its time zone has at the start of the
// transaction, like current_time. A statement cannot move the clock across a transition of a time zone, so the test
// assigns the start of the transaction.
TEST_CASE("The UTC offset of a TIMETZ is read at the start of the transaction", "[api]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("icu")) {
		return;
	}
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET TimeZone = 'Europe/Berlin'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE times AS SELECT TIME '12:00:00' AS t, '12:00:00' AS s, "
	                          "TIMETZ '12:00:00+00' AS z FROM range(3)"));

	struct Start {
		//! Seconds since the epoch
		int64_t instant;
		//! The UTC offsets at that instant, in seconds
		int64_t berlin;
		int64_t new_york;
		//! 12:00:00 in Berlin at that instant
		const char *noon;
	};
	// 2024-01-15 12:00:00 UTC and 2024-07-15 12:00:00 UTC: the wall clock of a run has the offsets of at most one
	const Start january {1705320000, 3600, -18000, "12:00:00+01"};
	const Start july {1721044800, 7200, -14400, "12:00:00+02"};
	auto begin = [&](const Start &start) {
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		MetaTransaction::Get(*con.context).start_timestamp = Timestamp::FromEpochSeconds(start.instant);
	};

	for (auto &start : {january, july}) {
		begin(start);

		const auto berlin = Value::BIGINT(start.berlin);
		const auto new_york = Value::BIGINT(start.new_york);
		auto result = con.Query("SELECT timezone(current_time), timezone(TIME '12:00:00'::TIMETZ), "
		                        "timezone('12:00:00'::VARCHAR::TIMETZ), "
		                        "timezone(timezone('America/New_York', TIMETZ '12:00:00+00'))");
		REQUIRE(CHECK_COLUMN(result, 0, {berlin}));
		REQUIRE(CHECK_COLUMN(result, 1, {berlin}));
		REQUIRE(CHECK_COLUMN(result, 2, {berlin}));
		REQUIRE(CHECK_COLUMN(result, 3, {new_york}));

		// the rows of a table, where the casts are not folded into constants
		result = con.Query("SELECT DISTINCT timezone(t::TIMETZ), timezone(s::TIMETZ), "
		                   "timezone(timezone('America/New_York', z)) FROM times");
		REQUIRE(CHECK_COLUMN(result, 0, {berlin}));
		REQUIRE(CHECK_COLUMN(result, 1, {berlin}));
		REQUIRE(CHECK_COLUMN(result, 2, {new_york}));
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
	}

	// a prepared statement whose only query-dependent expressions are these casts keeps its plan and runs in later
	// transactions. Every cast has the offset of the transaction that executes the statement, also a cast of a
	// constant: the optimizer does not fold it into a constant of the transaction that prepared the statement
	begin(july);
	auto prepared = con.Prepare("SELECT TIME '12:00:00'::TIMETZ::VARCHAR, $1::TIME::TIMETZ::VARCHAR, "
	                            "'12:00:00'::VARCHAR::TIMETZ::VARCHAR, $2::VARCHAR::TIMETZ::VARCHAR, "
	                            "TRY_CAST(TIME '12:00:00' AS TIMETZ)::VARCHAR, "
	                            "min((TIME '12:00:00' + to_seconds(range))::TIMETZ)::VARCHAR, "
	                            "[TIME '12:00:00']::TIMETZ[]::VARCHAR, "
	                            "list_transform([TIME '12:00:00'], lambda x: x::TIMETZ)::VARCHAR FROM range(1)");
	REQUIRE(!prepared->HasError());
	REQUIRE(!prepared->GetStatementProperties().always_require_rebind);
	// nor does it decide a condition over such a cast: the statistics of the cast are those of the executing query
	auto condition =
	    con.Prepare("SELECT count(*) FROM range(3) WHERE TIME '12:00:00'::TIMETZ::VARCHAR = '12:00:00+01'");
	REQUIRE(!condition->HasError());
	REQUIRE(!condition->GetStatementProperties().always_require_rebind);
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
	for (auto &start : {january, july, january}) {
		begin(start);
		auto result = prepared->Execute(Value::TIME(dtime_t(12 * Interval::MICROS_PER_HOUR)), Value("12:00:00"));
		for (idx_t column = 0; column < 6; column++) {
			REQUIRE(CHECK_COLUMN(result, column, {Value(start.noon)}));
		}
		const auto list = Value("['" + string(start.noon) + "']");
		REQUIRE(CHECK_COLUMN(result, 6, {list}));
		REQUIRE(CHECK_COLUMN(result, 7, {list}));
		result = condition->Execute();
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(start.berlin == 3600 ? 3 : 0)}));
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
	}

	// a bound cast holds no instant: bound in a January transaction, it has the offset of the July one that runs it
	begin(january);
	auto cast = BoundCastExpression::AddCastToType(
	    *con.context, make_uniq<BoundReferenceExpression>(LogicalType::TIME, 0), LogicalType::TIME_TZ);
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
	begin(july);
	{
		DataChunk input;
		input.Initialize(Allocator::DefaultAllocator(), {LogicalType::TIME});
		input.SetValue(0, 0, Value::TIME(dtime_t(0)));
		input.SetCardinality(1);
		Vector result(LogicalType::TIME_TZ);
		ExpressionExecutor executor(*con.context, *cast);
		executor.ExecuteExpression(input, result);
		REQUIRE(result.GetValue(0).GetValue<dtime_tz_t>().offset() == july.berlin);
	}
	REQUIRE_NO_FAIL(con.Query("COMMIT"));

	// a value that is cast outside of a transaction has the offset of the system clock
	REQUIRE(!con.context->transaction.HasActiveTransaction());
	for (auto &value : {Value::TIME(dtime_t(0)), Value("12:00:00")}) {
		const auto offset = value.CastAs(*con.context, LogicalType::TIME_TZ).GetValue<dtime_tz_t>().offset();
		REQUIRE((offset == 3600 || offset == 7200));
	}
	REQUIRE(Value("12:00:00+05:30").CastAs(*con.context, LogicalType::TIME_TZ).ToString() == "12:00:00+05:30");
}
