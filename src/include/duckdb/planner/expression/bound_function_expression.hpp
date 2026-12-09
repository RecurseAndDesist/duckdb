//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_function_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ScalarFunctionCatalogEntry;

//! Represents a function call that has been bound to a base function
class BoundFunctionExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_FUNCTION;

public:
	BoundFunctionExpression(BoundScalarFunction bound_function, vector<unique_ptr<Expression>> arguments,
	                        cow_ptr<FunctionData> bind_info, bool is_operator = false, Identifier alias = Identifier(),
	                        QueryLocation location = QueryLocation());

public:
	const BoundScalarFunction &Function() const {
		return function;
	}
	BoundScalarFunction &FunctionMutable() {
		return function;
	}
	const vector<unique_ptr<Expression>> &GetChildren() const {
		return children;
	}
	vector<unique_ptr<Expression>> &GetChildrenMutable() {
		return children;
	}
	const cow_ptr<FunctionData> &BindInfo() const {
		return bind_info;
	}
	cow_ptr<FunctionData> &BindInfoMutable() {
		return bind_info;
	}
	bool IsOperator() const {
		return is_operator;
	}
	bool &IsOperatorMutable() {
		return is_operator;
	}
	bool RequiresOrderedExecution() const;
	//! Marks the expression as part of a plan that is kept and executed by later queries
	void SetReusedAcrossQueries() {
		reused_across_queries = true;
	}
	//! Whether the value belongs to the query that executes the plan and not to the one that plans it: the function, or
	//! the body of its lambda, is consistent within a query only, and the plan is executed by later queries.
	//! Such a value is not a constant of the plan and has no statistics
	bool DependsOnExecutingQuery() const;

	bool IsVolatile() const override;
	bool IsConsistent() const override;
	bool IsFoldable() const override;
	bool CanThrow() const override;
	bool RequiresRebind() const override;
	string ToString() const override;
	bool PropagatesNullValues() const override;
	hash_t Hash() const override;
	bool Equals(const BaseExpression &other) const override;

	unique_ptr<Expression> Copy() const override;
	void Verify() const override;

	void Serialize(Serializer &serializer) const override;
	static unique_ptr<Expression> Deserialize(Deserializer &deserializer);

private:
	static ExpressionType GetFunctionExpressionType(const BoundScalarFunction &bound_function,
	                                                const vector<unique_ptr<Expression>> &arguments,
	                                                optional_ptr<const FunctionData> bind_info);

private:
	//! The bound function expression
	BoundScalarFunction function;
	//! List of child-expressions of the function
	vector<unique_ptr<Expression>> children;
	//! The bound function data (if any)
	cow_ptr<FunctionData> bind_info;
	//! Whether or not the function is an operator, only used for rendering
	bool is_operator;
	//! Whether the plan of the expression is kept and executed by later queries
	bool reused_across_queries = false;
};

} // namespace duckdb
