#ifndef OPENIVM_DELTA_COMPILER_HPP
#define OPENIVM_DELTA_COMPILER_HPP

#include "core/ivm_view_classifier.hpp"
#include "delta/delta_plan_fragment.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"

#include <unordered_map>

namespace duckdb {

struct DeltaCompileContext {
	OptimizerExtensionInput &input;
	Connection &metadata_con;
	const string &view;
	const DeltaViewModel &model;
	// The persisted type decides if DISTINCT and aggregates emit result rows or aggregate state.
	RefreshType storage_type;
};

class DeltaCompiler {
public:
	DeltaCompiler(OptimizerExtensionInput &input, Connection &metadata_con, const string &view,
	              const DeltaViewModel &model, RefreshType storage_type);

	// A copied subtree has no model nodes: it is compiled by operator kind.
	DeltaPlanFragment Compile(unique_ptr<LogicalOperator> &plan, LogicalOperator *&root, bool copied_subtree = false);

private:
	DeltaCompileContext context;
	unordered_map<const LogicalOperator *, idx_t> node_by_plan;
};

// Refresh-time model for dispatch and join planning. The persisted storage type lives in DeltaCompileContext.
DeltaViewModel BuildRefreshDeltaViewModel(OptimizerExtensionInput &input, LogicalOperator *optimized_plan,
                                          const vector<string> &output_names);

void LogDeltaModelSummary(const DeltaViewModel &model);

} // namespace duckdb

#endif // OPENIVM_DELTA_COMPILER_HPP
