#include "catch.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/types/value.hpp"
#include "test_helpers.hpp"

using namespace duckdb;
using namespace std;

static Value MapEntry(Value key, Value value) {
	return Value::STRUCT({{"key", std::move(key)}, {"value", std::move(value)}});
}

static LogicalType IntegerKeyEntryType() {
	return LogicalType::STRUCT({{"key", LogicalType::INTEGER}, {"value", LogicalType::VARCHAR}});
}

//! The error of Value::MAP over the entries as "<exception type>: <message>", or an empty string
static string MapEntriesError(duckdb::vector<Value> entries) {
	try {
		Value::MAP(IntegerKeyEntryType(), std::move(entries));
	} catch (std::exception &ex) {
		ErrorData error(ex);
		return Exception::ExceptionTypeToString(error.Type()) + ": " + error.RawMessage();
	}
	return string();
}

TEST_CASE("Value::MAP over entries checks keys of the key type", "[value]") {
	auto map = Value::MAP(IntegerKeyEntryType(), {MapEntry(Value::INTEGER(1), Value("a")),
	                                              MapEntry(Value::INTEGER(2), Value("b"))});
	REQUIRE(map.type() == LogicalType::MAP(LogicalType::INTEGER, LogicalType::VARCHAR));
	REQUIRE(map.ToString() == "{1=a, 2=b}");

	REQUIRE(MapEntriesError({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value::INTEGER(1), Value("b"))}) ==
	        "Invalid Input: Map keys must be unique.");
	REQUIRE(MapEntriesError({MapEntry(Value::INTEGER(1), Value("a")),
	                         MapEntry(Value(LogicalType::INTEGER), Value("b")),
	                         MapEntry(Value::INTEGER(1), Value("c"))}) == "Invalid Input: Map keys can not be NULL.");
}

TEST_CASE("Value::MAP over entries casts keys of another type", "[value]") {
	auto map = Value::MAP(IntegerKeyEntryType(), {MapEntry(Value("1"), Value("a")), MapEntry(Value("2"), Value("b"))});
	REQUIRE(map.type() == LogicalType::MAP(LogicalType::INTEGER, LogicalType::VARCHAR));
	REQUIRE(map.ToString() == "{1=a, 2=b}");

	// keys of the key type and keys to cast in one list
	map = Value::MAP(IntegerKeyEntryType(), {MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value("2"), Value("b"))});
	REQUIRE(map.ToString() == "{1=a, 2=b}");

	// distinct keys that are equal after the cast
	REQUIRE(MapEntriesError({MapEntry(Value::DOUBLE(1.2), Value("a")), MapEntry(Value::DOUBLE(1.4), Value("b"))}) ==
	        "Invalid Input: Map keys must be unique.");
	REQUIRE(MapEntriesError({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value("1"), Value("b"))}) ==
	        "Invalid Input: Map keys must be unique.");

	// a key that fails to cast
	REQUIRE(StringUtil::StartsWith(MapEntriesError({MapEntry(Value("abc"), Value("a"))}), "Conversion Error: "));

	// a NULL or duplicate key is reported before a key that fails to cast, wherever it is in the list
	REQUIRE(MapEntriesError({MapEntry(Value("abc"), Value("a")), MapEntry(Value(LogicalType::VARCHAR), Value("b"))}) ==
	        "Invalid Input: Map keys can not be NULL.");
	REQUIRE(MapEntriesError({MapEntry(Value("1"), Value("a")), MapEntry(Value("abc"), Value("b")),
	                         MapEntry(Value("1"), Value("c"))}) == "Invalid Input: Map keys must be unique.");
	REQUIRE(MapEntriesError({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value("abc"), Value("b")),
	                         MapEntry(Value(LogicalType::INTEGER), Value("c"))}) ==
	        "Invalid Input: Map keys can not be NULL.");

	// keys that collide only after the cast are reported in list order with NULL keys
	REQUIRE(MapEntriesError({MapEntry(Value::DOUBLE(1.2), Value("a")), MapEntry(Value::DOUBLE(1.4), Value("b")),
	                         MapEntry(Value(LogicalType::DOUBLE), Value("c"))}) ==
	        "Invalid Input: Map keys can not be NULL.");
}
