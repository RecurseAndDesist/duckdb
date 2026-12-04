#include "duckdb/optimizer/rule/null_range_key.hpp"

#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"

namespace duckdb {

NullRangeKeyRule::NullRangeKeyRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	root = make_uniq<ExpressionMatcher>();
	root->expr_class = ExpressionClass::BOUND_WINDOW;
}

unique_ptr<Expression> NullRangeKeyRule::Apply(LogicalOperator &op, vector<reference<Expression>> &bindings,
                                               bool &changes_made, bool is_root) {
	auto &window = bindings[0].get().Cast<BoundWindowExpression>();
	// an endpoint that is still computed from the key. The binder has folded the endpoint of a NULL offset
	const auto is_computed = [](const unique_ptr<Expression> &endpoint) {
		return endpoint && !endpoint->IsFoldable();
	};
	if (!is_computed(window.RangeStart()) && !is_computed(window.RangeEnd())) {
		return nullptr;
	}
	// the key the endpoints are computed from. The rules have folded it before they reach the window
	auto &key = window.RangeKey() ? *window.RangeKey() : *window.OrderBy()[0].expression;
	if (key.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
	    !key.Cast<BoundConstantExpression>().GetValue().IsNull()) {
		return nullptr;
	}
	// NULL -/+ offset is NULL whatever the offset is, so the offset is dead. A window that held it would still run
	// it: a volatile offset keeps a window that nothing reads. The endpoints take the place of the offsets, and the
	// rules fold them when they visit the boundaries again
	window.LowerRangeFrame();
	changes_made = true;
	return nullptr;
}

} // namespace duckdb
