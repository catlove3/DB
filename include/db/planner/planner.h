#pragma once

#include <db/planner/plan.h>
#include <cstddef>
#include <optional>

namespace db
{

struct planner_options
{
    std::size_t max_nodes = 4096; // Total across all query graphs.
    std::size_t max_queries = 128;
    std::size_t max_depth = 128; // Longest path in each local DAG and in the call DAG.
    // Validation charges owned descriptors, payloads, and peak traversal storage.
    std::size_t memory_limit_bytes = 8 * 1024 * 1024;
};

struct optimizer_options
{
    // Enable each pass only after its executor support and differential tests exist.
    bool enable_predicate_pushdown = false;
    bool enable_column_pruning = false;
    bool enable_index_scan = false;
    bool enable_index_join = false;
    bool enable_join_reordering = false;
    bool enable_hash_join = false;
    bool enable_runtime_bloom_filter = false;
    std::size_t max_index_ranges = 64;
    std::size_t max_join_candidates = 256;
    std::size_t max_join_tables = 8;
};

class planner
{
public:
    // Own the input. Resolve bound columns to graph row slots; lower outer
    // references to explicit parameters, including captures through nested calls.
    // Construct every subquery graph without reading tables or evaluating it.
    [[nodiscard]] query_plan build(bound_select query, planner_options options = {}) const;
};

class graph_analyzer
{
public:
    // Validate first. Return transitive row/parameter dependencies and error
    // properties, including subquery callees. Analyze every node, even unreachable
    // or LIMIT 0 branches. The returned facts belong to this exact graph revision.
    [[nodiscard]] plan_analysis analyze(const query_plan& plan,
                                        planner_options options = {}) const;
};

class access_path_selector
{
public:
    // Match one ready, schema-consistent INT index. Extract index_condition
    // expressions whose dependencies are available at context, excluding target
    // scan dependencies. Check NULL completeness and observable error ordering.
    // nullopt means no safe access; never execute a subquery to obtain a bound.
    [[nodiscard]] std::optional<index_access> match_index(
        const query_plan& plan, const plan_analysis& analysis,
        const access_context& context, const index_schema& index,
        optimizer_options optimization = {}, planner_options options = {}) const;

    // Enumerate indexes on context.scan and choose deterministically. An outer
    // row in context permits a parameterized probe using the same matcher.
    // Initial rule: full equality key, longer equality prefix, bounded next key,
    // then index ID. Missing safe candidates -> sequential_access.
    [[nodiscard]] table_access choose_scan(const query_plan& plan,
                                          const plan_analysis& analysis,
                                          const access_context& context,
                                          optimizer_options optimization = {},
                                          planner_options options = {}) const;
};

class optimizer
{
public:
    // Validate, analyze, apply enabled safe graph rewrites, then select physical
    // scan/join choices. Recompute facts after rewrites. All gates disabled must
    // produce a sequential/nested-loop baseline, not bypass planning.
    [[nodiscard]] physical_plan optimize(query_plan plan,
                                        optimizer_options optimization = {},
                                        planner_options options = {}) const;
};

// Check IDs, DAGs/call graph, input/output types, row bindings, parameter arity,
// subquery schemas, ordered effects and budgets. Shared row streams require an
// explicit future materialization policy; column reads are not stream consumers.
// Invalid options -> invalid_argument; malformed graphs -> internal_error;
// budgets -> resource_limit. No I/O, graph repair or evaluation during validation.
void validate_plan(const query_plan& plan, planner_options options = {});
void validate_plan(const physical_plan& plan, planner_options options = {});

} // namespace db
