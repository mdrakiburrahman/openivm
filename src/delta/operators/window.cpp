#include "delta/delta_operator.hpp"
#include "core/openivm_debug.hpp"
#include "duckdb/planner/operator/logical_window.hpp"

namespace duckdb {

DeltaPlanFragment CompileWindowDelta(DeltaOperatorInput input) {
	LogDeltaOperatorStrategy(input, DeltaOperatorStrategy::WINDOW_PASSTHROUGH);
	OPENIVM_DEBUG_PRINT("[DeltaWindow] Rewriting WINDOW node, %zu expressions\n", input.plan->expressions.size());

	// Passthrough: the child's multiplicity flows through the unchanged WINDOW. WINDOW_PARTITION refresh uses partition
	// recompute instead; this keeps the plan valid for callers that still rewrite through it.
	auto child_mul = input.CompileChild(input.plan->children[0], input.root);
	input.plan->children[0] = std::move(child_mul.op);

	auto plan_as_window = unique_ptr_cast<LogicalOperator, LogicalWindow>(std::move(input.plan));
	plan_as_window->ResolveOperatorTypes();

	OPENIVM_DEBUG_PRINT("[DeltaWindow] Done, mul_binding: table=%lu col=%lu\n",
	                    (unsigned long)child_mul.mul_binding.table_index.index,
	                    (unsigned long)child_mul.mul_binding.column_index.GetIndex());
	return {std::move(plan_as_window), child_mul.mul_binding};
}

} // namespace duckdb
