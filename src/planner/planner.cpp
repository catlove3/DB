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




/*
HELPER FOR PLANNER

*/
struct column_slot
{
    std::size_t source_index    = 0;
    table_id    table           = invalid_table_id;
    std::size_t ordinal         = 0;
    std::size_t slot            = 0;
};

struct scope_frame
{
    query_id                query;
    std::vector<node_id>    scans;
};

struct query_frame
{
    query_id                        id;
    node_id                         cur_rel;
    std::vector<column_slot>        layout;
    std::vector<bound_column>       captures;
};


struct plan_builder
{
    const planner_options& options;
    query_plan plan;
    std::size_t total_nodes = 0;
    std::size_t remaining = 0;
    std::vector<scope_frame> scopes;

    explicit plan_builder(const planner_options& opts) : options(opts),
                                                        remaining(opts.memory_limit_bytes)
    {

    }
    

    
    [[noreturn]] void fail(const char* reason, error_code code = error_code::internal_error)const
    {
        throw db_error(code,std::string("Planner::build: ") + reason);
    }


    void require(bool condition,const char* reason)const
    {
        if(!condition)
            fail(reason);
    }


    void charge(std::size_t need, std::size_t width = 1)
    {
        if(width > 0 && need > remaining / width)
            fail("memory budget exceeded", error_code::resource_limit);
        
        remaining -= need * width;
    }

    std::unique_ptr<node_output> make_scalar_output(data_type type, bool nullable)
    {
        require(valid_type(type),"invalid scalar type");
        charge(sizeof(scalar_output));

        decltype(auto) ret = std::make_unique<scalar_output>();
        ret->nullable = nullable;
        ret->type = type;
        
        return ret;
    }

    std::unique_ptr<node_output> make_truth_output()
    {
        charge(sizeof(truth_output));
        return std::make_unique<truth_output>();
    }

    std::unique_ptr<node_output> make_rows_output(const result_schema & columns)
    {
        charge(sizeof(rows_output));
        charge(columns.size(), sizeof(result_column));

        result_schema tmp;
        tmp.reserve(columns.size());

        for(decltype(auto) col : columns)
        {
            require(valid_type(col.type),"invalid column numeric type");
            charge(col.label.size());
            tmp.push_back({col.label,col.type,col.nullable});
        }
        
        decltype(auto) it = std::make_unique<rows_output>();
        it->columns = std::move(tmp);

        return it;
    }


    template<class Node>
    std::pair<node_id,Node &> add_node(query_id qid,std::unique_ptr<node_output> output)
    {
        if(total_nodes >= options.max_nodes)
            fail("node pool exhausted",error_code::resource_limit);
        
        require(qid.value < plan.queries.size() && output != nullptr,"invalid node added in");
        charge(sizeof(Node) + sizeof(std::unique_ptr<graph_node>));

        decltype(auto) ptr = std::make_unique<Node>();
        ptr->output = std::move(output);

        Node & ref = *ptr;

        const node_id id = plan.queries[qid.value].add(std::move(ptr));
        ++total_nodes;

        return {id, ref};
    }


    const result_schema & current_schema(const query_frame & frame)const
    {
        require(frame.id.value < plan.queries.size(),"invalid query id");
        decltype(auto) rel = plan.queries[frame.id.value].at(frame.cur_rel);

        require(rel.output != nullptr && rel.output->is<rows_output>(),"rows output expected");

        return rel.output->get<rows_output>().columns;
    }

    node_id resolve_local_column(query_frame& frame, const bound_column& column)
    {
        decltype(auto) it = std::find_if(frame.layout.begin(),frame.layout.end(),[&](const column_slot & item){
            return  item.source_index == column.source_index &&
                    item.ordinal      == column.ordinal      &&
                    item.table        == column.table;
        });

        if(it == frame.layout.end())
            fail("unmapped local column");
        
        const result_schema & schema = current_schema(frame);
        require(it->slot < schema.size(),"column slot OOR");

        const result_column & target = schema[it->slot];
        require(same_type(target,column),"local column type mismatch");

        auto[id,node] = this->add_node<column_node>(frame.id, make_scalar_output(target.type,target.nullable));
        node.input = frame.cur_rel;
        node.ordinal = it->slot;
        
        return id;
    }


    node_id resolve_column(query_frame& frame, const bound_column& column)
    {
        if(column.scope_depth == 0)
            return resolve_local_column(frame,column);
        
        require(column.scope_depth < scopes.size(),"outer scope range OOR");
        const scope_frame & ancestor = scopes[scopes.size() - 1 - column.scope_depth];

        require(column.source_index < ancestor.scans.size(),"outer src idx OOR");
        const scan_node & scan = plan.queries[ancestor.query.value].at(ancestor.scans[column.source_index]).get<scan_node>();

        require(scan.table.schema.id == column.table,"outer table id mismatch");
        const result_schema & out = scan.output->get<rows_output>().columns;

        require(column.ordinal < out.size(),"outer column ordinal OOR");
        const result_column & target = out[column.ordinal];

        require(same_type(target, column),"outer column type mismatch");
        decltype(auto) it = std::find_if(frame.captures.begin(),frame.captures.end(),[&](const bound_column & col){
            return col == column;
        });

        std::size_t param_slot = it == frame.captures.end() ? frame.captures.size() 
                                                            : static_cast<std::size_t>(it - frame.captures.begin());

        if(param_slot == frame.captures.size())
        {
            charge(sizeof(bound_column) + sizeof(query_parameter) +
                   scan.table.schema.name.size() + 1 + target.label.size());
            std::string label = scan.table.schema.name + "." + target.label;

            query_graph & graph = plan.queries[frame.id.value];
            require(param_slot == graph.parameters.size(), "capture parameter mismatch");

            frame.captures.push_back(column);
            query_parameter param;

            param.output.type = target.type;
            param.output.nullable = target.nullable;
            param.label = std::move(label);

            graph.parameters.push_back(std::move(param));
        }

        auto [id,node] = add_node<parameter_node>(frame.id,make_scalar_output(target.type,target.nullable));
        node.ordinal = param_slot;

        return id;
    }


    void build_from(query_frame& frame, std::vector<bound_table>& tables)
    {
        require(!tables.empty(), "SELECT requires at least one table");
        if(tables.size() > options.max_depth)
            fail("sql recursive depth exceeded",error_code::resource_limit);
        
        
        charge(tables.size(),sizeof(node_id));
        std::vector<node_id> scan_ids;
        scan_ids.reserve(tables.size());
        for(std::size_t s = 0; s < tables.size(); ++s)
        {
            bound_table & table = tables[s];
            require(table.database  != invalid_database_id   && 
                    table.database  != 0                     &&
                    table.schema.id != invalid_table_id      &&
                    table.schema.id != 0                     &&
                    !table.schema.columns.empty(),
                    "invalid scan table"
            );

            result_schema scan_cols;
            scan_cols.reserve(table.schema.columns.size());
            for(std::size_t i = 0; i < table.schema.columns.size(); ++i)
            {
                const column_schema & col_schema = table.schema.columns[i];
                require(col_schema.ordinal == i && valid_type(col_schema.type), "invalid table column");

                bool is_null = nullable(table.schema,col_schema);
                scan_cols.push_back(result_column{col_schema.name,col_schema.type,is_null});

                charge(sizeof(column_slot));
                std::size_t slot = frame.layout.size();
                frame.layout.push_back({s,table.schema.id,i,slot});
            }

            
            auto [scan_id, scan] = add_node<scan_node>(frame.id, make_rows_output(scan_cols));
            scan.source_index = s;
            scan.table = std::move(table);

            scan_ids.push_back(scan_id);
            if(0 == s)
                frame.cur_rel = scan_id;
            else
            {
                result_schema joined_cols = current_schema(frame);
                joined_cols.insert(joined_cols.end(), scan_cols.begin(), scan_cols.end());

                const node_id left_id = frame.cur_rel;
                auto [join_id, join] = add_node<join_node>(frame.id, make_rows_output(joined_cols));

                join.left = left_id;
                join.right = scan_id;

                frame.cur_rel = join_id;
            }
        }

        charge(sizeof(scope_frame));
        scopes.push_back({frame.id, std::move(scan_ids)});
    }

     query_id build_query(bound_select query, std::vector<bound_column>* out_captures = nullptr);


    std::pair<subquery_call, result_column> build_subquery(query_frame & caller, bound_subquery & sub)
    {
        require(sub.query != nullptr,"null subquery");

        std::vector<bound_column> child_captures;
        const query_id callee_id = build_query(std::move(*sub.query), &child_captures);

        const db::query_graph & callee = plan.queries[callee_id.value];
        const result_schema & cols = callee.at(callee.result).output->get<rows_output>().columns;
        require(cols.size() == 1, "subquery must return only one column");

        result_column  col = cols.front();
        subquery_call call;
        call.query = callee_id;
        if(!child_captures.empty())
        {
            charge(child_captures.size(),sizeof(node_id));
            call.arguments.reserve(child_captures.size());
            for(decltype(auto) it: child_captures)
            {
                require(it.scope_depth > 0, "invalid capture depth");
                --it.scope_depth;
                call.arguments.push_back(resolve_column(caller,it));
            }
        }

        return {std::move(call), std::move(col)};
    }


    node_id build_predicate(query_frame & frame, bound_predicate & pred)
    {
        if(decltype(auto) comp = std::get_if<bound_comparison>(&pred))
        {
            require(valid_comparison(comp->operation), "invalid comparison");

            const node_id left_id = resolve_column(frame, comp->left);
            const data_type expected_data_type = comp->left.type;

            node_id right_id;
            if(decltype(auto) right = std::get_if<bound_column>(&comp->right))
            {
                require(expected_data_type == right->type, "comparison column type mismatch");
                right_id = resolve_column(frame, *right);
            }
            else if(decltype(auto) right = std::get_if<value>(&comp->right))
            {
                require(matches(*right, expected_data_type, true), "comparison literal type mismatch");
                const bool is_null = std::holds_alternative<std::monostate>(*right);

                auto [id, node] = add_node<literal_node>(frame.id, make_scalar_output(expected_data_type, is_null));
                node.item = std::move(*right);
                right_id = id;
            }
            else if(decltype(auto) right = std::get_if<bound_subquery>(&comp->right))
            {
                auto [call, col] = build_subquery(frame, *right);
                require(expected_data_type == col.type, "subquery type mismatch with expected");

                auto [id, node] = add_node<scalar_subquery_node>(frame.id, make_scalar_output(col.type, true));
                node.call = std::move(call);
                right_id = id;
            }
            else
            {
                fail("invalid comparison operand");
            }

            auto [cmp_id, cmp_node] = add_node<comparison_node>(frame.id, make_truth_output());
            cmp_node.left = left_id;
            cmp_node.operation = comp->operation;
            cmp_node.right = right_id;
            return cmp_id;
        }
        else if(decltype(auto) check = std::get_if<bound_null_check>(&pred))
        {
            const node_id input_id = resolve_column(frame, check->column);
            auto [id, node] = add_node<null_check_node>(frame.id, make_truth_output());
            node.input = input_id;
            node.negated = check->negated;
            return id;
        }
        else if(decltype(auto) like = std::get_if<bound_like>(&pred))
        {
            require(like->column.type == data_type::VARCHAR, "LIKE requires VARCHAR");
            const node_id input_id = resolve_column(frame, like->column);

            auto [id, node] = add_node<like_node>(frame.id, make_truth_output());
            node.input = input_id;
            node.pattern = std::move(like->pattern);
            return id;
        }
        else if(decltype(auto) in = std::get_if<bound_in>(&pred))
        {
            const node_id input_id = resolve_column(frame, in->column);

            if(decltype(auto) right = std::get_if<std::vector<value>>(&in->right))
            {
                for(const value & elem : *right)
                    require(matches(elem, in->column.type, true), "incompatible IN value");

                auto [id, node] = add_node<in_values_node>(frame.id, make_truth_output());
                node.input = input_id;
                node.values = std::move(*right);
                return id;
            }
            else if(decltype(auto) sub = std::get_if<bound_subquery>(&in->right))
            {
                auto [call, col] = build_subquery(frame, *sub);
                require(col.type == in->column.type, "incompatible IN subquery type");

                auto [id, node] = add_node<in_subquery_node>(frame.id, make_truth_output());
                node.input = input_id;
                node.call = std::move(call);
                return id;
            }
        }

        fail("invalid predicate");
    }


    void build_where(query_frame & frame, bound_filter & where)
    {
        if(where.empty())
            return;

        charge(where.size(), sizeof(node_id));
        std::vector<node_id> terms;
        terms.reserve(where.size());
        for(bound_predicate & pred : where)
            terms.push_back(build_predicate(frame, pred));

        node_id cond_id;
        if(terms.size() == 1)
        {
            cond_id = terms.front();
        }
        else
        {
            auto [and_id, node] = add_node<and_node>(frame.id, make_truth_output());
            node.terms = std::move(terms);
            cond_id = and_id;
        }

        const result_schema schema = current_schema(frame);
        const node_id input_rel = frame.cur_rel;
        auto [filter_id, filter] = add_node<filter_node>(frame.id, make_rows_output(schema));
        filter.input = input_rel;
        filter.condition = cond_id;
        frame.cur_rel = filter_id;
    }

};

query_id plan_builder::build_query(bound_select query, std::vector<bound_column>* out_captures)
{
    if(scopes.size() + 1 > options.max_depth)
        fail("query call depth exceeded", error_code::resource_limit);
    if(plan.queries.size() >= options.max_queries)
        fail("query count exceeded", error_code::resource_limit);

    require(!query.projection.empty() && query.projection.size() == query.columns.size(),
            "invalid projection schema");

    charge(sizeof(query_graph));
    const query_id qid{plan.queries.size()};
    plan.queries.emplace_back();

    query_frame frame;
    frame.id = qid;

    build_from(frame, query.tables);
    build_where(frame, query.where);

    bool grouped = query.group_by.has_value();
    for(const bound_selector & selector : query.projection)
        if(std::holds_alternative<bound_aggregate>(selector))
            grouped = true;

    std::vector<std::size_t> aggregate_slots(query.projection.size(), invalid_graph_id);
    if(grouped)
    {
        std::optional<node_id> group_key_id;
        result_schema agg_schema;
        std::vector<aggregate_term> agg_terms;
        std::vector<column_slot> next_layout;

        if(query.group_by.has_value())
        {
            group_key_id = resolve_column(frame, *query.group_by);
            const graph_node & key_node = plan.queries[frame.id.value].at(*group_key_id);
            const scalar_output & key_out = key_node.output->get<scalar_output>();

            std::string key_label;
            if(const auto * col_node = key_node.get_if<column_node>())
                key_label = current_schema(frame)[col_node->ordinal].label;
            else if(const auto * param_node = key_node.get_if<parameter_node>())
                key_label = plan.queries[frame.id.value].parameters[param_node->ordinal].label;

            agg_schema.push_back({std::move(key_label), key_out.type, key_out.nullable});
            if(query.group_by->scope_depth == 0)
            {
                charge(sizeof(column_slot));
                next_layout.push_back({query.group_by->source_index, query.group_by->table,
                                       query.group_by->ordinal, 0});
            }
        }

        for(std::size_t i = 0; i < query.projection.size(); ++i)
        {
            const auto * agg_sel = std::get_if<bound_aggregate>(&query.projection[i]);
            if(!agg_sel)
                continue;

            const aggregate_function fn = agg_sel->function;
            require(fn >= aggregate_function::count && fn <= aggregate_function::sum,
                    "invalid aggregate function");
            require(agg_sel->argument.has_value() || fn == aggregate_function::count,
                    "missing aggregate argument");

            aggregate_term term;
            term.function = fn;
            data_type arg_type = data_type::INT;
            if(agg_sel->argument.has_value())
            {
                term.argument = resolve_column(frame, *agg_sel->argument);
                arg_type = plan.queries[frame.id.value].at(*term.argument).output->get<scalar_output>().type;
            }
            if(fn == aggregate_function::average || fn == aggregate_function::sum)
                require(arg_type != data_type::VARCHAR, "aggregate requires a numeric argument");

            const data_type res_type = fn == aggregate_function::count ? data_type::INT :
                                       fn == aggregate_function::average ? data_type::FLOAT : arg_type;
            const bool res_nullable = fn != aggregate_function::count;

            aggregate_slots[i] = agg_schema.size();
            agg_schema.push_back({query.columns[i].label, res_type, res_nullable});
            charge(sizeof(aggregate_term));
            agg_terms.push_back(term);
        }

        const node_id input_rel = frame.cur_rel;
        auto [agg_id, agg] = add_node<aggregate_node>(frame.id, make_rows_output(agg_schema));
        agg.input = input_rel;
        agg.group_key = group_key_id;
        agg.aggregates = std::move(agg_terms);

        frame.cur_rel = agg_id;
        frame.layout = std::move(next_layout);
    }

    if(query.order_by.has_value())
    {
        require(query.order_by->direction == sort_direction::ascending ||
                query.order_by->direction == sort_direction::descending,
                "invalid sort direction");

        const node_id key_id = resolve_column(frame, query.order_by->column);
        const result_schema schema = current_schema(frame);
        const node_id input_rel = frame.cur_rel;
        auto [sort_id, sort] = add_node<sort_node>(frame.id, make_rows_output(schema));
        sort.input = input_rel;
        sort.key = key_id;
        sort.direction = query.order_by->direction;
        frame.cur_rel = sort_id;
    }

    charge(query.projection.size(), sizeof(node_id));
    std::vector<node_id> proj_cols;
    proj_cols.reserve(query.projection.size());
    for(std::size_t i = 0; i < query.projection.size(); ++i)
    {
        node_id col_id;
        if(const auto * col = std::get_if<bound_column>(&query.projection[i]))
        {
            col_id = resolve_column(frame, *col);
        }
        else
        {
            require(aggregate_slots[i] != invalid_graph_id, "missing aggregate slot");
            const result_schema & cur = current_schema(frame);
            require(aggregate_slots[i] < cur.size(), "aggregate slot out of range");
            const result_column & slot_col = cur[aggregate_slots[i]];

            auto [cid, cnode] = add_node<column_node>(frame.id, make_scalar_output(slot_col.type, slot_col.nullable));
            cnode.input = frame.cur_rel;
            cnode.ordinal = aggregate_slots[i];
            col_id = cid;
        }

        const scalar_output & expr_out = plan.queries[frame.id.value].at(col_id).output->get<scalar_output>();
        require(same_type(query.columns[i], expr_out), "projection column type mismatch");
        proj_cols.push_back(col_id);
    }

    {
        const node_id input_rel = frame.cur_rel;
        auto [proj_id, proj] = add_node<project_node>(frame.id, make_rows_output(query.columns));
        proj.input = input_rel;
        proj.columns = std::move(proj_cols);
        frame.cur_rel = proj_id;
    }

    if(query.limit.has_value())
    {
        const result_schema schema = current_schema(frame);
        const node_id input_rel = frame.cur_rel;
        auto [lim_id, lim] = add_node<limit_node>(frame.id, make_rows_output(schema));
        lim.input = input_rel;
        lim.bounds = *query.limit;
        frame.cur_rel = lim_id;
    }

    plan.queries[frame.id.value].result = frame.cur_rel;
    scopes.pop_back();

    if(out_captures != nullptr)
        *out_captures = std::move(frame.captures);
    else
        require(frame.captures.empty(), "root query requires outer parameters");

    return frame.id;
}

bool legal_optimizer_option(const optimizer_options& options)
{
    return options.max_index_ranges > 0 && options.max_join_candidates > 0 &&
           options.max_join_tables > 0;
}

struct plan_analyzer
{
    const query_plan& plan;
    const planner_options& options;
    std::size_t remaining = 0;

    plan_analyzer(const query_plan& target, const planner_options& opts)
        : plan(target), options(opts), remaining(opts.memory_limit_bytes)
    {
    }

    [[noreturn]] void fail(const char* reason, error_code code = error_code::internal_error) const
    {
        throw db_error(code, std::string("graph_analyzer::analyze: ") + reason);
    }

    void charge(std::size_t count, std::size_t width = 1)
    {
        if (width > 0 && count > remaining / width)
            fail("memory budget exceeded", error_code::resource_limit);
        remaining -= count * width;
    }

    // Kahn's order where edges go from user -> dependency, so iterating the
    // returned order in reverse visits every dependency before its users.
    template<class Edges>
    std::vector<std::size_t> topological_order(std::size_t count, Edges edges)
    {
        charge(count, 2 * sizeof(std::size_t));
        std::vector<std::size_t> degree(count, 0);
        std::vector<std::size_t> order;
        order.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            edges(i, [&](std::size_t child) {
                ++degree[child];
            });
        for (std::size_t i = 0; i < count; ++i)
            if (degree[i] == 0)
                order.push_back(i);

        for (std::size_t head = 0; head < order.size(); ++head)
            edges(order[head], [&](std::size_t child) {
                if (--degree[child] == 0)
                    order.push_back(child);
            });
        if (order.size() != count)
            fail("dependency cycle encountered during analysis");
        return order;
    }

    void add_row(std::vector<node_id>& rows, node_id id)
    {
        const auto pos = std::lower_bound(rows.begin(), rows.end(), id,
            [](node_id lhs, node_id rhs) { return lhs.value < rhs.value; });
        if (pos != rows.end() && pos->value == id.value)
            return;
        charge(sizeof(node_id));
        rows.insert(pos, id);
    }

    void add_parameter(std::vector<std::size_t>& params, std::size_t slot)
    {
        const auto pos = std::lower_bound(params.begin(), params.end(), slot);
        if (pos != params.end() && *pos == slot)
            return;
        charge(sizeof(std::size_t));
        params.insert(pos, slot);
    }

    void merge_rows(std::vector<node_id>& dst, const std::vector<node_id>& src,
                    node_id exclude = {})
    {
        for (node_id id : src)
            if (id.value != exclude.value)
                add_row(dst, id);
    }

    void merge_parameters(std::vector<std::size_t>& dst, const std::vector<std::size_t>& src)
    {
        for (std::size_t slot : src)
            add_parameter(dst, slot);
    }

    void merge_all(node_dependencies& dst, const node_dependencies& src,
                   node_id exclude_row = {})
    {
        merge_rows(dst.rows, src.rows, exclude_row);
        merge_parameters(dst.parameters, src.parameters);
        dst.contains_subquery = dst.contains_subquery || src.contains_subquery;
        dst.may_raise = dst.may_raise || src.may_raise;
    }

    plan_analysis analyze()
    {
        charge(sizeof(plan_analysis));
        charge(plan.queries.size(), sizeof(query_analysis));

        plan_analysis result;
        result.queries.resize(plan.queries.size());
        for (std::size_t q = 0; q < plan.queries.size(); ++q)
        {
            const std::size_t count = plan.queries[q].nodes.size();
            charge(count, sizeof(node_dependencies));
            result.queries[q].nodes.resize(count);
        }

        const std::size_t budget_before_calls = remaining;
        const auto call_order = topological_order(plan.queries.size(),
            [&](std::size_t q, auto visit)
            {
                const auto& nodes = plan.queries[q].nodes;
                for (const auto& ptr : nodes)
                {
                    if (const auto* sub = ptr->get_if<scalar_subquery_node>())
                        visit(sub->call.query.value);
                    else if (const auto* in = ptr->get_if<in_subquery_node>())
                        visit(in->call.query.value);
                }
            });
        // Release the call-graph degree scratch budget once call_order is built;
        // call_order itself stays alive until all queries finish.
        remaining = budget_before_calls;
        charge(call_order.size(), sizeof(std::size_t));

        for (auto qit = call_order.rbegin(); qit != call_order.rend(); ++qit)
        {
            const std::size_t q = *qit;
            const query_graph& graph = plan.queries[q];
            auto& local_facts = result.queries[q].nodes;

            const std::size_t before_local_topo = remaining;
            const auto node_order = topological_order(graph.nodes.size(),
                [&](std::size_t n, auto visit)
                {
                    for_each_child(*graph.nodes[n], [&](node_id child) {
                        visit(child.value);
                    });
                });
            remaining = before_local_topo;
            charge(node_order.size(), sizeof(std::size_t));

            for (auto nit = node_order.rbegin(); nit != node_order.rend(); ++nit)
            {
                const std::size_t n = *nit;
                const graph_node& current = *graph.nodes[n];
                node_dependencies deps;
                deps.may_raise = false;

                switch (current.kind())
                {
                    case node_kind::literal:
                    case node_kind::truth_literal:
                    case node_kind::scan:
                        break;
                    case node_kind::parameter:
                        add_parameter(deps.parameters, current.get<parameter_node>().ordinal);
                        break;
                    case node_kind::column:
                        // Stop at the referenced relation's current row; do not expand to Scans.
                        add_row(deps.rows, current.get<column_node>().input);
                        break;
                    case node_kind::comparison:
                    {
                        const auto& cmp = current.get<comparison_node>();
                        merge_all(deps, local_facts[cmp.left.value]);
                        merge_all(deps, local_facts[cmp.right.value]);
                        break;
                    }
                    case node_kind::null_check:
                        merge_all(deps, local_facts[current.get<null_check_node>().input.value]);
                        break;
                    case node_kind::like:
                        merge_all(deps, local_facts[current.get<like_node>().input.value]);
                        break;
                    case node_kind::in_values:
                        merge_all(deps, local_facts[current.get<in_values_node>().input.value]);
                        break;
                    case node_kind::logical_and:
                    {
                        for (node_id term : current.get<and_node>().terms)
                            merge_all(deps, local_facts[term.value]);
                        break;
                    }
                    case node_kind::scalar_subquery:
                    {
                        const auto& sub = current.get<scalar_subquery_node>();
                        deps.contains_subquery = true;
                        // Scalar subquery may always raise a multi-row cardinality error.
                        deps.may_raise = true;
                        for (node_id arg : sub.call.arguments)
                            merge_all(deps, local_facts[arg.value]);
                        break;
                    }
                    case node_kind::in_subquery:
                    {
                        const auto& in = current.get<in_subquery_node>();
                        deps.contains_subquery = true;
                        merge_all(deps, local_facts[in.input.value]);
                        for (node_id arg : in.call.arguments)
                            merge_all(deps, local_facts[arg.value]);
                        const query_graph& callee = plan.queries[in.call.query.value];
                        const auto& callee_result = result.queries[in.call.query.value].nodes[callee.result.value];
                        deps.may_raise = deps.may_raise || callee_result.may_raise;
                        break;
                    }
                    case node_kind::join:
                    {
                        const auto& join = current.get<join_node>();
                        merge_all(deps, local_facts[join.left.value]);
                        merge_all(deps, local_facts[join.right.value]);
                        break;
                    }
                    case node_kind::filter:
                    {
                        const auto& flt = current.get<filter_node>();
                        merge_all(deps, local_facts[flt.input.value]);
                        merge_all(deps, local_facts[flt.condition.value], flt.input);
                        break;
                    }
                    case node_kind::project:
                    {
                        const auto& proj = current.get<project_node>();
                        merge_all(deps, local_facts[proj.input.value]);
                        for (node_id col : proj.columns)
                            merge_all(deps, local_facts[col.value], proj.input);
                        break;
                    }
                    case node_kind::aggregate:
                    {
                        const auto& agg = current.get<aggregate_node>();
                        merge_all(deps, local_facts[agg.input.value]);
                        if (agg.group_key)
                            merge_all(deps, local_facts[agg.group_key->value], agg.input);
                        for (const auto& term : agg.aggregates)
                            if (term.argument)
                                merge_all(deps, local_facts[term.argument->value], agg.input);
                        for (node_id dep_col : agg.dependent_columns)
                            merge_all(deps, local_facts[dep_col.value], agg.input);
                        break;
                    }
                    case node_kind::sort:
                    {
                        const auto& sort = current.get<sort_node>();
                        merge_all(deps, local_facts[sort.input.value]);
                        merge_all(deps, local_facts[sort.key.value], sort.input);
                        break;
                    }
                    case node_kind::limit:
                        merge_all(deps, local_facts[current.get<limit_node>().input.value]);
                        break;
                }

                local_facts[n] = std::move(deps);
            }

            // Reclaim per-query node_order scratch budget before the next query.
            remaining += node_order.size() * sizeof(std::size_t);
        }

        return result;
    }
};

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
        (optimization.enable_index_join || optimization.enable_join_reordering)
            ? join_algorithm::block_nested_loop
            : join_algorithm::nested_loop;
    join_choice baseline{join_id, fallback_algo, std::nullopt};
    if (!optimization.enable_index_join)
        return baseline;

    query_graph& graph = plan.queries[q];
    const query_analysis& qfacts = analysis.queries[q];
    const join_node& join = graph.at(join_id).get<join_node>();

    // Right input must resolve to a fixed Scan or Filter(Scan).
    node_id inner_scan_id = join.right;
    node_id inner_filter_id;
    if (const auto* inner_flt = graph.at(inner_scan_id).get_if<filter_node>())
    {
        inner_filter_id = inner_scan_id;
        inner_scan_id = inner_flt->input;
    }
    const auto* inner_scan = graph.at(inner_scan_id).get_if<scan_node>();
    if (!inner_scan || inner_scan->table.schema.indexes.empty())
        return baseline;

    // Require a Filter directly on top of this Join providing join conditions.
    const node_id join_filter_id = consumers[join_id.value];
    if (join_filter_id.value == invalid_graph_id || !graph.at(join_filter_id).is<filter_node>())
        return baseline;

    std::vector<node_id> join_conjuncts;
    flatten_and_terms(graph, graph.at(join_filter_id).get<filter_node>().condition, join_conjuncts);
    for (node_id t : join_conjuncts)
        if (qfacts.nodes[t.value].may_raise)
            return baseline;

    std::vector<node_id> inner_conjuncts;
    if (inner_filter_id.value != invalid_graph_id)
    {
        flatten_and_terms(graph, graph.at(inner_filter_id).get<filter_node>().condition, inner_conjuncts);
        for (node_id t : inner_conjuncts)
            if (qfacts.nodes[t.value].may_raise)
                return baseline;
    }

    const result_schema& left_schema = graph.at(join.left).output->get<rows_output>().columns;
    const std::size_t left_width = left_schema.size();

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
        return baseline;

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
        return baseline;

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
        return baseline;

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

    return join_choice{join_id, join_algorithm::index_nested_loop, std::move(best->access)};
}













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

query_plan planner::build(bound_select query, planner_options options) const
{
    if (!legal_option(options))
        throw db_error(error_code::invalid_argument, "invalid planner options");

    plan_builder builder(options);
    builder.charge(sizeof(query_plan));
    builder.plan.root = builder.build_query(std::move(query));
    validate_plan(builder.plan, options);
    return std::move(builder.plan);
}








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

plan_analysis graph_analyzer::analyze(const query_plan& plan, planner_options options) const
{
    validate_plan(plan, options);
    return plan_analyzer{plan, options}.analyze();
}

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
