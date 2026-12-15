#pragma once

#include <db/planner/planner.h>
#include <vector>

namespace db::planner_detail
{

bool legal_option(const planner_options& options) noexcept;
bool legal_optimizer_option(const optimizer_options& options) noexcept;
bool nullable(const table_schema& table, const column_schema& column);

// Visit each local edge in order, including repeated IDs and row bindings.
// A subquery's target is a query_id, so only its caller-side expressions belong here.
template<class F>
void for_each_child(const graph_node& node, F&& func)
{
    const auto visit_all = [&](const std::vector<node_id>& ids)
    {
        for (const auto& id : ids)
            func(id);
    };

    switch (node.kind())
    {
        case node_kind::literal:
        case node_kind::truth_literal:
        case node_kind::parameter:
        case node_kind::scan:
            break;
        case node_kind::column:
            func(node.get<column_node>().input);
            break;
        case node_kind::comparison:
        {
            const auto& comparison = node.get<comparison_node>();
            func(comparison.left);
            func(comparison.right);
            break;
        }
        case node_kind::null_check:
            func(node.get<null_check_node>().input);
            break;
        case node_kind::like:
            func(node.get<like_node>().input);
            break;
        case node_kind::in_values:
            func(node.get<in_values_node>().input);
            break;
        case node_kind::logical_and:
            visit_all(node.get<and_node>().terms);
            break;
        case node_kind::scalar_subquery:
            visit_all(node.get<scalar_subquery_node>().call.arguments);
            break;
        case node_kind::in_subquery:
        {
            const auto& subquery = node.get<in_subquery_node>();
            func(subquery.input);
            visit_all(subquery.call.arguments);
            break;
        }
        case node_kind::join:
        {
            const auto& join = node.get<join_node>();
            func(join.left);
            func(join.right);
            break;
        }
        case node_kind::filter:
        {
            const auto& filter = node.get<filter_node>();
            func(filter.input);
            func(filter.condition);
            break;
        }
        case node_kind::project:
        {
            const auto& project = node.get<project_node>();
            func(project.input);
            visit_all(project.columns);
            break;
        }
        case node_kind::aggregate:
        {
            const auto& aggregate = node.get<aggregate_node>();
            func(aggregate.input);
            if (aggregate.group_key)
                func(*aggregate.group_key);
            for (const auto& term : aggregate.aggregates)
                if (term.argument)
                    func(*term.argument);
            visit_all(aggregate.dependent_columns);
            break;
        }
        case node_kind::sort:
        {
            const auto& sort = node.get<sort_node>();
            func(sort.input);
            func(sort.key);
            break;
        }
        case node_kind::limit:
            func(node.get<limit_node>().input);
            break;
    }
}

} // namespace db::planner_detail
