#include "core/parser_sql_extractors.hpp"
#include "core/sql_utils.hpp"
#include "core/openivm_debug.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/collate_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

namespace duckdb {
namespace {

static SelectNode *AsSelect(QueryNode &node) {
	return node.type == QueryNodeType::SELECT_NODE ? &node.Cast<SelectNode>() : nullptr;
}

static string ExprSQL(optional_ptr<ParsedExpression> expression) {
	return expression ? expression->ToString() : "";
}

static bool ReadSource(TableRef &ref, string &table, string &alias) {
	if (ref.type != TableReferenceType::BASE_TABLE) {
		return false;
	}
	auto &base = ref.Cast<BaseTableRef>();
	if (base.at_clause || !base.column_name_alias.empty()) {
		return false;
	}
	auto unaliased = base.Copy();
	unaliased->alias.clear();
	table = unaliased->ToString();
	alias = base.alias.empty() ? base.Table().GetIdentifierName() : base.alias.GetIdentifierName();
	return true;
}

static bool ReadOutputs(SelectNode &select, vector<string> &names, vector<string> &expressions,
                        vector<vector<string>> &column_refs) {
	for (auto &expression : select.select_list) {
		if (expression->GetExpressionClass() == ExpressionClass::STAR) {
			auto &star = expression->Cast<StarExpression>();
			// The caller obtains the bound left-source columns for an unmodified star.
			return select.select_list.size() == 1 && star.ExcludeList().empty() && star.ReplaceList().empty() &&
			       star.RenameList().empty() && !star.Expression() && !star.IsColumns();
		}
		names.push_back(expression->GetName().GetIdentifierName());
		expressions.push_back(expression->ToString());
		column_refs.push_back(expression->GetExpressionClass() == ExpressionClass::COLUMN_REF
		                          ? IdentifiersToStrings(expression->Cast<ColumnRefExpression>().ColumnNames())
		                          : vector<string>());
	}
	return !names.empty();
}

static void CollectSelects(QueryNode &node, vector<SelectNode *> &result);

static void CollectSourceSelects(TableRef &ref, vector<SelectNode *> &result) {
	if (ref.type == TableReferenceType::SUBQUERY) {
		CollectSelects(*ref.Cast<SubqueryRef>().subquery->node, result);
	} else if (ref.type == TableReferenceType::JOIN) {
		auto &join = ref.Cast<JoinRef>();
		CollectSourceSelects(*join.left, result);
		CollectSourceSelects(*join.right, result);
	}
}

static void CollectSelects(QueryNode &node, vector<SelectNode *> &result) {
	if (auto select = AsSelect(node)) {
		result.push_back(select);
		CollectSourceSelects(*select->from_table, result);
	} else if (node.type == QueryNodeType::SET_OPERATION_NODE) {
		for (auto &child : node.Cast<SetOperationNode>().children) {
			CollectSelects(*child, result);
		}
	}
	for (auto &entry : node.cte_map.map) {
		CollectSelects(*entry.second->query_node, result);
	}
}

static vector<SelectNode *> Selects(QueryNode &root) {
	vector<SelectNode *> result;
	CollectSelects(root, result);
	return result;
}

static optional_ptr<FunctionExpression> MatchFunction(ParsedExpression &expression, const string &name) {
	if (expression.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return nullptr;
	}
	auto &function = expression.Cast<FunctionExpression>();
	return StringUtil::CIEquals(function.FunctionName().GetIdentifierName(), name) ? &function : nullptr;
}

static string ColumnName(const ParsedExpression &expression) {
	return expression.GetExpressionClass() == ExpressionClass::COLUMN_REF
	           ? expression.Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName()
	           : "";
}

static void Conjuncts(ParsedExpression &expression, vector<ParsedExpression *> &result) {
	if (expression.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		for (auto &child : expression.Cast<ConjunctionExpression>().GetChildren()) {
			Conjuncts(*child, result);
		}
	} else {
		result.push_back(&expression);
	}
}

static string RenameQualifier(ParsedExpression &expression, const string &table, const string &alias,
                              const string &replacement) {
	auto copy = expression.Copy();
	ParsedExpressionIterator::VisitExpressionMutable<ColumnRefExpression>(*copy, [&](ColumnRefExpression &column) {
		if (column.ColumnNames().size() > 1 &&
		    (StringUtil::CIEquals(column.ColumnNames()[column.ColumnNames().size() - 2].GetIdentifierName(), alias) ||
		     StringUtil::CIEquals(column.ColumnNames()[column.ColumnNames().size() - 2].GetIdentifierName(),
		                          SqlUtils::LastIdentifierPart(table)))) {
			column.ColumnNamesMutable() = replacement.empty()
			                                  ? vector<Identifier> {column.GetColumnName()}
			                                  : vector<Identifier> {Identifier(replacement), column.GetColumnName()};
		}
	});
	return copy->ToString();
}

static bool ReadsRelations(QueryNode &node);

// Whether an expression has a subquery that reads a relation (one that reads none is a constant).
static bool ReadsRelations(ParsedExpression &expression) {
	bool reads = false;
	ParsedExpressionIterator::VisitExpressionClassMutable(
	    expression, ExpressionClass::SUBQUERY, [&](ParsedExpression &subquery) {
		    reads = reads || ReadsRelations(*subquery.Cast<SubqueryExpression>().Subquery()->node);
	    });
	return reads;
}

static bool ReadsRelations(QueryNode &node) {
	bool reads = false;
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &child) { reads = reads || ReadsRelations(*child); },
	    [&](TableRef &ref) { reads = reads || ref.type == TableReferenceType::BASE_TABLE; });
	return reads;
}

// Calls leaf on every relation slot a query reads, through joins, FROM subqueries, expression
// subqueries and set operations; leaf may replace the slot. With on_cte, CTE bodies are visited too,
// each after on_cte receives its name.
static void ForEachRelation(QueryNode &root, const std::function<void(unique_ptr<TableRef> &)> &leaf,
                            const std::function<void(const Identifier &)> &on_cte = nullptr) {
	std::function<void(QueryNode &)> visit_node;
	std::function<void(unique_ptr<TableRef> &)> visit_ref;
	auto visit_expression = [&](ParsedExpression &expression) {
		ParsedExpressionIterator::VisitExpressionClassMutable(
		    expression, ExpressionClass::SUBQUERY,
		    [&](ParsedExpression &subquery) { visit_node(*subquery.Cast<SubqueryExpression>().Subquery()->node); });
	};
	visit_ref = [&](unique_ptr<TableRef> &ref) {
		if (ref->type == TableReferenceType::JOIN) {
			auto &join = ref->Cast<JoinRef>();
			visit_ref(join.left);
			visit_ref(join.right);
			if (join.condition) {
				visit_expression(*join.condition);
			}
		} else if (ref->type == TableReferenceType::SUBQUERY) {
			visit_node(*ref->Cast<SubqueryRef>().subquery->node);
		} else {
			leaf(ref);
		}
	};
	visit_node = [&](QueryNode &node) {
		for (auto &entry : node.cte_map.map) {
			if (on_cte) {
				on_cte(entry.first);
				visit_node(*entry.second->query_node);
			}
		}
		if (node.type == QueryNodeType::SET_OPERATION_NODE) {
			for (auto &child : node.Cast<SetOperationNode>().children) {
				visit_node(*child);
			}
		} else if (node.type == QueryNodeType::SELECT_NODE) {
			visit_ref(node.Cast<SelectNode>().from_table);
		}
		SqlUtils::ForEachNodeExpression(node, visit_expression);
	};
	visit_node(root);
}

// Replaces each plain DuckDB view a query reads, also in its expression subqueries, with the view's
// query: refresh reads the deltas of the tables under it, which a view does not have. A chain of
// views is inlined to its end; `expanding` holds the views on the current chain.
static void InlinePlainViews(QueryNode &node, const std::function<string(const string &, string &)> &view_sql,
                             case_insensitive_set_t &expanding) {
	ForEachRelation(node, [&](unique_ptr<TableRef> &ref) {
		if (ref->type != TableReferenceType::BASE_TABLE || !view_sql) {
			return;
		}
		auto &base = ref->Cast<BaseTableRef>();
		auto relation = base.Copy();
		relation->alias = Identifier();
		relation->column_name_alias.clear();
		string view_name;
		auto sql = view_sql(relation->ToString(), view_name);
		if (sql.empty()) {
			return;
		}
		auto query = SqlUtils::TryParseSelect(sql);
		if (!query || base.at_clause) {
			throw BinderException("Cannot read plain view '%s' as a semi/anti input of a materialized view",
			                      relation->ToString());
		}
		if (!expanding.insert(view_name).second) {
			throw BinderException("Plain view '%s' reads itself", view_name);
		}
		InlinePlainViews(*query->node, view_sql, expanding);
		expanding.erase(view_name);
		auto inlined = make_uniq<SubqueryRef>(std::move(query), base.alias.empty() ? base.Table() : base.alias);
		inlined->column_name_alias = base.column_name_alias;
		ref = std::move(inlined);
	});
}

static void InlinePlainViews(QueryNode &node, const std::function<string(const string &, string &)> &view_sql) {
	case_insensitive_set_t expanding;
	InlinePlainViews(node, view_sql, expanding);
}

// Whether any expression of a SELECT (not its FROM tree) reads a relation through a subquery.
static bool ExpressionsReadRelations(SelectNode &select) {
	bool reads = false;
	SqlUtils::ForEachNodeExpression(select,
	                                [&](ParsedExpression &expression) { reads = reads || ReadsRelations(expression); });
	return reads;
}

static void CollectAliases(TableRef &ref, case_insensitive_set_t &aliases) {
	if (ref.type == TableReferenceType::JOIN) {
		CollectAliases(*ref.Cast<JoinRef>().left, aliases);
		CollectAliases(*ref.Cast<JoinRef>().right, aliases);
	} else if (!ref.alias.empty()) {
		aliases.insert(ref.alias.GetIdentifierName());
	} else if (ref.type == TableReferenceType::BASE_TABLE) {
		aliases.insert(ref.Cast<BaseTableRef>().Table().GetIdentifierName());
	}
}

// The FROM-tree relation named relation, or the whole tree when relation is empty.
static TableRef *StarSource(TableRef &ref, const string &relation) {
	if (relation.empty()) {
		return &ref;
	}
	if (ref.type == TableReferenceType::JOIN) {
		auto left = StarSource(*ref.Cast<JoinRef>().left, relation);
		return left ? left : StarSource(*ref.Cast<JoinRef>().right, relation);
	}
	case_insensitive_set_t aliases;
	CollectAliases(ref, aliases);
	return aliases.count(relation) ? &ref : nullptr;
}

// SELECT * over a FROM tree as qualified column references, so that same-named columns of
// joined relations stay apart. USING columns appear once.
static bool ExpandStar(TableRef &ref, const std::function<vector<string>(const string &)> &table_columns,
                       vector<string> &exprs, vector<string> &names) {
	if (ref.type == TableReferenceType::JOIN) {
		auto &join = ref.Cast<JoinRef>();
		vector<string> right_exprs;
		vector<string> right_names;
		if (join.ref_type == JoinRefType::NATURAL || !ExpandStar(*join.left, table_columns, exprs, names) ||
		    !ExpandStar(*join.right, table_columns, right_exprs, right_names)) {
			return false;
		}
		auto left_count = names.size();
		for (idx_t i = 0; i < right_names.size(); i++) {
			if (std::none_of(join.using_columns.begin(), join.using_columns.end(), [&](const Identifier &column) {
				    return StringUtil::CIEquals(column.GetIdentifierName(), right_names[i]);
			    })) {
				exprs.push_back(right_exprs[i]);
				names.push_back(right_names[i]);
				continue;
			}
			// A USING column appears once, merged as DuckDB merges it: the left value, the right one
			// for a RIGHT join, and the first non-NULL of both for a FULL join.
			for (idx_t j = 0; j < left_count; j++) {
				if (!StringUtil::CIEquals(names[j], right_names[i])) {
					continue;
				}
				if (join.type == JoinType::RIGHT) {
					exprs[j] = right_exprs[i];
				} else if (join.type == JoinType::OUTER) {
					exprs[j] = "COALESCE(" + exprs[j] + ", " + right_exprs[i] + ")";
				}
				break;
			}
		}
		return true;
	}
	case_insensitive_set_t aliases;
	CollectAliases(ref, aliases);
	if (aliases.size() != 1) {
		return false;
	}
	for (auto &name : table_columns(ref.ToString())) {
		exprs.push_back(SqlUtils::QuoteIdentifier(*aliases.begin()) + "." + SqlUtils::QuoteIdentifier(name));
		names.push_back(name);
	}
	return true;
}

} // namespace

bool ExtractInnerDistinct(const string &sql, vector<string> &out_cols) {
	auto statement = SqlUtils::TryParseSelect(sql);
	if (!statement) {
		return false;
	}
	SelectNode *distinct = nullptr;
	for (auto select : Selects(*statement->node)) {
		for (auto &modifier : select->modifiers) {
			if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
				if (distinct || !modifier->Cast<DistinctModifier>().distinct_on_targets.empty()) {
					return false;
				}
				distinct = select;
			}
		}
	}
	if (!distinct || !distinct->groups.group_expressions.empty() || distinct->having) {
		return false;
	}
	// The bound input resolver handles projections, filters and limits in unary
	// source subqueries too; do not reject them before it can inspect the plan.
	auto source = distinct->from_table.get();
	while (source->type == TableReferenceType::SUBQUERY) {
		auto select = AsSelect(*source->Cast<SubqueryRef>().subquery->node);
		if (!select) {
			return false;
		}
		source = select->from_table.get();
	}
	string table, alias;
	if (!ReadSource(*source, table, alias)) {
		return false;
	}
	for (auto &expression : distinct->select_list) {
		if (expression->GetExpressionClass() == ExpressionClass::STAR) {
			return false;
		}
		out_cols.push_back(expression->GetName().GetIdentifierName());
	}
	QueryResult::DeduplicateColumns(out_cols);
	OPENIVM_DEBUG_PRINT("[EXTRACT] Parsed inner DISTINCT from %s\n", table.c_str());
	return !out_cols.empty();
}

static SelectNode *FindDistinctRepresentativeInput(QueryNode &query, idx_t columns) {
	SelectNode *distinct = nullptr;
	for (auto select : Selects(query)) {
		// Repeated DISTINCT expressions retain separate output positions, while
		// the parser deduplicates GROUP BY keys. A hidden count_star may follow.
		if (select->select_list.size() < columns) {
			continue;
		}
		bool groups_only = true;
		for (idx_t i = 0; i < columns; i++) {
			auto &expression = select->select_list[i];
			groups_only &= std::any_of(select->groups.group_expressions.begin(), select->groups.group_expressions.end(),
			                           [&](const auto &group) { return expression->Equals(*group); });
		}
		for (auto &group : select->groups.group_expressions) {
			bool projected = false;
			for (idx_t i = 0; i < columns; i++) {
				projected |= select->select_list[i]->Equals(*group);
			}
			groups_only &= projected;
		}
		for (idx_t i = columns; i < select->select_list.size(); i++) {
			auto count = MatchFunction(*select->select_list[i], "count_star");
			groups_only &= count && count->GetArguments().empty() && !count->Filter();
		}
		if (!groups_only) {
			continue;
		}
		if (distinct) {
			throw InternalException("Ambiguous DISTINCT representative input");
		}
		distinct = select;
	}
	return distinct;
}

vector<string> ReadDistinctRepresentativeCollations(const string &sql, idx_t columns) {
	if (sql.find("COLLATE") == string::npos && sql.find("collate") == string::npos) {
		return {};
	}
	auto statement = SqlUtils::TryParseSelect(sql);
	auto *distinct = statement ? FindDistinctRepresentativeInput(*statement->node, columns) : nullptr;
	if (!distinct) {
		return {};
	}
	vector<string> collations(columns);
	bool found = false;
	for (idx_t i = 0; i < columns; i++) {
		auto *expression = distinct->select_list[i].get();
		while (expression->GetExpressionClass() == ExpressionClass::CAST &&
		       StringUtil::CIEquals(expression->Cast<CastExpression>().TargetType().ToString(), "VARCHAR")) {
			expression = expression->Cast<CastExpression>().ChildMutable().get();
		}
		if (expression->GetExpressionClass() == ExpressionClass::COLLATE) {
			collations[i] = expression->Cast<CollateExpression>().Collation();
			found = true;
		}
	}
	return found ? std::move(collations) : vector<string>();
}

string UseDistinctRepresentatives(const string &sql, const RefreshMetadata::DistinctAuxMeta &meta,
                                  const string &aux_table) {
	const auto count_column = SqlUtils::QuoteIdentifier(meta.InternalColumn("_count"));
	const auto &columns = meta.representative_input ? meta.selected_source_columns : meta.cols;
	auto statement = SqlUtils::TryParseSelect(sql);
	D_ASSERT(statement);
	auto *distinct = FindDistinctRepresentativeInput(*statement->node, columns.size());
	if (!distinct) {
		throw InternalException("Missing DISTINCT representative input");
	}
	vector<string> outputs;
	auto sign_counts = RefreshMetadata::DistinctSignCountColumns(meta);
	for (idx_t i = 0; i < columns.size(); i++) {
		auto value = meta.representative_input ? meta.RepresentativeKey(i) : SqlUtils::QuoteIdentifier(columns[i]);
		for (const auto &entry : sign_counts) {
			if (entry.first == columns[i]) {
				value =
				    SqlUtils::FloatingRepresentativeSQL(value, SqlUtils::QuoteIdentifier(entry.second), count_column);
			}
		}
		outputs.push_back(value + " AS " +
		                  SqlUtils::QuoteIdentifier(distinct->select_list[i]->GetName().GetIdentifierName()));
	}
	for (idx_t i = columns.size(); i < distinct->select_list.size(); i++) {
		outputs.push_back(count_column + " AS " +
		                  SqlUtils::QuoteIdentifier(distinct->select_list[i]->GetName().GetIdentifierName()));
	}
	auto replacement = SqlUtils::TryParseSelect(
	    "SELECT " + StringUtil::Join(outputs, ", ") + " FROM " + aux_table + " WHERE " + count_column + " > 0" +
	    (meta.representative_input ? " AND " + SqlUtils::QuoteIdentifier(meta.InternalColumn("openivm_selected"))
	                               : ""));
	auto &selected = replacement->node->Cast<SelectNode>();
	distinct->select_list = std::move(selected.select_list);
	distinct->from_table = std::move(selected.from_table);
	distinct->where_clause = std::move(selected.where_clause);
	distinct->groups = std::move(selected.groups);
	OPENIVM_DEBUG_PRINT("[CREATE/REFRESH] Reading DISTINCT representatives from %s\n", aux_table.c_str());
	return statement->ToString();
}

bool ExtractCountDistinctAggregate(const string &sql, const vector<string> &group_columns,
                                   const vector<string> &output_names, CountDistinctExtract &out) {
	auto statement = SqlUtils::TryParseSelect(sql);
	auto select = statement ? AsSelect(*statement->node) : nullptr;
	string alias;
	if (!select || group_columns.empty() || select->groups.group_expressions.size() != group_columns.size() ||
	    !ReadSource(*select->from_table, out.source, alias)) {
		return false;
	}
	idx_t count_index = DConstants::INVALID_INDEX;
	for (idx_t i = 0; i < select->select_list.size(); i++) {
		auto count = MatchFunction(*select->select_list[i], "count");
		if (!count) {
			continue;
		}
		if (count_index != DConstants::INVALID_INDEX || !count->Distinct() || count->GetArguments().size() != 1 ||
		    count->Filter()) {
			return false;
		}
		count_index = i;
		out.distinct_expr = count->GetArguments()[0].GetExpression().ToString();
		out.distinct_col = ColumnName(count->GetArguments()[0].GetExpression());
		if (out.distinct_col.empty()) {
			out.distinct_col = "openivm_distinct_value";
		}
	}
	if (count_index == DConstants::INVALID_INDEX || count_index >= output_names.size()) {
		return false;
	}
	out.output_col = output_names[count_index];
	out.filter = ExprSQL(select->where_clause);
	for (auto &group : select->groups.group_expressions) {
		out.group_exprs.push_back(group->ToString());
	}
	return true;
}

bool ExtractFilteredGroupCount(const string &sql, const vector<string> &output_names, FilteredGroupCountExtract &out) {
	auto statement = SqlUtils::TryParseSelect(sql);
	if (!statement || output_names.size() != 1) {
		return false;
	}
	auto selects = Selects(*statement->node);
	bool has_count = false;
	for (auto select : selects) {
		for (auto &expression : select->select_list) {
			has_count |= bool(MatchFunction(*expression, "count_star"));
		}
	}
	if (!has_count) {
		return false;
	}
	for (auto select : selects) {
		if (select->select_list.size() != 2 || select->groups.group_expressions.size() != 1) {
			continue;
		}
		string alias;
		if (!ReadSource(*select->from_table, out.source, alias)) {
			continue;
		}
		for (idx_t i = 0; i < 2; i++) {
			auto sum = MatchFunction(*select->select_list[i], "sum");
			if (!sum || sum->GetArguments().size() != 1 || sum->Distinct() || sum->Filter()) {
				continue;
			}
			out.group_col = ColumnName(*select->select_list[1 - i]);
			out.sum_col = ColumnName(sum->GetArguments()[0].GetExpression());
			out.sum_alias = select->select_list[i]->GetName().GetIdentifierName();
			if (out.group_col.empty() || out.sum_col.empty() ||
			    !StringUtil::CIEquals(ColumnName(*select->groups.group_expressions[0]), out.group_col)) {
				return false;
			}
			for (auto outer : selects) {
				if (!outer->where_clause || outer->where_clause->GetExpressionClass() != ExpressionClass::COMPARISON) {
					continue;
				}
				auto &comparison = outer->where_clause->Cast<ComparisonExpression>();
				if (!StringUtil::CIEquals(ColumnName(*comparison.LeftMutable()), out.sum_alias) ||
				    (comparison.GetExpressionType() != ExpressionType::COMPARE_LESSTHAN &&
				     comparison.GetExpressionType() != ExpressionType::COMPARE_GREATERTHAN) ||
				    comparison.Right().GetExpressionClass() != ExpressionClass::CONSTANT) {
					continue;
				}
				auto value = comparison.Right().Cast<ConstantExpression>().GetLiteral().ToValue();
				if (value.IsNull() || !value.type().IsNumeric() || value.GetValue<double>() != 0) {
					return false;
				}
				out.comparison_op = ExpressionTypeToOperator(comparison.GetExpressionType());
				out.threshold_sql = comparison.Right().ToString();
				out.output_col = output_names[0];
				out.filter = select->where_clause ? RenameQualifier(*select->where_clause, out.source, alias, "") : "";
				return true;
			}
		}
	}
	return false;
}

bool RewriteProjectedExistsLookups(SelectStatement &statement, const DescribeLookupSource &describe) {
	auto select = AsSelect(*statement.node);
	if (!select || !select->from_table || select->from_table->sample || !select->modifiers.empty() ||
	    !select->groups.grouping_sets.empty() || select->aggregate_handling != AggregateHandling::STANDARD_HANDLING ||
	    select->having || select->qualify || select->sample) {
		return false;
	}
	string unused_table, left_alias;
	if (!ReadSource(*select->from_table, unused_table, left_alias)) {
		if (select->from_table->type != TableReferenceType::SUBQUERY || select->from_table->alias.empty()) {
			return false;
		}
		left_alias = select->from_table->alias.GetIdentifierName();
	}
	struct Lookup {
		ParsedExpression &projection;
		CaseCheck &check;
		SelectNode &right;
		const ColumnRefExpression &left_key;
		const ColumnRefExpression &right_key;
	};
	vector<Lookup> lookups;
	vector<StarExpression *> stars;
	for (auto &expression : select->select_list) {
		if (expression->GetExpressionClass() == ExpressionClass::STAR) {
			auto &star = expression->Cast<StarExpression>();
			if (star.IsColumns() || star.Expression() || !star.ExcludeList().empty() || !star.ReplaceList().empty() ||
			    !star.RenameList().empty()) {
				return false;
			}
			if (star.RelationName().empty()) {
				stars.push_back(&star);
			}
			continue;
		}
		idx_t subqueries = 0;
		ParsedExpressionIterator::VisitExpression<SubqueryExpression>(
		    *expression, [&](const SubqueryExpression &) { subqueries++; });
		if (!subqueries) {
			continue;
		}
		if (subqueries != 1 || expression->GetExpressionClass() != ExpressionClass::CASE) {
			return false;
		}
		auto &checks = expression->Cast<CaseExpression>().CaseChecksMutable();
		if (checks.size() != 1 || checks[0].when_expr->GetExpressionClass() != ExpressionClass::SUBQUERY) {
			return false;
		}
		auto &exists = checks[0].when_expr->Cast<SubqueryExpression>();
		if (exists.GetSubqueryType() != SubqueryType::EXISTS) {
			return false;
		}
		auto right = AsSelect(*exists.Subquery()->node);
		if (!right || !right->from_table || right->from_table->sample || !right->where_clause ||
		    right->where_clause->GetExpressionType() != ExpressionType::COMPARE_EQUAL || !right->modifiers.empty() ||
		    !right->groups.grouping_sets.empty() || right->aggregate_handling != AggregateHandling::STANDARD_HANDLING ||
		    right->having || right->qualify || right->sample || !right->cte_map.map.empty() ||
		    right->select_list.size() != 1 ||
		    right->select_list[0]->GetExpressionClass() != ExpressionClass::CONSTANT) {
			return false;
		}
		string right_alias;
		if (!ReadSource(*right->from_table, unused_table, right_alias) ||
		    StringUtil::CIEquals(left_alias, right_alias)) {
			return false;
		}
		auto &comparison = right->where_clause->Cast<ComparisonExpression>();
		auto qualified_key = [](const ParsedExpression &expr, const string &alias) -> const ColumnRefExpression * {
			if (expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
				return nullptr;
			}
			auto &column = expr.Cast<ColumnRefExpression>();
			const auto &names = column.ColumnNames();
			return names.size() == 2 && StringUtil::CIEquals(names.front().GetIdentifierName(), alias) ? &column
			                                                                                           : nullptr;
		};
		const ParsedExpression *lhs = &comparison.Left();
		const ParsedExpression *rhs = &comparison.Right();
		if (!qualified_key(*lhs, left_alias)) {
			std::swap(lhs, rhs);
		}
		auto left_key = qualified_key(*lhs, left_alias);
		auto right_key = qualified_key(*rhs, right_alias);
		if (!left_key || !right_key) {
			return false;
		}
		lookups.push_back({*expression, checks[0], *right, *left_key, *right_key});
	}
	if (lookups.empty()) {
		return false;
	}
	case_insensitive_set_t referenced_names;
	auto record_names = [&](const ParsedExpression &expr) {
		ParsedExpressionIterator::VisitExpression<ColumnRefExpression>(expr, [&](const ColumnRefExpression &column) {
			for (auto &part : column.ColumnNames()) {
				referenced_names.insert(part.GetIdentifierName());
			}
		});
	};
	for (auto &expression : select->select_list) {
		record_names(*expression);
	}
	if (select->where_clause) {
		bool has_subquery = false;
		ParsedExpressionIterator::VisitExpression<SubqueryExpression>(
		    *select->where_clause, [&](const SubqueryExpression &) { has_subquery = true; });
		if (has_subquery) {
			return false;
		}
		record_names(*select->where_clause);
	}
	const auto left_types = describe(*select, *select->from_table);
	for (auto &lookup : lookups) {
		const auto right_types = describe(*select, *lookup.right.from_table);
		// A local struct field reference can take precedence over the correlated qualifier.
		if (right_types.count(left_alias)) {
			return false;
		}
		auto left = left_types.find(lookup.left_key.GetColumnName().GetIdentifierName());
		auto right = right_types.find(lookup.right_key.GetColumnName().GetIdentifierName());
		// DISTINCT must use the same equality as the join. Implicit coercion can
		// map distinct source keys such as '01' and '1' to the same match.
		if (left == left_types.end() || right == right_types.end() || left->second != right->second ||
		    (!left->second.IsIntegral() &&
		     (left->second.id() != LogicalTypeId::VARCHAR || !StringType::GetCollation(left->second).empty()))) {
			return false;
		}
	}
	for (auto star : stars) {
		star->RelationNameMutable() = Identifier(left_alias);
	}
	idx_t next_lookup = 0;
	for (auto &lookup : lookups) {
		string name;
		do {
			name = "openivm_exists_lookup_" + to_string(next_lookup++);
		} while (StringUtil::CIEquals(name, left_alias) || left_types.count(name) || referenced_names.count(name));
		Identifier key_name(name);
		auto keys = make_uniq<SelectNode>();
		keys->from_table = lookup.right.from_table->Copy();
		auto key = lookup.right_key.Copy();
		key->SetAlias(key_name);
		keys->select_list.push_back(std::move(key));
		keys->modifiers.push_back(make_uniq<DistinctModifier>());
		auto key_stmt = make_uniq<SelectStatement>();
		key_stmt->node = std::move(keys);
		auto joined_key = make_uniq<ColumnRefExpression>(key_name, key_name);
		auto join = make_uniq<JoinRef>();
		join->type = JoinType::LEFT;
		join->left = std::move(select->from_table);
		join->right = make_uniq<SubqueryRef>(std::move(key_stmt), key_name);
		join->condition =
		    make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, lookup.left_key.Copy(), joined_key->Copy());
		select->from_table = std::move(join);
		auto present = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL);
		present->GetChildrenMutable().push_back(std::move(joined_key));
		lookup.projection.SetAlias(lookup.projection.GetName());
		lookup.check.when_expr = std::move(present);
	}
	OPENIVM_DEBUG_PRINT("[CREATE MV] Rewrote %zu projected EXISTS lookups to distinct-key LEFT joins\n",
	                    lookups.size());
	return true;
}

static bool InlineCommonTableExpressions(QueryNode &node);
