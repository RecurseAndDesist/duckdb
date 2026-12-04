#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/window_function_catalog_entry.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_binder/base_select_binder.hpp"
#include "duckdb/planner/query_node/bound_select_node.hpp"

namespace duckdb {

static unique_ptr<Expression> CastWindowExpression(ClientContext &context, unique_ptr<Expression> bound,
                                                   const LogicalType &type) {
	if (!bound) {
		return nullptr;
	}
	return BoundCastExpression::AddCastToType(context, std::move(bound), type);
}

static bool IsRangeType(const LogicalType &type) {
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

//! The reference to an operand of a RANGE frame expression: the key (0) or the offset (1). It stands at the place of
//! its operand in the query, which is where a cast of the operand reports an error
static unique_ptr<Expression> RangeOperandReference(const Expression &operand, idx_t index) {
	auto reference = make_uniq<BoundReferenceExpression>(operand.GetReturnType(), index);
	reference->SetQueryLocation(operand.GetQueryLocation());
	return std::move(reference);
}

//! Binds the frame endpoint of a RANGE offset: the ordering key minus or plus the offset
static unique_ptr<Expression> BindRangeEndpoint(ClientContext &context, const string &name, const Expression &order,
                                                const Expression &offset) {
	QueryErrorContext error_context(offset.GetQueryLocation());
	if (offset.GetReturnType() == LogicalType::SQLNULL) {
		throw BinderException(error_context, "Window RANGE expressions cannot be NULL");
	}
	// the function is selected for the operands themselves, as a constant binds to more types than its own. A
	// subquery cannot be copied, and only its type takes part
	vector<unique_ptr<Expression>> children;
	children.emplace_back(order.Copy());
	if (offset.HasSubquery()) {
		children.emplace_back(RangeOperandReference(offset, 1));
	} else {
		children.emplace_back(offset.Copy());
	}

	FunctionBinder function_binder(context);
	auto endpoint =
	    function_binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier(name), std::move(children), true);
	// +/- can be applied to non-scalar types,
	// so we can't rely on function binding to catch all problems.
	if (!IsRangeType(endpoint->GetReturnType())) {
		throw BinderException(error_context, "Invalid type for Window RANGE expression");
	}
	if (endpoint->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		if (!endpoint->IsFoldable()) {
			throw BinderException(error_context, "Window RANGE expressions require a function of two operands");
		}
		// a NULL operand folds the endpoint
		return endpoint;
	}
	if (endpoint->Cast<BoundFunctionExpression>().GetChildren().size() != 2) {
		throw BinderException(error_context, "Window RANGE expressions require a function of two operands");
	}
	return endpoint;
}

//! The type the window holds an operand without a type of its own in (a literal or a parameter), so that this type
//! selects the function of the endpoint again: the type the function was called with, not the one its arithmetic
//! fits the operand to
static LogicalType RangeOperandType(const Expression &endpoint, idx_t operand) {
	auto &call = endpoint.Cast<BoundFunctionExpression>();
	auto &arguments = call.Function().GetLogicalArguments();
	if (arguments.size() == 2 && arguments[operand].IsComplete()) {
		return arguments[operand];
	}
	return call.GetChildren()[operand]->GetReturnType();
}

//! The window keeps the offset as its boundary, so the endpoint refers to the ordering key (0) and to the offset (1),
//! under the casts its function was bound with
static void ReferRangeOperands(ClientContext &context, unique_ptr<Expression> &endpoint, const Expression &order,
                               unique_ptr<Expression> &offset) {
	if (!endpoint || endpoint->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return;
	}
	auto &operands = endpoint->Cast<BoundFunctionExpression>().GetChildrenMutable();
	const auto order_type = operands[0]->GetReturnType();
	const auto offset_type = operands[1]->GetReturnType();
	if (ExpressionBinder::GetExpressionReturnType(*offset) != offset->GetReturnType() ||
	    !offset->GetReturnType().IsComplete()) {
		// the function was selected for the value of a literal or a parameter
		offset = BoundCastExpression::AddCastToType(context, std::move(offset), RangeOperandType(*endpoint, 1));
	}
	operands[0] = BoundCastExpression::AddCastToType(context, RangeOperandReference(order, 0), order_type);
	operands[1] = BoundCastExpression::AddCastToType(context, RangeOperandReference(*offset, 1), offset_type);
}

//! A NULL operand folds the endpoint, which then takes neither the key nor the offset. Returns whether the window can
//! hold the offset of such an endpoint: only a NULL offset, as the constant it is. Over a NULL key the offset is
//! dead, and an expression the window held for it would still run: a subquery is planned, a column is read
static bool HoldFoldedRangeOffset(ClientContext &context, const unique_ptr<Expression> &endpoint,
                                  unique_ptr<Expression> &offset) {
	if (!endpoint || endpoint->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		return true;
	}
	Value value;
	if (!offset->IsFoldable() || !ExpressionExecutor::TryEvaluateScalar(context, *offset, value) || !value.IsNull()) {
		return false;
	}
	auto null_offset = make_uniq<BoundConstantExpression>(Value(offset->GetReturnType()));
	null_offset->SetQueryLocation(offset->GetQueryLocation());
	offset = std::move(null_offset);
	return true;
}

//! COUNT(*) FILTER (WHERE p) counts the rows where p holds, which is what COUNT(v) counts for a v
//! that is null exactly where p does not. Spelled that way the frame is answered by a segment tree;
//! COUNT(*) has no argument for one to be built over, so it counts the rows a filter leaves in one at
//! a time - a pass over the partition per row, where the frame grows a row at a time.
static void RewriteFilteredCountStar(WindowExpression &window) {
	if (!window.FilterMutable() || !window.GetArguments().empty() || window.Distinct() || !window.ArgOrders().empty()) {
		return;
	}
	auto &qualified = window.GetQualifiedName();
	// COUNT(*) reaches here as COUNT with no argument; the star is what the parser drops
	const auto &spelled = qualified.Name().GetIdentifierName();
	if (!qualified.Catalog().empty() || !qualified.Schema().empty() ||
	    (!StringUtil::CIEquals(spelled, CountFun::Name) && !StringUtil::CIEquals(spelled, CountStarFun::Name))) {
		return;
	}

	auto kept = make_uniq<CaseExpression>();
	CaseCheck check;
	check.when_expr = std::move(window.FilterMutable());
	check.then_expr = ConstantExpression::FromValue(Value::BOOLEAN(true));
	kept->CaseChecksMutable().push_back(std::move(check));
	kept->ElseMutable() = ConstantExpression::FromValue(Value(LogicalType::BOOLEAN));

	window.GetArgumentsMutable().emplace_back(std::move(kept));
	window.FilterMutable() = nullptr;
	window.SetFunctionName(CountFun::Name);
}

BindResult BaseSelectBinder::BindWindowExpression(WindowExpression &window, idx_t depth) {
	QueryErrorContext error_context(window.GetQueryLocation());

	RewriteFilteredCountStar(window);

	//	Check for macros pretending to be aggregates
	EntryLookupInfo function_lookup(CatalogType::SCALAR_FUNCTION_ENTRY, window.GetQualifiedName(), error_context);
	auto entry = GetCatalogEntry(function_lookup, OnEntryNotFound::RETURN_NULL);
	if (entry && entry->type == CatalogType::MACRO_ENTRY) {
		auto macro_expr = window.Copy();
		auto macro = make_uniq<FunctionExpression>(window.GetQualifiedName(), std::move(window.GetArgumentsMutable()),
		                                           std::move(window.FilterMutable()), nullptr, window.Distinct());
		return BindMacro(*macro, entry->Cast<ScalarMacroCatalogEntry>(), depth, macro_expr);
	}
	unique_ptr<Expression> presence;
	auto count_star = TryRewriteQualifiedCountStar(window, presence);
	if (count_star) {
		return BindWindowExpression(count_star->Cast<WindowExpression>(), depth);
	}

	auto name = window.GetAlias();

	if (inside_try) {
		throw BinderException("window functions are not allowed in try");
	}
	if (inside_aggregate) {
		throw BinderException(window, "aggregate function calls cannot contain window function calls");
	}
	if (inside_window) {
		throw BinderException(window, "window function calls cannot be nested");
	}
	if (depth > 0) {
		throw BinderException(window, "correlated columns in window functions not supported");
	}

	//  Look up the aggregate function in the catalog
	if (!entry ||
	    (entry->type != CatalogType::AGGREGATE_FUNCTION_ENTRY && entry->type != CatalogType::WINDOW_FUNCTION_ENTRY)) {
		//	Not an aggregate or window function: Look it up to generate error
		Catalog::GetEntry<AggregateFunctionCatalogEntry>(context,
		                                                 QualifiedName(window.GetQualifiedName().Catalog(),
		                                                               window.GetQualifiedName().Schema(),
		                                                               window.FunctionName()),
		                                                 error_context);
	}

	// If we have range expressions, then only one order by clause is allowed.
	const auto is_range = (window.WindowStart() == WindowBoundary::EXPR_PRECEDING_RANGE ||
	                       window.WindowStart() == WindowBoundary::EXPR_FOLLOWING_RANGE ||
	                       window.WindowEnd() == WindowBoundary::EXPR_PRECEDING_RANGE ||
	                       window.WindowEnd() == WindowBoundary::EXPR_FOLLOWING_RANGE);
	if (is_range && window.OrderBy().size() != 1) {
		throw BinderException(error_context, "RANGE frames must have only one ORDER BY expression");
	}
	// bind inside the children of the window function
	// we set the inside_window flag to true to prevent binding nested window functions
	inside_window = true;
	// window arguments are evaluated by the window operator, where a transported error flag has no
	// consumer; nested subqueries in them bind as plain subqueries
	const auto save_transport_try_errors = transport_try_errors;
	transport_try_errors = false;
	ErrorData error;
	vector<unique_ptr<Expression>> bound_args;
	if (presence) {
		D_ASSERT(window.GetArguments().size() == 1);
		const auto &star = window.GetArguments()[0].GetExpression().Cast<StarExpression>();
		bound_columns.push_back({Identifier(star.ToString()), star.GetQueryLocation()});
		bound_args.push_back(std::move(presence));
	} else {
		for (auto &child : window.GetArgumentsMutable()) {
			// arguments are aliased by their name, if any (see BindFunction for the rationale)
			bound_args.push_back(BindChild(child.GetExpressionMutable(), depth, error, child.GetName()));
		}
	}
	vector<unique_ptr<Expression>> bound_partitions;
	for (auto &child : window.PartitionsMutable()) {
		bound_partitions.push_back(BindChild(child, depth, error));
	}
	vector<unique_ptr<Expression>> bound_orders;
	for (auto &order : window.OrderByMutable()) {
		auto bound_order = BindChild(order.expression, depth, error);

		//	If the frame is a RANGE frame and the type is a time,
		//	then we have to convert the time to a timestamp to avoid wrapping.
		if (!is_range || error.HasError()) {
			bound_orders.push_back(std::move(bound_order));
			continue;
		}
		const auto type_id = bound_order->GetReturnType().id();
		if (type_id == LogicalTypeId::TIME || type_id == LogicalTypeId::TIME_TZ) {
			//	Convert to time + epoch and rebind
			unique_ptr<ParsedExpression> epoch = ConstantExpression::FromValue(Value::DATE(date_t::epoch()));
			vector<unique_ptr<Expression>> children;
			children.emplace_back(BindChild(epoch, depth, error));
			children.emplace_back(std::move(bound_order));
			FunctionBinder function_binder(context);
			bound_order = function_binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier("+"),
			                                                 std::move(children), true);
		}
		bound_orders.push_back(std::move(bound_order));
	}
	auto bound_filter = BindChild(window.FilterMutable(), depth, error);
	auto bound_start = BindChild(window.StartExprMutable(), depth, error);
	auto bound_end = BindChild(window.EndExprMutable(), depth, error);

	vector<unique_ptr<Expression>> bound_arg_orders;
	for (auto &order : window.ArgOrdersMutable()) {
		bound_arg_orders.push_back(BindChild(order.expression, depth, error));
	}

	inside_window = false;
	transport_try_errors = save_transport_try_errors;
	if (error.HasError()) {
		// failed to bind children of window function
		return BindResult(std::move(error));
	}

	//	Restore any collation expressions
	for (auto &bound_order : bound_arg_orders) {
		ExpressionBinder::PushCollation(context, bound_order, bound_order->GetReturnType());
	}
	for (auto &bound_partition : bound_partitions) {
		ExpressionBinder::PushCollation(context, bound_partition, bound_partition->GetReturnType());
	}
	for (auto &bound_order : bound_orders) {
		ExpressionBinder::PushCollation(context, bound_order, bound_order->GetReturnType());
	}

	vector<pair<Identifier, unique_ptr<Expression>>> arguments;
	arguments.reserve(window.GetArguments().size());
	for (idx_t arg_idx = 0; arg_idx < window.GetArgumentsMutable().size(); arg_idx++) {
		auto &arg = window.GetArgumentsMutable()[arg_idx];
		auto bound_arg = std::move(bound_args[arg_idx]);

		if (window.IsLegacyFunctionCall()) {
			arguments.emplace_back(Identifier(), std::move(bound_arg));
		} else {
			arguments.emplace_back(arg.GetName(), std::move(bound_arg));
		}
	}

	//  Determine the function type.
	LogicalType sql_type;
	unique_ptr<BoundAggregateFunction> aggregate;
	unique_ptr<BoundWindowFunction> window_func;
	cow_ptr<FunctionData> bind_info;
	vector<unique_ptr<Expression>> children;

	if (entry->type == CatalogType::AGGREGATE_FUNCTION_ENTRY) {
		auto &func = entry->Cast<AggregateFunctionCatalogEntry>();

		if (window.HasIgnoreNulls()) {
			throw BinderException(error_context, "RESPECT/IGNORE NULLS is not supported for windowed aggregates");
		}

		// bind the aggregate
		FunctionBinder function_binder(binder);
		auto window_bound_aggregate = function_binder.BindAggregateFunction(
		    func, std::move(arguments), error, nullptr,
		    window.Distinct() ? AggregateType::DISTINCT : AggregateType::NON_DISTINCT);
		// No function found, throw an error
		if (!window_bound_aggregate) {
			error.AddQueryLocation(window);
			error.Throw();
		}

		// create the aggregate
		aggregate = make_uniq<BoundAggregateFunction>(window_bound_aggregate->Function());
		bind_info = std::move(window_bound_aggregate->BindInfoMutable());
		children = std::move(window_bound_aggregate->GetChildrenMutable());
		sql_type = window_bound_aggregate->GetReturnType();

	} else {
		auto &func = entry->Cast<WindowFunctionCatalogEntry>();

		FunctionBinder function_binder(binder);
		// resolve the types of the ORDER BY expressions for the function's bind callback
		vector<LogicalType> order_types;
		for (auto &bound_order : bound_orders) {
			order_types.push_back(bound_order->GetReturnType());
		}
		vector<LogicalType> arg_order_types;
		for (auto &bound_order : bound_arg_orders) {
			arg_order_types.push_back(bound_order->GetReturnType());
		}
		auto window_bound_function =
		    function_binder.BindWindowFunction(func, std::move(arguments), error, order_types, arg_order_types);

		if (!window_bound_function) {
			error.AddQueryLocation(window);
			error.Throw();
		}

		// TODO: Move this into the binder
		auto &bound_function = *window_bound_function->WindowFunction();
		if (window.Distinct() && !bound_function.CanDistinct()) {
			throw BinderException(error_context, "DISTINCT is not implemented for the window function %s",
			                      window.FunctionName());
		}
		if (window.Filter() && !bound_function.CanFilter()) {
			throw BinderException(error_context, "FILTER is not implemented for the window function %s",
			                      window.FunctionName());
		}
		if (!window.ArgOrders().empty() && !bound_function.CanOrderBy()) {
			throw BinderException(error_context, "ORDER BY is not supported for the window function %s",
			                      window.FunctionName());
		}
		if (window.WindowExclude() != WindowExcludeMode::NO_OTHER && !window.ArgOrders().empty() &&
		    !bound_function.CanExclude()) {
			throw BinderException(error_context, "EXCLUDE is not supported for the window function %s",
			                      window.FunctionName());
		}
		if (window.HasIgnoreNulls() && !bound_function.CanIgnoreNulls()) {
			throw BinderException(error_context, "RESPECT/IGNORE NULLS is not supported for the window function %s",
			                      window.FunctionName());
		}

		window_func = std::move(window_bound_function->WindowFunctionMutable());
		bind_info = std::move(window_bound_function->BindInfoMutable());
		children = std::move(window_bound_function->GetChildrenMutable());
		sql_type = window_bound_function->GetReturnType();
	}

	auto result =
	    make_uniq<BoundWindowExpression>(sql_type, std::move(aggregate), std::move(window_func), std::move(bind_info));
	result->GetChildrenMutable() = std::move(children);
	for (auto &bound_partition : bound_partitions) {
		result->PartitionsMutable().push_back(std::move(bound_partition));
	}
	result->IgnoreNullsMutable() = window.IgnoreNulls();
	result->DistinctMutable() = window.Distinct();

	// Bind the endpoints of RANGE offsets as ORDER +/- offset.
	// Note that PRECEDING and FOLLOWING refer to the sequential order in the frame,
	// not the natural ordering of the type. This means that the offset arithmetic must be reversed
	// for ORDER BY DESC.
	// The window keeps the offsets as its boundaries, where the optimizer rewrites them apart from the ordering key.
	// The endpoints replace them when the frame is lowered for execution.
	auto &config = DBConfig::GetConfig(context);
	bool lower_range_frame = false;
	if (is_range) {
		D_ASSERT(window.OrderBy().size() == 1);
		auto &bound_order = bound_orders[0];
		const auto range_sense = config.ResolveOrder(context, window.OrderByMutable()[0].type);
		const auto bind_endpoint = [&](WindowBoundary boundary, const unique_ptr<Expression> &offset) {
			if (!BoundWindowExpression::IsRangeOffset(boundary)) {
				return unique_ptr<Expression>();
			}
			const bool preceding = boundary == WindowBoundary::EXPR_PRECEDING_RANGE;
			const auto range_name = (range_sense == OrderType::ASCENDING) == preceding ? "-" : "+";
			return BindRangeEndpoint(context, range_name, *bound_order, *offset);
		};
		auto &range_start = result->RangeStartMutable();
		auto &range_end = result->RangeEndMutable();
		range_start = bind_endpoint(window.WindowStart(), bound_start);
		range_end = bind_endpoint(window.WindowEnd(), bound_end);
		if (!HoldFoldedRangeOffset(context, range_start, bound_start) ||
		    !HoldFoldedRangeOffset(context, range_end, bound_end)) {
			// the frame of a NULL key holds the endpoints the binder bound, in place of the offsets
			lower_range_frame = true;
		}

		// Cast ORDER and boundary expressions to the same type
		auto frame_type = bound_order->GetReturnType();
		if (range_start) {
			frame_type = LogicalType::MaxLogicalType(context, frame_type, range_start->GetReturnType());
		}
		if (range_end) {
			frame_type = LogicalType::MaxLogicalType(context, frame_type, range_end->GetReturnType());
		}

		const bool literal_key =
		    ExpressionBinder::GetExpressionReturnType(*bound_order) != bound_order->GetReturnType();
		if (literal_key) {
			// a literal ordering key has no type of its own either. The endpoints stay as they were bound over the
			// literal, and the window holds the key in the type their functions were called with for it
			vector<LogicalType> key_types;
			for (auto endpoint : {range_start.get(), range_end.get()}) {
				// a NULL offset folds its endpoint, which then takes no key
				if (endpoint && endpoint->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
					key_types.push_back(RangeOperandType(*endpoint, 0));
				}
			}
			if (!key_types.empty() && key_types.front() != key_types.back()) {
				// the endpoints take it in two types, and no type of the key selects both functions again: the window
				// holds the endpoints the binder bound, in place of the offsets
				lower_range_frame = true;
			} else if (!key_types.empty()) {
				bound_order = BoundCastExpression::AddCastToType(context, std::move(bound_order), key_types.front());
			}
		}

		// The cast of the key to the frame type is held back from the ordering key only if no reader of the ordering
		// can tell the difference: it keeps distinct keys distinct and in their order, and it converts every key.
		// A cast that merges keys (BIGINT to DOUBLE) changes the peers, and one that can fail (DATE to TIMESTAMP)
		// raises an error that a rule which drops the window would drop with it. Such a cast is part of the ordering
		// key, and the window holds the key before it once more: the endpoint functions were selected for that key
		unique_ptr<Expression> range_key;
		const auto key_type = bound_order->GetReturnType();
		if (!lower_range_frame && key_type != frame_type &&
		    !BoundCastExpression::CastIsOrderPreserving(key_type, frame_type)) {
			if (literal_key) {
				// a typed constant in place of the literal would give the frame another type when it is bound again
				lower_range_frame = true;
			} else {
				range_key = std::move(bound_order);
				bound_order = BoundCastExpression::AddCastToType(context, range_key->Copy(), frame_type);
			}
		}
		auto &key = range_key ? *range_key : *bound_order;
		ReferRangeOperands(context, range_start, key, bound_start);
		ReferRangeOperands(context, range_end, key, bound_end);
		range_start = CastWindowExpression(context, std::move(range_start), frame_type);
		range_end = CastWindowExpression(context, std::move(range_end), frame_type);
		if (key.GetReturnType() != frame_type) {
			result->RangeOrderMutable() =
			    BoundCastExpression::AddCastToType(context, RangeOperandReference(key, 0), frame_type);
		}
		result->RangeKeyMutable() = std::move(range_key);
	}

	for (idx_t order_idx = 0; order_idx < window.OrderByMutable().size(); order_idx++) {
		auto &order = window.OrderByMutable()[order_idx];
		auto type = config.ResolveOrder(context, order.type);
		auto null_order = config.ResolveNullOrder(context, type, order.null_order);
		result->OrderByMutable().emplace_back(type, null_order, std::move(bound_orders[order_idx]));
	}

	// Argument orders are just like arguments, not frames
	for (idx_t order_idx = 0; order_idx < window.ArgOrdersMutable().size(); order_idx++) {
		auto &order = window.ArgOrdersMutable()[order_idx];
		auto type = config.ResolveOrder(context, order.type);
		auto null_order = config.ResolveNullOrder(context, type, order.null_order);
		result->ArgOrdersMutable().emplace_back(type, null_order, std::move(bound_arg_orders[order_idx]));
	}

	result->FilterMutable() = CastWindowExpression(context, std::move(bound_filter), LogicalType::BOOLEAN);
	if (is_range) {
		result->StartExprMutable() = std::move(bound_start);
		result->EndExprMutable() = std::move(bound_end);
	} else {
		result->StartExprMutable() = CastWindowExpression(context, std::move(bound_start), LogicalType::BIGINT);
		result->EndExprMutable() = CastWindowExpression(context, std::move(bound_end), LogicalType::BIGINT);
	}
	result->WindowStartMutable() = window.WindowStart();
	result->WindowEndMutable() = window.WindowEnd();
	result->WindowExcludeMutable() = window.WindowExclude();
	if (lower_range_frame) {
		result->LowerRangeFrame();
	}

	// move the WINDOW expression into the set of bound windows
	auto &window_type = result->GetReturnType();
	auto window_idx = ColumnBinding::PushExpression(node.windows, std::move(result));
	auto colref =
	    make_uniq<BoundColumnRefExpression>(name, window_type, ColumnBinding(node.window_index, window_idx), depth);
	return BindResult(std::move(colref));
}

} // namespace duckdb
