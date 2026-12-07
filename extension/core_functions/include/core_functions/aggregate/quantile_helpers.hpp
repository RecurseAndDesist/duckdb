//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/core_functions/aggregate/quantile_helpers.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/enums/quantile_enum.hpp"
#include "core_functions/aggregate/holistic_functions.hpp"

namespace duckdb {

//	Avoid using naked Values in inner loops...
struct QuantileValue {
	explicit QuantileValue(const Value &v) : val(v), dbl(v.GetValue<double>()) {
		const auto &type = val.type();
		switch (type.id()) {
		case LogicalTypeId::DECIMAL: {
			if (type.InternalType() == PhysicalType::VARCHAR) {
				// a wide decimal quantile has no HUGEINT representation, it is interpolated as DOUBLE
				val = Value::DOUBLE(dbl);
				break;
			}
			integral = IntegralValue::Get(v);
			scaling = Hugeint::POWERS_OF_TEN[DecimalType::GetScale(type)];
			break;
		}
		default:
			break;
		}
	}

	Value val;

	//	DOUBLE
	double dbl;

	//	DECIMAL
	hugeint_t integral;
	hugeint_t scaling;

	//! The rank arithmetic of a discrete quantile multiplies the row count by 10^scale of a DECIMAL fraction with an
	//! overflow check. Up to this scale no row count reaches the overflow, which takes 10^(38 - scale) rows.
	static constexpr uint8_t MAX_INFALLIBLE_SCALE = 18;

	//! True only if both fractions give the same result, or raise the same error, for every input. The rule is
	//! sufficient, not exact: two fractions that compare unequal can still agree (0.0 and 0.0::DOUBLE do)
	inline bool Equals(const QuantileValue &other, const bool continuous) const {
		if (!continuous) {
			//	A discrete quantile selects its element with integer arithmetic for a DECIMAL fraction and with
			//	floating point arithmetic for a DOUBLE fraction, so one value in the two types can select two
			//	elements. Two DECIMAL fractions of one value select the same element, whatever their width and
			//	scale, but where the arithmetic can overflow, the row count at which it does follows from the scale.
			const auto &type = val.type();
			const auto &other_type = other.val.type();
			if (type.id() != other_type.id()) {
				return false;
			}
			if (type.id() == LogicalTypeId::DECIMAL) {
				const auto scale = DecimalType::GetScale(type);
				const auto other_scale = DecimalType::GetScale(other_type);
				if (scale != other_scale && (scale > MAX_INFALLIBLE_SCALE || other_scale > MAX_INFALLIBLE_SCALE)) {
					return false;
				}
			}
		}
		//	A continuous quantile computes its rank from the DOUBLE of the fraction, whatever its type.
		//	Values of two types compare after a cast to a common type.
		return val == other.val;
	}
};

struct QuantileBindData : public FunctionData {
	QuantileBindData();
	explicit QuantileBindData(const Value &quantile_p);
	explicit QuantileBindData(const vector<Value> &quantiles_p);
	QuantileBindData(const QuantileBindData &other);

	unique_ptr<FunctionData> Copy() const override;
	bool Equals(const FunctionData &other_p) const override;

	static void Serialize(Serializer &serializer, const optional_ptr<const FunctionData> bind_data_p,
	                      const BoundAggregateFunction &function);

	static unique_ptr<FunctionData> Deserialize(Deserializer &deserializer, BoundAggregateFunction &function);

	vector<QuantileValue> quantiles;
	vector<idx_t> order;
	bool desc;
	//! Set by quantile_cont, whose fractions compare by value alone. Every other function leaves it unset and
	//! compares as a discrete quantile: median and mad interpolate as well, but bind one fixed fraction
	bool continuous = false;
};

} // namespace duckdb
