#include "internal.h"
#include <db/common/error.h>
#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{

using namespace db;
using namespace db::planner_detail;

// ---------- G4 / G5 helpers: index matching and safe graph rewrites ----------

comparison_operator flip_comparison(comparison_operator op) noexcept
{
    switch (op)
    {
        case comparison_operator::less: return comparison_operator::greater;
        case comparison_operator::less_equal: return comparison_operator::greater_equal;
        case comparison_operator::greater: return comparison_operator::less;
        case comparison_operator::greater_equal: return comparison_operator::less_equal;
        case comparison_operator::equal: return comparison_operator::equal;
        case comparison_operator::not_equal: return comparison_operator::not_equal;
    }
    return op;
}

bool is_index_bound_op(comparison_operator op) noexcept
{
    return op == comparison_operator::equal ||
           op == comparison_operator::less ||
           op == comparison_operator::less_equal ||
           op == comparison_operator::greater ||
           op == comparison_operator::greater_equal;
}

void flatten_and_terms(const query_graph& graph, node_id id, std::vector<node_id>& out)
{
    if (const auto* conj = graph.at(id).get_if<and_node>())
    {
        for (node_id term : conj->terms)
            flatten_and_terms(graph, term, out);
    }
    else
    {
        out.push_back(id);
    }
}

bool id_in_list(const std::vector<node_id>& list, node_id target) noexcept
{
    for (node_id item : list)
        if (item.value == target.value)
            return true;
    return false;
}

struct raw_key_bound
{
    std::size_t table_ordinal = 0;
    comparison_operator operation = comparison_operator::equal;
    node_id operand;
};

struct ranked_index_match
{
    index_access access;
    bool full_equality = false;
    std::size_t eq_prefix = 0;
    int range_score = 0; // 2: lower+upper, 1: one-sided, 0: none
};

bool is_better_index_match(const ranked_index_match& candidate, const ranked_index_match& best) noexcept
{
    if (candidate.full_equality != best.full_equality)
        return candidate.full_equality;
    if (candidate.eq_prefix != best.eq_prefix)
        return candidate.eq_prefix > best.eq_prefix;
    if (candidate.range_score != best.range_score)
        return candidate.range_score > best.range_score;
    return candidate.access.index.id < best.access.index.id;
}

void validate_access_context(const query_plan& plan, const plan_analysis& analysis,
                             const access_context& context,
                             const optimizer_options& optimization,
                             const planner_options& options)
{
    if (!legal_option(options) || !legal_optimizer_option(optimization))
        throw db_error(error_code::invalid_argument, "invalid access selection options");
    if (plan.queries.size() != analysis.queries.size() || context.query.value >= plan.queries.size())
        throw db_error(error_code::internal_error, "invalid query or analysis dimensions");
    const query_graph& graph = plan.queries[context.query.value];
    const query_analysis& qfacts = analysis.queries[context.query.value];
    if (graph.nodes.size() != qfacts.nodes.size())
        throw db_error(error_code::internal_error, "analysis node count mismatch");
    if (!graph.at(context.scan).is<scan_node>())
        throw db_error(error_code::internal_error, "access_context.scan is not a scan_node");
    if (context.filter.value != invalid_graph_id && !graph.at(context.filter).is<filter_node>())
        throw db_error(error_code::internal_error, "access_context.filter is not a filter_node");
    for (node_id row_id : context.available_rows)
    {
        if (!graph.at(row_id).is_relation() || row_id.value == context.scan.value)
            throw db_error(error_code::internal_error, "invalid available_rows entry in access_context");
    }
}

// Validate index against scan's table snapshot and organize safe bounds into an index_access.
std::optional<ranked_index_match> match_index_from_bounds(
    const scan_node& scan,
    const index_schema& index,
    const std::vector<raw_key_bound>& bounds,
    bool require_all_keys_not_null,
    const optimizer_options& optimization)
{
    const table_schema& table = scan.table.schema;
    if (index.id == invalid_index_id || index.id == 0)
        throw db_error(error_code::internal_error, "invalid index ID");
    const auto found = std::find_if(table.indexes.begin(), table.indexes.end(),
        [&](const index_schema& item) { return item.id == index.id; });
    if (found == table.indexes.end() ||
        found->name != index.name || found->columns != index.columns ||
        found->origin != index.origin || found->file_path != index.file_path ||
        found->null_policy != index.null_policy || found->state != index.state)
        throw db_error(error_code::internal_error, "index snapshot differs from scan table");

    if (index.state != index_state::ready ||
        index.null_policy != index_null_policy::skip_nulls ||
        index.columns.empty() || bounds.empty())
        return std::nullopt;

    std::vector<std::size_t> key_ordinals(index.columns.size(), 0);
    std::vector<bool> key_nullable(index.columns.size(), true);
    for (std::size_t k = 0; k < index.columns.size(); ++k)
    {
        const column_id cid = index.columns[k];
        const auto col = std::find_if(table.columns.begin(), table.columns.end(),
            [&](const column_schema& item) { return item.id == cid; });
        if (cid == invalid_column_id || cid == 0 || col == table.columns.end())
            throw db_error(error_code::internal_error, "index references unknown table column");
        if (col->type != data_type::INT)
            return std::nullopt; // Only INT keys are matched for index access.
        key_ordinals[k] = col->ordinal;
        key_nullable[k] = nullable(table, *col);
        if (require_all_keys_not_null && key_nullable[k])
            return std::nullopt; // Cannot risk skip_nulls hiding a row before a later may_raise term.
    }

    std::vector<std::vector<index_condition>> by_key(index.columns.size());
    for (const raw_key_bound& b : bounds)
    {
        if (!is_index_bound_op(b.operation))
            continue;
        for (std::size_t k = 0; k < index.columns.size(); ++k)
            if (key_ordinals[k] == b.table_ordinal)
                by_key[k].push_back(index_condition{k, b.operation, b.operand});
    }

    std::vector<index_condition> selected;
    std::vector<bool> constrained(index.columns.size(), false);
    std::size_t eq_prefix = 0;
    int range_score = 0;

    for (std::size_t k = 0; k < index.columns.size(); ++k)
    {
        if (by_key[k].empty())
            break;

        bool has_eq = false;
        bool has_lower = false;
        bool has_upper = false;
        for (const index_condition& c : by_key[k])
        {
            if (c.operation == comparison_operator::equal)
                has_eq = true;
            else if (c.operation == comparison_operator::greater ||
                     c.operation == comparison_operator::greater_equal)
                has_lower = true;
            else if (c.operation == comparison_operator::less ||
                     c.operation == comparison_operator::less_equal)
                has_upper = true;
        }

        for (const index_condition& c : by_key[k])
        {
            if (selected.size() >= optimization.max_index_ranges)
                break;
            selected.push_back(c);
        }
        constrained[k] = true;

        if (has_eq)
        {
            ++eq_prefix;
        }
        else
        {
            range_score = (has_lower && has_upper) ? 2 : ((has_lower || has_upper) ? 1 : 0);
            break; // Range on key k terminates equality prefix.
        }
    }

    if (selected.empty())
        return std::nullopt;

    // Prove skip_nulls completeness: every unconstrained key column must be NOT NULL.
    for (std::size_t k = 0; k < index.columns.size(); ++k)
        if (!constrained[k] && key_nullable[k])
            return std::nullopt;

    ranked_index_match match;
    match.access.index = index;
    match.access.conditions = std::move(selected);
    match.full_equality = (eq_prefix == index.columns.size());
    match.eq_prefix = eq_prefix;
    match.range_score = range_score;
    return match;
}

bool operand_is_safe_int(const query_graph& graph, const query_analysis& qfacts,
                         node_id operand, node_id target_scan,
                         const std::vector<node_id>& available_rows)
{
    const graph_node& node = graph.at(operand);
    if (!node.is_scalar() || node.is_subquery())
        return false;
    if (node.output->get<scalar_output>().type != data_type::INT)
        return false;
    const node_dependencies& deps = qfacts.nodes[operand.value];
    if (deps.may_raise || deps.contains_subquery)
        return false;
    for (node_id r : deps.rows)
    {
        if (r.value == target_scan.value || !id_in_list(available_rows, r))
            return false;
    }
    return true;
}

std::optional<ranked_index_match> match_index_internal(
    const query_plan& plan, const plan_analysis& analysis,
    const access_context& context, const index_schema& index,
    const optimizer_options& optimization, const planner_options& options)
{
    validate_access_context(plan, analysis, context, optimization, options);
    const query_graph& graph = plan.queries[context.query.value];
    const query_analysis& qfacts = analysis.queries[context.query.value];
    const scan_node& scan = graph.at(context.scan).get<scan_node>();

    // Always validate index snapshot against scan table even when filter is absent.
    if (context.filter.value == invalid_graph_id)
        return match_index_from_bounds(scan, index, {}, false, optimization);

    const filter_node& flt = graph.at(context.filter).get<filter_node>();
    std::vector<node_id> conjuncts;
    flatten_and_terms(graph, flt.condition, conjuncts);

    // Locate the first conjunct that may raise an expression error. Only terms strictly
    // before it whose operands are both NOT NULL are guaranteed to short-circuit to false
    // (never unknown) on skipped rows without altering error timing.
    std::size_t first_may_raise = conjuncts.size();
    for (std::size_t i = 0; i < conjuncts.size(); ++i)
    {
        if (qfacts.nodes[conjuncts[i].value].may_raise)
        {
            first_may_raise = i;
            break;
        }
    }
    const bool has_later_error = (first_may_raise < conjuncts.size());

    std::vector<raw_key_bound> bounds;
    for (std::size_t i = 0; i < first_may_raise; ++i)
    {
        const node_id term = conjuncts[i];
        const auto* cmp = graph.at(term).get_if<comparison_node>();
        if (!cmp || !is_index_bound_op(cmp->operation))
            continue;

        const auto* lcol = graph.at(cmp->left).get_if<column_node>();
        const auto* rcol = graph.at(cmp->right).get_if<column_node>();

        if (lcol && lcol->input.value == context.scan.value &&
            operand_is_safe_int(graph, qfacts, cmp->right, context.scan, context.available_rows))
        {
            if (has_later_error &&
                (graph.at(cmp->left).output->get<scalar_output>().nullable ||
                 graph.at(cmp->right).output->get<scalar_output>().nullable))
                continue;
            bounds.push_back({lcol->ordinal, cmp->operation, cmp->right});
        }
        else if (rcol && rcol->input.value == context.scan.value &&
                 operand_is_safe_int(graph, qfacts, cmp->left, context.scan, context.available_rows))
        {
            if (has_later_error &&
                (graph.at(cmp->left).output->get<scalar_output>().nullable ||
                 graph.at(cmp->right).output->get<scalar_output>().nullable))
                continue;
            bounds.push_back({rcol->ordinal, flip_comparison(cmp->operation), cmp->left});
        }
    }

    return match_index_from_bounds(scan, index, bounds, has_later_error, optimization);
}

std::size_t count_total_nodes(const query_plan& plan) noexcept
{
    std::size_t total = 0;
    for (const auto& q : plan.queries)
        total += q.nodes.size();
    return total;
}

void remap_node_edges(graph_node& node, const std::vector<node_id>& map)
{
    const auto remap = [&](node_id& id) { id = map[id.value]; };
    switch (node.kind())
    {
        case node_kind::literal:
        case node_kind::truth_literal:
        case node_kind::parameter:
        case node_kind::scan:
            break;
        case node_kind::column:
            remap(node.get<column_node>().input);
            break;
        case node_kind::comparison:
        {
            auto& c = node.get<comparison_node>();
            remap(c.left);
            remap(c.right);
            break;
        }
        case node_kind::null_check:
            remap(node.get<null_check_node>().input);
            break;
        case node_kind::like:
            remap(node.get<like_node>().input);
            break;
        case node_kind::in_values:
            remap(node.get<in_values_node>().input);
            break;
        case node_kind::logical_and:
            for (node_id& t : node.get<and_node>().terms)
                remap(t);
            break;
        case node_kind::scalar_subquery:
            for (node_id& a : node.get<scalar_subquery_node>().call.arguments)
                remap(a);
            break;
        case node_kind::in_subquery:
        {
            auto& in = node.get<in_subquery_node>();
            remap(in.input);
            for (node_id& a : in.call.arguments)
                remap(a);
            break;
        }
        case node_kind::join:
        {
            auto& j = node.get<join_node>();
            remap(j.left);
            remap(j.right);
            break;
        }
        case node_kind::filter:
        {
            auto& f = node.get<filter_node>();
            remap(f.input);
            remap(f.condition);
            break;
        }
        case node_kind::project:
        {
            auto& p = node.get<project_node>();
            remap(p.input);
            for (node_id& c : p.columns)
                remap(c);
            break;
        }
        case node_kind::aggregate:
        {
            auto& a = node.get<aggregate_node>();
            remap(a.input);
            if (a.group_key)
                remap(*a.group_key);
            for (auto& term : a.aggregates)
                if (term.argument)
                    remap(*term.argument);
            for (node_id& dep : a.dependent_columns)
                remap(dep);
            break;
        }
        case node_kind::sort:
        {
            auto& s = node.get<sort_node>();
            remap(s.input);
            remap(s.key);
            break;
        }
        case node_kind::limit:
            remap(node.get<limit_node>().input);
            break;
    }
}

// Keep only nodes reachable from graph.result, assigning dense local node_ids.
void compact_query_graph(query_graph& graph)
{
    const std::size_t n = graph.nodes.size();
    std::vector<unsigned char> reachable(n, 0);
    std::vector<std::size_t> stack;
    stack.push_back(graph.result.value);
    reachable[graph.result.value] = 1;

    while (!stack.empty())
    {
        const std::size_t cur = stack.back();
        stack.pop_back();
        for_each_child(*graph.nodes[cur], [&](node_id child) {
            if (!reachable[child.value])
            {
                reachable[child.value] = 1;
                stack.push_back(child.value);
            }
        });
    }

    std::vector<node_id> map(n);
    std::vector<std::unique_ptr<graph_node>> compacted;
    compacted.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (!reachable[i])
            continue;
        map[i] = node_id{compacted.size()};
        compacted.push_back(std::move(graph.nodes[i]));
    }
    for (auto& ptr : compacted)
        remap_node_edges(*ptr, map);
    graph.result = map[graph.result.value];
    graph.nodes = std::move(compacted);
}

std::vector<node_id> find_stream_consumers(const query_graph& graph)
{
    std::vector<node_id> consumer(graph.nodes.size());
    for (std::size_t i = 0; i < graph.nodes.size(); ++i)
    {
        const graph_node& node = *graph.nodes[i];
        if (!node.is_relation())
            continue;
        for_each_child(node, [&](node_id child) {
            if (graph.nodes[child.value]->is_relation())
                consumer[child.value] = node_id{i};
        });
    }
    return consumer;
}

std::unique_ptr<node_output> clone_output_descriptor(const node_output& out)
{
    if (const auto* s = out.get_if<scalar_output>())
    {
        auto copy = std::make_unique<scalar_output>();
        copy->type = s->type;
        copy->nullable = s->nullable;
        return copy;
    }
    if (out.is<truth_output>())
        return std::make_unique<truth_output>();
    const auto& r = out.get<rows_output>();
    auto copy = std::make_unique<rows_output>();
    copy->columns = r.columns;
    return copy;
}

void collect_expr_column_ordinals(const query_graph& graph, node_id expr, node_id target_rel,
                                  std::vector<std::size_t>& ordinals)
{
    const graph_node& node = graph.at(expr);
    if (const auto* col = node.get_if<column_node>())
    {
        if (col->input.value == target_rel.value)
            ordinals.push_back(col->ordinal);
        return;
    }
    if (node.is_relation())
        return;
    for_each_child(node, [&](node_id child) {
        collect_expr_column_ordinals(graph, child, target_rel, ordinals);
    });
}

std::size_t count_expr_nodes(const query_graph& graph, node_id expr)
{
    const graph_node& node = graph.at(expr);
    if (node.is_relation())
        return 0;
    std::size_t total = 1;
    for_each_child(node, [&](node_id child) {
        total += count_expr_nodes(graph, child);
    });
    return total;
}

// Clone a subquery-free expression tree, rebinding column_nodes from old_rel to new_rel.
node_id clone_rebound_expr(query_graph& graph, node_id expr, node_id old_rel,
                           node_id new_rel, std::size_t slot_offset)
{
    const graph_node& src = graph.at(expr);
    switch (src.kind())
    {
        case node_kind::literal:
        {
            auto ptr = std::make_unique<literal_node>();
            ptr->item = src.get<literal_node>().item;
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        case node_kind::truth_literal:
        {
            auto ptr = std::make_unique<truth_literal_node>();
            ptr->item = src.get<truth_literal_node>().item;
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        case node_kind::parameter:
        {
            auto ptr = std::make_unique<parameter_node>();
            ptr->ordinal = src.get<parameter_node>().ordinal;
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        case node_kind::column:
        {
            const auto& col = src.get<column_node>();
            auto ptr = std::make_unique<column_node>();
            ptr->input = (col.input.value == old_rel.value) ? new_rel : col.input;
            ptr->ordinal = (col.input.value == old_rel.value) ? (col.ordinal - slot_offset) : col.ordinal;
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        case node_kind::comparison:
        {
            const auto& cmp = src.get<comparison_node>();
            const node_id l = clone_rebound_expr(graph, cmp.left, old_rel, new_rel, slot_offset);
            const node_id r = clone_rebound_expr(graph, cmp.right, old_rel, new_rel, slot_offset);
            auto ptr = std::make_unique<comparison_node>();
            ptr->left = l;
            ptr->operation = cmp.operation;
            ptr->right = r;
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        case node_kind::null_check:
        {
            const auto& nc = src.get<null_check_node>();
            const node_id in = clone_rebound_expr(graph, nc.input, old_rel, new_rel, slot_offset);
            auto ptr = std::make_unique<null_check_node>();
            ptr->input = in;
            ptr->negated = nc.negated;
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        case node_kind::like:
        {
            const auto& lk = src.get<like_node>();
            const node_id in = clone_rebound_expr(graph, lk.input, old_rel, new_rel, slot_offset);
            auto ptr = std::make_unique<like_node>();
            ptr->input = in;
            ptr->pattern = lk.pattern;
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        case node_kind::in_values:
        {
            const auto& iv = src.get<in_values_node>();
            const node_id in = clone_rebound_expr(graph, iv.input, old_rel, new_rel, slot_offset);
            auto ptr = std::make_unique<in_values_node>();
            ptr->input = in;
            ptr->values = iv.values;
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        case node_kind::logical_and:
        {
            const auto& conj = src.get<and_node>();
            std::vector<node_id> cloned;
            cloned.reserve(conj.terms.size());
            for (node_id t : conj.terms)
                cloned.push_back(clone_rebound_expr(graph, t, old_rel, new_rel, slot_offset));
            auto ptr = std::make_unique<and_node>();
            ptr->terms = std::move(cloned);
            ptr->output = clone_output_descriptor(*src.output);
            return graph.add(std::move(ptr));
        }
        default:
            throw db_error(error_code::internal_error, "cannot clone unsupported expression node");
    }
}

node_id make_conjunction(query_graph& graph, std::vector<node_id> terms)
{
    if (terms.size() == 1)
        return terms.front();
    auto ptr = std::make_unique<and_node>();
    ptr->terms = std::move(terms);
    ptr->output = std::make_unique<truth_output>();
    return graph.add(std::move(ptr));
}

// Create a synthesized comparison (col(target_rel, target_ord) <op> clone(const_operand))
// for equivalence-class propagation across an equi-join.
node_id synthesize_derived_bound(query_graph& graph, node_id target_rel,
                                 std::size_t target_ord, comparison_operator op,
                                 node_id const_operand, node_id old_rel)
{
    const auto& target_col = graph.at(target_rel).output->get<rows_output>().columns[target_ord];
    auto cnode = std::make_unique<column_node>();
    cnode->input = target_rel;
    cnode->ordinal = target_ord;
    auto cout = std::make_unique<scalar_output>();
    cout->type = target_col.type;
    cout->nullable = target_col.nullable;
    cnode->output = std::move(cout);
    const node_id col_id = graph.add(std::move(cnode));

    const node_id rhs_id = clone_rebound_expr(graph, const_operand, old_rel, target_rel, 0);
    auto cmp = std::make_unique<comparison_node>();
    cmp->left = col_id;
    cmp->operation = op;
    cmp->right = rhs_id;
    cmp->output = std::make_unique<truth_output>();
    return graph.add(std::move(cmp));
}

bool predicate_never_unknown(const query_graph& graph, node_id term)
{
    const graph_node& node = graph.at(term);
    if (node.is<null_check_node>())
        return true;
    if (const auto* cmp = node.get_if<comparison_node>())
    {
        return !graph.at(cmp->left).output->get<scalar_output>().nullable &&
               !graph.at(cmp->right).output->get<scalar_output>().nullable;
    }
    return false;
}

// Update a relation consumer's direct stream input from old_rel to new_rel.
void replace_relation_input(query_graph& graph, node_id consumer_id, node_id old_rel, node_id new_rel)
{
    if (consumer_id.value == invalid_graph_id)
    {
        if (graph.result.value == old_rel.value)
            graph.result = new_rel;
        return;
    }
    graph_node& consumer = graph.at(consumer_id);
    switch (consumer.kind())
    {
        case node_kind::join:
        {
            auto& j = consumer.get<join_node>();
            if (j.left.value == old_rel.value) j.left = new_rel;
            if (j.right.value == old_rel.value) j.right = new_rel;
            break;
        }
        case node_kind::filter:
            consumer.get<filter_node>().input = new_rel;
            break;
        case node_kind::project:
            consumer.get<project_node>().input = new_rel;
            break;
        case node_kind::aggregate:
            consumer.get<aggregate_node>().input = new_rel;
            break;
        case node_kind::sort:
            consumer.get<sort_node>().input = new_rel;
            break;
        case node_kind::limit:
            consumer.get<limit_node>().input = new_rel;
            break;
        default:
            break;
    }
}

void rebind_column_inputs(query_graph& graph, node_id old_rel, node_id new_rel)
{
    for (auto& ptr : graph.nodes)
    {
        if (auto* col = ptr->get_if<column_node>())
            if (col->input.value == old_rel.value)
                col->input = new_rel;
    }
}

// Pass 1 (G5): Deterministic safe join reordering on flat join subtrees.
bool apply_join_reordering(query_plan& plan, const plan_analysis& analysis,
                           const optimizer_options& optimization,
                           const planner_options& options)
{
    bool changed_any = false;
    for (std::size_t q = 0; q < plan.queries.size(); ++q)
    {
        query_graph& graph = plan.queries[q];
        const query_analysis& qfacts = analysis.queries[q];
        const auto consumers = find_stream_consumers(graph);

        for (std::size_t n = 0; n < graph.nodes.size(); ++n)
        {
            if (!graph.nodes[n]->is<join_node>())
                continue;
            // Only process maximal join roots (whose consumer is not another join_node).
            const node_id top_join{n};
            const node_id top_consumer = consumers[n];
            if (top_consumer.value != invalid_graph_id && graph.at(top_consumer).is<join_node>())
                continue;

            // Collect leaves of this contiguous join subtree in left-to-right order.
            std::vector<node_id> leaves;
            auto collect_leaves = [&](auto&& self, node_id id) -> void
            {
                if (const auto* j = graph.at(id).get_if<join_node>())
                {
                    self(self, j->left);
                    self(self, j->right);
                }
                else
                {
                    leaves.push_back(id);
                }
            };
            collect_leaves(collect_leaves, top_join);

            if (leaves.size() < 2 || leaves.size() > optimization.max_join_tables)
                continue;

            // Walk the pass-through chain above top_join (Filter/Sort/Limit) to confirm
            // a terminating Project or Aggregate preserves the final output schema.
            std::vector<node_id> passthrough; // Includes top_join first, then Filter/Sort/Limit.
            passthrough.push_back(top_join);
            node_id cur = top_consumer;
            bool safe_chain = true;
            node_id top_filter;
            while (cur.value != invalid_graph_id)
            {
                const graph_node& cnode = graph.at(cur);
                if (cnode.is<project_node>() || cnode.is<aggregate_node>())
                    break;
                if (cnode.is<filter_node>())
                {
                    if (qfacts.nodes[cnode.get<filter_node>().condition.value].may_raise)
                    {
                        safe_chain = false;
                        break;
                    }
                    if (top_filter.value == invalid_graph_id)
                        top_filter = cur;
                    passthrough.push_back(cur);
                    cur = consumers[cur.value];
                    continue;
                }
                if (cnode.is<sort_node>() || cnode.is<limit_node>())
                {
                    passthrough.push_back(cur);
                    cur = consumers[cur.value];
                    continue;
                }
                safe_chain = false;
                break;
            }
            if (!safe_chain || cur.value == invalid_graph_id)
                continue;

            // Check none of the leaves may raise errors.
            bool leaf_may_raise = false;
            for (node_id lf : leaves)
                if (qfacts.nodes[lf.value].may_raise)
                    leaf_may_raise = true;
            if (leaf_may_raise)
                continue;

            // Compute leaf column spans in the original join layout.
            std::vector<std::size_t> leaf_offsets(leaves.size(), 0);
            std::vector<std::size_t> leaf_widths(leaves.size(), 0);
            std::size_t total_width = 0;
            for (std::size_t i = 0; i < leaves.size(); ++i)
            {
                leaf_offsets[i] = total_width;
                leaf_widths[i] = graph.at(leaves[i]).output->get<rows_output>().columns.size();
                total_width += leaf_widths[i];
            }

            auto slot_to_leaf = [&](std::size_t slot) -> std::pair<std::size_t, std::size_t>
            {
                for (std::size_t i = 0; i < leaves.size(); ++i)
                    if (slot >= leaf_offsets[i] && slot < leaf_offsets[i] + leaf_widths[i])
                        return {i, slot - leaf_offsets[i]};
                return {leaves.size(), 0};
            };

            auto leaf_has_ready_int_index = [&](std::size_t leaf_idx, std::size_t local_ord) -> bool
            {
                node_id sid = leaves[leaf_idx];
                if (const auto* f = graph.at(sid).get_if<filter_node>())
                    sid = f->input;
                const auto* sc = graph.at(sid).get_if<scan_node>();
                if (!sc)
                    return false;
                const auto& tbl = sc->table.schema;
                if (local_ord >= tbl.columns.size() || tbl.columns[local_ord].type != data_type::INT)
                    return false;
                const column_id cid = tbl.columns[local_ord].id;
                for (const auto& idx : tbl.indexes)
                {
                    if (idx.state != index_state::ready || idx.columns.empty())
                        continue;
                    if (idx.columns[0] == cid)
                        return true;
                }
                return false;
            };

            // Inspect top_filter predicates for single-leaf selectivity and pairwise join edges.
            std::vector<int> leaf_filter_score(leaves.size(), 0);
            std::vector<std::vector<bool>> connected(leaves.size(), std::vector<bool>(leaves.size(), false));
            std::vector<std::vector<bool>> indexed_join_to(leaves.size(), std::vector<bool>(leaves.size(), false));

            for (std::size_t i = 0; i < leaves.size(); ++i)
                if (graph.at(leaves[i]).is<filter_node>())
                    leaf_filter_score[i] += 2;

            if (top_filter.value != invalid_graph_id)
            {
                const auto& flt = graph.at(top_filter).get<filter_node>();
                std::vector<node_id> terms;
                flatten_and_terms(graph, flt.condition, terms);
                for (node_id t : terms)
                {
                    std::vector<std::size_t> ords;
                    collect_expr_column_ordinals(graph, t, flt.input, ords);
                    std::vector<std::size_t> touched;
                    for (std::size_t o : ords)
                    {
                        const auto [li, _] = slot_to_leaf(o);
                        if (li < leaves.size() && std::find(touched.begin(), touched.end(), li) == touched.end())
                            touched.push_back(li);
                    }
                    if (touched.size() == 1)
                    {
                        leaf_filter_score[touched[0]] += 1;
                        if (const auto* cmp = graph.at(t).get_if<comparison_node>())
                        {
                            if (is_index_bound_op(cmp->operation))
                            {
                                const int bonus = (cmp->operation == comparison_operator::equal) ? 3 : 2;
                                const auto* lc = graph.at(cmp->left).get_if<column_node>();
                                const auto* rc = graph.at(cmp->right).get_if<column_node>();
                                if (lc && lc->input.value == flt.input.value && !rc)
                                {
                                    const auto [li, lo] = slot_to_leaf(lc->ordinal);
                                    if (li < leaves.size() && leaf_has_ready_int_index(li, lo))
                                        leaf_filter_score[li] += bonus;
                                }
                                else if (rc && rc->input.value == flt.input.value && !lc)
                                {
                                    const auto [li, lo] = slot_to_leaf(rc->ordinal);
                                    if (li < leaves.size() && leaf_has_ready_int_index(li, lo))
                                        leaf_filter_score[li] += bonus;
                                }
                            }
                        }
                    }
                    else if (touched.size() == 2)
                    {
                        const std::size_t a = touched[0];
                        const std::size_t b = touched[1];
                        connected[a][b] = true;
                        connected[b][a] = true;
                        if (const auto* cmp = graph.at(t).get_if<comparison_node>())
                        {
                            const auto* lc = graph.at(cmp->left).get_if<column_node>();
                            const auto* rc = graph.at(cmp->right).get_if<column_node>();
                            if (cmp->operation == comparison_operator::equal && lc && rc &&
                                lc->input.value == flt.input.value && rc->input.value == flt.input.value)
                            {
                                const auto [la, oa] = slot_to_leaf(lc->ordinal);
                                const auto [lb, ob] = slot_to_leaf(rc->ordinal);
                                if (la < leaves.size() && lb < leaves.size() && la != lb)
                                {
                                    if (leaf_has_ready_int_index(lb, ob))
                                        indexed_join_to[la][lb] = true;
                                    if (leaf_has_ready_int_index(la, oa))
                                        indexed_join_to[lb][la] = true;
                                }
                            }
                        }
                    }
                }
            }

            // Greedy deterministic join ordering bounded by max_join_candidates.
            std::vector<std::size_t> order;
            std::vector<bool> used(leaves.size(), false);
            std::size_t candidates_checked = 0;

            // Pick driving (outermost) table: highest filter score, tie-break by original FROM order.
            std::size_t first = 0;
            for (std::size_t i = 0; i < leaves.size(); ++i)
            {
                if (++candidates_checked > optimization.max_join_candidates)
                    break;
                if (leaf_filter_score[i] > leaf_filter_score[first])
                    first = i;
            }
            order.push_back(first);
            used[first] = true;

            while (order.size() < leaves.size())
            {
                std::size_t best = leaves.size();
                int best_score = -1;
                for (std::size_t cand = 0; cand < leaves.size(); ++cand)
                {
                    if (used[cand])
                        continue;
                    if (++candidates_checked > optimization.max_join_candidates)
                        break;
                    bool is_conn = false;
                    bool has_idx_probe = false;
                    for (std::size_t prev : order)
                    {
                        is_conn = is_conn || connected[prev][cand];
                        has_idx_probe = has_idx_probe || indexed_join_to[prev][cand];
                    }
                    // Strongly prefer connected tables (no Cartesian product), then index-probeable inner tables.
                    const int score = (is_conn ? 100 : 0) +
                                      (has_idx_probe ? 20 : 0) +
                                      leaf_filter_score[cand];
                    if (best == leaves.size() || score > best_score)
                    {
                        best = cand;
                        best_score = score;
                    }
                }
                if (best == leaves.size())
                {
                    // Search budget spent; append remaining leaves in original order.
                    for (std::size_t cand = 0; cand < leaves.size(); ++cand)
                        if (!used[cand])
                        {
                            order.push_back(cand);
                            used[cand] = true;
                        }
                    break;
                }
                order.push_back(best);
                used[best] = true;
            }

            bool identical = true;
            for (std::size_t i = 0; i < order.size(); ++i)
                if (order[i] != i)
                    identical = false;
            if (identical)
                continue;

            // Check node budget for rebuilding leaves.size() - 1 new join_nodes.
            if (count_total_nodes(plan) + (leaves.size() - 1) > options.max_nodes)
                continue;

            // Build old_slot -> new_slot permutation and the new left-deep join chain.
            std::vector<std::size_t> slot_map(total_width, 0);
            result_schema new_schema;
            new_schema.reserve(total_width);
            node_id new_cur = leaves[order[0]];
            {
                const auto& cols = graph.at(new_cur).output->get<rows_output>().columns;
                for (std::size_t c = 0; c < cols.size(); ++c)
                {
                    slot_map[leaf_offsets[order[0]] + c] = new_schema.size();
                    new_schema.push_back(cols[c]);
                }
            }
            for (std::size_t i = 1; i < order.size(); ++i)
            {
                const node_id right_leaf = leaves[order[i]];
                const auto& rcols = graph.at(right_leaf).output->get<rows_output>().columns;
                for (std::size_t c = 0; c < rcols.size(); ++c)
                {
                    slot_map[leaf_offsets[order[i]] + c] = new_schema.size();
                    new_schema.push_back(rcols[c]);
                }
                auto jnode = std::make_unique<join_node>();
                jnode->left = new_cur;
                jnode->right = right_leaf;
                auto out = std::make_unique<rows_output>();
                out->columns = new_schema;
                jnode->output = std::move(out);
                new_cur = graph.add(std::move(jnode));
            }

            // Rewire consumer of top_join and update schemas + column ordinals in passthrough chain.
            replace_relation_input(graph, top_consumer, top_join, new_cur);
            rebind_column_inputs(graph, top_join, new_cur);

            std::vector<node_id> remapped_rels = passthrough;
            remapped_rels[0] = new_cur;
            for (std::size_t k = 1; k < remapped_rels.size(); ++k)
                graph.at(remapped_rels[k]).output->get<rows_output>().columns = new_schema;

            for (auto& ptr : graph.nodes)
            {
                if (auto* col = ptr->get_if<column_node>())
                    if (id_in_list(remapped_rels, col->input))
                        col->ordinal = slot_map[col->ordinal];
            }

            compact_query_graph(graph);
            changed_any = true;
            break; // Re-validate & re-analyze before further rewrites in this query.
        }
    }
    return changed_any;
}

// Pass 2 (G5): Safe predicate pushdown through joins.
bool apply_predicate_pushdown(query_plan& plan, const plan_analysis& analysis,
                              const planner_options& options)
{
    bool changed_any = false;
    for (std::size_t q = 0; q < plan.queries.size(); ++q)
    {
        query_graph& graph = plan.queries[q];
        const query_analysis& qfacts = analysis.queries[q];
        const auto consumers = find_stream_consumers(graph);

        // Scan in reverse so outer Filter(Join) pushes down before inner Joins.
        for (std::size_t n = graph.nodes.size(); n-- > 0;)
        {
            const auto* flt = graph.nodes[n]->get_if<filter_node>();
            if (!flt)
                continue;
            const auto* join = graph.at(flt->input).get_if<join_node>();
            if (!join)
                continue;

            const node_id flt_id{n};
            const node_id join_id = flt->input;
            const node_id left_id = join->left;
            const node_id right_id = join->right;

            std::vector<node_id> terms;
            flatten_and_terms(graph, flt->condition, terms);
            if (terms.empty())
                continue;

            // Locate first may_raise conjunct; only non-unknown terms strictly before it can
            // safely short-circuit below the join without altering observable errors.
            std::size_t first_may_raise = terms.size();
            for (std::size_t i = 0; i < terms.size(); ++i)
            {
                if (qfacts.nodes[terms[i].value].may_raise)
                {
                    first_may_raise = i;
                    break;
                }
            }
            const bool has_later_error = (first_may_raise < terms.size());

            const std::size_t left_width = graph.at(left_id).output->get<rows_output>().columns.size();

            // Collect cross-side equality pairs (left_ord, right_ord) for bound propagation.
            std::vector<std::pair<std::size_t, std::size_t>> eq_pairs;
            if (!has_later_error)
            {
                for (node_id t : terms)
                {
                    const auto* cmp = graph.at(t).get_if<comparison_node>();
                    if (!cmp || cmp->operation != comparison_operator::equal)
                        continue;
                    const auto* lc = graph.at(cmp->left).get_if<column_node>();
                    const auto* rc = graph.at(cmp->right).get_if<column_node>();
                    if (!lc || !rc || lc->input.value != join_id.value || rc->input.value != join_id.value)
                        continue;
                    if (lc->ordinal < left_width && rc->ordinal >= left_width)
                        eq_pairs.push_back({lc->ordinal, rc->ordinal - left_width});
                    else if (rc->ordinal < left_width && lc->ordinal >= left_width)
                        eq_pairs.push_back({rc->ordinal, lc->ordinal - left_width});
                }
            }

            struct derived_bound
            {
                std::size_t target_ord = 0;
                comparison_operator op = comparison_operator::equal;
                node_id const_operand;
            };

            std::vector<node_id> push_left;
            std::vector<node_id> push_right;
            std::vector<derived_bound> derived_left;
            std::vector<derived_bound> derived_right;
            std::vector<node_id> stay_top;

            for (std::size_t i = 0; i < terms.size(); ++i)
            {
                const node_id t = terms[i];
                if (i >= first_may_raise || qfacts.nodes[t.value].contains_subquery ||
                    (has_later_error && !predicate_never_unknown(graph, t)))
                {
                    stay_top.push_back(t);
                    continue;
                }
                std::vector<std::size_t> ords;
                collect_expr_column_ordinals(graph, t, join_id, ords);
                if (ords.empty())
                {
                    stay_top.push_back(t);
                    continue;
                }
                bool uses_left = false;
                bool uses_right = false;
                for (std::size_t o : ords)
                {
                    if (o < left_width) uses_left = true;
                    else uses_right = true;
                }
                if (uses_left && !uses_right)
                {
                    push_left.push_back(t);
                    // Propagate constant/parameter bounds across equi-join pairs to right side.
                    if (const auto* cmp = graph.at(t).get_if<comparison_node>())
                    {
                        const auto* lc = graph.at(cmp->left).get_if<column_node>();
                        const auto* rc = graph.at(cmp->right).get_if<column_node>();
                        std::optional<std::pair<std::size_t, std::pair<comparison_operator, node_id>>> src_bound;
                        if (lc && lc->input.value == join_id.value && qfacts.nodes[cmp->right.value].rows.empty())
                            src_bound = {lc->ordinal, {cmp->operation, cmp->right}};
                        else if (rc && rc->input.value == join_id.value && qfacts.nodes[cmp->left.value].rows.empty())
                            src_bound = {rc->ordinal, {flip_comparison(cmp->operation), cmp->left}};
                        if (src_bound)
                        {
                            for (const auto& [lo, ro] : eq_pairs)
                                if (lo == src_bound->first)
                                    derived_right.push_back({ro, src_bound->second.first, src_bound->second.second});
                        }
                    }
                }
                else if (uses_right && !uses_left)
                {
                    push_right.push_back(t);
                    // Propagate constant/parameter bounds across equi-join pairs to left side.
                    if (const auto* cmp = graph.at(t).get_if<comparison_node>())
                    {
                        const auto* lc = graph.at(cmp->left).get_if<column_node>();
                        const auto* rc = graph.at(cmp->right).get_if<column_node>();
                        std::optional<std::pair<std::size_t, std::pair<comparison_operator, node_id>>> src_bound;
                        if (lc && lc->input.value == join_id.value && qfacts.nodes[cmp->right.value].rows.empty())
                            src_bound = {lc->ordinal - left_width, {cmp->operation, cmp->right}};
                        else if (rc && rc->input.value == join_id.value && qfacts.nodes[cmp->left.value].rows.empty())
                            src_bound = {rc->ordinal - left_width, {flip_comparison(cmp->operation), cmp->left}};
                        if (src_bound)
                        {
                            for (const auto& [lo, ro] : eq_pairs)
                                if (ro == src_bound->first)
                                    derived_left.push_back({lo, src_bound->second.first, src_bound->second.second});
                        }
                    }
                }
                else
                {
                    stay_top.push_back(t);
                }
            }

            if (push_left.empty() && push_right.empty())
                continue;

            // Estimate added nodes before mutating to respect options.max_nodes.
            std::size_t added = 0;
            for (node_id t : push_left) added += count_expr_nodes(graph, t);
            for (node_id t : push_right) added += count_expr_nodes(graph, t);
            for (const auto& d : derived_left) added += 2 + count_expr_nodes(graph, d.const_operand);
            for (const auto& d : derived_right) added += 2 + count_expr_nodes(graph, d.const_operand);
            if (!push_left.empty() || !derived_left.empty()) added += 2;
            if (!push_right.empty() || !derived_right.empty()) added += 2;
            if (stay_top.size() > 1) added += 1;
            if (count_total_nodes(plan) + added > options.max_nodes)
                continue;

            auto apply_side = [&](node_id side_id, std::size_t offset,
                                  const std::vector<node_id>& direct_terms,
                                  const std::vector<derived_bound>& derived) -> node_id
            {
                if (direct_terms.empty() && derived.empty())
                    return side_id;
                node_id target_rel = side_id;
                std::vector<node_id> new_exprs;
                if (const auto* existing = graph.at(side_id).get_if<filter_node>())
                    target_rel = existing->input;
                for (node_id t : direct_terms)
                    new_exprs.push_back(clone_rebound_expr(graph, t, join_id, target_rel, offset));
                for (const auto& d : derived)
                    new_exprs.push_back(synthesize_derived_bound(graph, target_rel, d.target_ord,
                                                                 d.op, d.const_operand, join_id));
                if (auto* existing = graph.at(side_id).get_if<filter_node>())
                {
                    std::vector<node_id> merged;
                    flatten_and_terms(graph, existing->condition, merged);
                    merged.insert(merged.end(), new_exprs.begin(), new_exprs.end());
                    const node_id cond = make_conjunction(graph, std::move(merged));
                    graph.at(side_id).get<filter_node>().condition = cond;
                    return side_id;
                }
                const node_id cond = make_conjunction(graph, std::move(new_exprs));
                auto flt = std::make_unique<filter_node>();
                flt->input = side_id;
                flt->condition = cond;
                flt->output = clone_output_descriptor(*graph.at(side_id).output);
                return graph.add(std::move(flt));
            };

            const node_id new_left = apply_side(left_id, 0, push_left, derived_left);
            const node_id new_right = apply_side(right_id, left_width, push_right, derived_right);
            graph.at(join_id).get<join_node>().left = new_left;
            graph.at(join_id).get<join_node>().right = new_right;

            if (stay_top.empty())
            {
                // All predicates moved below the join; bypass the now-empty Filter.
                replace_relation_input(graph, consumers[flt_id.value], flt_id, join_id);
                rebind_column_inputs(graph, flt_id, join_id);
            }
            else
            {
                const node_id new_cond = make_conjunction(graph, std::move(stay_top));
                graph.at(flt_id).get<filter_node>().condition = new_cond;
            }

            compact_query_graph(graph);
            changed_any = true;
            break; // Re-validate & re-analyze before next pushdown step.
        }
    }
    return changed_any;
}

// Pass 3 (G5): Safe column pruning before Sort or Join.left (preserving index join targets).
bool apply_column_pruning(query_plan& plan, const optimizer_options& optimization,
                          const planner_options& options)
{
    bool changed_any = false;
    for (std::size_t q = 0; q < plan.queries.size(); ++q)
    {
        query_graph& graph = plan.queries[q];
        const auto consumers = find_stream_consumers(graph);

        for (std::size_t n = 0; n < graph.nodes.size(); ++n)
        {
            // Case A: Prune wide input immediately below a Sort whose output ends at Project/Aggregate.
            if (auto* sort = graph.nodes[n]->get_if<sort_node>())
            {
                const node_id sort_id{n};
                const node_id input_id = sort->input;
                if (graph.at(input_id).is<project_node>())
                    continue; // Already pruned.

                std::vector<node_id> chain;
                chain.push_back(sort_id);
                node_id cur = consumers[sort_id.value];
                while (cur.value != invalid_graph_id &&
                       (graph.at(cur).is<limit_node>() || graph.at(cur).is<filter_node>() ||
                        graph.at(cur).is<sort_node>()))
                {
                    chain.push_back(cur);
                    cur = consumers[cur.value];
                }
                if (cur.value == invalid_graph_id ||
                    (!graph.at(cur).is<project_node>() && !graph.at(cur).is<aggregate_node>()))
                    continue;

                const result_schema& in_schema = graph.at(input_id).output->get<rows_output>().columns;
                std::vector<bool> needed(in_schema.size(), false);
                for (const auto& ptr : graph.nodes)
                {
                    if (const auto* col = ptr->get_if<column_node>())
                        if (col->input.value == input_id.value || id_in_list(chain, col->input))
                            if (col->ordinal < needed.size())
                                needed[col->ordinal] = true;
                }

                std::vector<std::size_t> kept;
                for (std::size_t i = 0; i < needed.size(); ++i)
                    if (needed[i])
                        kept.push_back(i);
                if (kept.empty() && !in_schema.empty())
                    kept.push_back(0);
                if (kept.size() >= in_schema.size())
                    continue;
                if (count_total_nodes(plan) + kept.size() + 1 > options.max_nodes)
                    continue;

                std::vector<std::size_t> slot_map(in_schema.size(), invalid_graph_id);
                result_schema pruned_schema;
                pruned_schema.reserve(kept.size());
                std::vector<node_id> proj_cols;
                proj_cols.reserve(kept.size());
                for (std::size_t k = 0; k < kept.size(); ++k)
                {
                    const std::size_t old_ord = kept[k];
                    slot_map[old_ord] = k;
                    pruned_schema.push_back(in_schema[old_ord]);
                    auto c = std::make_unique<column_node>();
                    c->input = input_id;
                    c->ordinal = old_ord;
                    auto out = std::make_unique<scalar_output>();
                    out->type = in_schema[old_ord].type;
                    out->nullable = in_schema[old_ord].nullable;
                    c->output = std::move(out);
                    proj_cols.push_back(graph.add(std::move(c)));
                }

                auto pnode = std::make_unique<project_node>();
                pnode->input = input_id;
                pnode->columns = std::move(proj_cols);
                auto pout = std::make_unique<rows_output>();
                pout->columns = pruned_schema;
                pnode->output = std::move(pout);
                const node_id prune_id = graph.add(std::move(pnode));

                graph.at(sort_id).get<sort_node>().input = prune_id;
                for (node_id cid : chain)
                    graph.at(cid).output->get<rows_output>().columns = pruned_schema;

                // Remap sort.key and downstream columns reading the chain.
                for (std::size_t i = 0; i < graph.nodes.size(); ++i)
                {
                    if (i >= prune_id.value - kept.size() && i <= prune_id.value)
                        continue; // Leave the newly added prune project's own column reads alone.
                    if (auto* col = graph.nodes[i]->get_if<column_node>())
                    {
                        if (col->input.value == input_id.value)
                        {
                            col->input = prune_id;
                            col->ordinal = slot_map[col->ordinal];
                        }
                        else if (id_in_list(chain, col->input))
                        {
                            col->ordinal = slot_map[col->ordinal];
                        }
                    }
                }

                compact_query_graph(graph);
                changed_any = true;
                break;
            }

            // Case B: Prune wide left input of a Join across multi-level Join/Filter/Sort/Limit
            // chains terminated by Project/Aggregate (keeping Join.right untouched for index join).
            if (auto* join = graph.nodes[n]->get_if<join_node>())
            {
                const node_id join_id{n};
                const node_id left_id = join->left;
                if (graph.at(left_id).is<project_node>())
                    continue;

                struct ancestor_step
                {
                    node_id id;
                    std::size_t offset = 0; // Where left_id's columns begin inside this node's output.
                };

                std::vector<ancestor_step> chain;
                chain.push_back({join_id, 0});
                node_id prev = join_id;
                node_id cur = consumers[join_id.value];
                std::size_t cur_offset = 0;
                while (cur.value != invalid_graph_id)
                {
                    const graph_node& cnode = graph.at(cur);
                    if (cnode.is<project_node>() || cnode.is<aggregate_node>())
                        break;
                    if (cnode.is<filter_node>() || cnode.is<sort_node>() || cnode.is<limit_node>())
                    {
                        chain.push_back({cur, cur_offset});
                        prev = cur;
                        cur = consumers[cur.value];
                        continue;
                    }
                    if (const auto* pjoin = cnode.get_if<join_node>())
                    {
                        if (pjoin->right.value == prev.value)
                            cur_offset += graph.at(pjoin->left).output->get<rows_output>().columns.size();
                        chain.push_back({cur, cur_offset});
                        prev = cur;
                        cur = consumers[cur.value];
                        continue;
                    }
                    cur = {};
                    break;
                }
                if (cur.value == invalid_graph_id)
                    continue;

                const result_schema& l_schema = graph.at(left_id).output->get<rows_output>().columns;
                const std::size_t l_width = l_schema.size();
                if (l_width <= 1)
                    continue;
                (void)optimization;

                std::vector<bool> needed(l_width, false);
                for (const auto& ptr : graph.nodes)
                {
                    if (const auto* col = ptr->get_if<column_node>())
                    {
                        for (const auto& step : chain)
                        {
                            if (col->input.value == step.id.value &&
                                col->ordinal >= step.offset && col->ordinal < step.offset + l_width)
                                needed[col->ordinal - step.offset] = true;
                        }
                    }
                }

                std::vector<std::size_t> kept;
                for (std::size_t i = 0; i < l_width; ++i)
                    if (needed[i])
                        kept.push_back(i);
                if (kept.empty())
                    kept.push_back(0); // Preserve row multiplicity.
                if (kept.size() >= l_width)
                    continue;
                if (count_total_nodes(plan) + kept.size() + 1 > options.max_nodes)
                    continue;

                std::vector<std::size_t> kept_map(l_width, invalid_graph_id);
                result_schema pruned_left_schema;
                pruned_left_schema.reserve(kept.size());
                std::vector<node_id> proj_cols;
                proj_cols.reserve(kept.size());
                for (std::size_t k = 0; k < kept.size(); ++k)
                {
                    const std::size_t old_ord = kept[k];
                    kept_map[old_ord] = k;
                    pruned_left_schema.push_back(l_schema[old_ord]);
                    auto c = std::make_unique<column_node>();
                    c->input = left_id;
                    c->ordinal = old_ord;
                    auto out = std::make_unique<scalar_output>();
                    out->type = l_schema[old_ord].type;
                    out->nullable = l_schema[old_ord].nullable;
                    c->output = std::move(out);
                    proj_cols.push_back(graph.add(std::move(c)));
                }

                auto pnode = std::make_unique<project_node>();
                pnode->input = left_id;
                pnode->columns = std::move(proj_cols);
                auto pout = std::make_unique<rows_output>();
                pout->columns = pruned_left_schema;
                pnode->output = std::move(pout);
                const node_id prune_id = graph.add(std::move(pnode));

                const std::size_t shrink = l_width - kept.size();
                graph.at(join_id).get<join_node>().left = prune_id;

                for (const auto& step : chain)
                {
                    auto& cols = graph.at(step.id).output->get<rows_output>().columns;
                    result_schema updated;
                    updated.reserve(cols.size() - shrink);
                    updated.insert(updated.end(), cols.begin(), cols.begin() + static_cast<std::ptrdiff_t>(step.offset));
                    updated.insert(updated.end(), pruned_left_schema.begin(), pruned_left_schema.end());
                    updated.insert(updated.end(), cols.begin() + static_cast<std::ptrdiff_t>(step.offset + l_width), cols.end());
                    cols = std::move(updated);
                }

                for (auto& ptr : graph.nodes)
                {
                    if (auto* col = ptr->get_if<column_node>())
                    {
                        for (const auto& step : chain)
                        {
                            if (col->input.value == step.id.value)
                            {
                                if (col->ordinal >= step.offset + l_width)
                                    col->ordinal -= shrink;
                                else if (col->ordinal >= step.offset)
                                    col->ordinal = step.offset + kept_map[col->ordinal - step.offset];
                                break;
                            }
                        }
                    }
                }

                compact_query_graph(graph);
                changed_any = true;
                break;
            }
        }
    }
    return changed_any;
}

// Physical index nested-loop selection for one Join node, constructing rebound outer probe
// column_nodes only after a safe winning index is confirmed.
join_choice select_join_choice(query_plan& plan, const plan_analysis& analysis,
                               std::size_t q, node_id join_id,
                               const std::vector<node_id>& consumers,
                               const optimizer_options& optimization,
                               const planner_options& options)
{
    const join_algorithm fallback_algo =
        (optimization.enable_index_join || optimization.enable_join_reordering || optimization.enable_hash_join)
            ? join_algorithm::block_nested_loop
            : join_algorithm::nested_loop;
    join_choice baseline{join_id, fallback_algo, std::nullopt, {}, false};
    if (!optimization.enable_index_join && !optimization.enable_hash_join)
        return baseline;

    query_graph& graph = plan.queries[q];
    const query_analysis& qfacts = analysis.queries[q];
    const join_node& join = graph.at(join_id).get<join_node>();

    // Require a Filter directly on top of this Join providing join conditions.
    const node_id join_filter_id = consumers[join_id.value];
    if (join_filter_id.value == invalid_graph_id || !graph.at(join_filter_id).is<filter_node>())
        return baseline;

    std::vector<node_id> join_conjuncts;
    flatten_and_terms(graph, graph.at(join_filter_id).get<filter_node>().condition, join_conjuncts);
    for (node_id t : join_conjuncts)
        if (qfacts.nodes[t.value].may_raise)
            return baseline;

    const result_schema& left_schema = graph.at(join.left).output->get<rows_output>().columns;
    const result_schema& right_schema = graph.at(join.right).output->get<rows_output>().columns;
    const std::size_t left_width = left_schema.size();

    auto try_hash_join = [&]() -> join_choice
    {
        if (!optimization.enable_hash_join)
            return baseline;
        if (qfacts.nodes[join.left.value].may_raise || qfacts.nodes[join.right.value].may_raise)
            return baseline;

        std::vector<join_key_pair> hash_keys;
        for (node_id term : join_conjuncts)
        {
            const auto* cmp = graph.at(term).get_if<comparison_node>();
            if (!cmp || cmp->operation != comparison_operator::equal)
                continue;
            const auto* lcol = graph.at(cmp->left).get_if<column_node>();
            const auto* rcol = graph.at(cmp->right).get_if<column_node>();
            if (!lcol || !rcol || lcol->input.value != join_id.value || rcol->input.value != join_id.value)
                continue;
            std::optional<join_key_pair> kp;
            if (lcol->ordinal < left_width && rcol->ordinal >= left_width)
                kp = join_key_pair{lcol->ordinal, rcol->ordinal - left_width};
            else if (rcol->ordinal < left_width && lcol->ordinal >= left_width)
                kp = join_key_pair{rcol->ordinal, lcol->ordinal - left_width};
            if (!kp)
                continue;
            if (left_schema[kp->left_ordinal].type != right_schema[kp->right_ordinal].type)
                continue;
            const bool dup = std::any_of(hash_keys.begin(), hash_keys.end(), [&](const join_key_pair& e) {
                return e.left_ordinal == kp->left_ordinal && e.right_ordinal == kp->right_ordinal;
            });
            if (!dup)
                hash_keys.push_back(*kp);
        }
        if (hash_keys.empty())
            return baseline;
        return join_choice{join_id, join_algorithm::hash_join, std::nullopt,
                           std::move(hash_keys), optimization.enable_runtime_bloom_filter};
    };

    if (!optimization.enable_index_join)
        return try_hash_join();

    // Right input must resolve to a fixed Scan or Filter(Scan) for index_nested_loop.
    node_id inner_scan_id = join.right;
    node_id inner_filter_id;
    if (const auto* inner_flt = graph.at(inner_scan_id).get_if<filter_node>())
    {
        inner_filter_id = inner_scan_id;
        inner_scan_id = inner_flt->input;
    }
    const auto* inner_scan = graph.at(inner_scan_id).get_if<scan_node>();
    if (!inner_scan || inner_scan->table.schema.indexes.empty())
        return try_hash_join();

    std::vector<node_id> inner_conjuncts;
    if (inner_filter_id.value != invalid_graph_id)
    {
        flatten_and_terms(graph, graph.at(inner_filter_id).get<filter_node>().condition, inner_conjuncts);
        for (node_id t : inner_conjuncts)
            if (qfacts.nodes[t.value].may_raise)
                return try_hash_join();
    }

    // Represent candidate probe operands before creating any rebound graph nodes.
    struct pending_bound
    {
        std::size_t inner_ordinal = 0;
        comparison_operator op = comparison_operator::equal;
        bool is_outer_col = false;
        std::size_t outer_ordinal = 0;
        node_id existing_operand; // Used when !is_outer_col (literal/parameter).
    };

    std::vector<pending_bound> pending;
    const std::vector<node_id> no_rows;

    // 1. Extract cross-side join bounds from join_filter (inner col vs outer col or constant/param).
    for (node_id term : join_conjuncts)
    {
        const auto* cmp = graph.at(term).get_if<comparison_node>();
        if (!cmp || !is_index_bound_op(cmp->operation))
            continue;
        const auto* lcol = graph.at(cmp->left).get_if<column_node>();
        const auto* rcol = graph.at(cmp->right).get_if<column_node>();

        auto try_side = [&](const column_node* target_col, node_id other_id, comparison_operator op)
        {
            if (!target_col || target_col->input.value != join_id.value || target_col->ordinal < left_width)
                return;
            const std::size_t inner_ord = target_col->ordinal - left_width;
            if (const auto* ocol = graph.at(other_id).get_if<column_node>())
            {
                if (ocol->input.value == join_id.value && ocol->ordinal < left_width &&
                    left_schema[ocol->ordinal].type == data_type::INT)
                    pending.push_back({inner_ord, op, true, ocol->ordinal, {}});
            }
            else if (operand_is_safe_int(graph, qfacts, other_id, join_id, no_rows))
            {
                pending.push_back({inner_ord, op, false, 0, other_id});
            }
        };

        try_side(lcol, cmp->right, cmp->operation);
        try_side(rcol, cmp->left, flip_comparison(cmp->operation));
    }

    // 2. Also include safe constant/parameter bounds from inner_filter directly on inner_scan.
    for (node_id term : inner_conjuncts)
    {
        const auto* cmp = graph.at(term).get_if<comparison_node>();
        if (!cmp || !is_index_bound_op(cmp->operation))
            continue;
        const auto* lcol = graph.at(cmp->left).get_if<column_node>();
        const auto* rcol = graph.at(cmp->right).get_if<column_node>();
        if (lcol && lcol->input.value == inner_scan_id.value &&
            operand_is_safe_int(graph, qfacts, cmp->right, inner_scan_id, no_rows))
            pending.push_back({lcol->ordinal, cmp->operation, false, 0, cmp->right});
        else if (rcol && rcol->input.value == inner_scan_id.value &&
                 operand_is_safe_int(graph, qfacts, cmp->left, inner_scan_id, no_rows))
            pending.push_back({rcol->ordinal, flip_comparison(cmp->operation), false, 0, cmp->left});
    }

    if (pending.empty())
        return try_hash_join();

    // Encode pending index into raw_key_bound.operand temporarily to reuse match_index_from_bounds.
    std::vector<raw_key_bound> raw_bounds;
    raw_bounds.reserve(pending.size());
    for (std::size_t i = 0; i < pending.size(); ++i)
        raw_bounds.push_back({pending[i].inner_ordinal, pending[i].op, node_id{i}});

    std::optional<ranked_index_match> best;
    for (const index_schema& idx : inner_scan->table.schema.indexes)
    {
        auto matched = match_index_from_bounds(*inner_scan, idx, raw_bounds, false, optimization);
        if (!matched)
            continue;
        // Must use at least one outer-row probe condition to justify index_nested_loop.
        bool uses_outer = false;
        for (const auto& c : matched->access.conditions)
            if (pending[c.operand.value].is_outer_col)
                uses_outer = true;
        if (!uses_outer)
            continue;
        if (!best || is_better_index_match(*matched, *best))
            best = std::move(matched);
    }

    if (!best)
        return try_hash_join();

    // Count how many new outer-row probe column_nodes we need; verify max_nodes budget first.
    std::vector<std::size_t> unique_outer_ords;
    for (const auto& c : best->access.conditions)
    {
        const auto& p = pending[c.operand.value];
        if (p.is_outer_col &&
            std::find(unique_outer_ords.begin(), unique_outer_ords.end(), p.outer_ordinal) == unique_outer_ords.end())
            unique_outer_ords.push_back(p.outer_ordinal);
    }
    if (count_total_nodes(plan) + unique_outer_ords.size() > options.max_nodes)
        return try_hash_join();

    // Append rebound outer-row probe column_nodes (input = join.left) and rewrite operand IDs.
    std::vector<std::pair<std::size_t, node_id>> probe_nodes;
    probe_nodes.reserve(unique_outer_ords.size());
    for (std::size_t ord : unique_outer_ords)
    {
        auto col = std::make_unique<column_node>();
        col->input = join.left;
        col->ordinal = ord;
        auto out = std::make_unique<scalar_output>();
        out->type = left_schema[ord].type;
        out->nullable = left_schema[ord].nullable;
        col->output = std::move(out);
        probe_nodes.push_back({ord, graph.add(std::move(col))});
    }

    for (auto& c : best->access.conditions)
    {
        const auto& p = pending[c.operand.value];
        if (p.is_outer_col)
        {
            const auto it = std::find_if(probe_nodes.begin(), probe_nodes.end(),
                [&](const auto& item) { return item.first == p.outer_ordinal; });
            c.operand = it->second;
        }
        else
        {
            c.operand = p.existing_operand;
        }
    }

    return join_choice{join_id, join_algorithm::index_nested_loop, std::move(best->access), {}, false};
}













} // namespace


namespace db
{

/*
    CLASS : OPTIMIZER                                        [G3 / G5]
    docs:
        Take ownership of a query_plan and return a physical_plan containing the graph
        and one set of scan/join implementation choices for each query.
        Keep runtime objects and mutable execution state outside the returned plan.

    methods:
        optimize : Validate, analyze, apply enabled safe rules and select implementations.

    baseline:
        First implement the path with all optimization gates disabled: validate options
        and graph, analyze dependencies, assign sequential access to every Scan and
        ordinary nested loops to every Join, then validate and return the physical plan.
        Disabled optimization still produces a complete executable description.

    rewrites:
        Add predicate pushdown, column pruning and join transformations individually.
        Check applicability and budgets before rewriting; update schemas, slot mappings
        and edges together. After each committed rewrite validate and analyze again.
        Preserve result columns, duplicate multiplicity, NULL, required ordering and
        demand/error behavior. A shared expression never implies shared mutable cursors.
        Select indexes only after G4 execution support and scheduling contracts exist.
        Bound candidate search; retain a verified choice when the search budget is spent.
        Without explicit statistics, use deterministic rules rather than invented costs.

    errors:
        An inapplicable rule retains the original choice; internal errors still propagate.
        On failure release the owned local plan without promising to restore moved input.
        Verify each enabled rule against the baseline's results and expression errors.
*/

physical_plan optimizer::optimize(query_plan plan, optimizer_options optimization,
                                  planner_options options) const
{
    if (!legal_option(options) || !legal_optimizer_option(optimization))
        throw db_error(error_code::invalid_argument, "invalid optimizer or planner options");

    validate_plan(plan, options);
    plan_analysis analysis = graph_analyzer{}.analyze(plan, options);
    if (analysis.queries.size() != plan.queries.size())
        throw db_error(error_code::internal_error, "analysis query count mismatch");

    auto refresh = [&]()
    {
        validate_plan(plan, options);
        analysis = graph_analyzer{}.analyze(plan, options);
    };

    // Apply enabled logical graph rewrites; validate and re-analyze after every commit.
    if (optimization.enable_join_reordering)
    {
        while (apply_join_reordering(plan, analysis, optimization, options))
            refresh();
    }
    if (optimization.enable_predicate_pushdown)
    {
        while (apply_predicate_pushdown(plan, analysis, options))
            refresh();
    }
    if (optimization.enable_column_pruning)
    {
        while (apply_column_pruning(plan, optimization, options))
            refresh();
    }

    physical_plan result;
    result.graph = std::move(plan);
    result.queries.resize(result.graph.queries.size());

    // First choose Join implementations (index_nested_loop may append outer-row probe nodes).
    bool added_probe_nodes = false;
    for (std::size_t q = 0; q < result.graph.queries.size(); ++q)
    {
        const auto consumers = find_stream_consumers(result.graph.queries[q]);
        const std::size_t before = result.graph.queries[q].nodes.size();
        auto& impl = result.queries[q];
        for (std::size_t n = 0; n < before; ++n)
        {
            if (result.graph.queries[q].nodes[n]->is<join_node>())
            {
                impl.joins.push_back(select_join_choice(
                    result.graph, analysis, q, node_id{n}, consumers, optimization, options));
            }
        }
        if (result.graph.queries[q].nodes.size() != before)
            added_probe_nodes = true;
    }

    if (added_probe_nodes)
    {
        validate_plan(result.graph, options);
        analysis = graph_analyzer{}.analyze(result.graph, options);
    }

    // Choose Scan access paths using access_path_selector.
    access_path_selector selector;
    for (std::size_t q = 0; q < result.graph.queries.size(); ++q)
    {
        const auto& graph = result.graph.queries[q];
        const auto consumers = find_stream_consumers(graph);
        auto& impl = result.queries[q];
        for (std::size_t n = 0; n < graph.nodes.size(); ++n)
        {
            if (!graph.nodes[n]->is<scan_node>())
                continue;
            const node_id scan_id{n};
            table_access chosen = sequential_access{};
            if (optimization.enable_index_scan)
            {
                const node_id consumer = consumers[n];
                if (consumer.value != invalid_graph_id && graph.at(consumer).is<filter_node>())
                {
                    access_context ctx;
                    ctx.query = query_id{q};
                    ctx.scan = scan_id;
                    ctx.filter = consumer;
                    chosen = selector.choose_scan(result.graph, analysis, ctx, optimization, options);
                }
            }
            impl.scans.push_back({scan_id, std::move(chosen)});
        }
    }

    validate_plan(result, options);
    return result;
}

/*
    CLASS : ACCESS PATH SELECTOR                             [G4]
    docs:
        Choose how a Scan reads candidate rows using existing graph expressions.
        Describe deferred index conditions here; execution evaluates operands and builds
        actual integer ranges at an approved scan/probe point.

    inputs:
        plan/analysis  : Borrowed graph and facts from that exact unmodified revision.
        context.query  : Query containing the target scan and all operand node IDs.
        context.scan   : Target Scan node.
        context.filter : Original filter site, or invalid ID when there is no filter.
        available_rows : Current rows already bound before the target scan opens.
        index          : One target-table index snapshot, used only by match_index.

    methods:
        match_index : Return an owned index_access for one safe candidate, or nullopt.
        choose_scan : Enumerate target-table indexes and return table_access; no safe
                      candidate or disabled index scanning yields sequential_access.

    match_index logic:
        1. Validate options, graph/analysis dimensions and context IDs. Caller guarantees
           analysis freshness; matching dimensions alone cannot detect stale facts.
        2. Check the index against the scan's table snapshot, ready state and supported
           INT key definitions. A legitimate unusable index is a normal missing candidate.
        3. Identify conditions on target index columns from the original predicate graph.
           Normalize comparison direction and preserve the complete Filter for rechecks.
        4. Require scalar INT operands independent of the target scan. Their current-row
           dependencies must already be bound; query parameters belong to this invocation.
        5. Prove that boundary evaluation and skipping candidate rows preserve demand and
           observable expression errors. Availability alone is insufficient; reject a
           candidate when safety cannot be established, including unsafe subquery bounds.
        6. Organize conditions by index key position, using supported equality prefixes
           and the next range key. Prove NULL completeness for every skip_nulls key,
           including keys outside the chosen prefix, and enforce description budgets.
        7. Return index metadata and conditions containing operand node IDs, not endpoints.

    choose_scan logic:
        Enumerate the Scan's owned schema snapshot without rereading catalog or storage.
        Use the same matcher for candidates. Prefer a full equality key, then a longer
        equality prefix, then a bounded next key; break ties by index ID deterministically.
        Index joins can reuse matching only after their probe bindings are defined.

    errors:
        Invalid options -> invalid_argument; broken graph/context -> internal_error;
        explicit limits -> resource_limit. Inputs remain unchanged on every path.
        nullopt means no safe access, not contradictory runtime bounds. Contradictory
        evaluated conditions can produce empty ranges later. Do not catch arbitrary
        errors and disguise them as sequential-scan fallback.

    boundaries to settle before index joins and complex bounds:
        Join-filter columns read the joined row, which does not exist before an inner
        probe. Define who constructs rebound outer-row probe expressions or an explicit
        slot mapping; the const matcher cannot manufacture new graph operands itself.
        index_access has no guarded-evaluation schedule yet. Reject plans that need one
        until physical descriptors and execution support it. Keeping Filter alone cannot
        recover errors skipped with unread rows. IN subqueries stay predicates; their
        result sets are not scalar bounds. Range normalization stays in execution.
*/

std::optional<index_access> access_path_selector::match_index(
    const query_plan& plan, const plan_analysis& analysis,
    const access_context& context, const index_schema& index,
    optimizer_options optimization, planner_options options) const
{
    auto matched = match_index_internal(plan, analysis, context, index, optimization, options);
    if (!matched)
        return std::nullopt;
    return std::move(matched->access);
}

table_access access_path_selector::choose_scan(
    const query_plan& plan, const plan_analysis& analysis,
    const access_context& context, optimizer_options optimization,
    planner_options options) const
{
    validate_access_context(plan, analysis, context, optimization, options);
    if (!optimization.enable_index_scan || context.filter.value == invalid_graph_id)
        return sequential_access{};

    const scan_node& scan = plan.queries[context.query.value].at(context.scan).get<scan_node>();
    std::optional<ranked_index_match> best;
    for (const index_schema& idx : scan.table.schema.indexes)
    {
        auto matched = match_index_internal(plan, analysis, context, idx, optimization, options);
        if (matched && (!best || is_better_index_match(*matched, *best)))
            best = std::move(matched);
    }
    if (!best)
        return sequential_access{};
    return std::move(best->access);
}

} // namespace db
