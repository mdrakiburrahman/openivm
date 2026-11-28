#ifndef REFRESH_HPP
#define REFRESH_HPP

#pragma once

#include "duckdb.hpp"
#include "core/openivm_constants.hpp"

namespace duckdb {

// Generates refresh SQL for each view (including cascaded views) and executes it.
// The caller must own the database-wide OpenIVM mutation gate.
void UpsertDeltaQueriesLocked(ClientContext &context, const FunctionParameters &parameters);
string TransactionalRefreshQuery(ClientContext &context, const FunctionParameters &parameters);
string RefreshPipelineQuery(ClientContext &context, const FunctionParameters &parameters);
// SET openivm_internal_restore_collation = id: where a refresh program returned to the caller's transaction
// switches back from a view's creation-time collation to the caller's. A SET is the one statement such a
// program can run between others that both returns no rows and runs code when it executes.
constexpr const char *RESTORE_COLLATION_SETTING = "openivm_internal_restore_collation";
void RestoreCollationSetting(ClientContext &context, SetScope scope, Value &parameter);

} // namespace duckdb

#endif // REFRESH_HPP
