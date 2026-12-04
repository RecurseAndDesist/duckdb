//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_window_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"

namespace duckdb {

class BoundAggregateFunction;
class BoundWindowFunction;

class BoundWindowExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_WINDOW;

public:
	BoundWindowExpression(LogicalType return_type, unique_ptr<BoundAggregateFunction> aggregate,
	                      unique_ptr<BoundWindowFunction> window, cow_ptr<FunctionData> bind_info);

public:
	const unique_ptr<BoundAggregateFunction> &AggregateFunction() const {
		return aggregate;
	}
	unique_ptr<BoundAggregateFunction> &AggregateFunctionMutable() {
		return aggregate;
	}
	const unique_ptr<BoundWindowFunction> &WindowFunction() const {
		return window;
	}
	unique_ptr<BoundWindowFunction> &WindowFunctionMutable() {
		return window;
	}
	const cow_ptr<FunctionData> &BindInfo() const {
		return bind_info;
	}
	cow_ptr<FunctionData> &BindInfoMutable() {
		return bind_info;
	}
	const vector<unique_ptr<Expression>> &GetChildren() const {
		return children;
	}
	vector<unique_ptr<Expression>> &GetChildrenMutable() {
		return children;
	}
	const vector<unique_ptr<Expression>> &Partitions() const {
		return partitions;
	}
	vector<unique_ptr<Expression>> &PartitionsMutable() {
		return partitions;
	}
	const vector<BoundOrderByNode> &OrderBy() const {
		return orders;
	}
	vector<BoundOrderByNode> &OrderByMutable() {
		return orders;
	}
	const unique_ptr<Expression> &Filter() const {
		return filter_expr;
	}
	unique_ptr<Expression> &FilterMutable() {
		return filter_expr;
	}
	bool IgnoreNulls() const {
		return ignore_nulls;
	}
	bool &IgnoreNullsMutable() {
		return ignore_nulls;
	}
	bool Distinct() const {
		return distinct;
	}
	bool &DistinctMutable() {
		return distinct;
	}
	WindowBoundary WindowStart() const {
		return start;
	}
	WindowBoundary &WindowStartMutable() {
		return start;
	}
	WindowBoundary WindowEnd() const {
		return end;
	}
	WindowBoundary &WindowEndMutable() {
		return end;
	}
	WindowExcludeMode WindowExclude() const {
		return exclude_clause;
	}
	WindowExcludeMode &WindowExcludeMutable() {
		return exclude_clause;
	}
	const unique_ptr<Expression> &StartExpr() const {
		return start_expr;
	}
	unique_ptr<Expression> &StartExprMutable() {
		return start_expr;
	}
	const unique_ptr<Expression> &EndExpr() const {
		return end_expr;
	}
	unique_ptr<Expression> &EndExprMutable() {
		return end_expr;
	}
	//! Whether the boundary is the offset of a RANGE frame (<offset> PRECEDING or FOLLOWING)
	static bool IsRangeOffset(WindowBoundary boundary) {
		return boundary == WindowBoundary::EXPR_PRECEDING_RANGE || boundary == WindowBoundary::EXPR_FOLLOWING_RANGE;
	}
	//! Whether the window operator can look the endpoints of a RANGE frame up among ordering keys of this type
	static bool IsRangeType(const LogicalType &type);
	const unique_ptr<Expression> &RangeOrder() const {
		return range_order;
	}
	unique_ptr<Expression> &RangeOrderMutable() {
		return range_order;
	}
	const unique_ptr<Expression> &RangeStart() const {
		return range_start;
	}
	unique_ptr<Expression> &RangeStartMutable() {
		return range_start;
	}
	const unique_ptr<Expression> &RangeEnd() const {
		return range_end;
	}
	unique_ptr<Expression> &RangeEndMutable() {
		return range_end;
	}
	const unique_ptr<Expression> &RangeKey() const {
		return range_key;
	}
	unique_ptr<Expression> &RangeKeyMutable() {
		return range_key;
	}
	//! Whether the boundaries of a RANGE frame hold its offsets, and not yet the frame endpoints
	bool HasRangeOffsets() const {
		return range_start || range_end;
	}
	//! Whether the window holds the cast of its RANGE key to the frame type back from the ordering key
	bool HoldsBackRangeCast() const {
		return range_order && !range_key;
	}
	//! The ordering key of the lowered frame, which is what the window operator sorts by: the cast of the key to the
	//! frame type where the window holds that cast back, and the ordering key otherwise. A rule whose decision
	//! changes how many rows the window reads, and with that how often its boundaries are computed, takes this key,
	//! so that the decision does not depend on where the window holds the cast
	unique_ptr<Expression> LoweredOrderKey() const;
	//! Replaces the offsets of a RANGE frame by the frame endpoints, and casts the ordering key to their type
	void LowerRangeFrame();
	//! Whether the RANGE frame is one LowerRangeFrame can lower and the window operator can run. The binder builds
	//! no other, so this is a check of a window that was read
	bool RangeFrameIsValid() const;
	const vector<BoundOrderByNode> &ArgOrders() const {
		return arg_orders;
	}
	vector<BoundOrderByNode> &ArgOrdersMutable() {
		return arg_orders;
	}
	const vector<unique_ptr<BaseStatistics>> &PartitionsStats() const {
		return partitions_stats;
	}
	vector<unique_ptr<BaseStatistics>> &PartitionsStatsMutable() {
		return partitions_stats;
	}
	const vector<unique_ptr<BaseStatistics>> &ExprStats() const {
		return expr_stats;
	}
	vector<unique_ptr<BaseStatistics>> &ExprStatsMutable() {
		return expr_stats;
	}

	bool IsWindow() const override {
		return true;
	}
	bool IsFoldable() const override {
		return false;
	}
	bool IsVolatile() const override;
	bool IsConsistent() const override;
	bool CanThrow() const override;

	string ToString() const override;

	//! The number of ordering clauses the functions share
	static idx_t GetSharedOrders(const vector<BoundOrderByNode> &lhs, const vector<BoundOrderByNode> &rhs);
	idx_t GetSharedOrders(const BoundWindowExpression &other) const;

	bool PartitionsAreEquivalent(const BoundWindowExpression &other) const;
	bool KeysAreCompatible(const BoundWindowExpression &other) const;
	bool Equals(const BaseExpression &other) const override;

	unique_ptr<Expression> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static unique_ptr<Expression> Deserialize(Deserializer &deserializer);

private:
	//! Remove LEAD/LAG offset/default
	vector<unique_ptr<Expression>> SerializedChildren(Serializer &serializer) const;
	unique_ptr<Expression> SerializedOffset(Serializer &serializer) const;
	unique_ptr<Expression> SerializedDefault(Serializer &serializer) const;

private:
	//! The bound aggregate function
	unique_ptr<BoundAggregateFunction> aggregate;
	//! The bound window function
	unique_ptr<BoundWindowFunction> window;
	//! The bound function info
	cow_ptr<FunctionData> bind_info;
	//! The child expressions of the main window function
	vector<unique_ptr<Expression>> children;
	//! The set of expressions to partition by
	vector<unique_ptr<Expression>> partitions;
	//! Statistics belonging to the partitions expressions
	vector<unique_ptr<BaseStatistics>> partitions_stats;
	//! The set of ordering clauses
	vector<BoundOrderByNode> orders;
	//! Expression representing a filter, only used for aggregates
	unique_ptr<Expression> filter_expr;
	//! True to ignore NULL values
	bool ignore_nulls;
	//! Whether or not the aggregate function is distinct, only used for aggregates
	bool distinct;
	//! The window boundaries
	WindowBoundary start = WindowBoundary::INVALID;
	WindowBoundary end = WindowBoundary::INVALID;
	//! The EXCLUDE clause
	WindowExcludeMode exclude_clause = WindowExcludeMode::NO_OTHER;

	//! The frame boundaries. The boundary of a RANGE offset is the offset until the frame is lowered
	unique_ptr<Expression> start_expr;
	unique_ptr<Expression> end_expr;

	//! The frame endpoints of the RANGE offsets, key -/+ offset, as the binder bound them. They are bound over
	//! references to the key (0) and to the offset (1), and are cast to one type: the frame type. The key is the
	//! ordering key, or range_key if the window holds one
	unique_ptr<Expression> range_start;
	unique_ptr<Expression> range_end;
	//! The cast of the key (0) to the frame type, if it has another type: the ordering key of the lowered frame
	unique_ptr<Expression> range_order;
	//! The key before its cast to the frame type, a child of the window. The cast is held back from the ordering key
	//! (which is then the key, and this is empty) only if it keeps the order and the peers of the keys and cannot
	//! fail, so that every reader of the ordering sees the keys ordered as the window operator sorts them and no
	//! rule that drops the window drops an error with it. Any other cast is part of the ordering key, and the window
	//! holds the key before it here: the functions of the endpoints were selected for that key
	unique_ptr<Expression> range_key;

	//! The set of argument ordering clauses
	//! These are distinct from the frame ordering clauses e.g., the "x" in
	//! FIRST_VALUE(a ORDER BY x) OVER (PARTITION BY p ORDER BY s)
	vector<BoundOrderByNode> arg_orders;

	//! Statistics belonging to the other expressions (start, end, offset, default)
	vector<unique_ptr<BaseStatistics>> expr_stats;
};

} // namespace duckdb
