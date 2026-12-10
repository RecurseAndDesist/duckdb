#include "catch.hpp"
#include "duckdb/common/types/value.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

// SQL only passes entries read out of a MAP vector or built with the map's types, so this calls the constructor
TEST_CASE("Value::MAP over entries keeps the entries whose key and value have its types", "[value]") {
	auto entry_at = [](const Value &map, idx_t index) {
		return MapValue::GetChildren(map)[index];
	};
	auto key_at = [&](const Value &map, idx_t index) {
		return StructValue::GetChildren(entry_at(map, index))[0];
	};
	auto value_at = [&](const Value &map, idx_t index) {
		return StructValue::GetChildren(entry_at(map, index))[1];
	};

	// entries with the map's key and value types are kept and get its entry type in place of their names and alias
	auto named_type =
	    LogicalType::STRUCT({{"k", LogicalType::INTEGER}, {"v", LogicalType::VARCHAR}}).WithAlias("entry");
	auto map = Value::MAP(named_type, {Value::STRUCT(named_type, {Value::INTEGER(1), Value("a")}),
	                                   Value::STRUCT(named_type, {Value::INTEGER(2), Value("b")})});
	REQUIRE(map.type() == LogicalType::MAP(LogicalType::INTEGER, LogicalType::VARCHAR));
	REQUIRE(map.ToString() == "{1=a, 2=b}");
	auto &entry_type = ListType::GetChildType(map.type());
	for (idx_t i = 0; i < 2; i++) {
		REQUIRE(entry_at(map, i).type() == entry_type);
		REQUIRE(!entry_at(map, i).type().HasAlias());
	}

	// a value of another type in the second entry casts the keys and the values
	auto child_type = LogicalType::STRUCT({{"key", LogicalType::INTEGER}, {"value", LogicalType::INTEGER}});
	map = Value::MAP(child_type, {Value::STRUCT({{"key", Value::INTEGER(1)}, {"value", Value::INTEGER(2)}}),
	                              Value::STRUCT({{"key", Value::INTEGER(3)}, {"value", Value("4")}})});
	REQUIRE(value_at(map, 1).type() == LogicalType::INTEGER);
	REQUIRE(value_at(map, 1) == Value::INTEGER(4));

	// the type of the key decides, not the type of the entry, so a VARCHAR key in a retyped entry is cast
	auto retyped = Value::STRUCT({{"key", Value("1")}, {"value", Value::INTEGER(2)}}).WithType(child_type);
	map = Value::MAP(child_type, {retyped});
	REQUIRE(key_at(map, 0).type() == LogicalType::INTEGER);
	REQUIRE(key_at(map, 0) == Value::INTEGER(1));
}

// no MAP vector with checked keys holds a repeated or NULL key, so only the constructor reaches this key check
TEST_CASE("Value::MAP over entries checks the keys of the entries it keeps", "[value]") {
	auto entry_type = LogicalType::STRUCT({{"key", LogicalType::INTEGER}, {"value", LogicalType::VARCHAR}});
	auto entry = [&](Value key, const char *value) {
		return Value::STRUCT(entry_type, {std::move(key), Value(value)});
	};
	auto map_error = [](const char *message) {
		return ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Equals(message));
	};

	// the first repeated or NULL key in the order of the entries is reported
	REQUIRE_THROWS_MATCHES(Value::MAP(entry_type, {entry(Value::INTEGER(1), "a"), entry(Value::INTEGER(1), "b")}),
	                       std::exception, map_error("Map keys must be unique."));
	REQUIRE_THROWS_MATCHES(
	    Value::MAP(entry_type, {entry(Value::INTEGER(1), "a"), entry(Value(LogicalType::INTEGER), "b"),
	                            entry(Value::INTEGER(1), "c")}),
	    std::exception, map_error("Map keys can not be NULL."));
	REQUIRE_THROWS_MATCHES(Value::MAP(entry_type, {entry(Value::INTEGER(1), "a"), entry(Value::INTEGER(1), "b"),
	                                               entry(Value(LogicalType::INTEGER), "c")}),
	                       std::exception, map_error("Map keys must be unique."));
}
