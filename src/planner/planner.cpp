#include <db/planner/planner.h>
#include <db/common/error.h>
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace
{

using namespace db;

bool legal_option(const planner_options& options)
{
    return options.max_depth > 0 && options.max_nodes > 0 &&
           options.max_queries > 0 && options.memory_limit_bytes > 0;
}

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

bool valid_type(data_type type)
{
    return type == data_type::INT || type == data_type::FLOAT || type == data_type::VARCHAR;
}

bool matches(const value& item, data_type type, bool nullable)
{
    if (std::holds_alternative<std::monostate>(item))
        return nullable;
    if (const auto* number = std::get_if<double>(&item))
        return type == data_type::FLOAT && std::isfinite(*number);
    return (type == data_type::INT && std::holds_alternative<std::int32_t>(item)) ||
           (type == data_type::VARCHAR && std::holds_alternative<std::string>(item));
}

bool valid_comparison(comparison_operator op)
{
    return op >= comparison_operator::equal && op <= comparison_operator::greater_equal;
}

template<class A, class B>
bool same_type(const A& lhs, const B& rhs)
{
    return lhs.type == rhs.type && lhs.nullable == rhs.nullable;
}

bool nullable(const table_schema& table, const column_schema& column)
{
    if (table.primary_key)
    {
        const auto& key = table.primary_key->columns;
        if (std::find(key.begin(), key.end(), column.id) != key.end())
            return false;
    }
    return column.declared_nullable;
}



// Validation reads the owned snapshots only. Keep the same IDs in diagnostics
// even for disconnected nodes and for references to a different query.
struct plan_validator
{
    const query_plan& plan;
    const planner_options& options;
    std::size_t remaining;
    std::size_t query = invalid_graph_id;
    std::size_t node = invalid_graph_id;

    void require(bool condition, const char* reason)const
    {
        if (!condition)
            fail(reason);
    }

    [[noreturn]] void fail(const char* reason, error_code code = error_code::internal_error) const
    {
        std::string message = "validate_plan";
        if (query != invalid_graph_id)
            message += " query " + std::to_string(query);
        if (node != invalid_graph_id)
            message += " node " + std::to_string(node);
        throw db_error(code, message + ": " + reason);
    }
    // Charge owned storage and the peak scratch space before allocating it.
    // Vector slots include spare capacity. Text is counted in content bytes.
    void charge(std::size_t count, std::size_t width = 1)
    {
        if (count > remaining / width)
            fail("memory budget exceeded", error_code::resource_limit);
        remaining -= count * width;
    }

    template<class T>
    void account(const std::vector<T>& items)
    {
        charge(items.capacity(), sizeof(T));
    }

    void account(const value& item)
    {
        if (const auto* text = std::get_if<std::string>(&item))
            charge(text->size());
    }

    void account(const index_schema& index)
    {
        charge(index.name.size());
        charge(index.file_path.native().size(), sizeof(std::filesystem::path::value_type));
        account(index.columns);
    }

    void account(const table_schema& table)
    {
        charge(table.name.size());
        charge(table.heap_path.native().size(), sizeof(std::filesystem::path::value_type));
        account(table.columns);
        for (const auto& column : table.columns)
        {
            charge(column.name.size());
            account(column.default_value);
        }
        account(table.indexes);
        for (const auto& index : table.indexes)
            account(index);
        if (table.primary_key)
        {
            charge(table.primary_key->name.size());
            account(table.primary_key->columns);
        }
        account(table.foreign_keys);
        for (const auto& key : table.foreign_keys)
        {
            charge(key.name.size());
            account(key.child_columns);
            account(key.parent_columns);
        }
    }

    // Check every descriptor before examining edges, including forward references
    // and the result descriptors of queries that appear later in the arena.
    void check_outputs(const query_graph& graph)
    {
        account(graph.parameters);
        for (const auto& parameter : graph.parameters)
        {
            charge(parameter.label.size());
            require(valid_type(parameter.output.type), "invalid parameter type");
        }
        account(graph.nodes);
        for (node = 0; node < graph.nodes.size(); ++node)
        {
            const auto& ptr = graph.nodes[node];
            require(ptr != nullptr, "empty node slot");
            require(ptr->output != nullptr, "missing output");
            if (ptr->is_scalar())
            {
                const auto* out = ptr->output->get_if<scalar_output>();
                require(out && valid_type(out->type), "expected a typed scalar output");
                charge(sizeof(scalar_output));
            }
            else if (ptr->is_predicate())
            {
                require(ptr->output->is<truth_output>(), "expected a truth output");
                charge(sizeof(truth_output));
            }
            else
            {
                const auto* out = ptr->output->get_if<rows_output>();
                require(ptr->is_relation() && out, "unknown node kind or invalid row output");
                charge(sizeof(rows_output));
                account(out->columns);
                for (const auto& column : out->columns)
                {
                    require(valid_type(column.type), "invalid output column type");
                    charge(column.label.size());
                }
            }
        }
        node = graph.result.value;
        require(node < graph.nodes.size() && graph.nodes[node]->is_relation(),
                "result must refer to a row stream");
        node = invalid_graph_id;
    }

    const query_graph& graph() const { return plan.queries[query]; }

    const graph_node& input(node_id id) const
    {
        require(id.value < graph().nodes.size(), "local node ID out of range");
        return *graph().nodes[id.value];
    }

    const scalar_output& scalar(node_id id) const
    {
        const auto* out = input(id).output->get_if<scalar_output>();
        require(out != nullptr, "expected a scalar input");
        return *out;
    }

    const result_schema& rows(node_id id) const
    {
        const auto* out = input(id).output->get_if<rows_output>();
        require(out != nullptr, "expected a row stream input");
        return out->columns;
    }

    template<class T>
    const T& checked(const graph_node& current)
    {
        const auto* concrete = current.get_if<T>();
        require(concrete != nullptr, "node class disagrees with kind");
        charge(sizeof(T));
        return *concrete;
    }

    const result_column& check_call(const subquery_call& call)
    {
        account(call.arguments);
        require(call.query.value < plan.queries.size(), "invalid subquery target");
        const auto& callee = plan.queries[call.query.value];
        require(call.arguments.size() == callee.parameters.size(), "wrong subquery argument count");
        for (std::size_t i = 0; i < call.arguments.size(); ++i)
            require(same_type(scalar(call.arguments[i]), callee.parameters[i].output),
                    "subquery argument type or nullability mismatch");
        const auto& columns = callee.at(callee.result).output->get<rows_output>().columns;
        require(columns.size() == 1, "subquery must return a single column");
        return columns.front();
    }

    void check_scan(const scan_node& scan, const result_schema& out)
    {
        const auto& table = scan.table.schema;
        account(table);
        require(scan.table.database != invalid_database_id && scan.table.database != 0 &&
                table.id != invalid_table_id && table.id != 0, "invalid scan table identity");
        require(!table.columns.empty() && table.columns.size() == out.size(), "wrong scan width");
        for (std::size_t i = 0; i < out.size(); ++i)
        {
            const auto& column = table.columns[i];
            require(column.ordinal == i && column.name == out[i].label &&
                    column.type == out[i].type && nullable(table, column) == out[i].nullable,
                    "scan schema differs from table snapshot");
        }
    }

    void check_layout(const result_schema& out, const result_schema& first,
                      const result_schema* second = nullptr) const
    {
        std::size_t pos = 0;
        const auto append = [&](const result_schema& columns)
        {
            for (const auto& column : columns)
            {
                require(pos < out.size() && same_type(out[pos], column) &&
                        out[pos].label == column.label, "row layout mismatch");
                ++pos;
            }
        };
        append(first);
        if (second)
            append(*second);
        require(pos == out.size(), "unexpected output columns");
    }

    void check_aggregate(const aggregate_node& agg, const result_schema& out)
    {
        rows(agg.input);
        account(agg.aggregates);
        account(agg.dependent_columns);
        std::size_t pos = 0;
        const auto append = [&](node_id id)
        {
            require(pos < out.size() && same_type(out[pos], scalar(id)), "aggregate column mismatch");
            ++pos;
        };
        if (agg.group_key)
            append(*agg.group_key);
        for (const auto& term : agg.aggregates)
        {
            const auto fn = term.function;
            require(fn >= aggregate_function::count && fn <= aggregate_function::sum,
                    "invalid aggregate function");
            require(term.argument || fn == aggregate_function::count, "missing aggregate argument");
            const auto type = term.argument ? scalar(*term.argument).type : data_type::INT;
            if (fn == aggregate_function::average || fn == aggregate_function::sum)
                require(type != data_type::VARCHAR, "aggregate requires a numeric argument");
            const auto result = fn == aggregate_function::count ? data_type::INT :
                                fn == aggregate_function::average ? data_type::FLOAT : type;
            require(pos < out.size() && out[pos].type == result &&
                    out[pos].nullable == (fn != aggregate_function::count),
                    "aggregate result type or nullability mismatch");
            ++pos;
        }
        for (auto id : agg.dependent_columns)
            append(id);
        require(pos == out.size(), "wrong aggregate width");
    }

    void check_node(const graph_node& current)
    {
        const node_id self{node};
        switch (current.kind())
        {
            case node_kind::literal:
            {
                const auto& item = checked<literal_node>(current).item;
                account(item);
                const auto& out = scalar(self);
                require(matches(item, out.type, out.nullable), "literal type mismatch");
                break;
            }
            case node_kind::truth_literal:
            {
                const auto item = checked<truth_literal_node>(current).item;
                require(item == truth_value::false_value || item == truth_value::true_value ||
                        item == truth_value::unknown, "invalid truth literal");
                break;
            }
            case node_kind::column:
            {
                const auto& column = checked<column_node>(current);
                const auto& columns = rows(column.input);
                require(column.ordinal < columns.size(), "column ordinal out of range");
                require(same_type(scalar(self), columns[column.ordinal]), "column type mismatch");
                break;
            }
            case node_kind::parameter:
            {
                const auto slot = checked<parameter_node>(current).ordinal;
                require(slot < graph().parameters.size(), "parameter slot out of range");
                require(same_type(scalar(self), graph().parameters[slot].output),
                        "parameter type mismatch");
                break;
            }
            case node_kind::comparison:
            {
                const auto& cmp = checked<comparison_node>(current);
                require(valid_comparison(cmp.operation), "invalid comparison operator");
                require(scalar(cmp.left).type == scalar(cmp.right).type, "incompatible comparison");
                break;
            }
            case node_kind::null_check:
                scalar(checked<null_check_node>(current).input);
                break;
            case node_kind::like:
            {
                const auto& like = checked<like_node>(current);
                charge(like.pattern.size());
                require(scalar(like.input).type == data_type::VARCHAR, "LIKE requires VARCHAR");
                break;
            }
            case node_kind::in_values:
            {
                const auto& in = checked<in_values_node>(current);
                account(in.values);
                const auto type = scalar(in.input).type;
                for (const auto& item : in.values)
                {
                    account(item);
                    require(matches(item, type, true), "incompatible IN value");
                }
                break;
            }
            case node_kind::logical_and:
            {
                const auto& terms = checked<and_node>(current).terms;
                account(terms);
                for (auto term : terms)
                    require(input(term).is_predicate(), "AND requires predicates");
                break;
            }
            case node_kind::scalar_subquery:
            {
                const auto& column = check_call(checked<scalar_subquery_node>(current).call);
                // Even a non-null column yields NULL when the subquery returns no rows.
                require(scalar(self).type == column.type && scalar(self).nullable,
                        "invalid scalar subquery output");
                break;
            }
            case node_kind::in_subquery:
            {
                const auto& in = checked<in_subquery_node>(current);
                require(scalar(in.input).type == check_call(in.call).type, "incompatible IN subquery");
                break;
            }
            case node_kind::scan:
                check_scan(checked<scan_node>(current), rows(self));
                break;
            case node_kind::join:
            {
                const auto& join = checked<join_node>(current);
                check_layout(rows(self), rows(join.left), &rows(join.right));
                break;
            }
            case node_kind::filter:
            {
                const auto& filter = checked<filter_node>(current);
                check_layout(rows(self), rows(filter.input));
                require(input(filter.condition).is_predicate(), "filter requires a predicate");
                break;
            }
            case node_kind::project:
            {
                const auto& project = checked<project_node>(current);
                rows(project.input);
                account(project.columns);
                const auto& out = rows(self);
                require(out.size() == project.columns.size(), "wrong projection width");
                for (std::size_t i = 0; i < out.size(); ++i)
                    require(same_type(out[i], scalar(project.columns[i])), "projection type mismatch");
                break;
            }
            case node_kind::aggregate:
                check_aggregate(checked<aggregate_node>(current), rows(self));
                break;
            case node_kind::sort:
            {
                const auto& sort = checked<sort_node>(current);
                check_layout(rows(self), rows(sort.input));
                scalar(sort.key);
                require(sort.direction == sort_direction::ascending ||
                        sort.direction == sort_direction::descending, "invalid sort direction");
                break;
            }
            case node_kind::limit:
                check_layout(rows(self), rows(checked<limit_node>(current).input));
                break;
        }
    }

    // Reuse Kahn's level traversal for the two independent ID spaces. Edges
    // point from users to inputs, so reverse order visits dependencies first.
    template<class Edges>
    std::vector<std::size_t> topological_order(std::size_t count, Edges edges, bool calls)
    {
        std::vector<std::size_t> degree(count, 0);
        std::vector<std::size_t> order;
        order.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            edges(i, [&](std::size_t child) {
                require(child < count, "dependency ID out of range");
                ++degree[child];
            });
        for (std::size_t i = 0; i < count; ++i)
            if (degree[i] == 0)
                order.push_back(i);

        std::size_t depth = 0;
        std::size_t head = 0;
        while (head < order.size())
        {
            if (++depth > options.max_depth)
            {
                if (calls)
                    query = order[head];
                else
                    node = order[head];
                fail(calls ? "query call depth exceeded" : "node depth exceeded",
                     error_code::resource_limit);
            }
            const auto end = order.size();
            while (head < end)
                edges(order[head++], [&](std::size_t child) {
                    if (--degree[child] == 0)
                        order.push_back(child);
                });
        }
        if (order.size() != count)
        {
            // A remaining edge identifies both the query and the offending node.
            for (std::size_t i = 0; i < count; ++i)
                if (degree[i])
                    edges(i, [&](std::size_t child) {
                        if (degree[child])
                            fail(calls ? "query call cycle" : "node dependency cycle");
                    });
        }
        return order;
    }

    struct binding
    {
        node_id row;
        bool consumed = false;
    };

    void check_graph()
    {
        const auto& local = graph();
        const auto order = topological_order(local.nodes.size(), [&](std::size_t i, auto visit) {
            node = i;
            for_each_child(*local.nodes[i], [&](node_id child) { visit(child.value); });
        }, false);

        // An expression may depend on one current row, parameters, or neither.
        // Merge that row through shared expressions once, stopping at relations.
        std::vector<binding> state(local.nodes.size());
        for (auto it = order.rbegin(); it != order.rend(); ++it)
        {
            node = *it;
            const auto& current = *local.nodes[node];
            auto& row = state[node].row;
            for_each_child(current, [&](node_id id) {
                auto& child = state[id.value];
                const bool stream = local.nodes[id.value]->is_relation();
                if (stream && current.is_relation())
                {
                    require(!child.consumed, "row stream has multiple consumers");
                    child.consumed = true;
                    if (current.kind() == node_kind::join)
                        return;
                }
                const auto source = stream ? id : child.row;
                if (source.value == invalid_graph_id)
                    return;
                require(row.value == invalid_graph_id || row.value == source.value,
                        "expression reads a different current row");
                row = source;
            });
        }
        node = invalid_graph_id;
    }

    void check_calls()
    {
        topological_order(plan.queries.size(), [&](std::size_t i, auto visit) {
            query = i;
            const auto& nodes = graph().nodes;
            for (node = 0; node < nodes.size(); ++node)
            {
                if (const auto* sub = nodes[node]->get_if<scalar_subquery_node>())
                    visit(sub->call.query.value);
                else if (const auto* in = nodes[node]->get_if<in_subquery_node>())
                    visit(in->call.query.value);
            }
            node = invalid_graph_id;
        }, true);
        query = invalid_graph_id;
    }

    void account(const index_access& access)
    {
        account(access.index);
        account(access.conditions);
    }

    void check_index(const index_access& access, const scan_node& scan, node_id outer = {}) const
    {
        const auto& table = scan.table.schema;
        const auto& index = access.index;
        const auto found = std::find_if(table.indexes.begin(), table.indexes.end(),
            [&](const index_schema& item) { return item.id == index.id; });
        require(index.id != invalid_index_id && index.id != 0 && found != table.indexes.end() &&
                index.state == index_state::ready && found->state == index.state &&
                found->name == index.name && found->columns == index.columns &&
                found->origin == index.origin && found->file_path == index.file_path &&
                index.null_policy == index_null_policy::skip_nulls &&
                found->null_policy == index.null_policy, "index is not ready or differs from table");
        require(!index.columns.empty() && !access.conditions.empty(), "empty index access");
        for (const auto& condition : access.conditions)
        {
            require(condition.key_position < index.columns.size() && valid_comparison(condition.operation),
                    "invalid index key position or comparison");
            const auto& operand = input(condition.operand);
            if (operand.is_subquery())
                continue; // The logical pass already checked the call and its arguments.
            require(scalar(condition.operand).type == data_type::INT, "index operand must be INT");
            if (const auto* column = operand.get_if<column_node>())
                require(column->input.value == outer.value, "index operand row is unavailable");
        }
        bool equality_prefix = true;
        for (std::size_t i = 0; i < index.columns.size(); ++i)
        {
            const auto id = index.columns[i];
            const auto column = std::find_if(table.columns.begin(), table.columns.end(),
                [&](const column_schema& item) { return item.id == id; });
            require(id != invalid_column_id && id != 0 && column != table.columns.end() &&
                    column->type == data_type::INT, "invalid INT index key");
            bool constrained = false;
            bool equality = false;
            for (const auto& condition : access.conditions)
                if (condition.key_position == i)
                {
                    constrained = true;
                    equality |= condition.operation == comparison_operator::equal;
                }
            require(!constrained || equality_prefix, "index condition skips equality prefix");
            require(constrained || !nullable(table, *column), "index could skip NULL keys");
            equality_prefix = equality_prefix && equality;
        }
    }

    void check_choices(const query_implementation& choices)
    {
        const auto& nodes = graph().nodes;
        std::vector<unsigned char> seen(nodes.size(), 0);
        const auto choice = [&](node_id id, node_kind kind) -> const graph_node& {
            node = id.value;
            const auto& target = input(id);
            require(target.kind() == kind, "implementation choice for wrong node kind");
            require(!seen[node], "duplicate implementation choice");
            seen[node] = 1;
            return target;
        };

        for (const auto& scan : choices.scans)
        {
            const auto& target = choice(scan.node, node_kind::scan).get<scan_node>();
            require(!scan.access.valueless_by_exception(), "missing scan access");
            if (const auto* access = std::get_if<index_access>(&scan.access))
                check_index(*access, target);
        }
        for (const auto& join : choices.joins)
        {
            const auto& target = choice(join.node, node_kind::join).get<join_node>();
            switch (join.algorithm)
            {
                case join_algorithm::nested_loop:
                case join_algorithm::block_nested_loop:
                    require(!join.inner_access, "unexpected inner index access");
                    break;
                case join_algorithm::index_nested_loop:
                {
                    require(join.inner_access.has_value(), "missing inner index access");
                    auto right = target.right;
                    if (const auto* filter = input(right).get_if<filter_node>())
                        right = filter->input;
                    const auto* scan = input(right).get_if<scan_node>();
                    require(scan != nullptr, "index join needs a scan or filtered scan on the right");
                    check_index(*join.inner_access, *scan, target.left);
                    break;
                }
                default:
                    fail("invalid join algorithm");
            }
        }
        for (node = 0; node < nodes.size(); ++node)
            if (nodes[node]->is<scan_node>() || nodes[node]->is<join_node>())
                require(seen[node], "missing implementation choice");
        node = invalid_graph_id;
    }

    void account_choices(const std::vector<query_implementation>& choices)
    {
        charge(sizeof(choices));
        account(choices);
        for (query = 0; query < choices.size(); ++query)
        {
            account(choices[query].scans);
            account(choices[query].joins);
            for (const auto& scan : choices[query].scans)
                if (const auto* access = std::get_if<index_access>(&scan.access))
                    account(*access);
            for (const auto& join : choices[query].joins)
                if (join.inner_access)
                    account(*join.inner_access);
        }
        query = invalid_graph_id;
    }

    void validate(const std::vector<query_implementation>* choices = nullptr)
    {
        if (!legal_option(options))
            fail("invalid planner options", error_code::invalid_argument);
        if (plan.queries.size() > options.max_queries)
            fail("query count exceeded", error_code::resource_limit);
        query = plan.root.value;
        require(query < plan.queries.size(), "invalid root query");
        require(graph().parameters.empty(), "root query requires parameters");

        charge(sizeof(query_plan));
        charge(192); // Bounded diagnostic with two decimal IDs and a static reason.
        account(plan.queries);
        std::size_t nodes_left = options.max_nodes;
        for (query = 0; query < plan.queries.size(); ++query)
        {
            const auto count = graph().nodes.size();
            if (count > nodes_left)
                fail("total node count exceeded", error_code::resource_limit);
            nodes_left -= count;
            check_outputs(graph());
        }
        for (query = 0; query < plan.queries.size(); ++query)
        {
            const auto& nodes = graph().nodes;
            for (node = 0; node < nodes.size(); ++node)
                check_node(*nodes[node]);
            node = invalid_graph_id;
        }

        // All owned snapshots coexist with the traversal scratch space.
        query = invalid_graph_id;
        if (choices)
            account_choices(*choices);

        // Traversals run one at a time. The order vector survives the degree
        // array, which is released before allocating the current-row bindings.
        const auto available = remaining;
        for (query = 0; query < plan.queries.size(); ++query)
        {
            charge(graph().nodes.size(), sizeof(std::size_t) +
                   std::max(sizeof(binding), sizeof(std::size_t)));
            check_graph();
            remaining = available;
        }
        query = invalid_graph_id;
        charge(plan.queries.size(), 2 * sizeof(std::size_t));
        check_calls();

        if (!choices)
            return;
        require(choices->size() == plan.queries.size(), "wrong implementation count");
        // The per-node seen flags fit in the already checked graph workspace.
        for (query = 0; query < choices->size(); ++query)
            check_choices((*choices)[query]);
    }
};

} // namespace

namespace db
{

/*
    CLASS : NODE OUTPUT
    docs:
        Describe an output's type and shape without storing computed values or rows.
        graph_node owns its descriptor through unique_ptr<node_output>.
        A null descriptor means construction is unfinished; it never means SQL NULL.
        Every node in a validated graph must have a matching concrete descriptor.

    types:
        scalar_output : SQL data_type and nullability for one value.
        truth_output  : SQL true/false/unknown, consumed by conditions and filters.
        rows_output   : Ordered result_schema for a relation's stream of rows.
        Query parameters always use scalar_output, stored by value in query_parameter.

    methods:
        destructor : Keep the base abstract with a pure virtual declaration, but provide
                     its default definition here so derived outputs can be destroyed.
        is<T>      : Inspect the concrete type; the template stays in plan.h.
        get_if<T>  : Return a typed pointer or nullptr; const access preserves constness.
        get<T>     : Return a typed reference; a mismatch throws std::bad_cast.

    boundary:
        Output types use inheritance, without a separate output-kind enum or variant.
        The polymorphic descriptors are not C++17 aggregates; construct then fill fields.
        Destruction and typed access perform no query work and never open storage.
*/
node_output::~node_output() = default;

/*
    CLASS : GRAPH NODE
    docs:
        Provide one interface for value, predicate, relation and subquery plan nodes.
        A node describes an operation and its inputs; an execution object runs it later.
        The output member owns a type description, not a cached execution result.

    methods:
        kind         : Each concrete node returns its fixed operation kind.
        is_constant  : Recognize only literal and truth_literal nodes.
        is_scalar    : Recognize value-producing operations.
        is_predicate : Recognize SQL three-valued conditions.
        is_relation  : Recognize operations that produce a stream of rows.
        is_subquery  : Recognize scalar and IN adapters around a query call.
        is/get_if/get: Inspect the concrete node type; templates remain in plan.h.

    logic:
        Classification uses the operation kind, including while output is unfinished.
        Complete graph validation checks that the kind, concrete class and output agree.
        Whether a whole expression can be folded is a separate analysis question.
        An uncorrelated subquery is not automatically a constant or safe to run early.

    errors:
        Classification is noexcept and performs no allocation, traversal or evaluation.
        Typed get throws std::bad_cast on mismatch; get_if returns nullptr instead.
*/

bool graph_node::is_constant() const noexcept
{
    return kind() == node_kind::literal || kind() == node_kind::truth_literal;
}

bool graph_node::is_scalar() const noexcept
{
    const auto node_type = kind();
    return node_type == node_kind::literal || node_type == node_kind::column ||
           node_type == node_kind::parameter || node_type == node_kind::scalar_subquery;
}

bool graph_node::is_predicate() const noexcept
{
    const auto node_type = kind();
    return node_type == node_kind::truth_literal || node_type == node_kind::comparison ||
           node_type == node_kind::null_check || node_type == node_kind::like ||
           node_type == node_kind::in_values || node_type == node_kind::logical_and ||
           node_type == node_kind::in_subquery;
}

bool graph_node::is_relation() const noexcept
{
    const auto node_type = kind();
    return node_type == node_kind::scan || node_type == node_kind::join ||
           node_type == node_kind::filter || node_type == node_kind::project ||
           node_type == node_kind::aggregate || node_type == node_kind::sort ||
           node_type == node_kind::limit;
}

bool graph_node::is_subquery() const noexcept
{
    return kind() == node_kind::scalar_subquery || kind() == node_kind::in_subquery;
}

/*
    NODES : VALUES AND PREDICATES
    docs:
        Value nodes produce one scalar; predicate nodes produce true/false/unknown.
        All input node IDs belong to the containing query_graph.

    members:
        literal.item           : Owned SQL value, including NULL.
        truth_literal.item     : Owned three-valued truth result.
        column.input/ordinal   : A relation's current row and its output column position.
        parameter.ordinal      : Slot in the current query's parameter list.
        comparison.left/right  : Scalar operands; operation preserves comparison direction.
        null_check.input       : Scalar operand; negated selects IS NOT NULL.
        like.input/pattern     : Scalar operand and owned LIKE pattern.
        in_values.input/values : Scalar operand and owned constant candidates.
        and.terms              : Conditions in original WHERE order.
        subquery_call.query    : Callee query ID in the containing query_plan.
        subquery_call.arguments: Caller-local expressions in callee parameter order.

    evaluation:
        A column reads an already bound current row; it must not advance its stream.
        AND stops at false, continues after unknown, and yields true for no terms.
        A scalar subquery yields NULL for zero rows, a value for one, and errors for many.
        IN subqueries accept many rows and retain SQL NULL and empty-result semantics.
        Every query call has its own parameters, cursors and execution state.

    boundary:
        The methods below only identify node kinds. Runtime evaluation belongs to
        execution, including short-circuiting, scalar cardinality checks and IN matching.
*/

node_kind literal_node::kind() const noexcept
{
    return node_kind::literal;
}

node_kind truth_literal_node::kind() const noexcept
{
    return node_kind::truth_literal;
}

node_kind column_node::kind() const noexcept
{
    return node_kind::column;
}

node_kind parameter_node::kind() const noexcept
{
    return node_kind::parameter;
}

node_kind comparison_node::kind() const noexcept
{
    return node_kind::comparison;
}

node_kind null_check_node::kind() const noexcept
{
    return node_kind::null_check;
}

node_kind like_node::kind() const noexcept
{
    return node_kind::like;
}

node_kind in_values_node::kind() const noexcept
{
    return node_kind::in_values;
}

node_kind and_node::kind() const noexcept
{
    return node_kind::logical_and;
}

node_kind scalar_subquery_node::kind() const noexcept
{
    return node_kind::scalar_subquery;
}

node_kind in_subquery_node::kind() const noexcept
{
    return node_kind::in_subquery;
}

/*
    NODES : RELATIONS
    docs:
        Describe row-stream transformations and the schema visible to the next node.
        Column expressions use positions in that schema, not arbitrary base-table slots.

    members:
        scan.table/source_index : Owned table snapshot and original FROM occurrence.
        join.left/right         : Input streams; concatenate left then right columns.
        filter.input/condition  : Input stream and a predicate; only true retains a row.
        project.input/columns   : Input stream and ordered output expressions.
        aggregate.input         : Rows to group and aggregate.
        aggregate.group_key     : Optional grouping expression.
        aggregate.aggregates    : Functions and arguments; only COUNT(*) omits an argument.
        dependent_columns       : Columns proven constant within each group.
        sort.input/key/direction: Input stream, ordering expression and direction.
        limit.input/bounds      : Input stream and nonnegative count/offset.

    layout:
        Join is a duplicate-preserving Cartesian product; conditions live in a filter.
        Filter, Sort and Limit preserve the input schema. Project preserves expression
        order and duplicates. Aggregate emits the optional group key, aggregate values,
        then dependent columns; a later Project restores the SELECT layout and labels.

    boundary:
        These nodes own no leases, cursors, accumulated rows or sort buffers.
        The first implementation permits one stream consumer per relation; column reads
        are current-row bindings, not additional stream consumers. Sharing a definition
        does not authorize sharing a mutable cursor or removing duplicate result rows.
*/

node_kind scan_node::kind() const noexcept
{
    return node_kind::scan;
}

node_kind join_node::kind() const noexcept
{
    return node_kind::join;
}

node_kind filter_node::kind() const noexcept
{
    return node_kind::filter;
}

node_kind project_node::kind() const noexcept
{
    return node_kind::project;
}

node_kind aggregate_node::kind() const noexcept
{
    return node_kind::aggregate;
}

node_kind sort_node::kind() const noexcept
{
    return node_kind::sort;
}

node_kind limit_node::kind() const noexcept
{
    return node_kind::limit;
}

/*
    MODULE : GRAPH PLANNING IMPLEMENTATION
    docs:
        Graph containers and validation are implemented below. Later stages keep
        declarations until their implementations are ready.

    order:
        G0 : Graph containers and validation.
        G1 : Convert bound_select into owned, parameterized query graphs.
        G2 : Derive current-row/parameter dependencies and expression error properties.
        G3 : Select sequential scans and ordinary nested-loop joins for the baseline.
        G4 : Match indexes and describe deferred bounds; execution computes the ranges.
        G5 : Add individually enabled rewrites and refresh analysis after every rewrite.

    ownership:
        Read-only calls borrow inputs until return. build and optimize take ownership
        by value and publish a completed result only on success. Do not retain AST,
        bound-object or catalog-service references inside the returned plan.

    errors:
        Invalid options -> invalid_argument; malformed graphs -> internal_error;
        explicit node/query/depth/memory limits -> resource_limit.
        Check growth and arithmetic before allocation, including output descriptors,
        schemas, traversal state and diagnostic text. add/at have no options argument;
        their callers enforce whole-plan budgets. Do not turn arbitrary exceptions
        into normal missing candidates, and do not promise bad_alloc conversion.
*/

/*
    STRUCTS : QUERY GRAPH / QUERY PLAN                         [G0]
    docs:
        query_graph owns nodes and parameters for one query; result selects its row output.
        query_plan owns all query graphs; root selects the entry query.
        node_id addresses only one graph, while query_id addresses query_plan::queries.

    methods:
        add : Take unique_ptr<graph_node>, append the object, and return its local node_id.
        at  : Resolve a local node_id to graph_node& or const graph_node&.

    logic:
        add first rejects a null argument, then checks that the new index is representable
        and not invalid_graph_id. Append without moving existing IDs and return the index
        only after insertion succeeds. Allow unfinished inputs/output during construction;
        validation checks the completed graph before it is published.

        Both at overloads check the invalid sentinel, vector bounds and a non-null slot
        before dereferencing. They never create a node, repair an edge or evaluate it.
        Appending preserves node object references; destroying or replacing the object
        invalidates them. An ID alone cannot detect use with a different valid graph.

    errors:
        add with a null argument -> invalid_argument; exhausted ID space -> resource_limit.
        at with an invalid index or empty slot -> internal_error.
        A failed add leaves existing nodes/IDs unchanged, but does not return ownership
        of its argument to the caller. A failed at does not modify the graph.

    completion:
        Verify append/lookup, const access, null and invalid-ID rejection, and stable IDs
        across vector growth. Do not sort, compact or erase slots behind existing edges.
*/


graph_node& query_graph::at(node_id id)
{
    return const_cast<graph_node&>(std::as_const(*this).at(id));
}

const graph_node& query_graph::at(node_id id) const
{
    if (id.value >= nodes.size() || !nodes[id.value])
        throw db_error(error_code::internal_error, "invalid node " + std::to_string(id.value));
    return *nodes[id.value];
}

node_id query_graph::add(std::unique_ptr<graph_node> node)
{
    if (!node)
        throw db_error(error_code::invalid_argument, "cannot append a null graph node");
    if (nodes.size() == invalid_graph_id || nodes.size() == nodes.max_size())
        throw db_error(error_code::resource_limit, "graph node IDs exhausted");
    const node_id id{nodes.size()};
    nodes.push_back(std::move(node));
    return id;
}

/*
    FUNCTIONS : VALIDATE PLAN                                [G0]
    docs:
        Validate an entire logical or physical plan without repairing or executing it.
        Both overloads borrow their input and return void on success.

    methods:
        validate_plan(query_plan)    : Check graph structure, schemas and query calls.
        validate_plan(physical_plan) : Check the logical graph, then implementation choices.

    logical checks:
        1. Validate positive option limits, total query/node counts and traversal budgets.
           Require a valid root with no caller-supplied parameters.
        2. Inspect every graph and node, including unreachable and LIMIT 0 branches.
           Check non-null nodes/output, local IDs, parameter slots and a row-valued result.
        3. Match concrete node class, kind and concrete output type. Check scalar types,
           column positions, named input categories and each relation's output layout.
        4. Bind Filter/Project/Sort/Aggregate expressions to their direct input's current
           row. Values from enclosing queries must arrive through explicit parameters.
        5. Check query-call targets, argument counts/types/nullability and single-column
           results for scalar/IN subqueries; do not evaluate their runtime cardinality.
        6. Detect local dependency cycles and query-call cycles with bounded traversal.
           Distinguish stream-consumption, expression, row-binding and query-call edges.
           Enforce the initial single-consumer stream policy without counting column reads.

    physical checks:
        Require one implementation entry per query and exactly one choice per Scan/Join.
        Reject duplicate, missing or wrong-kind choice IDs. Validate index ownership,
        supported keys and local operand IDs. For subquery operands, validate the call
        in the logical graph and leave index eligibility and timing to access selection.
        Ordinary/block nested loops have no inner_access; index nested loops require it
        and a fixed Scan or Filter(Scan) right input.

    errors:
        Apply the module's option/graph/budget error categories without changing input.
        Include query/node identity in diagnostics. Structural validation cannot prove
        an arbitrary rewrite preserves original error timing; each rule must prove that.
        Never open tables/indexes or run a subquery merely to validate a plan.
*/




void validate_plan(const query_plan& plan, planner_options options)
{
    plan_validator{plan, options, options.memory_limit_bytes}.validate();
}

void validate_plan(const physical_plan& plan, planner_options options)
{
    plan_validator{plan.graph, options, options.memory_limit_bytes}.validate(&plan.queries);
}

/*
    CLASS : PLANNER                                          [G1]
    docs:
        Turn an owned bound_select into an owned query_plan.
        Binding has already resolved names/types/scopes; construction resolves those
        references into local graph edges, current-row positions and query parameters.

    methods:
        build : Construct the root query and every nested query, then validate the result.

    logic:
        1. Validate options, establish the root graph and maintain scope/layout mappings.
        2. Create Scan nodes in FROM order; combine them with duplicate-preserving Joins.
           Keep source_index so distinct occurrences of the same table remain distinct.
        3. Lower values and predicates into expressions bound to the current input row.
           Preserve WHERE term order in AND and place the Filter after its relation input.
        4. Build each subquery as its own graph. Allocate parameter slots for outer values
           and caller-local argument expressions; forward ancestor captures through each
           intervening query. Never put parent-row pointers into the subquery graph.
        5. Arrange grouping, aggregates, sorting, projection and limit according to their
           semantics. Recompute output schemas and column positions at each boundary.
           Retain hidden sort columns until sorting is complete, then restore SELECT
           order, duplicate columns and labels through the final projection.
        6. Set each result and the plan root, validate all graphs, then return the plan.

    ownership:
        Node payloads and schemas must survive destruction of the input bound objects.
        Reacquire query references by ID after recursive queries-vector growth.
        Column identity includes scope, source occurrence and original column position;
        base-table ordinals cannot be reused blindly after Join/Project/Aggregate/Sort.

    errors:
        Invalid options -> invalid_argument; malformed bound structures or inconsistent
        mappings -> internal_error; construction budget exhaustion -> resource_limit.
        On failure destroy the unpublished local plan; moved input is not restored.
        Runtime values and scalar-subquery cardinality errors belong to execution.
*/


/*
    CLASS : GRAPH ANALYZER                                   [G2]
    docs:
        Derive facts about a validated query_plan without changing or executing it.
        plan_analysis mirrors query/node indexing; each entry describes one node.

    methods:
        analyze : Borrow the plan, validate it, and return complete dependency/error facts.

    outputs:
        rows              : Current-row bindings required in the containing query.
        parameters        : Parameter slots required during this query invocation.
        contains_subquery : Whether evaluation includes a query call.
        may_raise         : Conservative possibility of an observable expression error.

    logic:
        Process callees before callers and local dependencies before their users.
        Literals have no dependencies; parameters depend on their slots; columns depend
        on the referenced relation's current row, not all of its underlying Scan nodes.
        Merge expression dependencies into stable, deduplicated sets. For relations,
        distinguish internally supplied row bindings from values required before opening.
        Calls combine caller argument dependencies and callee error properties; never
        copy callee-local row IDs into the caller's dependency set.
        Scalar subqueries retain possible cardinality errors even without parameters.
        AND analysis may conservatively merge errors; runtime still short-circuits false
        and continues after unknown. Dependency order does not authorize eager execution.

    errors:
        Validation and budget failures publish no partial analysis and do not mutate input.
        may_raise concerns expression errors; it does not authorize suppressing I/O failures.
        Results belong to this exact graph revision. Array sizes cannot prove freshness;
        callers must reanalyze after rewrites because no revision token exists yet.
*/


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


} // namespace db
