#ifndef PLAN_REWRITE_HPP
#define PLAN_REWRITE_HPP

#include "core/derived_aggregate_output.hpp"
#include "duckdb.hpp"
#include "duckdb/planner/logical_operator.hpp"

#include <functional>

namespace duckdb {

struct CreateMVPlanFacts;
class BoundWindowExpression;
class LogicalComparisonJoin;
class LogicalAggregate;
class LogicalProjection;
bool IsRunningWindowCandidate(const BoundWindowExpression &window);

/// The single-child path from a plan root down to the first operator that is neither a projection nor accepted by
/// `pass_through` (a MATERIALIZED_CTE passes through to its consumer, children[1]).
struct OutputSpine {
	vector<LogicalProjection *> projections; // root first
	LogicalOperator *parent = nullptr;       // operator directly above `bottom`, nullptr when `bottom` is the root
	LogicalOperator *bottom = nullptr;
	unordered_map<TableIndex, const LogicalProjection *> ProjectionMap() const;
};
OutputSpine FindOutputSpine(LogicalOperator *root, const std::function<bool(const LogicalOperator &)> &pass_through);
// Follow ORDER BY/LIMIT/TOP_N and materialized CTE consumers above aggregate state.
OutputSpine FindAggregateOutputSpine(LogicalOperator *root);
// Also follow CREATE TABLE and HAVING filters from the stored view output.
// Include DISTINCT when locating output expressions through a row-selection boundary.
OutputSpine ViewOutputSpine(LogicalOperator *root, bool include_distinct = false);
/// The aggregate at the bottom of the spine, directly or below a HAVING filter.
LogicalAggregate *SpineAggregate(const OutputSpine &spine);
/// Visit each aggregate binding reached from the spine's output projection; `computed` is set below any expression
/// that is not a column pass-through.
void VisitSpineAggregateInputs(const OutputSpine &spine, TableIndex aggregate_index,
                               const std::function<void(ColumnBinding, bool)> &visit);

/// Keep the first usable projection refresh key whose lineage stays on
/// preserved inputs; search its preserved subtree when that key is unsafe.
LogicalComparisonJoin *FindProjectionKeyJoin(LogicalOperator &plan);

struct PlanRewriteNeeds {
	bool inline_cte_refs = false;
	bool fold_constant_scalar_subqueries = false;
	bool aggregate_filters = false;
	bool distinct = false;
	bool derived_aggregates = false;
	bool has_aggregate = false;
	bool outer_join_support = false;
	bool blocking_set_operation = false;
	bool semi_anti_subqueries = false;
	bool running_window_state = false;
};

/// Turn a copy of the stored DISTINCT ON plan into candidate-key discovery input.
bool RemoveDistinctOnWinnerFilters(unique_ptr<LogicalOperator> &plan);

/// Convert FILTER to a NULL-masked argument only for known NULL-ignoring unary
/// aggregates and COUNT(*). Retain native FILTER for all other signatures.
/// Apply to both the SELECT serialization plan and the full CREATE analysis plan.
void RewriteAggregateFilters(ClientContext &context, unique_ptr<LogicalOperator> &plan);

/// Fold provably-constant uncorrelated scalar subqueries (e.g. `(SELECT k FROM constants_cte)`) to literals,
/// on both the SELECT plan (LPTS output) and the CREATE plan (so AnalyzePlan does not see the guard's ungrouped
/// `first()` and degrade to FULL_REFRESH). Requires inlined CTEs; never folds a subquery that scans base tables.
void FoldConstantScalarSubqueries(ClientContext &context, unique_ptr<LogicalOperator> &plan);

/// Rewrite a materialized view's logical plan in place for IVM: DISTINCT → AGGREGATE + openivm_distinct_count,
/// AVG(x) → openivm_sum_<alias>/openivm_count_<alias> with SUM/COUNT as <alias>, LEFT/RIGHT JOIN →
/// openivm_left_key projection. planner_names (user aliases) name aggregate expressions for LPTS; unaliased
/// ones get generated names. `needs` (from InlineCtesIfPresent) skips passes that cannot match.
void PlanRewrite(ClientContext &context, Binder &binder, unique_ptr<LogicalOperator> &plan,
                 vector<string> &planner_names, const PlanRewriteNeeds &needs);

/// Expand materialized CTE references into independently renumbered plan copies.
/// Join delta compilation needs one leaf per CTE occurrence so it can generate
/// every inclusion-exclusion cross-term. This is also used after rebinding the
/// compact CTE graph emitted by LPTS for a stored materialized-view definition.
void InlineMaterializedCteRefs(ClientContext &context, Binder &binder, unique_ptr<LogicalOperator> &plan);

bool RenderPlanOutputExpression(ClientContext &context, const Expression &expression, LogicalOperator &plan,
                                const CreateMVPlanFacts &facts, const vector<string> &output_names, string &sql);
vector<string> DirectDecomposedAggregateOutputs(LogicalOperator &plan, const vector<string> &output_names);
string ResolvePlanOutputColumn(ColumnBinding binding, LogicalOperator &plan, const CreateMVPlanFacts &facts,
                               const vector<string> &output_names);

void InjectHiddenGroupKeys(unique_ptr<LogicalOperator> &plan);

/// Remove the HAVING FILTER above the aggregate and return its predicate as SQL over output aliases ("" without
/// HAVING). Aggregates it reads that the SELECT list lacks (e.g. `SUM(COALESCE(x, 0))`) become hidden
/// `openivm_having_N` projection columns appended to `output_names`, which the predicate references.
string StripHavingFilter(ClientContext &context, unique_ptr<LogicalOperator> &plan, vector<string> &output_names);

/// Extract deterministic scalar outputs computed by the top projection from
/// aggregate outputs that are also projected by name. `complete` is false when
/// any user-visible expression cannot be rendered solely in terms of stored
/// output columns, so refresh compilation can fail closed.
DerivedAggregateOutputInfo ExtractDerivedAggregateOutputs(ClientContext &context, const LogicalOperator &plan,
                                                          const CreateMVPlanFacts &facts,
                                                          const vector<string> &output_names,
                                                          const vector<string> &decomposed_outputs = {});

} // namespace duckdb

#endif // PLAN_REWRITE_HPP
