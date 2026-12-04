#include "catch.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/types/value.hpp"

using namespace duckdb;

static bool PropertiesAreEqual(Value lhs, Value rhs) {
	ExtensionTypeInfo left;
	ExtensionTypeInfo right;
	left.properties.emplace("property", std::move(lhs));
	right.properties.emplace("property", std::move(rhs));
	return ExtensionTypeInfo::Equals(&left, &right);
}

static bool ModifiersAreEqual(Value lhs, Value rhs) {
	ExtensionTypeInfo left;
	ExtensionTypeInfo right;
	left.modifiers.emplace_back(std::move(lhs));
	right.modifiers.emplace_back(std::move(rhs));
	return ExtensionTypeInfo::Equals(&left, &right);
}

static Value AsVariant(const Value &value) {
	return value.DefaultCastAs(LogicalType::VARIANT());
}

// No SQL statement builds an extension type with these values: the only properties are those of an AGGREGATE_STATE
// type, which holds its constants in a VARIANT, and the modifiers of a type are bound to one type per position
TEST_CASE("Test the equality of extension type info", "[extension_type_info]") {
	SECTION("the same value of two types") {
		REQUIRE(PropertiesAreEqual(Value::INTEGER(1), Value::INTEGER(1)));
		REQUIRE(!PropertiesAreEqual(Value::INTEGER(1), Value::BIGINT(1)));
		REQUIRE(!PropertiesAreEqual(Value::DOUBLE(0.5), Value::DECIMAL(int16_t(5), 2, 1)));
		REQUIRE(!PropertiesAreEqual(Value::DECIMAL(int16_t(5), 2, 1), Value::DECIMAL(int16_t(50), 3, 2)));
	}

	SECTION("NULL") {
		REQUIRE(PropertiesAreEqual(Value(LogicalType::INTEGER), Value(LogicalType::INTEGER)));
		REQUIRE(!PropertiesAreEqual(Value(LogicalType::INTEGER), Value::INTEGER(1)));
		REQUIRE(!PropertiesAreEqual(Value::INTEGER(1), Value(LogicalType::INTEGER)));
		REQUIRE(PropertiesAreEqual(Value(LogicalType::LIST(LogicalType::INTEGER)),
		                           Value(LogicalType::LIST(LogicalType::INTEGER))));
	}

	SECTION("the two zeros of a floating point type") {
		REQUIRE(PropertiesAreEqual(Value::DOUBLE(-0.0), Value::DOUBLE(-0.0)));
		REQUIRE(!PropertiesAreEqual(Value::DOUBLE(0.0), Value::DOUBLE(-0.0)));
		REQUIRE(!PropertiesAreEqual(Value::FLOAT(0.0f), Value::FLOAT(-0.0f)));
		REQUIRE(PropertiesAreEqual(Value::DOUBLE(0.5), Value::DOUBLE(0.5)));
		REQUIRE(!PropertiesAreEqual(Value::DOUBLE(0.5), Value::DOUBLE(0.25)));
	}

	SECTION("nested values") {
		auto zero = Value::DOUBLE(0.0);
		auto negative_zero = Value::DOUBLE(-0.0);
		REQUIRE(PropertiesAreEqual(Value::LIST(LogicalType::DOUBLE, {zero, negative_zero}),
		                           Value::LIST(LogicalType::DOUBLE, {zero, negative_zero})));
		REQUIRE(!PropertiesAreEqual(Value::LIST(LogicalType::DOUBLE, {zero, zero}),
		                            Value::LIST(LogicalType::DOUBLE, {zero, negative_zero})));
		REQUIRE(!PropertiesAreEqual(Value::LIST(LogicalType::DOUBLE, {zero}),
		                            Value::LIST(LogicalType::DOUBLE, {zero, zero})));
		REQUIRE(!PropertiesAreEqual(Value::LIST(LogicalType::DOUBLE, {zero, zero}),
		                            Value::LIST(LogicalType::DOUBLE, {zero})));
		REQUIRE(PropertiesAreEqual(Value::ARRAY(LogicalType::DOUBLE, {zero, negative_zero}),
		                           Value::ARRAY(LogicalType::DOUBLE, {zero, negative_zero})));
		REQUIRE(!PropertiesAreEqual(Value::ARRAY(LogicalType::DOUBLE, {zero, zero}),
		                            Value::ARRAY(LogicalType::DOUBLE, {zero, negative_zero})));
		REQUIRE(PropertiesAreEqual(Value::STRUCT({{"a", zero}, {"b", negative_zero}}),
		                           Value::STRUCT({{"a", zero}, {"b", negative_zero}})));
		REQUIRE(!PropertiesAreEqual(Value::STRUCT({{"a", zero}, {"b", zero}}),
		                            Value::STRUCT({{"a", zero}, {"b", negative_zero}})));
	}

	SECTION("a VARIANT holds the type of its value") {
		REQUIRE(PropertiesAreEqual(AsVariant(Value::DOUBLE(0.5)), AsVariant(Value::DOUBLE(0.5))));
		REQUIRE(!PropertiesAreEqual(AsVariant(Value::DOUBLE(0.5)), AsVariant(Value::DECIMAL(int16_t(5), 2, 1))));
		REQUIRE(!PropertiesAreEqual(AsVariant(Value::DOUBLE(0.0)), AsVariant(Value::DOUBLE(-0.0))));
		REQUIRE(!PropertiesAreEqual(AsVariant(Value::INTEGER(1)), AsVariant(Value::BIGINT(1))));
	}

	SECTION("modifiers") {
		REQUIRE(ModifiersAreEqual(Value::INTEGER(1), Value::INTEGER(1)));
		REQUIRE(!ModifiersAreEqual(Value::INTEGER(1), Value::INTEGER(2)));
		REQUIRE(!ModifiersAreEqual(Value::INTEGER(1), Value::BIGINT(1)));
		REQUIRE(ModifiersAreEqual(Value(LogicalType::INTEGER), Value(LogicalType::INTEGER)));
		REQUIRE(!ModifiersAreEqual(Value(LogicalType::INTEGER), Value::INTEGER(1)));
		REQUIRE(!ModifiersAreEqual(Value::DOUBLE(0.0), Value::DOUBLE(-0.0)));
	}
}
