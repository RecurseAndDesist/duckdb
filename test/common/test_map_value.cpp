// Value::MAP over entries checks the keys as given, and the cast keys only if a key changes in the cast.
// This is a C++ test because SQL cannot reach the cases below: every SQL path builds the MAP in a vector first,
// so Value::MAP is handed keys and values that already have the types of the MAP.

#include "catch.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/types/value.hpp"
#include "test_helpers.hpp"

using namespace duckdb;
using namespace std;

static Value MapEntry(Value key, Value value) {
	return Value::STRUCT({{"key", std::move(key)}, {"value", std::move(value)}});
}

static LogicalType MapEntryType(const LogicalType &key_type, const LogicalType &value_type) {
	return LogicalType::STRUCT({{"key", key_type}, {"value", value_type}});
}

static string MapErrorString(std::exception &ex) {
	ErrorData error(ex);
	return Exception::ExceptionTypeToString(error.Type()) + ": " + error.RawMessage();
}

//! The error of Value::MAP over the entries as "<exception type>: <message>", or the MAP as a string
static string MapOfEntries(const LogicalType &entry_type, duckdb::vector<Value> entries) {
	try {
		return Value::MAP(entry_type, std::move(entries)).ToString();
	} catch (std::exception &ex) {
		return MapErrorString(ex);
	}
}

//! Value::MAP over entries of an INTEGER to VARCHAR map
static string IntegerKeyMap(duckdb::vector<Value> entries) {
	return MapOfEntries(MapEntryType(LogicalType::INTEGER, LogicalType::VARCHAR), std::move(entries));
}

//! Value::MAP over entries of an INTEGER to INTEGER map
static string IntegerValueMap(duckdb::vector<Value> entries) {
	return MapOfEntries(MapEntryType(LogicalType::INTEGER, LogicalType::INTEGER), std::move(entries));
}

static const char *const NULL_KEY = "Invalid Input: Map keys can not be NULL.";
static const char *const DUPLICATE_KEY = "Invalid Input: Map keys must be unique.";
static const char *const FAILED_CAST = "Invalid Input: Failed to cast value: Could not convert string 'abc' to INT32";

TEST_CASE("Value::MAP over entries checks keys of the key type", "[value]") {
	auto map = Value::MAP(MapEntryType(LogicalType::INTEGER, LogicalType::VARCHAR),
	                      {MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value::INTEGER(2), Value("b"))});
	REQUIRE(map.type() == LogicalType::MAP(LogicalType::INTEGER, LogicalType::VARCHAR));
	REQUIRE(map.ToString() == "{1=a, 2=b}");

	REQUIRE(IntegerKeyMap({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value::INTEGER(1), Value("b"))}) ==
	        DUPLICATE_KEY);
	REQUIRE(IntegerKeyMap({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value(LogicalType::INTEGER), Value("b")),
	                       MapEntry(Value::INTEGER(1), Value("c"))}) == NULL_KEY);
	REQUIRE(IntegerKeyMap({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value::INTEGER(1), Value("b")),
	                       MapEntry(Value(LogicalType::INTEGER), Value("c"))}) == DUPLICATE_KEY);
}

TEST_CASE("Value::MAP over entries casts keys of another type", "[value]") {
	auto map = Value::MAP(MapEntryType(LogicalType::INTEGER, LogicalType::VARCHAR),
	                      {MapEntry(Value("1"), Value("a")), MapEntry(Value("2"), Value("b"))});
	REQUIRE(map.type() == LogicalType::MAP(LogicalType::INTEGER, LogicalType::VARCHAR));
	REQUIRE(map.ToString() == "{1=a, 2=b}");

	// keys of the key type and keys to cast in one list
	REQUIRE(IntegerKeyMap({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value("2"), Value("b"))}) == "{1=a, 2=b}");

	// distinct keys that are equal after the cast
	REQUIRE(IntegerKeyMap({MapEntry(Value::DOUBLE(1.2), Value("a")), MapEntry(Value::DOUBLE(1.4), Value("b"))}) ==
	        DUPLICATE_KEY);
	REQUIRE(IntegerKeyMap({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value("1"), Value("b"))}) ==
	        DUPLICATE_KEY);
	// the cast keys are checked if any key is cast, whether it is the first or the last of the list
	REQUIRE(IntegerKeyMap({MapEntry(Value::DOUBLE(1.2), Value("a")), MapEntry(Value::DOUBLE(1.4), Value("b")),
	                       MapEntry(Value::INTEGER(2), Value("c"))}) == DUPLICATE_KEY);
	REQUIRE(IntegerKeyMap({MapEntry(Value::INTEGER(2), Value("a")), MapEntry(Value::DOUBLE(1.2), Value("b")),
	                       MapEntry(Value::DOUBLE(1.4), Value("c"))}) == DUPLICATE_KEY);

	// a key that fails to cast
	REQUIRE(IntegerKeyMap({MapEntry(Value("abc"), Value("a"))}) == FAILED_CAST);

	// a NULL or duplicate key is reported before a key that fails to cast, wherever it is in the list
	REQUIRE(IntegerKeyMap({MapEntry(Value("abc"), Value("a")), MapEntry(Value(LogicalType::VARCHAR), Value("b"))}) ==
	        NULL_KEY);
	REQUIRE(IntegerKeyMap({MapEntry(Value("1"), Value("a")), MapEntry(Value("abc"), Value("b")),
	                       MapEntry(Value("1"), Value("c"))}) == DUPLICATE_KEY);
	REQUIRE(IntegerKeyMap({MapEntry(Value::INTEGER(1), Value("a")), MapEntry(Value("abc"), Value("b")),
	                       MapEntry(Value(LogicalType::INTEGER), Value("c"))}) == NULL_KEY);

	// a NULL key as given takes precedence over a collision introduced by the cast
	REQUIRE(IntegerKeyMap({MapEntry(Value::DOUBLE(1.2), Value("a")), MapEntry(Value::DOUBLE(1.4), Value("b")),
	                       MapEntry(Value(LogicalType::DOUBLE), Value("c"))}) == NULL_KEY);
}

TEST_CASE("Value::MAP over entries compares the whole key type", "[value]") {
	auto entry_type = MapEntryType(LogicalType::DECIMAL(4, 1), LogicalType::VARCHAR);

	// DECIMAL keys of another width and scale are cast: 1.04 and 1.01 are both 1.0 as DECIMAL(4,1)
	REQUIRE(MapOfEntries(entry_type, {MapEntry(Value::DECIMAL(int64_t(104), 5, 2), Value("a")),
	                                  MapEntry(Value::DECIMAL(int64_t(101), 5, 2), Value("b"))}) == DUPLICATE_KEY);
	REQUIRE(MapOfEntries(entry_type, {MapEntry(Value::DECIMAL(int64_t(104), 5, 2), Value("a")),
	                                  MapEntry(Value::DECIMAL(int64_t(21), 5, 2), Value("b"))}) == "{1.0=a, 0.2=b}");

	// 12345 does not fit DECIMAL(4,1), the NULL key behind it is reported first
	REQUIRE(MapOfEntries(entry_type, {MapEntry(Value::DECIMAL(int64_t(12345), 10, 0), Value("a")),
	                                  MapEntry(Value(LogicalType::DECIMAL(4, 1)), Value("b"))}) == NULL_KEY);
	REQUIRE(MapOfEntries(entry_type, {MapEntry(Value::DECIMAL(int16_t(10), 4, 1), Value("a")),
	                                  MapEntry(Value::DECIMAL(int64_t(12345), 10, 0), Value("b")),
	                                  MapEntry(Value::DECIMAL(int16_t(10), 4, 1), Value("c"))}) == DUPLICATE_KEY);
}

TEST_CASE("Value::MAP over entries checks all keys before it casts a value", "[value]") {
	REQUIRE(IntegerValueMap({MapEntry(Value::INTEGER(1), Value("7")), MapEntry(Value::INTEGER(2), Value("8"))}) ==
	        "{1=7, 2=8}");

	// a value that fails to cast
	REQUIRE(IntegerValueMap({MapEntry(Value::INTEGER(1), Value("abc"))}) == FAILED_CAST);

	// a NULL or duplicate key behind it is reported first, for keys of the key type
	REQUIRE(IntegerValueMap({MapEntry(Value::INTEGER(1), Value("abc")),
	                         MapEntry(Value(LogicalType::INTEGER), Value("2"))}) == NULL_KEY);
	REQUIRE(IntegerValueMap({MapEntry(Value::INTEGER(1), Value("abc")), MapEntry(Value::INTEGER(1), Value("2"))}) ==
	        DUPLICATE_KEY);
	// and for keys of another type
	REQUIRE(IntegerValueMap({MapEntry(Value("1"), Value("abc")), MapEntry(Value(LogicalType::VARCHAR), Value("2"))}) ==
	        NULL_KEY);
	REQUIRE(IntegerValueMap({MapEntry(Value("1"), Value("abc")), MapEntry(Value("1"), Value("2"))}) == DUPLICATE_KEY);

	// keys that collide only after the cast are found entry by entry, behind the value of the first entry
	REQUIRE(IntegerValueMap({MapEntry(Value::DOUBLE(1.2), Value("abc")), MapEntry(Value::DOUBLE(1.4), Value("2"))}) ==
	        FAILED_CAST);
	REQUIRE(IntegerValueMap({MapEntry(Value::DOUBLE(1.2), Value("1")), MapEntry(Value::DOUBLE(1.4), Value("abc"))}) ==
	        DUPLICATE_KEY);
}

TEST_CASE("Value::MAP over entries checks a key before it reads the next entry", "[value]") {
	auto entry_type = MapEntryType(LogicalType::INTEGER, LogicalType::VARCHAR);
	auto one = MapEntry(Value::INTEGER(1), Value("a"));
	auto null_key = MapEntry(Value(LogicalType::INTEGER), Value("a"));

	// a NULL entry behind a NULL or duplicate key
	REQUIRE(MapOfEntries(entry_type, {null_key, Value(entry_type)}) == NULL_KEY);
	REQUIRE(MapOfEntries(entry_type, {one, one, Value(entry_type)}) == DUPLICATE_KEY);
	// the entry type is read after the keys are checked
	REQUIRE(MapOfEntries(LogicalType::INTEGER, {null_key}) == NULL_KEY);
}

TEST_CASE("Value::MAP over keys and values checks the cast keys", "[value]") {
	auto map_of = [](duckdb::vector<Value> keys) {
		duckdb::vector<Value> values;
		for (idx_t i = 0; i < keys.size(); i++) {
			values.emplace_back("v");
		}
		try {
			return Value::MAP(LogicalType::INTEGER, LogicalType::VARCHAR, std::move(keys), std::move(values))
			    .ToString();
		} catch (std::exception &ex) {
			return MapErrorString(ex);
		}
	};
	REQUIRE(map_of({Value::INTEGER(1), Value("2")}) == "{1=v, 2=v}");
	REQUIRE(map_of({Value::INTEGER(1), Value::INTEGER(1)}) == DUPLICATE_KEY);
	REQUIRE(map_of({Value::INTEGER(1), Value(LogicalType::INTEGER)}) == NULL_KEY);
	REQUIRE(map_of({Value::DOUBLE(1.2), Value::DOUBLE(1.4)}) == DUPLICATE_KEY);
	// this overload does not look at the keys behind a key that fails to cast
	REQUIRE(map_of({Value("abc"), Value(LogicalType::VARCHAR)}) == FAILED_CAST);
}
