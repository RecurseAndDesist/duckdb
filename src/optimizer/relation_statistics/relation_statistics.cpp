#include "duckdb/optimizer/relation_statistics/relation_statistics.hpp"

#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

DistinctCount::DistinctCount(CardinalityValue distinct_count, DistinctCountSource source)
    : distinct_count(distinct_count), source(source) {
}

void SemiAntiJoinDomainEvidence::TightenDomainBound(idx_t bound) {
	if (!domain_bound.IsValid() || bound < domain_bound.GetIndex()) {
		domain_bound = optional_idx(bound);
	}
}

void SemiAntiJoinDomainEvidence::MarkUnique() {
	is_unique = true;
}

void SemiAntiJoinDomainEvidence::Invalidate() {
	domain_bound = optional_idx();
	is_unique = false;
}

optional_idx SemiAntiJoinDomainEvidence::GetDomainBound() const {
	return domain_bound;
}

optional<CardinalityValue> SemiAntiJoinDomainEvidence::GetSupportedDomainSize(CardinalityValue current_domain) const {
	optional<CardinalityValue> result;
	if (is_unique) {
		result = current_domain;
	}
	if (domain_bound.IsValid()) {
		auto bound = CardinalityValue(domain_bound.GetIndex());
		result = result ? MinValue(*result, bound) : bound;
	}
	return result;
}

RelationColumnStats::RelationColumnStats(ColumnBinding binding, DistinctCount domain, Identifier name)
    : RelationColumnStats(binding, domain, domain, std::move(name)) {
}

RelationColumnStats::RelationColumnStats(ColumnBinding binding, DistinctCount total_domain,
                                         DistinctCount current_domain, Identifier name,
                                         SemiAntiJoinDomainEvidence semi_anti_join_domain_evidence)
    : binding(binding), total_domain(total_domain), current_domain(current_domain),
      semi_anti_join_domain_evidence(semi_anti_join_domain_evidence), name(std::move(name)) {
}

optional<CardinalityValue> RelationColumnStats::GetSupportedSemiAntiDomainSize() const {
	return semi_anti_join_domain_evidence.GetSupportedDomainSize(current_domain.distinct_count);
}

void RelationColumnStats::MarkNullExtended() {
	base_stats = nullptr;
	if (list_stats && !list_stats->CanHaveNull()) {
		auto nullable_stats = list_stats->ToUnique();
		nullable_stats->Set(StatsInfo::CAN_HAVE_NULL_VALUES);
		list_stats = shared_ptr<BaseStatistics>(nullable_stats.release());
	}
}

RelationStats::RelationStats() : cardinality(1), row_retention(1), stats_initialized(false) {
}

bool RelationStats::IsEmpty() const {
	return max_cardinality.IsValid() && max_cardinality.GetIndex() == 0;
}

CardinalityValue RelationStats::GetCardinality() const {
	return max_cardinality.IsValid() ? MinValue(cardinality, CardinalityValue(max_cardinality.GetIndex()))
	                                 : cardinality;
}

CardinalityValue RelationStats::GetCardinalityForCost() const {
	return IsEmpty() ? CardinalityValue(0) : MaxValue(CardinalityValue(1), GetCardinality());
}

idx_t RelationStats::GetCardinalityForPlan() const {
	auto result = GetCardinalityForCost().GetIndex();
	return max_cardinality.IsValid() ? MinValue(result, max_cardinality.GetIndex()) : result;
}

optional_idx RelationStats::FindColumn(ColumnBinding binding) const {
	for (idx_t column_idx = 0; column_idx < columns.size(); column_idx++) {
		if (columns[column_idx].binding == binding) {
			return column_idx;
		}
	}
	return {};
}

optional_ptr<const RelationColumnStats> RelationStats::GetColumnStats(ColumnBinding binding) const {
	auto column_idx = FindColumn(binding);
	if (!column_idx.IsValid()) {
		return nullptr;
	}
	return columns[column_idx.GetIndex()];
}

void RelationStats::ProjectColumnSets(const vector<ColumnSetDistinctCount> &source, vector<optional_idx> source_ids) {
	D_ASSERT(source_ids.size() == columns.size());
	unordered_map<idx_t, idx_t> marginals;
	for (idx_t i = 0; i < source_ids.size(); i++) {
		if (!source_ids[i].IsValid()) {
			continue;
		}
		auto &lower = marginals[source_ids[i].GetIndex()];
		auto &domain = columns[i].current_domain;
		if (domain.IsObserved()) {
			lower = MaxValue(lower, domain.distinct_count.GetIndex());
		}
	}
	for (auto &set : source) {
		auto count = set.distinct_count;
		bool complete = true;
		for (auto id : set.columns) {
			auto it = marginals.find(id);
			if (it == marginals.end()) {
				complete = false;
				break;
			}
			// Independent sketches can disagree. Every observed marginal is a lower bound on the tuple NDV.
			count = MaxValue(count, it->second);
		}
		if (complete) {
			column_sets.push_back({set.columns, count, set.all_non_null});
		}
	}
	if (!column_sets.empty()) {
		column_set_source_ids = std::move(source_ids);
	}
}

optional_idx RelationStats::ColumnSetSourceId(optional_idx output) const {
	if (!output.IsValid() || output.GetIndex() >= column_set_source_ids.size()) {
		return {};
	}
	return column_set_source_ids[output.GetIndex()];
}

optional_ptr<const ColumnSetDistinctCount> RelationStats::FindColumnSet(vector<idx_t> indices) const {
	for (auto &index : indices) {
		auto id = ColumnSetSourceId(index);
		if (!id.IsValid()) {
			return nullptr;
		}
		index = id.GetIndex();
	}
	std::sort(indices.begin(), indices.end());
	indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
	for (auto &set : column_sets) {
		if (set.columns == indices) {
			return &set;
		}
	}
	return nullptr;
}

bool RelationStats::MatchesBindings(const vector<ColumnBinding> &bindings) const {
	if (columns.size() != bindings.size()) {
		return false;
	}
	for (idx_t column_idx = 0; column_idx < columns.size(); column_idx++) {
		if (columns[column_idx].binding != bindings[column_idx]) {
			return false;
		}
	}
	return true;
}

void RelationStats::CapCurrentDomainsToCardinality() {
	cardinality = GetCardinality();
	for (auto &column : columns) {
		column.current_domain.distinct_count = MinValue(column.current_domain.distinct_count, cardinality);
	}
}

RelationColumnStatsLookup::RelationColumnStatsLookup(const RelationStats &stats) {
	AddRelation(stats);
}

void RelationColumnStatsLookup::AddRelation(const RelationStats &stats) {
	for (auto &column : stats.columns) {
		columns.emplace(column.binding, column);
	}
}

optional_ptr<const RelationColumnStats> RelationColumnStatsLookup::Find(ColumnBinding binding) const {
	auto entry = columns.find(binding);
	if (entry == columns.end()) {
		return nullptr;
	}
	return entry->second.get();
}

void RelationStats::Verify(const vector<ColumnBinding> &bindings) const {
	D_ASSERT(!stats_initialized || MatchesBindings(bindings));
	if (!stats_initialized) {
		return;
	}
	D_ASSERT(cardinality == GetCardinality());
	D_ASSERT(row_retention >= 0 && row_retention <= 1);
	for (auto &column : columns) {
		(void)column;
		D_ASSERT(column.current_domain.distinct_count <= column.total_domain.distinct_count);
		D_ASSERT(column.current_domain.distinct_count <= cardinality);
	}
}

} // namespace duckdb
