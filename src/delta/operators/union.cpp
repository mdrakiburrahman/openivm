#include "compile_facts.hpp"
#include "core/openivm_debug.hpp"
#include "core/sql_utils.hpp"
#include "delta/delta_operator.hpp"
#include "delta/operators/join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"

namespace duckdb {

static bool UnionArmIsUnchanged(LogicalOperator &node, const openivm::CompileFacts &facts) {
	switch (node.type) {
	case LogicalOperatorType::LOGICAL_GET: {
		auto table = node.Cast<LogicalGet>().GetTable();
		return table && node.children.empty() && StringUtil::CIEquals(FactDeltaShape(facts, *table), "UNCHANGED");
	}
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return node.children.size() == 1 && UnionArmIsUnchanged(*node.children.front(), facts);
	case LogicalOperatorType::LOGICAL_UNION:
		if (node.Cast<LogicalSetOperation>().setop_all && !node.children.empty()) {
			for (auto &child : node.children) {
				if (!UnionArmIsUnchanged(*child, facts)) {
					return false;
				}
			}
			return true;
		}
		return false;
	default:
		return false;
	}
}

DeltaPlanFragment CompileUnionDelta(DeltaOperatorInput input) {
	LogDeltaOperatorStrategy(input, DeltaOperatorStrategy::UNION_ALL_LINEAR);
	OPENIVM_DEBUG_PRINT("[DeltaUnion] Rewriting UNION ALL node, %zu children\n", input.plan->children.size());

	auto &set_op = input.plan->Cast<LogicalSetOperation>();
	if (!set_op.setop_all) {
		throw NotImplementedException("UNION without ALL is not supported for delta compilation");
	}
	if (input.plan->children.empty()) {
		throw InternalException("UNION delta compilation requires at least one child");
	}

	auto &context = input.context.input.context;
	auto facts = openivm::CompileFactsContextSlot::Get(context);
	if (facts.compile_only && !facts.delta_shape.empty() &&
	    SqlUtils::GetBoolSetting(context, "openivm_skip_empty_deltas", true)) {
		auto &children = input.plan->children;
		vector<unique_ptr<LogicalOperator>> active;
		for (auto &child : children) {
			if (!UnionArmIsUnchanged(*child, facts)) {
				active.push_back(std::move(child));
			}
		}
		// Keep one typed delta arm when all arms are proven empty.
		if (active.empty()) {
			active.push_back(std::move(children.front()));
		}
		OPENIVM_DEBUG_PRINT("[DeltaUnion] Pruned %zu unchanged arms\n", children.size() - active.size());
		children = std::move(active);
	}

	for (auto &child : input.plan->children) {
		auto child_delta = input.CompileChild(child, input.root);
		child = std::move(child_delta.op);
	}

	if (input.plan->children.size() == 1) {
		// Keep the set operation's output bindings when its sole remaining arm becomes the input.
		auto projection = LogicalProjection::CreateIdentity(set_op.table_index, std::move(input.plan->children.front()));
		projection->ResolveOperatorTypes();
		auto new_mul_binding = projection->GetColumnBindings().back();
		return {std::move(projection), new_mul_binding};
	}

	// Update the UNION's column count to match the rewritten children (which now include multiplicity).
	// Use GetColumnBindings().size() to preserve the UNION's own output bindings for parent operators.
	set_op.column_count = input.plan->children[0]->GetColumnBindings().size();
	input.plan->ResolveOperatorTypes();

	auto union_bindings = input.plan->GetColumnBindings();
	ColumnBinding new_mul_binding = union_bindings.back();

	OPENIVM_DEBUG_PRINT("[DeltaUnion] Done, mul_binding: table=%lu col=%lu\n",
	                    (unsigned long)new_mul_binding.table_index.index,
	                    (unsigned long)new_mul_binding.column_index.GetIndex());
	return {std::move(input.plan), new_mul_binding};
}

} // namespace duckdb
