#pragma once

#include <db/execution/bound.h>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace db
{

// IDs address owned arenas, never live executors or borrowed AST nodes.
// node_id is local to one query_graph; query_id addresses query_plan::queries.
inline constexpr std::size_t invalid_graph_id = std::numeric_limits<std::size_t>::max();
struct node_id
{
    std::size_t value = invalid_graph_id;
};

struct query_id
{
    std::size_t value = invalid_graph_id;
};

// Output descriptors contain types and schemas, never computed values or rows.
class node_output
{
public:
    virtual ~node_output() = 0;

    // Typed access follows graph_node: get_if returns nullptr on mismatch;
    // get returns a reference or throws std::bad_cast. No output-kind enum.
    template<class T>
    bool is() const noexcept;

    template<class T>
    T* get_if() noexcept;

    template<class T>
    const T* get_if() const noexcept;

    template<class T>
    T& get();

    template<class T>
    const T& get() const;
};

struct scalar_output final : node_output
{
    data_type type = data_type::INT;
    bool nullable = true;
};

// SQL true / false / unknown, not a nullable C++ bool.
struct truth_output final : node_output {};

struct rows_output final : node_output
{
    result_schema columns;
};

enum class node_kind
{
    literal, truth_literal, column, parameter, comparison, null_check, like, in_values,
    logical_and, scalar_subquery, in_subquery,
    scan, join, filter, project, aggregate, sort, limit
};

// Unified node interface, inspired by json's type queries and typed access.
// Concrete node classes describe operations; runtime operators execute them.
class graph_node
{
public:
    // Null only during construction; a validated node owns a matching descriptor.
    std::unique_ptr<node_output> output;

    virtual ~graph_node() = default;
    virtual node_kind kind() const noexcept = 0;

    // Structural queries only. Folding an expression into a literal requires
    // graph analysis; an uncorrelated subquery is not a constant node.
    bool is_constant() const noexcept;
    bool is_scalar() const noexcept;
    bool is_predicate() const noexcept;
    bool is_relation() const noexcept;
    bool is_subquery() const noexcept;

    // get_if returns nullptr on a type mismatch; get returns a reference and
    // throws std::bad_cast on mismatch. No payload copying or node execution.
    template<class T>
    bool is() const noexcept;

    template<class T>
    T* get_if() noexcept;

    template<class T>
    const T* get_if() const noexcept;

    template<class T>
    T& get();

    template<class T>
    const T& get() const;
};

// ---------- Values and predicates ----------

struct literal_node final : graph_node
{
    value item;
    node_kind kind() const noexcept override;
};

struct truth_literal_node final : graph_node
{
    truth_value item = truth_value::true_value;
    node_kind kind() const noexcept override;
};

struct column_node final : graph_node
{
    // Read a slot from the CURRENT row of this relation. This edge describes
    // a row binding; evaluating it must not advance the relation's cursor.
    node_id input;
    std::size_t ordinal = 0;
    node_kind kind() const noexcept override;
};

struct parameter_node final : graph_node
{
    // Slot in the containing query_graph::parameters, supplied by its caller.
    std::size_t ordinal = 0;
    node_kind kind() const noexcept override;
};

struct comparison_node final : graph_node
{
    node_id left;
    comparison_operator operation = comparison_operator::equal;
    node_id right;
    node_kind kind() const noexcept override;
};

struct null_check_node final : graph_node
{
    node_id input;
    bool negated = false;
    node_kind kind() const noexcept override;
};
struct like_node final : graph_node
{
    node_id input;
    std::string pattern;
    node_kind kind() const noexcept override;
};
struct in_values_node final : graph_node
{
    node_id input;
    std::vector<value> values;
    node_kind kind() const noexcept override;
};

struct and_node final : graph_node
{
    // Preserve WHERE order. false stops evaluation; unknown does not. Empty
    // terms mean true. Dependency order alone does not authorize eager work.
    std::vector<node_id> terms;
    node_kind kind() const noexcept override;
};

struct subquery_call
{
    query_id query;
    // Expressions in the CALLER graph, in callee parameter order. Each call
    // creates its own execution frame; the graph contains no cached results.
    std::vector<node_id> arguments;
};

// Demand-driven: zero rows -> NULL; one row -> its value; two rows -> error.
struct scalar_subquery_node final : graph_node
{
    subquery_call call;
    node_kind kind() const noexcept override;
};
// A separate adapter: multiple rows are legal, with SQL IN/NULL semantics.
struct in_subquery_node final : graph_node
{
    node_id input;
    subquery_call call;
    node_kind kind() const noexcept override;
};

// ---------- Relations (streams of rows) ----------

struct scan_node final : graph_node
{
    bound_table table;
    std::size_t source_index = 0; // Original FROM occurrence, including self joins.
    node_kind kind() const noexcept override;
};

struct join_node final : graph_node
{
    // Logical Cartesian product, preserving duplicates and left/right order.
    // The WHERE condition is a downstream filter, avoiding a dependency cycle
    // between the joined row and the condition that reads that row.
    node_id left;
    node_id right;
    node_kind kind() const noexcept override;
};

struct filter_node final : graph_node
{
    node_id input;
    node_id condition;
    node_kind kind() const noexcept override;
};
struct project_node final : graph_node
{
    node_id input;
    std::vector<node_id> columns;
    node_kind kind() const noexcept override;
};

struct aggregate_term
{
    aggregate_function function = aggregate_function::count;
    std::optional<node_id> argument; // Only COUNT(*) has no argument.
};

struct aggregate_node final : graph_node
{
    node_id input;
    std::optional<node_id> group_key;
    std::vector<aggregate_term> aggregates;
    // Columns proven constant per group. Output order is group key (if any),
    // aggregate results, then these columns. A later projection restores SELECT.
    std::vector<node_id> dependent_columns;
    node_kind kind() const noexcept override;
};

struct sort_node final : graph_node
{
    node_id input;
    node_id key;
    sort_direction direction = sort_direction::ascending;
    node_kind kind() const noexcept override;
};
struct limit_node final : graph_node
{
    node_id input;
    bound_limit bounds;
    node_kind kind() const noexcept override;
};

struct query_parameter
{
    // Query parameters are always scalar, so the descriptor is stored by value.
    scalar_output output;
    std::string label; // Diagnostics only; identity is the parameter slot.
};

struct query_graph
{
    query_graph() = default;
    query_graph(const query_graph&) = delete;
    query_graph& operator=(const query_graph&) = delete;
    query_graph(query_graph&&) noexcept = default;
    query_graph& operator=(query_graph&&) noexcept = default;

    std::vector<query_parameter> parameters;
    std::vector<std::unique_ptr<graph_node>> nodes;
    node_id result; // A rows_output node; IDs remain stable while appending.

    // G0 container interfaces: IDs are checked, null node slots are rejected.
    // nodes owns the objects; a node ID is a graph edge, not an owning pointer.
    graph_node& at(node_id id);
    const graph_node& at(node_id id) const;
    node_id add(std::unique_ptr<graph_node> node);
};

struct query_plan
{
    query_plan() = default;
    query_plan(const query_plan&) = delete;
    query_plan& operator=(const query_plan&) = delete;
    query_plan(query_plan&&) noexcept = default;
    query_plan& operator=(query_plan&&) noexcept = default;

    std::vector<query_graph> queries;
    query_id root;
};

// ---------- Derived facts; recompute after graph rewrites ----------

struct node_dependencies
{
    std::vector<node_id> rows; // Current-row bindings required in this query.
    std::vector<std::size_t> parameters;
    bool contains_subquery = false;
    bool may_raise = true; // Conservative until analysis proves otherwise.
};
struct query_analysis
{
    std::vector<node_dependencies> nodes;
};

struct plan_analysis
{
    std::vector<query_analysis> queries;
};

// ---------- Physical choices ----------

struct index_condition
{
    std::size_t key_position = 0; // Position in index_schema::columns, not column ID.
    comparison_operator operation = comparison_operator::equal;
    // Reference in the caller's graph. Subqueries remain deferred expressions.
    // Access selection decides whether and when they can supply index bounds.
    node_id operand;
};

struct index_access
{
    index_schema index;
    // This is a range PROGRAM, not evaluated endpoints. At its approved demand
    // point, evaluate operands then intersect/split/normalize integer ranges.
    // Always retain the complete original filter for execution-time rechecks.
    std::vector<index_condition> conditions;
};
struct sequential_access {};
using table_access = std::variant<sequential_access, index_access>;

struct access_context
{
    query_id query;
    node_id scan;
    node_id filter; // Original evaluation site; invalid ID means no filter.
    // Rows already bound BEFORE the target scan, e.g. the outer side of a loop.
    // Availability is necessary, but error/short-circuit safety must also hold.
    std::vector<node_id> available_rows;
};

struct scan_choice
{
    node_id node;
    table_access access;
};

enum class join_algorithm
{
    nested_loop, block_nested_loop, index_nested_loop, hash_join
};
struct join_key_pair
{
    std::size_t left_ordinal = 0;
    std::size_t right_ordinal = 0;
};
struct join_choice
{
    node_id node;
    join_algorithm algorithm = join_algorithm::nested_loop;
    // Only index_nested_loop uses this; its right input must resolve to a
    // fixed Scan/Filter(Scan). The complete join/inner filters remain in the graph.
    std::optional<index_access> inner_access;
    // Only hash_join uses these: equi-join column pairs (left_ordinal, right_ordinal).
    std::vector<join_key_pair> hash_keys;
    // When true on hash_join, build a Blocked Bloom Filter on left keys and push it
    // down to the right Probe Scan/Filter(Scan) before row decoding.
    bool enable_bloom_filter = false;
};
struct query_implementation
{
    std::vector<scan_choice> scans;
    std::vector<join_choice> joins;
};
struct physical_plan
{
    physical_plan() = default;
    physical_plan(const physical_plan&) = delete;
    physical_plan& operator=(const physical_plan&) = delete;
    physical_plan(physical_plan&&) noexcept = default;
    physical_plan& operator=(physical_plan&&) noexcept = default;

    query_plan graph;
    // One entry per query, with one choice per scan/join. Other node semantics
    // are fixed. No cursors, materialized rows or mutable execution frames here.
    std::vector<query_implementation> queries;
};

template<class T>
bool node_output::is() const noexcept
{
    return get_if<T>() != nullptr;
}

template<class T>
T* node_output::get_if() noexcept
{
    return dynamic_cast<T*>(this);
}

template<class T>
const T* node_output::get_if() const noexcept
{
    return dynamic_cast<const T*>(this);
}

template<class T>
T& node_output::get()
{
    return dynamic_cast<T&>(*this);
}

template<class T>
const T& node_output::get() const
{
    return dynamic_cast<const T&>(*this);
}

template<class T>
bool graph_node::is() const noexcept
{
    return get_if<T>() != nullptr;
}

template<class T>
T* graph_node::get_if() noexcept
{
    return dynamic_cast<T*>(this);
}

template<class T>
const T* graph_node::get_if() const noexcept
{
    return dynamic_cast<const T*>(this);
}

template<class T>
T& graph_node::get()
{
    return dynamic_cast<T&>(*this);
}

template<class T>
const T& graph_node::get() const
{
    return dynamic_cast<const T&>(*this);
}

} // namespace db
