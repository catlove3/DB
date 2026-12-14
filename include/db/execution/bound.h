#pragma once

#include <db/catalog/catalog.h>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace db
{

// ---------- Bound data: owned values and schema, no AST/ANTLR borrows ----------

struct result_column
{
    std::string label;
    data_type type = data_type::INT;
    bool nullable = true;
};

using result_schema = std::vector<result_column>;

struct bound_table
{
    database_id database = invalid_database_id;
    table_schema schema;
};

struct bound_column
{
    table_id table = invalid_table_id;
    std::size_t ordinal = 0;
    data_type type = data_type::INT;
    bool nullable = true;
    // Index into the owning query's tables; ordinal stays local to that table.
    // For UPDATE/DELETE, the target table is source 0.
    std::size_t source_index = 0;
    // 0 is the current query; positive values address enclosing query scopes.
    std::size_t scope_depth = 0;

    // Compare column identity; type and nullability are validated separately.
    bool operator==(const bound_column& other) const noexcept
    {
        return scope_depth == other.scope_depth && table == other.table &&
               source_index == other.source_index && ordinal == other.ordinal;
    }
};

enum class comparison_operator
{
    equal, not_equal, less, less_equal, greater, greater_equal
};

struct bound_select;

struct bound_subquery
{
    // A successfully bound subquery always owns a non-null query.
    // Single-column output is checked during binding. Scalar comparisons also
    // require an execution-time cardinality check; IN accepts multiple rows.
    std::unique_ptr<bound_select> query;
};

using bound_operand = std::variant<bound_column, value, bound_subquery>;

struct bound_comparison
{
    bound_column left;
    comparison_operator operation = comparison_operator::equal;
    bound_operand right;
};

struct bound_null_check
{
    bound_column column;
    bool negated = false;
};

struct bound_in
{
    bound_column column;
    std::variant<std::vector<value>, bound_subquery> right;
};

struct bound_like
{
    bound_column column;
    // Owned pattern without SQL quotes; retain LIKE wildcards for evaluation.
    std::string pattern;
};

using bound_predicate = std::variant<bound_comparison, bound_null_check,
                                     bound_in, bound_like>;
// AND in source order; empty means no WHERE restriction.
using bound_filter = std::vector<bound_predicate>;

struct bound_create_database { std::string name; };
struct bound_drop_database { database_id id = invalid_database_id; };
struct bound_use_database { database_id id = invalid_database_id; };
struct bound_show_databases {};
struct bound_show_tables {};

struct bound_show_indexes
{
    database_id database = invalid_database_id;
    // SHOW INDEXES has no table argument: retain current-database snapshots.
    std::vector<bound_table> tables;
};

struct bound_index_definition
{
    std::optional<std::string> name;
    // Table-local column ordinals, preserving declaration order.
    std::vector<std::size_t> columns;
};

struct bound_primary_key_definition
{
    std::optional<std::string> name;
    std::vector<std::size_t> columns;
};

struct bound_foreign_key_definition
{
    std::optional<std::string> name;
    std::vector<std::size_t> child_columns;
    // A self-reference in CREATE TABLE has no allocated table ID yet.
    bool references_self = false;
    // Present exactly when references_self is false.
    std::optional<bound_table> parent_table;
    std::vector<std::size_t> parent_columns;
};

struct bound_create_table
{
    create_table_request request;
    database_id database = invalid_database_id;
    // Resolved counterparts of request's constraint declarations. Child/self
    // ordinals refer to request.columns; external parents own schema snapshots.
    std::optional<bound_primary_key_definition> primary_key;
    std::vector<bound_foreign_key_definition> foreign_keys;
};

struct bound_drop_table { bound_table table; };
struct bound_describe_table { bound_table table; };
struct bound_noop {};

struct bound_add_index
{
    bound_table table;
    bound_index_definition definition;
};

struct bound_drop_index
{
    bound_table table;
    index_id id = invalid_index_id;
};

struct bound_add_primary_key
{
    bound_table table;
    bound_primary_key_definition definition;
};

struct bound_drop_primary_key
{
    bound_table table;
    // Resolve an omitted SQL name to the table's existing primary key too.
    constraint_id id = invalid_constraint_id;
};

struct bound_add_foreign_key
{
    bound_table table;
    bound_foreign_key_definition definition;
};

struct bound_drop_foreign_key
{
    bound_table table;
    constraint_id id = invalid_constraint_id;
};

struct bound_add_unique
{
    bound_table table;
    bound_index_definition definition;
};

struct bound_load
{
    bound_table table;
    std::filesystem::path input_path;
    std::string delimiter;
};

struct bound_insert
{
    bound_table table;
    std::vector<row> rows;
};

enum class aggregate_function
{
    count, average, maximum, minimum, sum
};

struct bound_aggregate
{
    aggregate_function function = aggregate_function::count;
    // No argument means COUNT(*); other aggregates require a column.
    std::optional<bound_column> argument;
};

using bound_selector = std::variant<bound_column, bound_aggregate>;

enum class sort_direction { ascending, descending };

struct bound_order
{
    bound_column column;
    sort_direction direction = sort_direction::ascending;
};

struct bound_limit
{
    // LIMIT/OFFSET are nonnegative counts, not INT-valued SQL expressions.
    std::uint64_t count = 0;
    std::uint64_t offset = 0;
};

struct bound_select
{
    // Preserve FROM order; source_index disambiguates table occurrences.
    std::vector<bound_table> tables;
    bound_filter where;
    // Expand SELECT * into columns in FROM/column order during binding.
    std::vector<bound_selector> projection;
    // Exactly one result column per selector, including aggregate results.
    result_schema columns;
    std::optional<bound_column> group_by;
    std::optional<bound_order> order_by;
    std::optional<bound_limit> limit;
};

struct bound_assignment
{
    bound_column column;
    value replacement;
};

struct bound_update
{
    bound_table table;
    std::vector<bound_assignment> assignments;
    bound_filter where;
};

struct bound_delete
{
    bound_table table;
    bound_filter where;
};

using bound_statement = std::variant<
    bound_create_database, bound_drop_database, bound_use_database,
    bound_show_databases, bound_show_tables, bound_show_indexes, bound_create_table,
    bound_drop_table, bound_describe_table, bound_insert, bound_select,
    bound_update, bound_delete, bound_noop, bound_load,
    bound_add_index, bound_drop_index,
    bound_add_primary_key, bound_drop_primary_key,
    bound_add_foreign_key, bound_drop_foreign_key, bound_add_unique
>;

} // namespace db
