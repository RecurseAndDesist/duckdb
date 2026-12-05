#include "catch.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/function/scalar/variant_utils.hpp"

#include <cmath>
#include <cstring>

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

static Value NaNWithPayload(uint64_t payload) {
	auto bits = uint64_t(0x7ff8000000000000) | payload;
	double result;
	memcpy(&result, &bits, sizeof(double));
	return Value::DOUBLE(result);
}

// No SQL statement builds an extension type with these values. The only properties in the tree are those of an
// AGGREGATE_STATE type: each constant is encoded once, into a VARIANT, from a value an aggregate recorded, and no
// aggregate records a NULL, an INTERVAL, an ARRAY or a NaN. The modifiers of the types in the tree are integers.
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
		// a NULL has a type
		REQUIRE(!PropertiesAreEqual(Value(LogicalType::INTEGER), Value(LogicalType::BIGINT)));
		REQUIRE(!PropertiesAreEqual(Value(LogicalType::DOUBLE), Value(LogicalType::DECIMAL(2, 1))));
		REQUIRE(!PropertiesAreEqual(Value(LogicalType::LIST(LogicalType::INTEGER)),
		                            Value(LogicalType::LIST(LogicalType::BIGINT))));
	}

	SECTION("values that compare equal and are not the same") {
		REQUIRE(PropertiesAreEqual(Value::DOUBLE(-0.0), Value::DOUBLE(-0.0)));
		REQUIRE(!PropertiesAreEqual(Value::DOUBLE(0.0), Value::DOUBLE(-0.0)));
		REQUIRE(!PropertiesAreEqual(Value::FLOAT(0.0f), Value::FLOAT(-0.0f)));
		REQUIRE(PropertiesAreEqual(NaNWithPayload(1), NaNWithPayload(1)));
		REQUIRE(!PropertiesAreEqual(NaNWithPayload(1), NaNWithPayload(2)));
		// one month and thirty days
		REQUIRE(PropertiesAreEqual(Value::INTERVAL(1, 0, 0), Value::INTERVAL(1, 0, 0)));
		REQUIRE(!PropertiesAreEqual(Value::INTERVAL(1, 0, 0), Value::INTERVAL(0, 30, 0)));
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
		REQUIRE(!PropertiesAreEqual(Value::STRUCT({{"a", zero}, {"b", zero}}),
		                            Value::STRUCT({{"a", zero}, {"b", negative_zero}})));
		// the names of the fields are compared as they are written: the two STRUCT types are equal
		REQUIRE(Value::STRUCT({{"a", zero}}).type() == Value::STRUCT({{"A", zero}}).type());
		REQUIRE(PropertiesAreEqual(Value::STRUCT({{"a", zero}}), Value::STRUCT({{"a", zero}})));
		REQUIRE(!PropertiesAreEqual(Value::STRUCT({{"a", zero}}), Value::STRUCT({{"A", zero}})));
		REQUIRE(!PropertiesAreEqual(Value::LIST({Value::STRUCT({{"a", zero}})}),
		                            Value::LIST({Value::STRUCT({{"A", zero}})})));
	}

	SECTION("a VARIANT is the value it holds, under the type it holds it") {
		REQUIRE(!PropertiesAreEqual(AsVariant(Value::DOUBLE(0.0)), AsVariant(Value::DOUBLE(-0.0))));
		REQUIRE(!PropertiesAreEqual(AsVariant(Value::INTEGER(42)), AsVariant(Value::BIGINT(42))));
		// the VARIANT extracted from an object keeps the keys and the values of the object: another encoding of 42
		auto object = AsVariant(Value::STRUCT({{"x", Value::INTEGER(42)}, {"y", Value::INTEGER(7)}}));
		Vector source(object, count_t(1));
		Vector extracted(LogicalType::VARIANT());
		VariantUtils::VariantExtract(source, {VariantPathComponent("x")}, extracted, 1);
		auto encoded = AsVariant(Value::INTEGER(42));
		auto key_count = [](const Value &variant) {
			return ListValue::GetChildren(StructValue::GetChildren(variant)[0]).size();
		};
		REQUIRE(key_count(extracted.GetValue(0)) == 2);
		REQUIRE(key_count(encoded) == 0);
		REQUIRE(PropertiesAreEqual(extracted.GetValue(0), encoded));
		REQUIRE(!PropertiesAreEqual(extracted.GetValue(0), AsVariant(Value::INTEGER(7))));
		// the keys of an object as they are written
		REQUIRE(PropertiesAreEqual(AsVariant(Value::STRUCT({{"a", Value::INTEGER(1)}})),
		                           AsVariant(Value::STRUCT({{"a", Value::INTEGER(1)}}))));
		REQUIRE(!PropertiesAreEqual(AsVariant(Value::STRUCT({{"a", Value::INTEGER(1)}})),
		                            AsVariant(Value::STRUCT({{"A", Value::INTEGER(1)}}))));
	}

	SECTION("a TYPE is the type it holds, as it is written") {
		REQUIRE(PropertiesAreEqual(Value::TYPE(LogicalType::INTEGER), Value::TYPE(LogicalType::INTEGER)));
		REQUIRE(!PropertiesAreEqual(Value::TYPE(LogicalType::INTEGER), Value::TYPE(LogicalType::BIGINT)));
		REQUIRE(!PropertiesAreEqual(Value::TYPE(LogicalType::LIST(LogicalType::INTEGER)),
		                            Value::TYPE(LogicalType::LIST(LogicalType::BIGINT))));
		// two types that compare equal and that a function bound with one of them tells apart
		auto nocase = LogicalType::VARCHAR_COLLATION("nocase");
		auto noaccent = LogicalType::VARCHAR_COLLATION("noaccent");
		REQUIRE(nocase == noaccent);
		REQUIRE(PropertiesAreEqual(Value::TYPE(nocase), Value::TYPE(nocase)));
		REQUIRE(!PropertiesAreEqual(Value::TYPE(nocase), Value::TYPE(noaccent)));
		REQUIRE(!PropertiesAreEqual(Value::TYPE(nocase), Value::TYPE(LogicalType::VARCHAR)));
		REQUIRE(!PropertiesAreEqual(Value::TYPE(LogicalType::LIST(nocase)), Value::TYPE(LogicalType::LIST(noaccent))));
		auto lower = LogicalType::STRUCT({{"a", LogicalType::INTEGER}});
		auto upper = LogicalType::STRUCT({{"A", LogicalType::INTEGER}});
		REQUIRE(lower == upper);
		REQUIRE(!PropertiesAreEqual(Value::TYPE(lower), Value::TYPE(upper)));
		// an extension type inside it, by its own properties
		auto holder = [](Value property) {
			auto info = make_uniq<ExtensionTypeInfo>();
			info->properties.emplace("property", std::move(property));
			return Value::TYPE(
			    LogicalType(LogicalType::INTEGER).WithAlias("HOLDER").WithExtensionInfo(std::move(info)));
		};
		REQUIRE(PropertiesAreEqual(holder(Value::DOUBLE(0.5)), holder(Value::DOUBLE(0.5))));
		REQUIRE(!PropertiesAreEqual(holder(Value::DOUBLE(0.5)), holder(Value::DECIMAL(int16_t(5), 2, 1))));
		REQUIRE(!PropertiesAreEqual(holder(Value::DOUBLE(0.0)), holder(Value::DOUBLE(-0.0))));
		REQUIRE(!PropertiesAreEqual(holder(Value::TYPE(nocase)), holder(Value::TYPE(noaccent))));
	}

	SECTION("modifiers") {
		REQUIRE(ModifiersAreEqual(Value::INTEGER(1), Value::INTEGER(1)));
		REQUIRE(!ModifiersAreEqual(Value::INTEGER(1), Value::INTEGER(2)));
		REQUIRE(!ModifiersAreEqual(Value::INTEGER(1), Value::BIGINT(1)));
		REQUIRE(ModifiersAreEqual(Value(LogicalType::INTEGER), Value(LogicalType::INTEGER)));
		REQUIRE(!ModifiersAreEqual(Value(LogicalType::INTEGER), Value::INTEGER(1)));
		REQUIRE(!ModifiersAreEqual(Value::DOUBLE(0.0), Value::DOUBLE(-0.0)));
	}

	SECTION("what is compared is unchanged: only what both sides have") {
		ExtensionTypeInfo one;
		one.properties.emplace("property", Value::INTEGER(1));
		one.modifiers.emplace_back(Value::INTEGER(1));
		// a property or a modifier that only one side has, and a side without extension info
		ExtensionTypeInfo more;
		more.properties.emplace("property", Value::INTEGER(1));
		more.properties.emplace("other", Value::INTEGER(2));
		more.modifiers.emplace_back(Value::INTEGER(1));
		more.modifiers.emplace_back(Value::INTEGER(2));
		REQUIRE(ExtensionTypeInfo::Equals(&one, &more));
		REQUIRE(ExtensionTypeInfo::Equals(&more, &one));
		REQUIRE(ExtensionTypeInfo::Equals(&one, nullptr));
		REQUIRE(ExtensionTypeInfo::Equals(nullptr, &one));
		ExtensionTypeInfo other;
		other.properties.emplace("other", Value::INTEGER(3));
		REQUIRE(ExtensionTypeInfo::Equals(&one, &other));
		REQUIRE(!ExtensionTypeInfo::Equals(&more, &other));
	}
}
