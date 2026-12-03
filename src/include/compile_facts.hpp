#ifndef OPENIVM_COMPILE_FACTS_HPP
#define OPENIVM_COMPILE_FACTS_HPP

#include "duckdb.hpp"
#include "core/sql_utils.hpp"
#include "duckdb/common/unordered_map.hpp"

namespace duckdb {
namespace openivm {

struct CompileFactsFkRelation {
	string child_table;
	vector<string> child_columns;
	string parent_table;
	vector<string> parent_columns;
	bool rely = true;
};

// Pending changes of one tracked source, as measured by the native refresh that compiles the plan.
// Never parsed from JSON facts: compile-only callers cannot see the deltas their plans will read.
struct SourceDeltaActivity {
	string delta_key;       // the source's openivm_delta_tables table_name
	string delta_table_sql; // qualified physical delta table
	Value last_update;      // the view's watermark for the source
	int64_t pending_rows = 0;
	int64_t delete_rows = 0;
};

// Per-call compile context for `openivm_compile_with_facts`; default-constructed for native PRAGMA refresh.
// Field names match the snake_case JSON wire form 1:1; unknown JSON fields (including schema_version) are
// ignored, so older writers work.
class CompileFacts {
public:
	SqlDialect target_dialect = SqlDialect::DUCKDB; // required when parsed from JSON
	bool compile_only = false;                      // default false
	bool force_view_delta_cascade = false;

	// Set true ONLY when an external classifier has PROVEN, from the actual change
	// log, that this batch is append-only (every new commit a blind append /
	// AddFile-only, no RemoveFile dataChange). When true under compile_only it
	// re-enables the insert-only fast paths that compile_only otherwise disables.
	// Defaults false — conservative.
	bool assume_insert_only = false;
	bool running_window_incremental = false;
	bool emit_spark_hints = false;

	// Per-source delta shape and RELY FK declarations supplied by the caller.
	// Compile-time facts only; the compile path may not see source catalog
	// constraints (e.g. Spark/Delta tables).
	unordered_map<string, string> delta_shape;
	vector<CompileFactsFkRelation> fk_relations;
	// Keyed by the source's qualified catalog.schema.table name. Lets join compilation reuse the
	// refresh's delta-activity counts and watermarks instead of re-querying every leaf.
	unordered_map<string, SourceDeltaActivity> delta_activity;
};

// RAII installer for `CompileFacts` on the active ClientContext. Optimizer rules receive only a
// `ClientContext &`, so the facts live on `ClientContext::registered_state` while the bind/compile is
// in flight. Without a slot, readers fall back to a default-constructed `CompileFacts`.
class CompileFactsContextSlot {
public:
	// Slot key used in `ClientContext::registered_state`.
	static constexpr const char *SLOT_KEY = "openivm_compile_facts";

	CompileFactsContextSlot(ClientContext &ctx, shared_ptr<CompileFacts> facts);
	~CompileFactsContextSlot();
	CompileFactsContextSlot(const CompileFactsContextSlot &) = delete;
	CompileFactsContextSlot &operator=(const CompileFactsContextSlot &) = delete;

	// The installed facts, or default-constructed CompileFacts without a slot (native-refresh semantics).
	static CompileFacts Get(ClientContext &ctx);
	static void MarkStoredResultDelta(ClientContext &ctx);
	bool UsesStoredResultDelta() const;

private:
	ClientContext &ctx;
	bool installed;
};

// Table function `openivm_compile_with_facts`, one row per top-level SQL statement. The signatures name
// duckdb:: types explicitly: a forward declaration in this namespace would shadow the real type.
unique_ptr<duckdb::FunctionData> OpenIvmCompileWithFactsBind(duckdb::ClientContext &context,
                                                             duckdb::TableFunctionBindInput &input,
                                                             duckdb::vector<duckdb::LogicalType> &return_types,
                                                             duckdb::vector<duckdb::Identifier> &names);
unique_ptr<duckdb::GlobalTableFunctionState> OpenIvmCompileWithFactsInit(duckdb::ClientContext &context,
                                                                         duckdb::TableFunctionInitInput &input);
void OpenIvmCompileWithFactsExecute(duckdb::ClientContext &context, duckdb::TableFunctionInput &data_p,
                                    duckdb::DataChunk &output);

} // namespace openivm
} // namespace duckdb

#endif // OPENIVM_COMPILE_FACTS_HPP
