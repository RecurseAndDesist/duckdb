#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/catalog/catalog_entry/window_function_catalog_entry.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/expression_map.hpp"

#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/function/function_serialization.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

BoundWindowExpression::BoundWindowExpression(LogicalType return_type, unique_ptr<BoundAggregateFunction> aggregate,
                                             unique_ptr<BoundWindowFunction> window, cow_ptr<FunctionData> bind_info)
    : Expression(window.get() ? window->window_enum : ExpressionType::WINDOW_AGGREGATE, ExpressionClass::BOUND_WINDOW,
                 std::move(return_type)),
      aggregate(std::move(aggregate)), window(std::move(window)), bind_info(std::move(bind_info)), ignore_nulls(false),
      distinct(false) {
}

//! Whether one of the expressions the window holds apart from its children satisfies the predicate: the frame
//! endpoints of a RANGE frame and the cast of its key run with the window
template <class PREDICATE>
static bool AnyRangeExpression(const BoundWindowExpression &window, PREDICATE predicate) {
	for (auto &expr : {&window.RangeStart(), &window.RangeEnd(), &window.RangeOrder()}) {
		if (*expr && predicate(**expr)) {
			return true;
		}
	}
	return false;
}

bool BoundWindowExpression::IsVolatile() const {
	auto stability = aggregate ? aggregate->GetStability() : window->GetStability();
	return stability == FunctionStability::VOLATILE || Expression::IsVolatile() ||
	       AnyRangeExpression(*this, [](const Expression &expr) { return expr.IsVolatile(); });
}

bool BoundWindowExpression::IsConsistent() const {
	return Expression::IsConsistent() &&
	       !AnyRangeExpression(*this, [](const Expression &expr) { return !expr.IsConsistent(); });
}

bool BoundWindowExpression::CanThrow() const {
	auto errors = aggregate ? aggregate->GetErrorMode() : window->GetErrorMode();
	return errors == FunctionErrors::CAN_THROW_RUNTIME_ERROR || Expression::CanThrow() ||
	       AnyRangeExpression(*this, [](const Expression &expr) { return expr.CanThrow(); });
}

string BoundWindowExpression::ToString() const {
	string function_name =
	    aggregate.get() ? aggregate->GetName().GetIdentifierName() : window->GetName().GetIdentifierName();
	return WindowExpression::ToString<BoundWindowExpression, Expression, BoundOrderByNode>(*this, string(),
	                                                                                       function_name);
}

bool BoundWindowExpression::Equals(const BaseExpression &other_p) const {
	if (!Expression::Equals(other_p)) {
		return false;
	}
	auto &other = other_p.Cast<BoundWindowExpression>();

	if (ignore_nulls != other.ignore_nulls) {
		return false;
	}
	if (distinct != other.distinct) {
		return false;
	}
	if (start != other.start || end != other.end) {
		return false;
	}
	if (exclude_clause != other.exclude_clause) {
		return false;
	}

	// If there are aggregates, check they are equal
	if (aggregate.get() != other.aggregate.get()) {
		if (!aggregate || !other.aggregate || *aggregate != *other.aggregate) {
			return false;
		}
	}
	// If there are windows, check they are equal
	if (window.get() != other.window.get()) {
		if (!window || !other.window || *window != *other.window) {
			return false;
		}
	}
	// If there's function data, check if they are equal
	if (bind_info.get() != other.bind_info.get()) {
		if (!bind_info || !other.bind_info || !bind_info->Equals(*other.bind_info)) {
			return false;
		}
	}
	// check if the child expressions are equivalent
	if (!Expression::ListEquals(children, other.children)) {
		return false;
	}
	if (!Expression::ListEquals(partitions, other.partitions)) {
		return false;
	}
	// check if the filter expressions are equivalent
	if (!Expression::Equals(filter_expr, other.filter_expr)) {
		return false;
	}

	// check if the argument orderings are equivalent
	if (arg_orders.size() != other.arg_orders.size()) {
		return false;
	}
	for (idx_t i = 0; i < arg_orders.size(); i++) {
		if (!arg_orders[i].Equals(other.arg_orders[i])) {
			return false;
		}
	}

	// check if the framing expressions are equivalent
	if (!Expression::Equals(start_expr, other.start_expr) || !Expression::Equals(end_expr, other.end_expr)) {
		return false;
	}
	// equal offsets can be bound to different endpoints: a constant offset is fitted to the ordering key
	if (!Expression::Equals(range_start, other.range_start) || !Expression::Equals(range_end, other.range_end) ||
	    !Expression::Equals(range_order, other.range_order) || !Expression::Equals(range_key, other.range_key)) {
		return false;
	}

	return KeysAreCompatible(other);
}

bool BoundWindowExpression::PartitionsAreEquivalent(const BoundWindowExpression &other) const {
	// Partitions are neither order nor duplicate sensitive, so compare them as sets.
	expression_set_t lhs;
	for (const auto &partition : partitions) {
		lhs.insert(*partition);
	}
	expression_set_t rhs;
	for (const auto &partition : other.partitions) {
		rhs.insert(*partition);
	}
	if (lhs.size() != rhs.size()) {
		return false;
	}
	for (const auto &partition : lhs) {
		if (!rhs.count(partition)) {
			return false;
		}
	}
	return true;
}

idx_t BoundWindowExpression::GetSharedOrders(const vector<BoundOrderByNode> &lhs, const vector<BoundOrderByNode> &rhs) {
	const auto overlap = MinValue<idx_t>(lhs.size(), rhs.size());

	idx_t result = 0;
	for (; result < overlap; ++result) {
		if (!lhs.at(result).Equals(rhs.at(result))) {
			return 0;
		}
	}

	return result;
}

idx_t BoundWindowExpression::GetSharedOrders(const BoundWindowExpression &other) const {
	return GetSharedOrders(orders, other.orders);
}

bool BoundWindowExpression::KeysAreCompatible(const BoundWindowExpression &other) const {
	if (!PartitionsAreEquivalent(other)) {
		return false;
	}
	// check if the orderings are equivalent
	if (orders.size() != other.orders.size()) {
		return false;
	}
	for (idx_t i = 0; i < orders.size(); i++) {
		if (!orders[i].Equals(other.orders[i])) {
			return false;
		}
	}
	return true;
}

bool BoundWindowExpression::IsRangeType(const LogicalType &type) {
	switch (type.InternalType()) {
	case PhysicalType::INT8:
	case PhysicalType::INT16:
	case PhysicalType::INT32:
	case PhysicalType::INT64:
	case PhysicalType::UINT8:
	case PhysicalType::UINT16:
	case PhysicalType::UINT32:
	case PhysicalType::UINT64:
	case PhysicalType::INT128:
	case PhysicalType::UINT128:
	case PhysicalType::FLOAT:
	case PhysicalType::DOUBLE:
	case PhysicalType::INTERVAL:
		return true;
	case PhysicalType::VARCHAR:
		// wide decimals are BIGNUM blobs whose byte order is their numeric order
		return type.id() == LogicalTypeId::DECIMAL;
	default:
		return false;
	}
}

//! Replaces the references of a RANGE frame expression: the key (0) and the offset (1), which it holds once
static void BindRangeOperands(unique_ptr<Expression> &expr, const Expression &key, unique_ptr<Expression> &offset) {
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_REF) {
		const bool is_key = expr->Cast<BoundReferenceExpression>().Index() == 0;
		auto &operand = is_key ? key : *offset;
		if (operand.GetReturnType() != expr->GetReturnType()) {
			throw InternalException("RANGE frame operand of type %s was bound as %s",
			                        operand.GetReturnType().ToString(), expr->GetReturnType().ToString());
		}
		expr = is_key ? key.Copy() : std::move(offset);
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<Expression> &child) { BindRangeOperands(child, key, offset); });
}

unique_ptr<Expression> BoundWindowExpression::LoweredOrderKey() const {
	D_ASSERT(orders.size() == 1);
	// what LowerRangeFrame makes the ordering key: the readers of the ordering agree with the window operator
	auto &key = range_key ? *range_key : *orders[0].expression;
	if (!range_order) {
		return key.Copy();
	}
	auto result = range_order->Copy();
	unique_ptr<Expression> no_offset;
	BindRangeOperands(result, key, no_offset);
	return result;
}

void BoundWindowExpression::LowerRangeFrame() {
	if (!HasRangeOffsets()) {
		return;
	}
	D_ASSERT(orders.size() == 1);
	auto &order = orders[0];
	// the endpoints and the ordering key of the lowered frame are computed from one key
	auto &key = range_key ? *range_key : *order.expression;
	if (range_start) {
		BindRangeOperands(range_start, key, start_expr);
		start_expr = std::move(range_start);
	}
	if (range_end) {
		BindRangeOperands(range_end, key, end_expr);
		end_expr = std::move(range_end);
	}
	if (range_order) {
		unique_ptr<Expression> no_offset;
		BindRangeOperands(range_order, key, no_offset);
		order.expression = std::move(range_order);
		if (order.stats && !range_key) {
			// the statistics are those of the key before the cast, which keeps NULL and nothing else of them
			auto stats = BaseStatistics::CreateUnknown(order.expression->GetReturnType());
			stats.CopyValidity(*order.stats);
			order.stats = stats.ToUnique();
		}
	}
	range_key.reset();
}

//! The references a RANGE frame expression holds to the key (0) and to the offset (1)
struct RangeOperandCounts {
	idx_t key = 0;
	idx_t offset = 0;
};

//! Whether a RANGE frame expression holds what LowerRangeFrame replaces and nothing else: functions and constants
//! over references to the key (0) and to the offset (1), each in the type of its operand
static bool RangeExpressionIsValid(const Expression &expr, const LogicalType &key_type,
                                   optional_ptr<const Expression> offset, RangeOperandCounts &counts) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONSTANT:
		return true;
	case ExpressionClass::BOUND_REF: {
		const auto index = expr.Cast<BoundReferenceExpression>().Index();
		if (index == 0) {
			counts.key++;
			return expr.GetReturnType() == key_type;
		}
		counts.offset++;
		return index == 1 && offset && expr.GetReturnType() == offset->GetReturnType();
	}
	case ExpressionClass::BOUND_FUNCTION: {
		bool valid = true;
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
			valid = valid && RangeExpressionIsValid(child, key_type, offset, counts);
		});
		return valid;
	}
	default:
		return false;
	}
}

//! Whether the expression is a NULL constant, under casts or not
static bool IsNullConstant(const Expression &expr) {
	if (BoundCastExpression::IsCast(expr)) {
		return IsNullConstant(BoundCastExpression::Child(expr.Cast<BoundFunctionExpression>()));
	}
	return expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
	       expr.Cast<BoundConstantExpression>().GetValue().IsNull();
}

//! Whether a frame with a RANGE offset can have the boundary at this end: the boundaries of the RANGE unit that the
//! parser accepts there. A boundary of another unit next to the offset would give the frame that unit, and the window
//! operator would read the offset as a count
static bool IsRangeFrameBoundary(WindowBoundary boundary, bool is_start) {
	switch (boundary) {
	case WindowBoundary::UNBOUNDED_PRECEDING:
		return is_start;
	case WindowBoundary::UNBOUNDED_FOLLOWING:
		return !is_start;
	case WindowBoundary::CURRENT_ROW_RANGE:
	case WindowBoundary::EXPR_PRECEDING_RANGE:
	case WindowBoundary::EXPR_FOLLOWING_RANGE:
		return true;
	default:
		return false;
	}
}

//! The expression below its casts
static const Expression &BelowCasts(const Expression &expr) {
	reference<const Expression> result(expr);
	while (BoundCastExpression::IsCast(result.get())) {
		result = BoundCastExpression::Child(result.get().Cast<BoundFunctionExpression>());
	}
	return result.get();
}

//! Whether the expression is the reference to a RANGE operand, the key (0) or the offset (1), under casts or not
static bool IsRangeOperand(const Expression &expr, idx_t operand) {
	auto &operand_reference = BelowCasts(expr);
	return operand_reference.GetExpressionClass() == ExpressionClass::BOUND_REF &&
	       operand_reference.Cast<BoundReferenceExpression>().Index() == operand;
}

//! Whether the expression reads no column that the other expression does not read
static bool ReadsColumnsOf(const Expression &expr, const Expression &other) {
	column_binding_set_t columns;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
	    other, [&](const BoundColumnRefExpression &column) { columns.insert(column.Binding()); });
	bool result = true;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
	    expr, [&](const BoundColumnRefExpression &column) { result = result && columns.count(column.Binding()); });
	return result;
}

bool BoundWindowExpression::RangeFrameIsValid() const {
	const bool start_offset = IsRangeOffset(start);
	const bool end_offset = IsRangeOffset(end);
	if (!start_offset && !end_offset) {
		return !range_start && !range_end && !range_order && !range_key;
	}
	// a RANGE offset is measured from one ordering key, and the boundary holds the offset or the endpoint
	if (orders.size() != 1 || (start_offset && !start_expr) || (end_offset && !end_expr)) {
		return false;
	}
	// a frame has one unit and runs forward: the other boundary is one a RANGE frame has at that end
	if (!IsRangeFrameBoundary(start, true) || !IsRangeFrameBoundary(end, false)) {
		return false;
	}
	// the window operator looks the endpoints up along the sense of that key
	if (orders[0].type != OrderType::ASCENDING && orders[0].type != OrderType::DESCENDING) {
		return false;
	}
	auto &order = *orders[0].expression;
	if (!HasRangeOffsets()) {
		// a lowered frame: the window operator looks the endpoints up among the ordering keys, in one type
		return !range_order && !range_key && IsRangeType(order.GetReturnType()) &&
		       (!start_offset || start_expr->GetReturnType() == order.GetReturnType()) &&
		       (!end_offset || end_expr->GetReturnType() == order.GetReturnType());
	}
	// every offset has its endpoint: a frame is lowered as a whole
	if (start_offset != (range_start != nullptr) || end_offset != (range_end != nullptr)) {
		return false;
	}
	auto &key_type = range_key ? range_key->GetReturnType() : order.GetReturnType();
	auto &frame_type = range_order ? range_order->GetReturnType() : key_type;
	if (!IsRangeType(frame_type)) {
		return false;
	}
	const auto endpoint_is_valid = [&](WindowBoundary boundary, const unique_ptr<Expression> &endpoint,
	                                   const unique_ptr<Expression> &offset) {
		if (!endpoint) {
			return true;
		}
		RangeOperandCounts counts;
		if (endpoint->GetReturnType() != frame_type ||
		    !RangeExpressionIsValid(*endpoint, key_type, offset.get(), counts)) {
			return false;
		}
		if (counts.key == 0 && counts.offset == 0) {
			// the endpoint folded, which only a NULL operand does. The offset has to say so: text written from
			// another offset binds an endpoint that is not NULL
			return IsNullConstant(*endpoint) && IsNullConstant(*offset);
		}
		// an offset from the key. The offset is moved into its one reference (a subquery cannot be copied)
		if (counts.key == 0 || counts.offset != 1) {
			return false;
		}
		// PRECEDING and FOLLOWING count along the sense of the key: the endpoint before a row is the key minus the
		// offset if the key ascends, and the key plus the offset if it descends
		auto &call = BelowCasts(*endpoint);
		if (call.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			return false;
		}
		auto &function = call.Cast<BoundFunctionExpression>();
		const bool preceding = boundary == WindowBoundary::EXPR_PRECEDING_RANGE;
		const auto name = (orders[0].type == OrderType::ASCENDING) == preceding ? "-" : "+";
		if (function.Function().GetName() != name) {
			return false;
		}
		// the key is the first operand and the offset the second: offset minus key is another endpoint
		auto &operands = function.GetChildren();
		return operands.size() == 2 && IsRangeOperand(*operands[0], 0) && IsRangeOperand(*operands[1], 1);
	};
	if (!endpoint_is_valid(start, range_start, start_expr) || !endpoint_is_valid(end, range_end, end_expr)) {
		return false;
	}
	if (!range_order) {
		// no cast: the ordering key is the key
		return !range_key;
	}
	// the ordering key of the lowered frame is the key cast to the frame type
	RangeOperandCounts counts;
	if (!BoundCastExpression::IsCast(*range_order) ||
	    !RangeExpressionIsValid(*range_order, key_type, nullptr, counts)) {
		return false;
	}
	if (BoundCastExpression::Child(range_order->Cast<BoundFunctionExpression>()).GetExpressionClass() !=
	    ExpressionClass::BOUND_REF) {
		return false;
	}
	if (range_key) {
		// that cast is part of the ordering key, which the optimizer rewrites apart from the key: it is still
		// computed from the columns of the key
		return order.GetReturnType() == frame_type && ReadsColumnsOf(order, *range_key);
	}
	// the cast is held back from the ordering key: it has to be one that the readers of the ordering can ignore
	return BoundCastExpression::CastIsOrderPreserving(key_type, frame_type);
}

unique_ptr<Expression> BoundWindowExpression::Copy() const {
	unique_ptr<BoundAggregateFunction> agg_copy;
	if (aggregate) {
		agg_copy = make_uniq<BoundAggregateFunction>(*aggregate);
	}
	unique_ptr<BoundWindowFunction> win_copy;
	if (window) {
		win_copy = make_uniq<BoundWindowFunction>(*window);
	}
	unique_ptr<FunctionData> bind_copy;
	if (bind_info) {
		bind_copy = bind_info->Copy();
	}
	auto new_window =
	    make_uniq<BoundWindowExpression>(return_type, std::move(agg_copy), std::move(win_copy), std::move(bind_copy));
	new_window->CopyProperties(*this);
	for (auto &child : children) {
		new_window->children.push_back(child->Copy());
	}
	for (auto &e : partitions) {
		new_window->partitions.push_back(e->Copy());
	}
	for (auto &ps : partitions_stats) {
		if (ps) {
			new_window->partitions_stats.push_back(ps->ToUnique());
		} else {
			new_window->partitions_stats.push_back(nullptr);
		}
	}
	for (auto &o : orders) {
		new_window->orders.emplace_back(o.type, o.null_order, o.expression->Copy());
	}

	for (auto &o : arg_orders) {
		new_window->arg_orders.emplace_back(o.type, o.null_order, o.expression->Copy());
	}

	new_window->filter_expr = filter_expr ? filter_expr->Copy() : nullptr;

	new_window->start = start;
	new_window->end = end;
	new_window->exclude_clause = exclude_clause;
	new_window->start_expr = start_expr ? start_expr->Copy() : nullptr;
	new_window->end_expr = end_expr ? end_expr->Copy() : nullptr;
	new_window->range_start = range_start ? range_start->Copy() : nullptr;
	new_window->range_end = range_end ? range_end->Copy() : nullptr;
	new_window->range_order = range_order ? range_order->Copy() : nullptr;
	new_window->range_key = range_key ? range_key->Copy() : nullptr;
	new_window->ignore_nulls = ignore_nulls;
	new_window->distinct = distinct;

	for (auto &es : expr_stats) {
		if (es) {
			new_window->expr_stats.push_back(es->ToUnique());
		} else {
			new_window->expr_stats.push_back(nullptr);
		}
	}
	return std::move(new_window);
}

vector<unique_ptr<Expression>> BoundWindowExpression::SerializedChildren(Serializer &serializer) const {
	vector<unique_ptr<Expression>> result;
	idx_t nargs = children.size();
	if (!serializer.ShouldSerialize(StorageVersion::V2_0_0) && window) {
		const auto &function_name = window->GetName();
		if (function_name == "lead" || function_name == "lag") {
			nargs = 1;
		}
	}

	for (idx_t i = 0; i < nargs; ++i) {
		result.emplace_back(children[i]->Copy());
	}

	return result;
}

unique_ptr<Expression> BoundWindowExpression::SerializedOffset(Serializer &serializer) const {
	if (!serializer.ShouldSerialize(StorageVersion::V2_0_0) && children.size() > 1 && window) {
		const auto &function_name = window->GetName();
		if (function_name == "lead" || function_name == "lag") {
			return children[1]->Copy();
		}
	}

	return nullptr;
}

unique_ptr<Expression> BoundWindowExpression::SerializedDefault(Serializer &serializer) const {
	if (!serializer.ShouldSerialize(StorageVersion::V2_0_0) && children.size() > 2 && window) {
		const auto &function_name = window->GetName();
		if (function_name == "lead" || function_name == "lag") {
			return children[2]->Copy();
		}
	}

	return nullptr;
}

void BoundWindowExpression::Serialize(Serializer &serializer) const {
	if (HasRangeOffsets() && !serializer.ShouldSerialize(StorageVersion::V2_1_0)) {
		// readers before v2.1.0 expect the frame endpoints in place of the offsets
		auto lowered = Copy();
		lowered->Cast<BoundWindowExpression>().LowerRangeFrame();
		lowered->Serialize(serializer);
		return;
	}
	Expression::Serialize(serializer);
	serializer.WriteProperty(200, "return_type", return_type);
	serializer.WriteProperty(201, "children", SerializedChildren(serializer));
	if (type == ExpressionType::WINDOW_AGGREGATE) {
		D_ASSERT(aggregate);
		FunctionSerializer::Serialize(serializer, *aggregate, bind_info.get());
	} else if (type == ExpressionType::WINDOW_FUNCTION) {
		//	New window function. Older versions will treat it as an unknown aggregate.
		D_ASSERT(window);
		FunctionSerializer::Serialize(serializer, *window, bind_info.get());
	} // else the expression type is all we need as there is no binding info.
	auto null_expr = unique_ptr<Expression>();
	serializer.WriteProperty(202, "partitions", partitions);
	serializer.WriteProperty(203, "orders", orders);
	serializer.WritePropertyWithDefault(204, "filters", filter_expr, unique_ptr<Expression>());
	serializer.WriteProperty(205, "ignore_nulls", ignore_nulls);
	serializer.WriteProperty(206, "start", start);
	serializer.WriteProperty(207, "end", end);
	serializer.WritePropertyWithDefault(208, "start_expr", start_expr, unique_ptr<Expression>());
	serializer.WritePropertyWithDefault(209, "end_expr", end_expr, unique_ptr<Expression>());
	serializer.WritePropertyWithDefault(210, "offset_expr", SerializedOffset(serializer), unique_ptr<Expression>());
	serializer.WritePropertyWithDefault(211, "default_expr", SerializedDefault(serializer), unique_ptr<Expression>());
	serializer.WriteProperty(212, "exclude_clause", exclude_clause);
	serializer.WriteProperty(213, "distinct", distinct);
	serializer.WriteProperty(214, "arg_orders", arg_orders);
	if (serializer.ShouldSerialize(StorageVersion::V2_1_0)) {
		// older readers do not know these fields, whether they hold a value or not
		serializer.WritePropertyWithDefault(221, "range_start", range_start, unique_ptr<Expression>());
		serializer.WritePropertyWithDefault(222, "range_end", range_end, unique_ptr<Expression>());
		serializer.WritePropertyWithDefault(223, "range_order", range_order, unique_ptr<Expression>());
		serializer.WritePropertyWithDefault(224, "range_key", range_key, unique_ptr<Expression>());
	}
}

//! The RANGE frame records v2.0 wrote next to the lowered frame. They are read and dropped
struct DeletedWindowRangeCast {
	static DeletedWindowRangeCast Deserialize(Deserializer &deserializer) {
		deserializer.ReadDeletedProperty<LogicalType>(100, "source_type");
		deserializer.ReadDeletedProperty<LogicalType>(101, "target_type");
		deserializer.ReadDeletedProperty<bool>(102, "try_cast");
		deserializer.ReadDeletedProperty<bool>(103, "default_cast");
		return DeletedWindowRangeCast();
	}
};

struct DeletedWindowRangeBoundary {
	static unique_ptr<DeletedWindowRangeBoundary> Deserialize(Deserializer &deserializer) {
		deserializer.ReadDeletedProperty<QualifiedName>(100, "function_name");
		deserializer.ReadDeletedProperty<vector<LogicalType>>(101, "arguments");
		deserializer.ReadDeletedProperty<LogicalType>(102, "return_type");
		deserializer.ReadDeletedProperty<LogicalType>(103, "order_type");
		deserializer.ReadDeletedProperty<LogicalType>(104, "offset_type");
		deserializer.ReadDeletedProperty<vector<DeletedWindowRangeCast>>(105, "order_casts");
		deserializer.ReadDeletedProperty<vector<DeletedWindowRangeCast>>(106, "result_casts");
		deserializer.ReadDeletedProperty<WindowBoundary>(107, "boundary");
		deserializer.ReadDeletedProperty<OrderType>(108, "direction");
		return make_uniq<DeletedWindowRangeBoundary>();
	}
};

unique_ptr<Expression> BoundWindowExpression::Deserialize(Deserializer &deserializer) {
	auto expression_type = deserializer.Get<ExpressionType>();
	auto return_type = deserializer.ReadProperty<LogicalType>(200, "return_type");
	auto children = deserializer.ReadProperty<vector<unique_ptr<Expression>>>(201, "children");
	unique_ptr<BoundAggregateFunction> aggregate;
	unique_ptr<BoundWindowFunction> window;
	unique_ptr<FunctionData> bind_info;
	if (expression_type == ExpressionType::WINDOW_AGGREGATE) {
		auto entry = FunctionSerializer::Deserialize<BoundAggregateFunction, AggregateFunctionCatalogEntry>(
		    deserializer, CatalogType::AGGREGATE_FUNCTION_ENTRY, children, return_type);
		aggregate = make_uniq<BoundAggregateFunction>(std::move(entry.first));
		bind_info = std::move(entry.second);
	} else if (expression_type == ExpressionType::WINDOW_FUNCTION) {
		//	New window function
		auto entry = FunctionSerializer::Deserialize<BoundWindowFunction, WindowFunctionCatalogEntry>(
		    deserializer, CatalogType::WINDOW_FUNCTION_ENTRY, children, return_type);
		window = make_uniq<BoundWindowFunction>(std::move(entry.first));
		bind_info = std::move(entry.second);
	}
	auto result =
	    make_uniq<BoundWindowExpression>(return_type, std::move(aggregate), std::move(window), std::move(bind_info));
	unique_ptr<Expression> expr;
	result->children = std::move(children);
	deserializer.ReadProperty(202, "partitions", result->partitions);
	deserializer.ReadProperty(203, "orders", result->orders);
	deserializer.ReadPropertyWithExplicitDefault(204, "filters", result->filter_expr, unique_ptr<Expression>());
	deserializer.ReadProperty(205, "ignore_nulls", result->ignore_nulls);
	deserializer.ReadProperty(206, "start", result->start);
	deserializer.ReadProperty(207, "end", result->end);
	deserializer.ReadPropertyWithExplicitDefault(208, "start_expr", result->start_expr, unique_ptr<Expression>());
	deserializer.ReadPropertyWithExplicitDefault(209, "end_expr", result->end_expr, unique_ptr<Expression>());
	// offset and default are now just children
	deserializer.ReadPropertyWithExplicitDefault(210, "offset_expr", expr, unique_ptr<Expression>());
	if (expr) {
		result->children.emplace_back(std::move(expr));
	}
	deserializer.ReadPropertyWithExplicitDefault(211, "default_expr", expr, unique_ptr<Expression>());
	if (expr) {
		result->children.emplace_back(std::move(expr));
	}
	deserializer.ReadProperty(212, "exclude_clause", result->exclude_clause);
	deserializer.ReadProperty(213, "distinct", result->distinct);
	deserializer.ReadPropertyWithExplicitDefault(214, "arg_orders", result->arg_orders, vector<BoundOrderByNode>());
	deserializer.ReadDeletedProperty<unique_ptr<ParsedExpression>>(215, "sql_range_start");
	deserializer.ReadDeletedProperty<unique_ptr<ParsedExpression>>(216, "sql_range_end");
	deserializer.ReadDeletedProperty<LogicalType>(217, "sql_range_order_type");
	deserializer.ReadDeletedProperty<unique_ptr<DeletedWindowRangeBoundary>>(218, "sql_range_start_boundary");
	deserializer.ReadDeletedProperty<unique_ptr<DeletedWindowRangeBoundary>>(219, "sql_range_end_boundary");
	deserializer.ReadDeletedProperty<vector<DeletedWindowRangeCast>>(220, "sql_range_order_casts");
	deserializer.ReadPropertyWithExplicitDefault(221, "range_start", result->range_start, unique_ptr<Expression>());
	deserializer.ReadPropertyWithExplicitDefault(222, "range_end", result->range_end, unique_ptr<Expression>());
	deserializer.ReadPropertyWithExplicitDefault(223, "range_order", result->range_order, unique_ptr<Expression>());
	deserializer.ReadPropertyWithExplicitDefault(224, "range_key", result->range_key, unique_ptr<Expression>());
	if (!result->RangeFrameIsValid()) {
		throw SerializationException("Window RANGE frame endpoints do not match the frame boundaries");
	}

	//	Builtin window functions didn't used to be serialized, so we need to look them up in the system catalog
	if (!result->aggregate && !result->window) {
		const auto name = WindowExpression::ExpressionTypeToWindow(expression_type);
		vector<LogicalType> arguments;
		arguments.reserve(result->children.size());
		for (auto &child : result->children) {
			arguments.push_back(child->GetReturnType());
		}

		auto &context = deserializer.Get<ClientContext &>();
		auto binder = Binder::CreateBinder(context);
		EntryLookupInfo lookup(CatalogType::SCALAR_FUNCTION_ENTRY, QualifiedName(Identifier(name)));
		auto entry = binder->GetCatalogEntry(Identifier::SystemCatalog(), Identifier::DefaultSchema(), lookup,
		                                     OnEntryNotFound::THROW_EXCEPTION);
		auto &func = entry->Cast<WindowFunctionCatalogEntry>();

		auto best = FunctionBinder::SelectFunction(binder->context, func.functions, arguments);
		if (!best.IsSuccess()) {
			best.GetError().Throw();
		}
		FunctionBinder function_binder(*binder);

		vector<pair<Identifier, unique_ptr<Expression>>> keyword_args;
		auto [bound_func, bind_info] =
		    function_binder.ResolveWindowFunction(best.GetBinding(), result->children, keyword_args);

		result->bind_info = std::move(bind_info);
		result->type = expression_type;
		result->window = make_uniq<BoundWindowFunction>(std::move(bound_func));
	}

	return std::move(result);
}

} // namespace duckdb
