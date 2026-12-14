#include <db/common/error.h>
#include <db/planner/planner.h>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

namespace
{
using namespace db;

#define CHECK(condition) \
    do { \
        if (!(condition)) \
            throw std::runtime_error(std::string("line ") + std::to_string(__LINE__) + ": " #condition); \
    } while (false)

template<class F>
void expect(error_code code, F action, const char* location = "")
{
    try
    {
        action();
    }
    catch (const db_error& error)
    {
        CHECK(error.code() == code);
        CHECK(std::string(error.what()).find(location) != std::string::npos);
        return;
    }
    throw std::runtime_error("expected a db_error");
}

template<class Plan>
void reject(const Plan& plan, const char* location = "")
{
    expect(error_code::internal_error, [&] { validate_plan(plan); }, location);
}

template<class Node, class Output = scalar_output>
Node& append(query_graph& graph)
{
    auto ptr = std::make_unique<Node>();
    ptr->output = std::make_unique<Output>();
    auto& node = *ptr;
    graph.add(std::move(ptr));
    return node;
}

const result_schema one_int{{"id", data_type::INT, true}};

scan_node& scan(query_graph& graph, std::size_t source = 0)
{
    auto& node = append<scan_node, rows_output>(graph);
    node.source_index = source;
    node.table.database = 1;
    node.table.schema.id = source + 1;
    auto& column = node.table.schema.columns.emplace_back();
    column.name = "id";
    column.id = 10;
    node.output->get<rows_output>().columns = one_int;
    return node;
}

query_plan make_plan(std::size_t count = 1)
{
    query_plan plan;
    plan.root = {0};
    plan.queries.resize(count);
    for (auto& graph : plan.queries)
    {
        scan(graph);
        graph.result = {0};
    }
    return plan;
}

void containers_and_malformed_plans()
{
    query_plan plan;
    reject(plan);
    plan.root = {0};
    auto& graph = plan.queries.emplace_back();
    reject(plan);
    expect(error_code::invalid_argument, [&] { graph.add(nullptr); });
    CHECK(graph.nodes.empty());
    auto& source = scan(graph);
    graph.result = {0};
    const auto& read_only = graph;
    CHECK(&read_only.at({0}) == &source);
    expect(error_code::internal_error, [&] { read_only.at({}); });
    expect(error_code::internal_error, [&] { graph.at({1}); });
    graph.nodes.emplace_back();
    expect(error_code::internal_error, [&] { read_only.at({1}); });
    reject(plan, "query 0 node 1");
    graph.nodes.pop_back();
    validate_plan(plan);
    plan.root = {1};
    reject(plan);
    plan.root = {0};
    graph.parameters.emplace_back();
    reject(plan);
    graph.parameters.clear();

    auto& limit = append<limit_node, rows_output>(graph);
    limit.output->get<rows_output>().columns = one_int;
    limit.input = {0};
    graph.result = {1}; // LIMIT 0 still validates the complete graph.
    auto& column = append<column_node>(graph);
    reject(plan, "query 0 node 2"); // Unreachable, invalid input ID.
    column.input = {0};
    column.ordinal = 1;
    reject(plan);
    column.ordinal = 0;
    validate_plan(plan);
    graph.result = {2};
    reject(plan);
    graph.result = {1};
    column.output = std::make_unique<truth_output>();
    reject(plan);
    column.output.reset();
    reject(plan);
    graph.nodes.pop_back();

    struct impostor final : graph_node
    {
        node_kind kind() const noexcept override { return node_kind::filter; }
    };
    append<impostor, rows_output>(graph);
    reject(plan, "query 0 node 2");
}

void bindings_and_depth()
{
    auto plan = make_plan();
    auto& graph = plan.queries.front();
    auto& age = append<column_node>(graph);
    age.input = {0};
    auto& literal = append<literal_node>(graph);
    literal.item = std::int32_t{18};
    auto& comparison = append<comparison_node, truth_output>(graph);
    comparison.left = {1};
    comparison.right = {2};
    auto& filter = append<filter_node, rows_output>(graph);
    filter.input = {0};
    filter.condition = {3};
    filter.output->get<rows_output>().columns = one_int;
    auto& id = append<column_node>(graph);
    id.input = {4};
    auto& projection = append<project_node, rows_output>(graph);
    projection.input = {4};
    projection.columns = {{5}, {5}};
    projection.output->get<rows_output>().columns = {one_int[0], one_int[0]};
    graph.result = {6};
    planner_options options;
    options.max_depth = 6; // Project -> Column -> Filter -> Comparison -> Column -> Scan.
    validate_plan(plan, options);
    options.max_depth = 5;
    expect(error_code::resource_limit, [&] { validate_plan(plan, options); });
    id.input = {0}; // Same schema, wrong current row.
    reject(plan, "query 0 node 6");
    id.input = {4};
    filter.condition = {2};
    reject(plan);
    filter.condition = {3};
    literal.item = std::string("18");
    reject(plan);
    literal.item = std::int32_t{18};
    auto& second = append<limit_node, rows_output>(graph);
    second.output->get<rows_output>().columns = one_int;
    second.input = {0};
    reject(plan); // Two stream consumers.
    second.input = {7};
    reject(plan, "query 0 node 7"); // Disconnected cycle.
    second.input = {4};
    reject(plan);
    graph.nodes.pop_back();
    validate_plan(plan);
}

void predicates_and_layout()
{
    auto plan = make_plan();
    auto& graph = plan.queries[0];
    auto& source = graph.at({0}).get<scan_node>();
    source.table.schema.primary_key.emplace().columns = {10};
    reject(plan);
    source.output->get<rows_output>().columns[0].nullable = false;
    validate_plan(plan);

    auto& text = append<literal_node>(graph);
    text.item = std::string("value");
    text.output->get<scalar_output>().type = data_type::VARCHAR;
    auto& like = append<like_node, truth_output>(graph);
    like.input = {1};
    auto& list = append<in_values_node, truth_output>(graph);
    list.input = {1};
    list.values = {std::string("ok"), std::monostate{}};
    auto& truth = append<truth_literal_node, truth_output>(graph);
    truth.item = truth_value::false_value;
    auto& terms = append<and_node, truth_output>(graph);
    terms.terms = {{4}, {2}, {3}};
    validate_plan(plan);
    list.values.push_back(std::int32_t{42}); // Short-circuiting cannot hide a bad type.
    reject(plan, "query 0 node 3");
    list.values.clear();
    validate_plan(plan);
    terms.terms.push_back({1});
    reject(plan);
    terms.terms.clear();
    auto& sort = append<sort_node, rows_output>(graph);
    sort.input = {0};
    sort.key = {1};
    sort.output->get<rows_output>().columns = one_int;
    reject(plan); // Wrong nullability on a pass-through column.
    sort.output->get<rows_output>().columns[0].nullable = false;
    graph.result = {6};
    validate_plan(plan);
}

void aggregates()
{
    auto plan = make_plan();
    auto& graph = plan.queries[0];
    append<column_node>(graph).input = {0};
    auto& agg = append<aggregate_node, rows_output>(graph);
    agg.input = {0};
    agg.group_key = node_id{1};
    agg.aggregates = {{aggregate_function::count, std::nullopt},
                      {aggregate_function::average, node_id{1}}};
    agg.dependent_columns = {{1}};
    auto& columns = agg.output->get<rows_output>().columns;
    columns = {one_int[0], {"COUNT(*)", data_type::INT, false},
               {"AVG(id)", data_type::FLOAT, true}, one_int[0]};
    graph.result = {2};
    validate_plan(plan);
    std::swap(columns[1], columns[2]);
    reject(plan);
    std::swap(columns[1], columns[2]);
    agg.aggregates[1].argument.reset();
    reject(plan, "query 0 node 2");
}

void subqueries()
{
    auto plan = make_plan(2);
    auto& caller = plan.queries[0];
    auto& callee = plan.queries[1];
    callee.parameters.emplace_back();
    auto& param = append<parameter_node>(callee);
    append<column_node>(caller).input = {0};
    auto& scalar = append<scalar_subquery_node>(caller);
    scalar.call = {{1}, {{1}}};
    auto& in = append<in_subquery_node, truth_output>(caller);
    in.input = {1};
    in.call = scalar.call;
    auto& filter = append<filter_node, rows_output>(caller);
    filter.input = {0};
    filter.condition = {3};
    filter.output->get<rows_output>().columns = one_int;
    caller.result = {4};
    validate_plan(plan);
    param.ordinal = 1;
    reject(plan, "query 1 node 1");
    param.ordinal = 0;
    in.call.arguments.clear();
    reject(plan);
    in.call.arguments = {{1}};
    scalar.call.query = {2};
    reject(plan);
    scalar.call.query = {1};
    scalar.output->get<scalar_output>().nullable = false;
    reject(plan);
    scalar.output->get<scalar_output>().nullable = true;
    callee.parameters[0].output.nullable = false;
    param.output->get<scalar_output>().nullable = false;
    reject(plan, "query 0");
    callee.parameters[0].output.nullable = true;
    param.output->get<scalar_output>().nullable = true;
    auto& multi = append<project_node, rows_output>(callee);
    multi.input = {0};
    multi.columns = {{1}, {1}};
    multi.output->get<rows_output>().columns = {one_int[0], one_int[0]};
    callee.result = {2};
    reject(plan, "query 0");
    callee.result = {0};
    callee.nodes.pop_back();
    validate_plan(plan);
    append<scalar_subquery_node>(callee).call.query = {0};
    reject(plan, "query 0 node 2");
}

void budgets()
{
    auto plan = make_plan(3);
    append<scalar_subquery_node>(plan.queries[0]).call.query = {1};
    append<scalar_subquery_node>(plan.queries[1]).call.query = {2};
    planner_options options;
    options.max_nodes = 5;
    options.max_queries = 3;
    options.max_depth = 3;
    validate_plan(plan, options);
    const auto limited = [&] {
        expect(error_code::resource_limit, [&] { validate_plan(plan, options); });
    };
    options.max_depth = 2;
    limited(); // Each local graph has depth one. The call graph has depth three.
    options.max_depth = 3;
    --options.max_nodes;
    limited();
    ++options.max_nodes;
    --options.max_queries;
    limited();
    ++options.max_queries;
    options.memory_limit_bytes = 0;
    expect(error_code::invalid_argument, [&] { validate_plan(plan, options); });
    options.memory_limit_bytes = 16384;
    validate_plan(plan, options);
    auto& literal = append<literal_node>(plan.queries[2]);
    literal.item = std::string(16384, 'x');
    literal.output->get<scalar_output>().type = data_type::VARCHAR;
    ++options.max_nodes;
    limited();
    validate_plan(plan);
}

void deep_graph_and_physical_budget()
{
    physical_plan plan;
    plan.graph = make_plan();
    auto& graph = plan.graph.queries[0];
    const auto* source = &graph.at({0});
    for (std::size_t i = 0; i < 2048; ++i)
    {
        auto& limit = append<limit_node, rows_output>(graph);
        limit.input = graph.result;
        limit.output->get<rows_output>().columns = one_int;
        graph.result = {graph.nodes.size() - 1};
    }
    CHECK(&graph.at({0}) == source);
    auto& choices = plan.queries.emplace_back();
    choices.scans.push_back({{0}, sequential_access{}});
    planner_options options;
    options.max_depth = graph.nodes.size();
    validate_plan(plan, options);
    --options.max_depth;
    expect(error_code::resource_limit, [&] { validate_plan(plan, options); });
    ++options.max_depth;

    // The logical plan still fits when the implementation owns a large buffer.
    choices.scans.reserve(8192);
    options.memory_limit_bytes = choices.scans.capacity() * sizeof(scan_choice);
    validate_plan(plan.graph, options);
    expect(error_code::resource_limit, [&] { validate_plan(plan, options); });
}

void subquery_index_operands()
{
    physical_plan plan;
    plan.graph = make_plan(2);
    auto& caller = plan.graph.queries[0];
    auto& callee = plan.graph.queries[1];
    auto& key = caller.at({0}).get<scan_node>().table.schema.indexes.emplace_back();
    key.id = 5;
    key.columns = {10};
    key.state = index_state::ready;
    append<column_node>(caller).input = {0};
    auto& scalar = append<scalar_subquery_node>(caller);
    scalar.call.query = {1};
    auto& comparison = append<comparison_node, truth_output>(caller);
    comparison.left = {1};
    comparison.right = {2};
    auto& filter = append<filter_node, rows_output>(caller);
    filter.input = {0};
    filter.condition = {3};
    filter.output->get<rows_output>().columns = one_int;
    caller.result = {4};
    plan.queries.resize(2);
    for (auto& choices : plan.queries)
        choices.scans.push_back({{0}, sequential_access{}});
    validate_plan(plan);

    auto& access = plan.queries[0].scans[0].access;
    access = index_access{key, {{0, comparison_operator::equal, {2}}}};
    validate_plan(plan);
    callee.parameters.emplace_back();
    scalar.call.arguments = {{1}};
    validate_plan(plan); // A correlated call can also be referenced by the index.

    auto& in = append<in_subquery_node, truth_output>(caller);
    in.input = {1};
    in.call = scalar.call;
    filter.condition = {5};
    auto& operand = std::get<index_access>(access).conditions.front().operand;
    operand = {5};
    validate_plan(plan);
    operand = {6};
    reject(plan, "query 0 node 0");
    operand = {5};
    in.call.query = {2};
    reject(plan, "query 0 node 5");
}

void physical_choices()
{
    physical_plan plan;
    plan.graph = make_plan();
    auto& graph = plan.graph.queries[0];
    auto& inner = scan(graph, 1);
    auto& key = inner.table.schema.indexes.emplace_back();
    key.id = 5;
    key.columns = {10};
    key.state = index_state::ready;
    auto& column = append<column_node>(graph);
    column.input = {0};
    append<literal_node>(graph).item = std::int32_t{4};
    append<null_check_node, truth_output>(graph).input = {3};
    auto& filter = append<filter_node, rows_output>(graph);
    filter.input = {1};
    filter.condition = {4};
    filter.output->get<rows_output>().columns = one_int;
    auto& join = append<join_node, rows_output>(graph);
    join.left = {0};
    join.right = {5};
    join.output->get<rows_output>().columns = {one_int[0], one_int[0]};
    graph.result = {6};
    validate_plan(plan.graph);
    reject(plan);
    auto& choices = plan.queries.emplace_back();
    choices.scans = {{{0}, sequential_access{}}, {{1}, sequential_access{}}};
    reject(plan, "query 0 node 6");
    auto& impl = choices.joins.emplace_back();
    impl.node = {6};
    validate_plan(plan);
    choices.scans[1].node = {0};
    reject(plan);
    choices.scans[1].node = {6};
    reject(plan);
    choices.scans[1].node = {1};

    index_access access{key, {{0, comparison_operator::equal, {3}}}};
    choices.scans[1].access = access;
    validate_plan(plan);
    auto& saved = std::get<index_access>(choices.scans[1].access);
    saved.index.state = index_state::building;
    reject(plan);
    saved.index = key;
    saved.conditions[0].operand = {};
    reject(plan);
    saved.conditions[0].operand = {3};
    choices.scans[0].access = access;
    reject(plan); // Index belongs to the inner table only.
    choices.scans[0].access = sequential_access{};
    access.conditions[0].operand = {2};
    choices.scans[1].access = access;
    reject(plan); // Standalone scans cannot see the outer row.
    choices.scans[1].access = sequential_access{};
    impl.algorithm = join_algorithm::index_nested_loop;
    reject(plan);
    impl.inner_access = access;
    validate_plan(plan); // Outer row is available during an inner probe.
    column.input = {6};
    reject(plan, "query 0 node 6");
    column.input = {0};
    impl.inner_access->conditions[0].key_position = 1;
    reject(plan);
    impl.inner_access->conditions[0].key_position = 0;
    impl.algorithm = join_algorithm::block_nested_loop;
    reject(plan);
    impl.inner_access.reset();
    validate_plan(plan);
}
} // namespace

int main()
{
    try
    {
        containers_and_malformed_plans();
        bindings_and_depth();
        predicates_and_layout();
        aggregates();
        subqueries();
        budgets();
        deep_graph_and_physical_budget();
        subquery_index_operands();
        physical_choices();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
