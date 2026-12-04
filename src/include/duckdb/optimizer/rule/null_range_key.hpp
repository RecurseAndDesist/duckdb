//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/null_range_key.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

// Lowers the RANGE frame of a window whose ordering key has folded to NULL, as the binder does over a NULL key: the
// frame endpoints replace the offsets and are folded as the expressions they are.
class NullRangeKeyRule : public Rule {
public:
	explicit NullRangeKeyRule(ExpressionRewriter &rewriter);

	unique_ptr<Expression> Apply(LogicalOperator &op, vector<reference<Expression>> &bindings, bool &changes_made,
	                             bool is_root) override;
};

} // namespace duckdb
