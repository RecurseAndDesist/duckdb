#include "duckdb/planner/sql_export/bound_expression_sql_exporter_internal.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/sql_export_helpers.hpp"
#include "duckdb/common/types/decimal.hpp"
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

//! The offset a lowered RANGE boundary is written as, if there is one: a NULL endpoint is what a NULL offset binds
//! to over any key, and the frame does not depend on the type of that offset. It is written in a type that the
//! ordering key of a lowered frame, which has the type of the endpoint, takes an offset in. The frame types are
//! those the binder gives a frame: a key of another TIMESTAMP unit is in a TIMESTAMP frame under an INTERVAL offset
static unique_ptr<Expression> LoweredRangeOffset(optional_ptr<ClientContext> context,
                                                 const unique_ptr<Expression> &boundary) {
	if (!boundary) {
		return nullptr;
	}
	reference<const Expression> endpoint(*boundary);
	while (BoundCastExpression::IsCast(endpoint.get())) {
		endpoint = BoundCastExpression::Child(endpoint.get().Cast<BoundFunctionExpression>());
	}
	if (endpoint.get().GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
	    !endpoint.get().Cast<BoundConstantExpression>().GetValue().IsNull()) {
		return nullptr;
	}
	auto &frame_type = boundary->GetReturnType();
	switch (frame_type.id()) {
	case LogicalTypeId::DATE:
		return make_uniq<BoundConstantExpression>(Value(LogicalType::INTEGER));
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::INTERVAL:
		return make_uniq<BoundConstantExpression>(Value(LogicalType::INTERVAL));
	case LogicalTypeId::DECIMAL: {
		// the offset of a DECIMAL key is a DECIMAL, and their difference is one digit wider than the frame type. At
		// the widest DECIMAL of the session no offset binds over a key of the frame type, unless that limit is the
		// widest fixed-size DECIMAL, where the difference keeps the width and checks for overflow
		const auto width = DecimalType::GetWidth(frame_type);
		const auto width_limit = DecimalWidthLimit::FromSetting(context).ResultWidth(width);
		if (width >= width_limit && Decimal::IsWide(width_limit)) {
			return nullptr;
		}
		return make_uniq<BoundConstantExpression>(Value(frame_type));
	}
	default:
		if (!frame_type.IsNumeric()) {
			return nullptr;
		}
		return make_uniq<BoundConstantExpression>(Value(frame_type));
	}
}

//! Whether the key of a RANGE frame is the same expression in the exported text as in the plan, whatever the text is
//! bound and optimized to: a column, which the window operator reads in both, or a constant. The frame of a NULL
//! constant is lowered when the text is bound
static bool IsStableRangeKey(const Expression &key) {
	if (key.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		return !key.Cast<BoundConstantExpression>().GetValue().IsNull();
	}
	return key.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
}

//! Whether it can be observed that the offset of a RANGE frame is evaluated: the offset has an effect or can raise an
//! error (IsFoldable excludes a volatile function), or it reads a column or a subquery, whose producer the optimizer
//! removes with its last reader. The frame evaluates the offset under the cast to the type its endpoint function
//! takes it in. The endpoint holds that cast, as its second operand, and the cast can raise where the offset cannot
static bool IsObservedRangeOffset(WindowBoundary boundary, const unique_ptr<Expression> &offset,
                                  const unique_ptr<Expression> &endpoint) {
	if (!BoundWindowExpression::IsRangeOffset(boundary) || !endpoint) {
		// no offset, or a boundary that holds its endpoint in place of the offset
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
	// a lowered frame is written if each of its endpoints stands for an offset
	const bool start_is_lowered = IsLoweredRangeOffset(expression.WindowStart(), expression.RangeStart());
	const bool end_is_lowered = IsLoweredRangeOffset(expression.WindowEnd(), expression.RangeEnd());
	auto lowered_start =
	    start_is_lowered ? LoweredRangeOffset(context.client_context, expression.StartExpr()) : nullptr;
	auto lowered_end = end_is_lowered ? LoweredRangeOffset(context.client_context, expression.EndExpr()) : nullptr;
	if ((start_is_lowered && !lowered_start) || (end_is_lowered && !lowered_end)) {
		return BoundExpressionSQLExportResult::Failure({BoundExpressionSQLExportState::UnsupportedFeature(
		    path, "window_range_offset", "The RANGE endpoint does not retain its SQL offset and ordering operand")});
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
