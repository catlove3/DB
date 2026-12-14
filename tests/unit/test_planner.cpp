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

bound_table make_bound_table(table_id id, std::string name, bool pk_id = true)
{
    bound_table tbl;
    tbl.database = 1;
    tbl.schema.id = id;
    tbl.schema.name = std::move(name);
    auto add_col = [&](column_id cid, std::size_t ord, std::string cname, data_type type, bool decl_null)
    {
        auto& col = tbl.schema.columns.emplace_back();
        col.id = cid;
        col.ordinal = ord;
        col.name = std::move(cname);
        col.type = type;
        col.declared_nullable = decl_null;
    };
    add_col(1, 0, "id", data_type::INT, true);
    add_col(2, 1, "name", data_type::VARCHAR, true);
    add_col(3, 2, "score", data_type::FLOAT, true);
    if (pk_id)
        tbl.schema.primary_key.emplace().columns = {1};
    return tbl;
}

bound_column col_ref(table_id tid, std::size_t ord, data_type type, bool is_null,
                     std::size_t source = 0, std::size_t depth = 0)
{
    return bound_column{tid, ord, type, is_null, source, depth};
}

void build_join_predicates_and_sort()
{
    planner p;
    query_plan plan;
    {
        // Self-join: SELECT t0.id, t0.id, t1.name FROM student, student
        // WHERE t0.id = t1.id AND t0.name = NULL AND t1.name LIKE 'a%'
        //   AND t0.id IS NOT NULL AND t1.id IN (1, NULL)
        // ORDER BY t1.score DESC LIMIT 5 OFFSET 2;
        bound_select q;
        q.tables.push_back(make_bound_table(10, "student", true));
        q.tables.push_back(make_bound_table(10, "student", true));
        const auto t0_id = col_ref(10, 0, data_type::INT, false, 0, 0);
        const auto t0_name = col_ref(10, 1, data_type::VARCHAR, true, 0, 0);
        const auto t1_id = col_ref(10, 0, data_type::INT, false, 1, 0);
        const auto t1_name = col_ref(10, 1, data_type::VARCHAR, true, 1, 0);
        const auto t1_score = col_ref(10, 2, data_type::FLOAT, true, 1, 0);

        q.where.push_back(bound_comparison{t0_id, comparison_operator::equal, t1_id});
        q.where.push_back(bound_comparison{t0_name, comparison_operator::equal, value{std::monostate{}}});
        q.where.push_back(bound_like{t1_name, "a%"});
        q.where.push_back(bound_null_check{t0_id, true});
        q.where.push_back(bound_in{t1_id, std::vector<value>{std::int32_t{1}, std::monostate{}}});

        q.order_by = bound_order{t1_score, sort_direction::descending};
        q.projection = {t0_id, t0_id, t1_name};
        q.columns = {{"id", data_type::INT, false},
                     {"id", data_type::INT, false},
                     {"name", data_type::VARCHAR, true}};
        q.limit = bound_limit{5, 2};

        plan = p.build(std::move(q));
    } // Original bound_select is destroyed here.

    validate_plan(plan);
    CHECK(plan.queries.size() == 1 && plan.root.value == 0);
    const auto& g = plan.queries[0];
    const auto& lim = g.at(g.result).get<limit_node>();
    CHECK(lim.bounds.count == 5 && lim.bounds.offset == 2);
    const auto& proj = g.at(lim.input).get<project_node>();
    CHECK(proj.columns.size() == 3);
    CHECK(proj.output->get<rows_output>().columns.size() == 3);
    CHECK(g.at(proj.columns[0]).get<column_node>().ordinal == 0);
    CHECK(g.at(proj.columns[1]).get<column_node>().ordinal == 0);
    CHECK(g.at(proj.columns[2]).get<column_node>().ordinal == 4); // source 1 col 1 -> slot 3 + 1 = 4

    const auto& sort = g.at(proj.input).get<sort_node>();
    CHECK(sort.direction == sort_direction::descending);
    CHECK(g.at(sort.key).get<column_node>().ordinal == 5); // hidden sort column t1.score -> slot 5

    const auto& flt = g.at(sort.input).get<filter_node>();
    const auto& conj = g.at(flt.condition).get<and_node>();
    CHECK(conj.terms.size() == 5);
    CHECK(g.at(conj.terms[0]).is<comparison_node>());
    CHECK(g.at(conj.terms[1]).is<comparison_node>());
    const auto& null_cmp = g.at(conj.terms[1]).get<comparison_node>();
    const auto& null_lit_out = g.at(null_cmp.right).output->get<scalar_output>();
    CHECK(null_lit_out.type == data_type::VARCHAR && null_lit_out.nullable);
    CHECK(g.at(conj.terms[2]).is<like_node>());
    CHECK(g.at(conj.terms[3]).is<null_check_node>());
    CHECK(g.at(conj.terms[4]).is<in_values_node>());

    const auto& join = g.at(flt.input).get<join_node>();
    CHECK(g.at(join.left).get<scan_node>().source_index == 0);
    CHECK(g.at(join.right).get<scan_node>().source_index == 1);
}

void build_aggregates_and_grouping()
{
    planner p;
    // 1. Global aggregate without GROUP BY.
    {
        bound_select q;
        q.tables.push_back(make_bound_table(20, "scores", true));
        const auto id = col_ref(20, 0, data_type::INT, false);
        const auto name = col_ref(20, 1, data_type::VARCHAR, true);
        const auto score = col_ref(20, 2, data_type::FLOAT, true);
        q.projection = {
            bound_aggregate{aggregate_function::count, std::nullopt},
            bound_aggregate{aggregate_function::average, id},
            bound_aggregate{aggregate_function::sum, score},
            bound_aggregate{aggregate_function::minimum, name},
            bound_aggregate{aggregate_function::maximum, id}
        };
        q.columns = {
            {"COUNT(*)", data_type::INT, false},
            {"AVG(id)", data_type::FLOAT, true},
            {"SUM(score)", data_type::FLOAT, true},
            {"MIN(name)", data_type::VARCHAR, true},
            {"MAX(id)", data_type::INT, true}
        };
        auto plan = p.build(std::move(q));
        validate_plan(plan);
        const auto& g = plan.queries[0];
        const auto& proj = g.at(g.result).get<project_node>();
        const auto& agg = g.at(proj.input).get<aggregate_node>();
        CHECK(!agg.group_key.has_value() && agg.aggregates.size() == 5);
    }

    // 2. GROUP BY with hidden sort column: SELECT COUNT(*) FROM scores GROUP BY name ORDER BY name DESC.
    {
        bound_select q;
        q.tables.push_back(make_bound_table(20, "scores", true));
        const auto name = col_ref(20, 1, data_type::VARCHAR, true);
        q.group_by = name;
        q.order_by = bound_order{name, sort_direction::descending};
        q.projection = {bound_aggregate{aggregate_function::count, std::nullopt}};
        q.columns = {{"COUNT(*)", data_type::INT, false}};
        auto plan = p.build(std::move(q));
        validate_plan(plan);
        const auto& g = plan.queries[0];
        const auto& proj = g.at(g.result).get<project_node>();
        CHECK(proj.columns.size() == 1 && g.at(proj.columns[0]).get<column_node>().ordinal == 1);
        const auto& sort = g.at(proj.input).get<sort_node>();
        CHECK(g.at(sort.key).get<column_node>().ordinal == 0);
        const auto& agg = g.at(sort.input).get<aggregate_node>();
        CHECK(agg.group_key.has_value() && agg.aggregates.size() == 1);
    }

    // 3. GROUP BY without aggregates: SELECT name FROM scores GROUP BY name.
    {
        bound_select q;
        q.tables.push_back(make_bound_table(20, "scores", true));
        const auto name = col_ref(20, 1, data_type::VARCHAR, true);
        q.group_by = name;
        q.projection = {name};
        q.columns = {{"name", data_type::VARCHAR, true}};
        auto plan = p.build(std::move(q));
        validate_plan(plan);
        const auto& g = plan.queries[0];
        const auto& proj = g.at(g.result).get<project_node>();
        const auto& agg = g.at(proj.input).get<aggregate_node>();
        CHECK(agg.group_key.has_value() && agg.aggregates.empty());
    }

    // 4. Ungrouped local column in aggregate query must fail with internal_error.
    {
        bound_select q;
        q.tables.push_back(make_bound_table(20, "scores", true));
        const auto id = col_ref(20, 0, data_type::INT, false);
        const auto name = col_ref(20, 1, data_type::VARCHAR, true);
        q.group_by = name;
        q.projection = {id, bound_aggregate{aggregate_function::count, std::nullopt}};
        q.columns = {{"id", data_type::INT, false}, {"COUNT(*)", data_type::INT, false}};
        expect(error_code::internal_error, [&] { (void)p.build(std::move(q)); });
    }
}

void build_correlated_subqueries()
{
    // 3-level nested query Q0 -> Q1 -> Q2:
    // Q0: SELECT t0.id FROM t0 WHERE t0.id = (
    //       Q1: SELECT t1.id FROM t1 WHERE t1.id IN (
    //             Q2: SELECT t2.id FROM t2 WHERE t2.id = t1.id AND t2.id = t0.id AND t2.id > t0.id
    //           )
    //     )
    auto q2 = std::make_unique<bound_select>();
    q2->tables.push_back(make_bound_table(32, "t2", true));
    const auto t2_id = col_ref(32, 0, data_type::INT, false, 0, 0);
    const auto q2_ref_t1 = col_ref(31, 0, data_type::INT, false, 0, 1);
    const auto q2_ref_t0 = col_ref(30, 0, data_type::INT, false, 0, 2);
    q2->where.push_back(bound_comparison{t2_id, comparison_operator::equal, q2_ref_t1});
    q2->where.push_back(bound_comparison{t2_id, comparison_operator::equal, q2_ref_t0});
    q2->where.push_back(bound_comparison{t2_id, comparison_operator::greater, q2_ref_t0});
    q2->projection = {t2_id};
    q2->columns = {{"id", data_type::INT, false}};

    auto q1 = std::make_unique<bound_select>();
    q1->tables.push_back(make_bound_table(31, "t1", true));
    const auto t1_id = col_ref(31, 0, data_type::INT, false, 0, 0);
    q1->where.push_back(bound_in{t1_id, bound_subquery{std::move(q2)}});
    q1->projection = {t1_id};
    q1->columns = {{"id", data_type::INT, false}};

    bound_select q0;
    q0.tables.push_back(make_bound_table(30, "t0", true));
    const auto t0_id = col_ref(30, 0, data_type::INT, false, 0, 0);
    q0.where.push_back(bound_comparison{t0_id, comparison_operator::equal, bound_subquery{std::move(q1)}});
    q0.projection = {t0_id};
    q0.columns = {{"id", data_type::INT, false}};

    planner p;
    auto plan = p.build(std::move(q0));
    validate_plan(plan);
    CHECK(plan.queries.size() == 3);
    CHECK(plan.queries[0].parameters.empty());
    CHECK(plan.queries[1].parameters.size() == 1); // Forwarded capture of t0.id
    CHECK(plan.queries[2].parameters.size() == 2); // Distinct slots for t1.id (depth 1) and t0.id (depth 2), deduped!

    // Scalar subquery output must be nullable even though Q1 returns NOT NULL PK t1.id.
    const auto& g0 = plan.queries[0];
    const auto& f0 = g0.at(g0.at(g0.result).get<project_node>().input).get<filter_node>();
    const auto& cmp0 = g0.at(f0.condition).get<comparison_node>();
    const auto& sub0 = g0.at(cmp0.right).get<scalar_subquery_node>();
    CHECK(sub0.output->get<scalar_output>().nullable);
    CHECK(sub0.call.query.value == 1 && sub0.call.arguments.size() == 1);
    CHECK(g0.at(sub0.call.arguments[0]).is<column_node>());

    // Q1 passes local column_node for t1.id and parameter_node for forwarded t0.id to Q2.
    const auto& g1 = plan.queries[1];
    const auto& f1 = g1.at(g1.at(g1.result).get<project_node>().input).get<filter_node>();
    const auto& in1 = g1.at(f1.condition).get<in_subquery_node>();
    CHECK(in1.call.query.value == 2 && in1.call.arguments.size() == 2);
    CHECK(g1.at(in1.call.arguments[0]).is<column_node>());
    CHECK(g1.at(in1.call.arguments[1]).is<parameter_node>());
    CHECK(g1.at(in1.call.arguments[1]).get<parameter_node>().ordinal == 0);
}

void build_errors_and_budgets()
{
    planner p;
    auto make_simple = []()
    {
        bound_select q;
        q.tables.push_back(make_bound_table(40, "t", true));
        const auto id = col_ref(40, 0, data_type::INT, false);
        q.projection = {id};
        q.columns = {{"id", data_type::INT, false}};
        return q;
    };

    // Invalid options -> invalid_argument.
    {
        planner_options opts;
        opts.max_nodes = 0;
        expect(error_code::invalid_argument, [&] { (void)p.build(make_simple(), opts); });
    }

    // Node budget -> resource_limit.
    {
        planner_options opts;
        opts.max_nodes = 2; // Simple SELECT needs Scan + Column + Project = 3 nodes.
        expect(error_code::resource_limit, [&] { (void)p.build(make_simple(), opts); });
    }

    // Query count & call depth budgets -> resource_limit.
    {
        auto make_nested = [&]()
        {
            auto inner = std::make_unique<bound_select>(make_simple());
            auto outer = make_simple();
            const auto id = col_ref(40, 0, data_type::INT, false);
            outer.where.push_back(bound_in{id, bound_subquery{std::move(inner)}});
            return outer;
        };
        planner_options opts;
        opts.max_queries = 1;
        expect(error_code::resource_limit, [&] { (void)p.build(make_nested(), opts); });
        opts.max_queries = 10;
        opts.max_depth = 1;
        expect(error_code::resource_limit, [&] { (void)p.build(make_nested(), opts); });
    }

    // Memory budget -> resource_limit.
    {
        planner_options opts;
        opts.memory_limit_bytes = 64;
        expect(error_code::resource_limit, [&] { (void)p.build(make_simple(), opts); });
    }

    // Malformed bound_select structures -> internal_error.
    {
        bound_select empty;
        expect(error_code::internal_error, [&] { (void)p.build(std::move(empty)); });

        auto null_sub = make_simple();
        null_sub.where.push_back(bound_in{col_ref(40, 0, data_type::INT, false), bound_subquery{nullptr}});
        expect(error_code::internal_error, [&] { (void)p.build(std::move(null_sub)); });

        auto bad_root_scope = make_simple();
        bad_root_scope.where.push_back(bound_null_check{col_ref(40, 0, data_type::INT, false, 0, 1), false});
        expect(error_code::internal_error, [&] { (void)p.build(std::move(bad_root_scope)); });

        auto bad_nan = make_simple();
        bad_nan.where.push_back(bound_comparison{col_ref(40, 2, data_type::FLOAT, true),
            comparison_operator::equal, value{std::numeric_limits<double>::quiet_NaN()}});
        expect(error_code::internal_error, [&] { (void)p.build(std::move(bad_nan)); });

        auto multi_col_sub = std::make_unique<bound_select>(make_simple());
        multi_col_sub->projection.push_back(col_ref(40, 0, data_type::INT, false));
        multi_col_sub->columns.push_back({"id", data_type::INT, false});
        auto caller = make_simple();
        caller.where.push_back(bound_in{col_ref(40, 0, data_type::INT, false),
            bound_subquery{std::move(multi_col_sub)}});
        expect(error_code::internal_error, [&] { (void)p.build(std::move(caller)); });
    }
}

void analyze_dependencies_and_errors()
{
    planner p;
    graph_analyzer analyzer;

    // 1. Multi-table join: column_node on Join stops at Join ID (not underlying Scans),
    //    and Filter consumes its direct input row binding internally.
    {
        bound_select q;
        q.tables.push_back(make_bound_table(50, "a", true));
        q.tables.push_back(make_bound_table(51, "b", true));
        const auto a_id = col_ref(50, 0, data_type::INT, false, 0, 0);
        const auto b_id = col_ref(51, 0, data_type::INT, false, 1, 0);
        q.where.push_back(bound_comparison{a_id, comparison_operator::equal, b_id});
        q.projection = {a_id};
        q.columns = {{"id", data_type::INT, false}};

        auto plan = p.build(std::move(q));
        auto facts = analyzer.analyze(plan);
        CHECK(facts.queries.size() == 1);
        const auto& g = plan.queries[0];
        const auto& nf = facts.queries[0].nodes;
        CHECK(nf.size() == g.nodes.size());

        const auto& proj = g.at(g.result).get<project_node>();
        const auto filter_id = proj.input;
        const auto& flt = g.at(filter_id).get<filter_node>();
        const auto join_id = flt.input;
        const auto& cmp = g.at(flt.condition).get<comparison_node>();

        // Column node reads Join's current row only (not Scan 0 / Scan 1).
        CHECK(nf[cmp.left.value].rows.size() == 1 && nf[cmp.left.value].rows[0].value == join_id.value);
        CHECK(nf[flt.condition.value].rows.size() == 1 && nf[flt.condition.value].rows[0].value == join_id.value);
        CHECK(!nf[flt.condition.value].may_raise && !nf[flt.condition.value].contains_subquery);

        // Filter & Project internally bind their input stream, so rows required before open is empty.
        CHECK(nf[filter_id.value].rows.empty() && nf[filter_id.value].parameters.empty());
        CHECK(nf[g.result.value].rows.empty() && !nf[g.result.value].may_raise);
    }

    // 2. 3-level correlated subqueries: parameter/row isolation and error propagation.
    {
        auto make_three_level = [&](bool inner_scalar_subquery)
        {
            auto q2 = std::make_unique<bound_select>();
            q2->tables.push_back(make_bound_table(62, "t2", true));
            const auto t2_id = col_ref(62, 0, data_type::INT, false, 0, 0);
            const auto q2_t1 = col_ref(61, 0, data_type::INT, false, 0, 1);
            const auto q2_t0 = col_ref(60, 0, data_type::INT, false, 0, 2);
            q2->where.push_back(bound_comparison{t2_id, comparison_operator::equal, q2_t1});
            q2->where.push_back(bound_comparison{t2_id, comparison_operator::equal, q2_t0});
            if (inner_scalar_subquery)
            {
                auto q3 = std::make_unique<bound_select>();
                q3->tables.push_back(make_bound_table(63, "t3", true));
                const auto t3_id = col_ref(63, 0, data_type::INT, false, 0, 0);
                q3->projection = {t3_id};
                q3->columns = {{"id", data_type::INT, false}};
                q2->where.push_back(bound_comparison{t2_id, comparison_operator::equal, bound_subquery{std::move(q3)}});
            }
            q2->projection = {t2_id};
            q2->columns = {{"id", data_type::INT, false}};

            auto q1 = std::make_unique<bound_select>();
            q1->tables.push_back(make_bound_table(61, "t1", true));
            const auto t1_id = col_ref(61, 0, data_type::INT, false, 0, 0);
            q1->where.push_back(bound_in{t1_id, bound_subquery{std::move(q2)}});
            q1->projection = {t1_id};
            q1->columns = {{"id", data_type::INT, false}};

            bound_select q0;
            q0.tables.push_back(make_bound_table(60, "t0", true));
            const auto t0_id = col_ref(60, 0, data_type::INT, false, 0, 0);
            q0.where.push_back(bound_comparison{t0_id, comparison_operator::equal, bound_subquery{std::move(q1)}});
            q0.projection = {t0_id};
            q0.columns = {{"id", data_type::INT, false}};
            return p.build(std::move(q0));
        };

        // Without scalar subquery inside Q2: Q1's IN subquery has may_raise == false,
        // while Q0's scalar subquery has may_raise == true (cardinality error).
        {
            auto plan = make_three_level(false);
            auto facts = analyzer.analyze(plan);
            const auto& g2 = plan.queries[2];
            const auto& f2 = facts.queries[2].nodes;
            CHECK(f2[g2.result.value].rows.empty());
            CHECK((f2[g2.result.value].parameters == std::vector<std::size_t>{0, 1}));
            CHECK(!f2[g2.result.value].contains_subquery && !f2[g2.result.value].may_raise);

            const auto& g1 = plan.queries[1];
            const auto& f1 = facts.queries[1].nodes;
            const auto& flt1 = g1.at(g1.at(g1.result).get<project_node>().input).get<filter_node>();
            const auto in_id = flt1.condition;
            // Callee-local row IDs never leak into caller; caller only depends on its own Scan + param 0.
            CHECK(f1[in_id.value].rows.size() == 1 && f1[in_id.value].rows[0].value == flt1.input.value);
            CHECK((f1[in_id.value].parameters == std::vector<std::size_t>{0}));
            CHECK(f1[in_id.value].contains_subquery && !f1[in_id.value].may_raise);
            CHECK(f1[g1.result.value].rows.empty() && !f1[g1.result.value].may_raise);

            const auto& g0 = plan.queries[0];
            const auto& f0 = facts.queries[0].nodes;
            const auto& flt0 = g0.at(g0.at(g0.result).get<project_node>().input).get<filter_node>();
            const auto& cmp0 = g0.at(flt0.condition).get<comparison_node>();
            CHECK(f0[cmp0.right.value].contains_subquery && f0[cmp0.right.value].may_raise);
            CHECK(f0[g0.result.value].rows.empty() && f0[g0.result.value].parameters.empty());
            CHECK(f0[g0.result.value].contains_subquery && f0[g0.result.value].may_raise);
        }

        // With an uncorrelated scalar subquery inside Q2: error property propagates up to Q1's IN subquery.
        {
            auto plan = make_three_level(true);
            auto facts = analyzer.analyze(plan);
            const auto& g1 = plan.queries[1];
            const auto& f1 = facts.queries[1].nodes;
            const auto& flt1 = g1.at(g1.at(g1.result).get<project_node>().input).get<filter_node>();
            CHECK(f1[flt1.condition.value].contains_subquery && f1[flt1.condition.value].may_raise);
            CHECK(f1[g1.result.value].may_raise);
        }
    }

    // 3. Unreachable node & LIMIT 0 branch are still analyzed; invalid options / bad plan rejected.
    {
        auto plan = make_plan();
        auto& g = plan.queries[0];
        auto& lim = append<limit_node, rows_output>(g);
        lim.input = {0};
        lim.bounds = {0, 0};
        lim.output->get<rows_output>().columns = one_int;
        g.result = {1};
        auto& dead_col = append<column_node>(g);
        dead_col.input = {0};
        auto facts = analyzer.analyze(plan);
        CHECK(facts.queries[0].nodes.size() == 3);
        CHECK(facts.queries[0].nodes[2].rows.size() == 1 && facts.queries[0].nodes[2].rows[0].value == 0);

        planner_options bad_opts;
        bad_opts.max_depth = 0;
        expect(error_code::invalid_argument, [&] { (void)analyzer.analyze(plan, bad_opts); });

        planner_options tight_opts;
        tight_opts.memory_limit_bytes = 64;
        expect(error_code::resource_limit, [&] { (void)analyzer.analyze(plan, tight_opts); });
    }
}

void optimize_baseline_and_options()
{
    planner p;
    optimizer opt;

    // Multi-table join + subquery -> every Scan gets sequential_access, every Join gets nested_loop.
    auto inner = std::make_unique<bound_select>();
    inner->tables.push_back(make_bound_table(72, "c", true));
    const auto c_id = col_ref(72, 0, data_type::INT, false, 0, 0);
    inner->projection = {c_id};
    inner->columns = {{"id", data_type::INT, false}};

    bound_select outer;
    outer.tables.push_back(make_bound_table(70, "a", true));
    outer.tables.push_back(make_bound_table(71, "b", true));
    const auto a_id = col_ref(70, 0, data_type::INT, false, 0, 0);
    const auto b_id = col_ref(71, 0, data_type::INT, false, 1, 0);
    outer.where.push_back(bound_comparison{a_id, comparison_operator::equal, b_id});
    outer.where.push_back(bound_in{a_id, bound_subquery{std::move(inner)}});
    outer.projection = {a_id};
    outer.columns = {{"id", data_type::INT, false}};

    auto logical = p.build(std::move(outer));
    auto physical = opt.optimize(std::move(logical));
    validate_plan(physical);

    CHECK(physical.queries.size() == 2);
    CHECK(physical.queries[0].scans.size() == 2);
    CHECK(physical.queries[0].joins.size() == 1);
    CHECK(physical.queries[1].scans.size() == 1);
    CHECK(physical.queries[1].joins.empty());
    for (const auto& impl : physical.queries)
    {
        for (const auto& sc : impl.scans)
            CHECK(std::holds_alternative<sequential_access>(sc.access));
        for (const auto& jc : impl.joins)
            CHECK(jc.algorithm == join_algorithm::nested_loop && !jc.inner_access.has_value());
    }

    // Invalid optimizer_options or malformed plan -> expected error codes.
    optimizer_options bad_opt;
    bad_opt.max_index_ranges = 0;
    expect(error_code::invalid_argument, [&] { (void)opt.optimize(make_plan(), bad_opt); });

    query_plan bad_plan;
    expect(error_code::internal_error, [&] { (void)opt.optimize(std::move(bad_plan)); });
}

index_schema make_index(index_id id, std::string name, std::vector<column_id> cols,
                        index_state state = index_state::ready,
                        index_origin origin = index_origin::explicit_index)
{
    index_schema idx;
    idx.id = id;
    idx.name = std::move(name);
    idx.columns = std::move(cols);
    idx.state = state;
    idx.origin = origin;
    idx.null_policy = index_null_policy::skip_nulls;
    idx.file_path = "idx_" + std::to_string(id) + ".ib";
    return idx;
}

bound_table make_indexed_table(table_id tid, std::string name)
{
    bound_table tbl;
    tbl.database = 1;
    tbl.schema.id = tid;
    tbl.schema.name = std::move(name);
    auto add_col = [&](column_id cid, std::size_t ord, std::string cname, data_type type, bool decl_null)
    {
        auto& col = tbl.schema.columns.emplace_back();
        col.id = cid;
        col.ordinal = ord;
        col.name = std::move(cname);
        col.type = type;
        col.declared_nullable = decl_null;
    };
    add_col(1, 0, "id", data_type::INT, true);      // PK -> effective NOT NULL
    add_col(2, 1, "a", data_type::INT, true);       // nullable INT
    add_col(3, 2, "b", data_type::INT, false);      // NOT NULL INT
    add_col(4, 3, "name", data_type::VARCHAR, true);
    tbl.schema.primary_key.emplace().columns = {1};
    tbl.schema.indexes.push_back(make_index(10, "pk_id", {1}, index_state::ready, index_origin::primary_key));
    tbl.schema.indexes.push_back(make_index(20, "idx_ab", {2, 3}, index_state::ready));
    tbl.schema.indexes.push_back(make_index(30, "idx_ba", {3, 2}, index_state::ready));
    tbl.schema.indexes.push_back(make_index(40, "idx_building", {1}, index_state::building));
    tbl.schema.indexes.push_back(make_index(50, "idx_name", {4}, index_state::ready));
    return tbl;
}

void g4_index_matching_and_selection()
{
    planner p;
    graph_analyzer analyzer;
    access_path_selector selector;

    // 1. skip_nulls completeness: WHERE b = 10 cannot use idx_ba (3,2) because key 1 (a) is nullable.
    {
        bound_select q;
        q.tables.push_back(make_indexed_table(80, "t"));
        const auto id = col_ref(80, 0, data_type::INT, false);
        const auto b = col_ref(80, 2, data_type::INT, false);
        q.where.push_back(bound_comparison{b, comparison_operator::equal, value{std::int32_t{10}}});
        q.projection = {id};
        q.columns = {{"id", data_type::INT, false}};

        auto plan = p.build(std::move(q));
        auto facts = analyzer.analyze(plan);
        const auto& g = plan.queries[0];
        const auto flt_id = g.at(g.result).get<project_node>().input;
        const auto scan_id = g.at(flt_id).get<filter_node>().input;
        const auto& indexes = g.at(scan_id).get<scan_node>().table.schema.indexes;

        access_context ctx{query_id{0}, scan_id, flt_id, {}};
        optimizer_options opts;
        opts.enable_index_scan = true;
        CHECK(!selector.match_index(plan, facts, ctx, indexes[2], opts).has_value()); // idx_ba rejected (nullable a)
        CHECK(!selector.match_index(plan, facts, ctx, indexes[3], opts).has_value()); // building rejected
        CHECK(!selector.match_index(plan, facts, ctx, indexes[4], opts).has_value()); // VARCHAR rejected
        CHECK(std::holds_alternative<sequential_access>(selector.choose_scan(plan, facts, ctx, opts)));
    }

    // 2. Full prefix + range + deterministic ranking + disabled flag fallback.
    {
        bound_select q;
        q.tables.push_back(make_indexed_table(80, "t"));
        const auto id = col_ref(80, 0, data_type::INT, false);
        const auto a = col_ref(80, 1, data_type::INT, true);
        const auto b = col_ref(80, 2, data_type::INT, false);
        // b = 10 AND a >= 5 AND a <= 20 AND id > 1
        q.where.push_back(bound_comparison{b, comparison_operator::equal, value{std::int32_t{10}}});
        q.where.push_back(bound_comparison{a, comparison_operator::greater_equal, value{std::int32_t{5}}});
        q.where.push_back(bound_comparison{a, comparison_operator::less_equal, value{std::int32_t{20}}});
        q.where.push_back(bound_comparison{id, comparison_operator::greater, value{std::int32_t{1}}});
        q.projection = {id};
        q.columns = {{"id", data_type::INT, false}};

        auto plan = p.build(std::move(q));
        auto facts = analyzer.analyze(plan);
        const auto& g = plan.queries[0];
        const auto flt_id = g.at(g.result).get<project_node>().input;
        const auto scan_id = g.at(flt_id).get<filter_node>().input;
        access_context ctx{query_id{0}, scan_id, flt_id, {}};

        // Disabled index scan -> sequential_access.
        optimizer_options disabled;
        CHECK(std::holds_alternative<sequential_access>(selector.choose_scan(plan, facts, ctx, disabled)));

        // Enabled -> idx_ba (eq prefix 1 + two-sided range on a) beats pk_id (range only) and idx_ab (range only).
        optimizer_options enabled;
        enabled.enable_index_scan = true;
        auto chosen = selector.choose_scan(plan, facts, ctx, enabled);
        CHECK(std::holds_alternative<index_access>(chosen));
        const auto& acc = std::get<index_access>(chosen);
        CHECK(acc.index.id == 30 && acc.conditions.size() == 3);
    }

    // 3. Short-circuit error safety with may_raise scalar subquery:
    //    - Non-null PK = non-null literal BEFORE subquery -> SAFE to use PK index!
    //    - Subquery BEFORE PK = 7 -> REJECTED (would skip errors on non-matching rows).
    //    - Nullable key a = 7 BEFORE subquery -> REJECTED (UNKNOWN does not short-circuit AND).
    {
        auto make_sub = []()
        {
            auto sub = std::make_unique<bound_select>();
            sub->tables.push_back(make_indexed_table(81, "u"));
            const auto u_id = col_ref(81, 0, data_type::INT, false);
            sub->projection = {u_id};
            sub->columns = {{"id", data_type::INT, false}};
            return bound_subquery{std::move(sub)};
        };

        const auto id = col_ref(80, 0, data_type::INT, false);
        const auto a = col_ref(80, 1, data_type::INT, true);
        const auto b = col_ref(80, 2, data_type::INT, false);
        optimizer_options enabled;
        enabled.enable_index_scan = true;

        // Case A: id = 7 BEFORE subquery -> safe index scan on pk_id (10).
        {
            bound_select q;
            q.tables.push_back(make_indexed_table(80, "t"));
            q.where.push_back(bound_comparison{id, comparison_operator::equal, value{std::int32_t{7}}});
            q.where.push_back(bound_comparison{b, comparison_operator::equal, make_sub()});
            q.projection = {id};
            q.columns = {{"id", data_type::INT, false}};
            auto plan = p.build(std::move(q));
            auto facts = analyzer.analyze(plan);
            const auto& g = plan.queries[0];
            const auto flt_id = g.at(g.result).get<project_node>().input;
            const auto scan_id = g.at(flt_id).get<filter_node>().input;
            access_context ctx{query_id{0}, scan_id, flt_id, {}};
            auto chosen = selector.choose_scan(plan, facts, ctx, enabled);
            CHECK(std::holds_alternative<index_access>(chosen));
            CHECK(std::get<index_access>(chosen).index.id == 10);
        }

        // Case B: subquery BEFORE id = 7 -> must stay sequential_access.
        {
            bound_select q;
            q.tables.push_back(make_indexed_table(80, "t"));
            q.where.push_back(bound_comparison{b, comparison_operator::equal, make_sub()});
            q.where.push_back(bound_comparison{id, comparison_operator::equal, value{std::int32_t{7}}});
            q.projection = {id};
            q.columns = {{"id", data_type::INT, false}};
            auto plan = p.build(std::move(q));
            auto facts = analyzer.analyze(plan);
            const auto& g = plan.queries[0];
            const auto flt_id = g.at(g.result).get<project_node>().input;
            const auto scan_id = g.at(flt_id).get<filter_node>().input;
            access_context ctx{query_id{0}, scan_id, flt_id, {}};
            CHECK(std::holds_alternative<sequential_access>(selector.choose_scan(plan, facts, ctx, enabled)));
        }

        // Case C: nullable a = 7 BEFORE subquery -> must stay sequential_access.
        {
            bound_select q;
            q.tables.push_back(make_indexed_table(80, "t"));
            q.where.push_back(bound_comparison{a, comparison_operator::equal, value{std::int32_t{7}}});
            q.where.push_back(bound_comparison{b, comparison_operator::equal, make_sub()});
            q.projection = {id};
            q.columns = {{"id", data_type::INT, false}};
            auto plan = p.build(std::move(q));
            auto facts = analyzer.analyze(plan);
            const auto& g = plan.queries[0];
            const auto flt_id = g.at(g.result).get<project_node>().input;
            const auto scan_id = g.at(flt_id).get<filter_node>().input;
            access_context ctx{query_id{0}, scan_id, flt_id, {}};
            CHECK(std::holds_alternative<sequential_access>(selector.choose_scan(plan, facts, ctx, enabled)));
        }
    }
}

void g5_predicate_pushdown_and_index_scan()
{
    planner p;
    optimizer opt;

    // 1. Equivalence-class propagation: WHERE a.id = b.id AND a.id = 42 derives b.id = 42 too!
    {
        bound_select q;
        q.tables.push_back(make_indexed_table(90, "a"));
        q.tables.push_back(make_indexed_table(91, "b"));
        const auto a_id = col_ref(90, 0, data_type::INT, false, 0, 0);
        const auto b_id = col_ref(91, 0, data_type::INT, false, 1, 0);
        const auto b_name = col_ref(91, 3, data_type::VARCHAR, true, 1, 0);
        q.where.push_back(bound_comparison{a_id, comparison_operator::equal, b_id});
        q.where.push_back(bound_comparison{a_id, comparison_operator::equal, value{std::int32_t{42}}});
        q.projection = {a_id, b_name};
        q.columns = {{"id", data_type::INT, false}, {"name", data_type::VARCHAR, true}};

        optimizer_options opts;
        opts.enable_predicate_pushdown = true;
        opts.enable_index_scan = true;
        auto physical = opt.optimize(p.build(std::move(q)), opts);
        validate_plan(physical);

        // Both a and b got pushed-down filters and matched pk_id indexes (via equivalence propagation)!
        CHECK(physical.queries[0].scans.size() == 2);
        for (const auto& sc : physical.queries[0].scans)
        {
            CHECK(std::holds_alternative<index_access>(sc.access));
            CHECK(std::get<index_access>(sc.access).index.id == 10);
        }
    }

    // 2. Short-circuit safety in pushdown:
    //    - Subquery BEFORE a.id = 42 -> must NOT push a.id = 42!
    //    - Non-null a.id = 42 BEFORE subquery -> safe to push a.id = 42 to Scan(a)!
    {
        auto make_sub = []()
        {
            auto sub = std::make_unique<bound_select>();
            sub->tables.push_back(make_indexed_table(92, "c"));
            sub->projection = {col_ref(92, 0, data_type::INT, false)};
            sub->columns = {{"id", data_type::INT, false}};
            return bound_subquery{std::move(sub)};
        };

        const auto a_id = col_ref(90, 0, data_type::INT, false, 0, 0);
        const auto b_id = col_ref(91, 0, data_type::INT, false, 1, 0);
        optimizer_options opts;
        opts.enable_predicate_pushdown = true;
        opts.enable_index_scan = true;

        bound_select unsafe_q;
        unsafe_q.tables.push_back(make_indexed_table(90, "a"));
        unsafe_q.tables.push_back(make_indexed_table(91, "b"));
        unsafe_q.where.push_back(bound_comparison{b_id, comparison_operator::equal, make_sub()});
        unsafe_q.where.push_back(bound_comparison{a_id, comparison_operator::equal, value{std::int32_t{42}}});
        unsafe_q.projection = {a_id};
        unsafe_q.columns = {{"id", data_type::INT, false}};
        auto unsafe_phys = opt.optimize(p.build(std::move(unsafe_q)), opts);
        validate_plan(unsafe_phys);
        for (const auto& sc : unsafe_phys.queries[0].scans)
            CHECK(std::holds_alternative<sequential_access>(sc.access));

        bound_select safe_prefix_q;
        safe_prefix_q.tables.push_back(make_indexed_table(90, "a"));
        safe_prefix_q.tables.push_back(make_indexed_table(91, "b"));
        safe_prefix_q.where.push_back(bound_comparison{a_id, comparison_operator::equal, value{std::int32_t{42}}});
        safe_prefix_q.where.push_back(bound_comparison{b_id, comparison_operator::equal, make_sub()});
        safe_prefix_q.projection = {a_id};
        safe_prefix_q.columns = {{"id", data_type::INT, false}};
        auto safe_phys = opt.optimize(p.build(std::move(safe_prefix_q)), opts);
        validate_plan(safe_phys);
        std::size_t idx_count = 0;
        for (const auto& sc : safe_phys.queries[0].scans)
            if (std::holds_alternative<index_access>(sc.access))
                ++idx_count;
        CHECK(idx_count == 1);
    }
}

void g5_full_pipeline_reorder_prune_and_index_join()
{
    planner p;
    optimizer opt;

    // 1. 3-table join: SELECT a.id, c.name FROM a, b, c
    //    WHERE a.id = c.b AND b.id = c.id AND c.id = 7;
    //    Original order (a, b, c) has a Cartesian product Join(a, b) and c last!
    bound_select q;
    q.tables.push_back(make_indexed_table(100, "a"));
    q.tables.push_back(make_indexed_table(101, "b"));
    q.tables.push_back(make_indexed_table(102, "c"));
    const auto a_id = col_ref(100, 0, data_type::INT, false, 0, 0);
    const auto b_id = col_ref(101, 0, data_type::INT, false, 1, 0);
    const auto c_id = col_ref(102, 0, data_type::INT, false, 2, 0);
    const auto c_b = col_ref(102, 2, data_type::INT, false, 2, 0);
    const auto c_name = col_ref(102, 3, data_type::VARCHAR, true, 2, 0);

    q.where.push_back(bound_comparison{a_id, comparison_operator::equal, c_b});
    q.where.push_back(bound_comparison{b_id, comparison_operator::equal, c_id});
    q.where.push_back(bound_comparison{c_id, comparison_operator::equal, value{std::int32_t{7}}});
    q.projection = {a_id, c_name};
    q.columns = {{"id", data_type::INT, false}, {"name", data_type::VARCHAR, true}};

    optimizer_options all_on;
    all_on.enable_predicate_pushdown = true;
    all_on.enable_column_pruning = true;
    all_on.enable_index_scan = true;
    all_on.enable_index_join = true;
    all_on.enable_join_reordering = true;

    auto physical = opt.optimize(p.build(std::move(q)), all_on);
    validate_plan(physical);

    // Output schema preserved exactly.
    const auto& g = physical.graph.queries[0];
    const auto& out_cols = g.at(g.result).output->get<rows_output>().columns;
    CHECK(out_cols.size() == 2 && out_cols[0].label == "id" && out_cols[1].label == "name");

    // Verify no stacked Filter(Filter(...)) layers exist.
    for (const auto& node : g.nodes)
        if (const auto* flt = node->get_if<filter_node>())
            CHECK(!g.at(flt->input).is<filter_node>());

    // Table c got pushed-down c.id = 7 AND table b got propagated b.id = 7 -> both match IndexScan!
    std::size_t index_scans = 0;
    for (const auto& sc : physical.queries[0].scans)
        if (std::holds_alternative<index_access>(sc.access))
            ++index_scans;
    CHECK(index_scans == 2);

    // Both joins choose index_nested_loop!
    CHECK(physical.queries[0].joins.size() == 2);
    for (const auto& jc : physical.queries[0].joins)
    {
        CHECK(jc.algorithm == join_algorithm::index_nested_loop);
        CHECK(jc.inner_access.has_value() && jc.inner_access->index.id == 10);
    }

    // 2. Non-indexed join with enable_index_join = true falls back to block_nested_loop (not nested_loop).
    {
        bound_select bnl_q;
        bnl_q.tables.push_back(make_indexed_table(100, "a"));
        bnl_q.tables.push_back(make_indexed_table(101, "b"));
        const auto a_name = col_ref(100, 3, data_type::VARCHAR, true, 0, 0);
        const auto b_name = col_ref(101, 3, data_type::VARCHAR, true, 1, 0);
        bnl_q.where.push_back(bound_comparison{a_name, comparison_operator::equal, b_name});
        bnl_q.projection = {a_id};
        bnl_q.columns = {{"id", data_type::INT, false}};

        optimizer_options join_opt;
        join_opt.enable_index_join = true;
        auto bnl_phys = opt.optimize(p.build(std::move(bnl_q)), join_opt);
        validate_plan(bnl_phys);
        CHECK(bnl_phys.queries[0].joins.size() == 1);
        CHECK(bnl_phys.queries[0].joins[0].algorithm == join_algorithm::block_nested_loop);
        CHECK(!bnl_phys.queries[0].joins[0].inner_access.has_value());
    }

    // 3. Column pruning before Sort on a wide table: SELECT id FROM w ORDER BY b DESC.
    bound_select sort_q;
    sort_q.tables.push_back(make_indexed_table(110, "w")); // 4 columns: id, a, b, name
    const auto w_id = col_ref(110, 0, data_type::INT, false);
    const auto w_b = col_ref(110, 2, data_type::INT, false);
    sort_q.order_by = bound_order{w_b, sort_direction::descending};
    sort_q.projection = {w_id};
    sort_q.columns = {{"id", data_type::INT, false}};

    optimizer_options prune_only;
    prune_only.enable_column_pruning = true;
    auto pruned = opt.optimize(p.build(std::move(sort_q)), prune_only);
    validate_plan(pruned);
    const auto& pg = pruned.graph.queries[0];
    const auto& final_proj = pg.at(pg.result).get<project_node>();
    const auto& sort_node_ref = pg.at(final_proj.input).get<sort_node>();
    // Sort input was pruned from 4 columns down to 2 columns (id and b)!
    CHECK(pg.at(sort_node_ref.input).is<project_node>());
    CHECK(sort_node_ref.output->get<rows_output>().columns.size() == 2);
    CHECK(final_proj.output->get<rows_output>().columns.size() == 1);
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
        build_join_predicates_and_sort();
        build_aggregates_and_grouping();
        build_correlated_subqueries();
        build_errors_and_budgets();
        analyze_dependencies_and_errors();
        optimize_baseline_and_options();
        g4_index_matching_and_selection();
        g5_predicate_pushdown_and_index_scan();
        g5_full_pipeline_reorder_prune_and_index_join();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
