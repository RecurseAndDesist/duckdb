#include "duckdb/planner/sql_export/bound_expression_sql_exporter_internal.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/sql_export_helpers.hpp"
#include "duckdb/function/window_function.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"

namespace duckdb {

static bool IsOrderDependentBoundary(WindowBoundary boundary) {
	switch (boundary) {
	case WindowBoundary::EXPR_PRECEDING_RANGE:
	case WindowBoundary::EXPR_FOLLOWING_RANGE:
	case WindowBoundary::CURRENT_ROW_GROUPS:
	case WindowBoundary::EXPR_PRECEDING_GROUPS:
	case WindowBoundary::EXPR_FOLLOWING_GROUPS:
		return true;
	default:
		return false;
	}
}

//! Whether a boundary holds the frame endpoint of a RANGE offset in place of the offset: the frame was lowered for
//! execution or for a reader before v2.1.0, or it was lowered over a literal or a NULL ordering key. The SQL offset
//! cannot be read back from the endpoint
static bool IsLoweredRangeOffset(WindowBoundary boundary, const unique_ptr<Expression> &endpoint) {
	return BoundWindowExpression::IsRangeOffset(boundary) && !endpoint;
}

//! Whether the expression is a NULL constant, as it is or under casts: the ordering key that the binder or the
//! expression rewriter lowered a RANGE frame over, under its cast to the frame type, and the endpoint that a NULL
//! operand folded
static bool IsNullConstant(const Expression &expr) {
	reference<const Expression> constant(expr);
	while (BoundCastExpression::IsCast(constant.get())) {
		constant = BoundCastExpression::Child(constant.get().Cast<BoundFunctionExpression>());
	}
	return constant.get().GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
	       constant.get().Cast<BoundConstantExpression>().GetValue().IsNull();
}

//! The offset that a boundary of a lowered RANGE frame over a NULL key is written as, if there is one: a NULL endpoint
//! is what a NULL offset binds to. Every row is a peer of every other row over a NULL key, so the frame does not
//! depend on the type the offset gives it. The offset is written in a type that the ordering key of the lowered
//! frame, which has the type of the endpoint, takes an offset in under every setting. The frame types are those the
//! binder gives a frame: a key of another TIMESTAMP unit is in a TIMESTAMP frame under an INTERVAL offset
static unique_ptr<Expression> LoweredRangeOffset(const unique_ptr<Expression> &boundary) {
	if (!boundary || !IsNullConstant(*boundary)) {
		return nullptr;
	}
	auto &frame_type = boundary->GetReturnType();
	switch (frame_type.id()) {
	case LogicalTypeId::DATE:
		return make_uniq<BoundConstantExpression>(Value(LogicalType::INTEGER));
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
	case LogicalTypeId::INTERVAL:
		return make_uniq<BoundConstantExpression>(Value(LogicalType::INTERVAL));
	case LogicalTypeId::DECIMAL:
		// the difference of two DECIMALs is one digit wider than they are, and whether a session has that digit is
		// a setting (max_decimal_width) of the session that binds the text. A DOUBLE offset binds over a DECIMAL
		// key of every width. Over a key that is not NULL it would merge keys that the DECIMAL frame tells apart
		return make_uniq<BoundConstantExpression>(Value(LogicalType::DOUBLE));
	default:
		if (!frame_type.IsNumeric()) {
			return nullptr;
		}
		return make_uniq<BoundConstantExpression>(Value(frame_type));
	}
}

//! Whether the key of a RANGE frame is a column, as it is or under the function the binder puts on such a key: a TIME
//! is added to the epoch, and an INTERVAL is normalized as any ordering key of that type is. Such a function is NULL
//! for the rows whose column is NULL and for no other row, and it is a constant where the column is one, so the frame
//! evaluates its offsets for the rows it evaluates them for over the column itself. The text holds the normalized
//! INTERVAL, which is normalized once more when it is bound
static bool IsRangeKeyColumn(const Expression &key) {
	if (key.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		return true;
	}
	if (key.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &function = key.Cast<BoundFunctionExpression>();
	auto &operands = function.GetChildren();
	auto &name = function.Function().GetName();
	if (name == "normalized_interval") {
		return operands.size() == 1 && IsRangeKeyColumn(*operands[0]);
	}
	if (name != "+" || operands.size() != 2 || operands[0]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
	    operands[0]->Cast<BoundConstantExpression>().GetValue().IsNull()) {
		return false;
	}
	const auto time_type = operands[1]->GetReturnType().id();
	return operands[1]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
	       (time_type == LogicalTypeId::TIME || time_type == LogicalTypeId::TIME_TZ);
}

//! Whether the key of a RANGE frame is the same expression in the exported text as in the plan, whatever the text is
//! bound and optimized to: a column, which the window operator reads in both, or a constant. The frame of a NULL
//! constant is lowered when the text is bound
static bool IsStableRangeKey(const Expression &key) {
	if (key.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		return !key.Cast<BoundConstantExpression>().GetValue().IsNull();
	}
	return IsRangeKeyColumn(key);
}

//! Whether it can be observed that the offset of a RANGE frame is evaluated: the offset has an effect or can raise an
//! error (IsFoldable excludes a volatile function), or it reads a column or a subquery, whose producer the optimizer
//! removes with its last reader. The frame evaluates the offset under the cast to the type its endpoint function
//! takes it in. The endpoint holds that cast, as its second operand, and the cast can raise where the offset cannot
static bool IsObservedRangeOffset(WindowBoundary boundary, const unique_ptr<Expression> &offset,
                                  const unique_ptr<Expression> &endpoint) {
	if (!BoundWindowExpression::IsRangeOffset(boundary)) {
		return false;
	}
	if (!offset->IsFoldable() || offset->CanThrow()) {
		return true;
	}
	reference<const Expression> call(*endpoint);
	if (BoundCastExpression::IsCast(call.get())) {
		call = BoundCastExpression::Child(call.get().Cast<BoundFunctionExpression>());
	}
	if (call.get().GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		// a NULL offset has folded its endpoint
		return false;
	}
	auto &operands = call.get().Cast<BoundFunctionExpression>().GetChildren();
	return operands.size() == 2 && operands[1]->CanThrow();
}

BoundExpressionSQLExportResult BoundExpressionSQLExportState::ExportWindow(const BoundWindowExpression &expression,
                                                                           const LogicalPlanVerificationPath &path) {
	if (expression.AggregateFunction()) {
		return BoundExpressionSQLExportState::PreserveCollation(
		    expression.GetReturnType(), ExportWindowFunction(expression, *expression.AggregateFunction(), path), path);
	}
	D_ASSERT(expression.WindowFunction());
	return BoundExpressionSQLExportState::PreserveCollation(
	    expression.GetReturnType(), ExportWindowFunction(expression, *expression.WindowFunction(), path), path);
}

template <class FUNCTION>
BoundExpressionSQLExportResult
BoundExpressionSQLExportState::ExportWindowFunction(const BoundWindowExpression &expression, const FUNCTION &function,
                                                    const LogicalPlanVerificationPath &path) {
	auto &definition = function.GetDefinition();
	D_ASSERT(definition);
	auto identity = BoundExpressionSQLExportState::DefinitionFunctionIdentity(
	    *definition, function.GetLogicalArguments(), function.GetLogicalReturnType());
	if (!identity.IsValid()) {
		identity.arguments.clear();
		for (auto &child : expression.GetChildren()) {
			identity.arguments.push_back(child->GetReturnType());
		}
		identity.return_type = expression.GetReturnType();
		if (!identity.IsValid()) {
			return BoundExpressionSQLExportResult::Failure({BoundExpressionSQLExportState::InternalExpressionInvariant(
			    path, expression, "Bound window function identity is incomplete")});
		}
		//	Without a complete logical signature the function cannot be rebound from SQL
		return BoundExpressionSQLExportResult::Failure({BoundExpressionSQLExportState::UnsupportedFunction(
		    path, std::move(identity), "The window function does not have a complete logical signature")});
	}
	if (expression.GetChildren().size() != function.GetLogicalArguments().size()) {
		return BoundExpressionSQLExportResult::Failure({BoundExpressionSQLExportState::UnsupportedFunction(
		    path, std::move(identity), "The window function does not retain every SQL argument")});
	}
	auto name = BoundExpressionSQLExportState::RebindableFunctionName(*definition);
	if (!name || !SQLExportHelpers::IsSQLValueType(expression.GetReturnType()) ||
	    definition->GetProperties().GetCaptureArgumentAliases()) {
		return BoundExpressionSQLExportResult::Failure({BoundExpressionSQLExportState::UnsupportedFunction(
		    path, std::move(identity), "The window function no longer represents its logical SQL signature")});
	}
	// a lowered frame is written if its key is the NULL it was lowered over and each of its endpoints stands for an
	// offset
	const bool start_is_lowered = IsLoweredRangeOffset(expression.WindowStart(), expression.RangeStart());
	const bool end_is_lowered = IsLoweredRangeOffset(expression.WindowEnd(), expression.RangeEnd());
	unique_ptr<Expression> lowered_start;
	unique_ptr<Expression> lowered_end;
	if (start_is_lowered || end_is_lowered) {
		// a lowered frame over another key is a plan that was written for a reader before v2.1.0, or the frame of a
		// literal key
		if (!expression.HasRangeOffsets() && IsNullConstant(*expression.OrderBy()[0].expression)) {
			lowered_start = start_is_lowered ? LoweredRangeOffset(expression.StartExpr()) : nullptr;
			lowered_end = end_is_lowered ? LoweredRangeOffset(expression.EndExpr()) : nullptr;
		}
		if ((start_is_lowered && !lowered_start) || (end_is_lowered && !lowered_end)) {
			return BoundExpressionSQLExportResult::Failure({BoundExpressionSQLExportState::UnsupportedFeature(
			    path, "window_range_offset",
			    "The RANGE endpoint does not retain its SQL offset and ordering operand")});
		}
	}
	if (expression.HasRangeOffsets()) {
		// The frame evaluates an offset for the rows whose key is not a constant NULL: the endpoint is the key minus or
		// plus the offset, and a NULL key that is a constant skips the offset. The text is bound and optimized again,
		// where an expression of the plan can fold to such a constant (a condition that statistics propagation
		// decided after the rules ran), or stop being one (a key that the text computes below the window). The rows
		// of the frame are the same either way, the evaluation of the offsets is not. The frame of a key that stays
		// what it is is written with any offset, and the frame of another key only with offsets whose evaluation
		// cannot be observed
		auto &key = *expression.OrderBy()[0].expression;
		if (!IsStableRangeKey(key) &&
		    (IsObservedRangeOffset(expression.WindowStart(), expression.StartExpr(), expression.RangeStart()) ||
		     IsObservedRangeOffset(expression.WindowEnd(), expression.EndExpr(), expression.RangeEnd()))) {
			return BoundExpressionSQLExportResult::Failure({BoundExpressionSQLExportState::UnsupportedFeature(
			    path, "window_range_offset",
			    "The RANGE frame has a computed ordering key and an offset whose evaluation can be observed: it is "
			    "not a constant expression, or it can raise an error, by itself or in its cast to the frame. The "
			    "exported text can evaluate the offset for other rows")});
		}
	}

	vector<ChildExpression> source_children;
	for (auto &partition : expression.Partitions()) {
		source_children.emplace_back(partition.get());
	}
	for (auto &order : expression.OrderBy()) {
		source_children.emplace_back(order.expression.get());
	}
	for (idx_t i = 0; i < expression.GetChildren().size(); i++) {
		source_children.emplace_back(expression.GetChildren()[i].get());
	}
	if (expression.Filter()) {
		source_children.emplace_back(expression.Filter().get(), LogicalType::BOOLEAN);
	}
	if (expression.StartExpr()) {
		source_children.emplace_back(lowered_start ? lowered_start.get() : expression.StartExpr().get());
	}
	if (expression.EndExpr()) {
		source_children.emplace_back(lowered_end ? lowered_end.get() : expression.EndExpr().get());
	}
	for (auto &order : expression.ArgOrders()) {
		source_children.emplace_back(order.expression.get());
	}
	vector<unique_ptr<ParsedExpression>> children;
	vector<LogicalPlanVerificationIssue> issues;
	ExportChildren(source_children, path, children, issues);
	if (!issues.empty()) {
		return BoundExpressionSQLExportResult::Failure(std::move(issues));
	}
	auto window = make_uniq<WindowExpression>(name->Catalog().GetIdentifierName(), name->Schema().GetIdentifierName(),
	                                          name->Name().GetIdentifierName());
	window->SetQualifiedName(*name);
	idx_t ordinal = 0;
	for (idx_t i = 0; i < expression.Partitions().size(); i++) {
		window->PartitionsMutable().push_back(std::move(children[ordinal++]));
	}
	// Some functions read the ORDER BY values (the argument ordering if there is one, else the window ordering)
	auto &window_function = expression.WindowFunction();
	bool requires_ordering = window_function && window_function->GetDefinition()->RequiresOrdering();
	// RANGE offsets and GROUPS frames are defined in terms of the ORDER BY
	bool needs_order =
	    IsOrderDependentBoundary(expression.WindowStart()) || IsOrderDependentBoundary(expression.WindowEnd());
	if (requires_ordering && expression.ArgOrders().empty()) {
		needs_order = true;
	}
	for (auto &order : expression.OrderBy()) {
		auto &child = children[ordinal++];
		if (!needs_order && SQLExportHelpers::IsConstantOrderKey(*order.expression, *child)) {
			continue;
		}
		window->OrderByMutable().emplace_back(
		    order.type, order.null_order,
		    SQLExportHelpers::OrderExpression(order.expression->GetReturnType(), std::move(child)));
	}
	auto &named_arguments = function.GetNamedArguments();
	auto positional_count = function.GetPositionalArgumentCount();
	if (!named_arguments.empty() && positional_count + named_arguments.size() != expression.GetChildren().size()) {
		return BoundExpressionSQLExportResult::Failure({BoundExpressionSQLExportState::UnsupportedFunction(
		    path, std::move(identity), "The named SQL arguments are incomplete")});
	}
	for (idx_t i = 0; i < expression.GetChildren().size(); i++) {
		auto argument_name =
		    !named_arguments.empty() && i >= positional_count ? named_arguments[i - positional_count] : Identifier();
		window->GetArgumentsMutable().emplace_back(std::move(argument_name), std::move(children[ordinal++]));
	}
	if (expression.Filter()) {
		window->FilterMutable() = std::move(children[ordinal++]);
	}
	if (expression.StartExpr()) {
		window->StartExprMutable() = std::move(children[ordinal++]);
	}
	if (expression.EndExpr()) {
		window->EndExprMutable() = std::move(children[ordinal++]);
	}
	for (auto &order : expression.ArgOrders()) {
		auto &child = children[ordinal++];
		if (!requires_ordering && SQLExportHelpers::IsConstantOrderKey(*order.expression, *child)) {
			continue;
		}
		window->ArgOrdersMutable().emplace_back(
		    order.type, order.null_order,
		    SQLExportHelpers::OrderExpression(order.expression->GetReturnType(), std::move(child)));
	}
	window->IgnoreNullsMutable() = expression.IgnoreNulls();
	window->HasIgnoreNullsMutable() = expression.IgnoreNulls();
	window->DistinctMutable() = expression.Distinct();
	window->WindowStartMutable() = expression.WindowStart();
	window->WindowEndMutable() = expression.WindowEnd();
	window->WindowExcludeMutable() = expression.WindowExclude();
	unique_ptr<ParsedExpression> result = std::move(window);
	if (SQLExportHelpers::IsSQLRepresentableType(expression.GetReturnType()) && definition->HasBindCallback() &&
	    definition->GetReturnType() != expression.GetReturnType()) {
		return RestoreResultType(expression.GetReturnType(), std::move(result), path);
	}
	return BoundExpressionSQLExportResult::Success(std::move(result));
}

} // namespace duckdb
