#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/catalog/catalog_entry/window_function_catalog_entry.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/expression_map.hpp"

#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/function_serialization.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

BoundWindowExpression::~BoundWindowExpression() = default;

BoundWindowExpression::BoundWindowExpression(LogicalType return_type, unique_ptr<BoundAggregateFunction> aggregate,
                                             unique_ptr<BoundWindowFunction> window, cow_ptr<FunctionData> bind_info)
    : Expression(window.get() ? window->window_enum : ExpressionType::WINDOW_AGGREGATE, ExpressionClass::BOUND_WINDOW,
                 std::move(return_type)),
      aggregate(std::move(aggregate)), window(std::move(window)), bind_info(std::move(bind_info)), ignore_nulls(false),
      distinct(false) {
}

//! Whether one of the expressions the window holds apart from its children satisfies the predicate: the frame
//! endpoints of a RANGE frame and the cast of its key to the frame type run with the window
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
	    !Expression::Equals(range_order, other.range_order)) {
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
	auto &key = *orders[0].expression;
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
	// the endpoints and the ordering key of the lowered frame are computed from the ordering key, which the window
	// holds once
	auto &key = *order.expression;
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
		if (order.stats) {
			// the statistics are those of the key before the cast, which keeps NULL and nothing else of them
			auto stats = BaseStatistics::CreateUnknown(order.expression->GetReturnType());
			stats.CopyValidity(*order.stats);
			order.stats = stats.ToUnique();
		}
	}
}

//! Whether the expression holds a copy of the key
static bool HoldsKey(const Expression &expr, const Expression &key) {
	if (expr.Equals(key)) {
		return true;
	}
	bool holds = false;
	ExpressionIterator::EnumerateChildren(expr,
	                                      [&](const Expression &child) { holds = holds || HoldsKey(child, key); });
	return holds;
}

optional_idx BoundWindowExpression::LoweredRangeKeyCasts() const {
	D_ASSERT(orders.size() == 1);
	// an endpoint that is not volatile holds no call of a volatile key: it folded to a constant (a NULL offset)
	const auto holds_key = [](WindowBoundary boundary, const unique_ptr<Expression> &endpoint, const Expression &key) {
		return !IsRangeOffset(boundary) || !endpoint->IsVolatile() || HoldsKey(*endpoint, key);
	};
	reference<const Expression> key(*orders[0].expression);
	idx_t casts = 0;
	while (!holds_key(start, start_expr, key) || !holds_key(end, end_expr, key)) {
		if (!BoundCastExpression::IsCast(key)) {
			return optional_idx();
		}
		auto &cast = key.get().Cast<BoundFunctionExpression>();
		if (cast.GetChildren().size() != 1) {
			return optional_idx();
		}
		key = BoundCastExpression::Child(cast);
		casts++;
	}
	return casts;
}

//! Whether the expression is a reference or holds one. The key and the offsets of a window read the columns of its
//! input. A reference is an operand of a RANGE frame expression: the key (0) or the offset (1)
static bool HoldsReference(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
		return true;
	}
	bool holds = false;
	ExpressionIterator::EnumerateChildren(expr,
	                                      [&](const Expression &child) { holds = holds || HoldsReference(child); });
	return holds;
}

//! Whether a frame with a RANGE offset can have these boundaries: those of the RANGE unit, in an order that the
//! parser accepts. A boundary of another unit next to the offset would give the frame that unit, and the window
//! operator would read the offset as a count
static bool IsRangeFrame(WindowBoundary start, WindowBoundary end) {
	switch (start) {
	case WindowBoundary::UNBOUNDED_PRECEDING:
	case WindowBoundary::EXPR_PRECEDING_RANGE:
		break;
	case WindowBoundary::CURRENT_ROW_RANGE:
		// a frame that starts at the current row does not end before it
		if (end == WindowBoundary::EXPR_PRECEDING_RANGE) {
			return false;
		}
		break;
	case WindowBoundary::EXPR_FOLLOWING_RANGE:
		// a frame that starts after the current row does not end at or before it
		if (end == WindowBoundary::EXPR_PRECEDING_RANGE || end == WindowBoundary::CURRENT_ROW_RANGE) {
			return false;
		}
		break;
	default:
		return false;
	}
	switch (end) {
	case WindowBoundary::UNBOUNDED_FOLLOWING:
	case WindowBoundary::CURRENT_ROW_RANGE:
	case WindowBoundary::EXPR_PRECEDING_RANGE:
	case WindowBoundary::EXPR_FOLLOWING_RANGE:
		return true;
	default:
		return false;
	}
}

//! Whether the endpoint a window holds for a RANGE offset is a constant, as it is or under its cast to the frame type:
//! a NULL offset folded it
static bool IsFoldedRangeEndpoint(const Expression &endpoint) {
	if (endpoint.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		return true;
	}
	if (!BoundCastExpression::IsCast(endpoint)) {
		return false;
	}
	auto &operands = endpoint.Cast<BoundFunctionExpression>().GetChildren();
	return operands.size() == 1 && operands[0] && operands[0]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT;
}

//! Binds the frame endpoint of a RANGE offset over references to the ordering key (0) and to the offset (1), as the
//! window holds it next to the offset. A NULL offset folds its endpoint, and such an endpoint is bound over the NULL
//! constant that the window holds for the offset. Returns nullptr if the binder holds no such endpoint
static unique_ptr<Expression> BindRangeEndpoint(ClientContext &context, WindowBoundary boundary,
                                                const BoundOrderByNode &order, const Expression &offset, bool folded) {
	// PRECEDING and FOLLOWING count along the sense of the key: the endpoint before a row is the key minus the offset
	// if the key ascends, and the key plus the offset if it descends
	const bool preceding = boundary == WindowBoundary::EXPR_PRECEDING_RANGE;
	const auto name = (order.type == OrderType::ASCENDING) == preceding ? "-" : "+";
	vector<unique_ptr<Expression>> operands;
	operands.push_back(make_uniq<BoundReferenceExpression>(order.expression->GetReturnType(), idx_t(0)));
	if (folded) {
		if (offset.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		    !offset.Cast<BoundConstantExpression>().GetValue().IsNull()) {
			return nullptr;
		}
		operands.push_back(offset.Copy());
	} else {
		operands.push_back(make_uniq<BoundReferenceExpression>(offset.GetReturnType(), idx_t(1)));
	}
	FunctionBinder function_binder(context);
	ErrorData error;
	auto endpoint = function_binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier(name),
	                                                   std::move(operands), error, true);
	if (!endpoint || !BoundWindowExpression::IsRangeType(endpoint->GetReturnType())) {
		return nullptr;
	}
	if (folded) {
		return endpoint->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT ? std::move(endpoint) : nullptr;
	}
	// the function takes the key first and the offset second, each under the cast to the type it takes it in
	if (endpoint->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
	    endpoint->Cast<BoundFunctionExpression>().GetChildren().size() != 2) {
		return nullptr;
	}
	return endpoint;
}

//! Whether a held RANGE frame expression is the one that was bound: the same calls for the same types and with the
//! same bind data, over the same references and constants. A bound function also carries what its bind callback
//! derived from a constant operand for the optimizer (monotonicity, statistics), which the frame does not depend on
//! and which a function that was read does not have
static bool RangeExpressionEquals(const unique_ptr<Expression> &held, const unique_ptr<Expression> &bound) {
	if (!held || !bound) {
		return !held && !bound;
	}
	if (held->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
	    bound->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return held->Equals(*bound);
	}
	auto &held_call = held->Cast<BoundFunctionExpression>();
	auto &bound_call = bound->Cast<BoundFunctionExpression>();
	auto &held_function = held_call.Function();
	auto &bound_function = bound_call.Function();
	if (held_call.GetReturnType() != bound_call.GetReturnType() ||
	    held_function.GetName() != bound_function.GetName() ||
	    held_function.GetArguments() != bound_function.GetArguments() ||
	    !FunctionData::Equals(held_call.BindInfo().get(), bound_call.BindInfo().get())) {
		return false;
	}
	auto &held_operands = held_call.GetChildren();
	auto &bound_operands = bound_call.GetChildren();
	if (held_operands.size() != bound_operands.size()) {
		return false;
	}
	for (idx_t i = 0; i < held_operands.size(); i++) {
		if (!RangeExpressionEquals(held_operands[i], bound_operands[i])) {
			return false;
		}
	}
	return true;
}

bool BoundWindowExpression::RangeFrameIsValid(ClientContext &context) const {
	const bool start_offset = IsRangeOffset(start);
	const bool end_offset = IsRangeOffset(end);
	if (!start_offset && !end_offset) {
		return !range_start && !range_end && !range_order;
	}
	// a RANGE offset is measured from one ordering key, and the boundary holds the offset or the endpoint
	if (orders.size() != 1 || !orders[0].expression || (start_offset && !start_expr) || (end_offset && !end_expr)) {
		return false;
	}
	// a frame has one unit and runs forward
	if (!IsRangeFrame(start, end)) {
		return false;
	}
	// the window operator looks the endpoints up along the sense of that key
	auto &order = orders[0];
	if (order.type != OrderType::ASCENDING && order.type != OrderType::DESCENDING) {
		return false;
	}
	if (HoldsReference(*order.expression) || (start_offset && HoldsReference(*start_expr)) ||
	    (end_offset && HoldsReference(*end_expr))) {
		return false;
	}
	auto &key_type = order.expression->GetReturnType();
	if (!HasRangeOffsets()) {
		// a lowered frame: the window operator looks the endpoints up among the ordering keys, in one type. Physical
		// planning evaluates a volatile ordering key once and replaces its copy in the endpoints
		return !range_order && IsRangeType(key_type) && (!start_offset || start_expr->GetReturnType() == key_type) &&
		       (!end_offset || end_expr->GetReturnType() == key_type) &&
		       (!order.expression->IsVolatile() || LoweredRangeKeyCasts().IsValid());
	}
	// every offset has its endpoint: a frame is lowered as a whole
	if (start_offset != (range_start != nullptr) || end_offset != (range_end != nullptr)) {
		return false;
	}
	// The window holds what the binder binds for the type of the key, the offsets and the boundaries, so lowering
	// substitutes into expressions of a known shape, and text written from the key and the offsets binds the same
	// frame. The expressions are bound again and compared: nothing else is read from the held ones
	unique_ptr<Expression> bound_start;
	unique_ptr<Expression> bound_end;
	unique_ptr<Expression> bound_order;
	try {
		auto frame_type = key_type;
		const auto bind_endpoint = [&](WindowBoundary boundary, const unique_ptr<Expression> &offset,
		                               const unique_ptr<Expression> &held, unique_ptr<Expression> &endpoint) {
			if (!held) {
				return true;
			}
			endpoint = BindRangeEndpoint(context, boundary, order, *offset, IsFoldedRangeEndpoint(*held));
			if (!endpoint) {
				return false;
			}
			frame_type = LogicalType::MaxLogicalType(context, frame_type, endpoint->GetReturnType());
			return true;
		};
		if (!bind_endpoint(start, start_expr, range_start, bound_start) ||
		    !bind_endpoint(end, end_expr, range_end, bound_end)) {
			return false;
		}
		// the key and the endpoints are cast to one type, which the window is sorted by
		if (bound_start) {
			bound_start = BoundCastExpression::AddCastToType(context, std::move(bound_start), frame_type);
		}
		if (bound_end) {
			bound_end = BoundCastExpression::AddCastToType(context, std::move(bound_end), frame_type);
		}
		if (key_type != frame_type) {
			bound_order = BoundCastExpression::AddCastToType(
			    context, make_uniq<BoundReferenceExpression>(key_type, idx_t(0)), frame_type);
		}
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (error.Type() == ExceptionType::INTERNAL || error.Type() == ExceptionType::FATAL) {
			throw;
		}
		// the operands bind no frame in this session
		return false;
	}
	return RangeExpressionEquals(range_start, bound_start) && RangeExpressionEquals(range_end, bound_end) &&
	       RangeExpressionEquals(range_order, bound_order);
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
	if (!result->RangeFrameIsValid(deserializer.Get<ClientContext &>())) {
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
