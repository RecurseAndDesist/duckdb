#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

//! Statistics gathered inside a view describe the data it reads - they may only be exposed to the caller if
//! every row that is read is also emitted. Any operator that removes rows means the statistics below it also cover
//! rows that the view hides, so only row-preserving operators are accepted here.
static bool EmitsAllRows(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_SECURE_VIEW:
		// a nested secure view applies this same rule to its own contents - nothing beyond what it exposes itself
		// can reach this boundary, so there is no need to look inside it
		return true;
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		break;
	case LogicalOperatorType::LOGICAL_GET: {
		auto &get = op.Cast<LogicalGet>();
		if (get.table_filters.HasFilters() || get.extra_info.sample_options || get.dynamic_filters) {
			return false;
		}
		if (!get.children.empty()) {
			// an in-out function decides itself which of the rows it reads it emits
			return false;
		}
		break;
	}
	default:
		return false;
	}
	for (auto &child : op.children) {
		if (!EmitsAllRows(*child)) {
			return false;
		}
	}
	return true;
}

LogicalSecureView::LogicalSecureView() : LogicalOperator(LogicalOperatorType::LOGICAL_SECURE_VIEW) {
}

LogicalSecureView::LogicalSecureView(string view_name_p, unique_ptr<LogicalOperator> child)
    : LogicalOperator(LogicalOperatorType::LOGICAL_SECURE_VIEW), view_name(std::move(view_name_p)) {
	children.push_back(std::move(child));
}

LogicalSecureView::LogicalSecureView(string view_name_p, QualifiedName source_name_p,
                                     vector<LogicalType> source_types_p, optional_ptr<BoundAtClause> at_clause,
                                     unique_ptr<LogicalOperator> child)
    : LogicalOperator(LogicalOperatorType::LOGICAL_SECURE_VIEW), view_name(std::move(view_name_p)), has_source(true),
      source_name(std::move(source_name_p)), source_types(std::move(source_types_p)),
      has_at_clause(at_clause != nullptr) {
	if (at_clause) {
		at_unit = at_clause->Unit();
		at_value = at_clause->GetValue();
	}
	output_bindings = child->GetColumnBindings();
	D_ASSERT(output_bindings.size() == source_types.size());
	for (idx_t i = 0; i < source_types.size(); i++) {
		output_expressions.push_back(
		    make_uniq<BoundColumnRefExpression>(source_types[i], ColumnBinding(TableIndex(0), ProjectionIndex(i))));
	}
	children.push_back(std::move(child));
}

//! Whether the operator is a secure view that hides rows. Such a view reports the estimate of its own definition, so
//! nothing below it takes part in the estimate of an operator above it
static bool ReportsDefinitionCardinality(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_SECURE_VIEW && !op.Cast<LogicalSecureView>().propagate_statistics;
}

struct RememberedEstimate {
	reference<LogicalOperator> op;
	bool has_estimated_cardinality;
	idx_t estimated_cardinality;
};

//! Forget the estimates the operators remember, so that estimating them again only looks at the operators themselves
static void ForgetEstimates(LogicalOperator &op, vector<RememberedEstimate> &remembered) {
	remembered.push_back({op, op.has_estimated_cardinality, op.estimated_cardinality});
	op.has_estimated_cardinality = false;
	if (ReportsDefinitionCardinality(op)) {
		return;
	}
	for (auto &child : op.children) {
		ForgetEstimates(*child, remembered);
	}
}

//! Estimate the filters in the contents of a view from the definition alone: a filter keeps the default fraction of
//! its input, whatever the statistics of the input say about its predicates
static void EstimateFilters(ClientContext &context, LogicalOperator &op) {
	if (ReportsDefinitionCardinality(op)) {
		return;
	}
	for (auto &child : op.children) {
		EstimateFilters(context, *child);
	}
	if (op.type != LogicalOperatorType::LOGICAL_FILTER) {
		return;
	}
	auto input = op.children[0]->EstimateCardinality(context);
	auto output = static_cast<double>(input) * RelationStatisticsHelper::DEFAULT_SELECTIVITY;
	op.SetEstimatedCardinality(input == 0 ? 0 : MaxValue<idx_t>(static_cast<idx_t>(output), 1));
}

//! The estimate that a view that hides rows reports is derived from its definition and the row counts of what it
//! scans. The statistics of its contents also describe the rows the view does not emit, so an estimate derived from
//! them would differ between contents that only differ in hidden rows. The filters of the definition are estimated
//! at the default selectivity instead, and no estimate that an operator of the contents remembers is used: a rule
//! may have derived it from statistics
static idx_t EstimateDefinitionCardinality(ClientContext &context, LogicalOperator &contents) {
	vector<RememberedEstimate> remembered;
	ForgetEstimates(contents, remembered);
	EstimateFilters(context, contents);
	auto result = contents.EstimateCardinality(context);
	// estimating the contents remembers the estimate in every operator - the contents of the view are optimized as
	// if this estimate had never been made
	for (auto &entry : remembered) {
		entry.op.get().has_estimated_cardinality = entry.has_estimated_cardinality;
		entry.op.get().estimated_cardinality = entry.estimated_cardinality;
	}
	return result;
}

void LogicalSecureView::AnalyzeStatistics(ClientContext &context, LogicalOperator &plan) {
	// nested views first: the estimate of a view is derived from the estimates the views inside it report
	for (auto &child : plan.children) {
		AnalyzeStatistics(context, *child);
	}
	if (plan.type != LogicalOperatorType::LOGICAL_SECURE_VIEW) {
		return;
	}
	auto &view = plan.Cast<LogicalSecureView>();
	if (view.propagate_statistics || view.definition_cardinality.IsValid()) {
		// analyzed before - the contents may have been optimized since, and no longer show which rows the view hides
		return;
	}
	// the statistics of a view may only be exposed if the view emits every row it reads - otherwise they would
	// describe values from rows that the view does not return
	view.propagate_statistics = EmitsAllRows(*view.children[0]);
	if (!view.propagate_statistics) {
		view.definition_cardinality = EstimateDefinitionCardinality(context, *view.children[0]);
		view.SetEstimatedCardinality(view.definition_cardinality.GetIndex());
	}
}

idx_t LogicalSecureView::EstimateCardinality(ClientContext &context) {
	if (propagate_statistics) {
		return LogicalOperator::EstimateCardinality(context);
	}
	// a view that hides rows never reports what the optimizer derived for its contents. A view that was not analyzed
	// (the plan is not optimized, or it was serialized without the estimate) derives the estimate here
	if (!definition_cardinality.IsValid()) {
		definition_cardinality = EstimateDefinitionCardinality(context, *children[0]);
	}
	SetEstimatedCardinality(definition_cardinality.GetIndex());
	return estimated_cardinality;
}

vector<ColumnBinding> LogicalSecureView::GetColumnBindings() {
	return children[0]->GetColumnBindings();
}

InsertionOrderPreservingMap<string> LogicalSecureView::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["View"] = view_name;
	if (!pushed_filters.empty()) {
		result["Filters"] = StringUtil::Join(pushed_filters, "\n");
	}
	SetParamsEstimatedCardinality(result);
	return result;
}

void LogicalSecureView::ResolveTypes() {
	types = children[0]->types;
}

} // namespace duckdb
