#pragma once

#include <db/execution/bound.h>
#include <db/common/error.h>
#include <db/planner/planner.h>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace db
{

class statement;
class literal;

// Binding, Scan/Filter/Projection, basic row mutations and memory spooling
// are implemented.
// Index/constraint maintenance and the remaining execution interfaces still
// require implementation before the complete SQL pipeline can use them.

class binder
{
public:
    // Borrow only during the call. Convert owned literal spelling to a value;
    // numeric overflow -> value_out_of_range; no implicit INT/FLOAT conversion.
    [[nodiscard]] value bind_literal(const literal& input) const;

    // Catalog is the single source of current-database state. Resolve names and
    // validate the whole statement before accessing records. Execute the returned
    // snapshot immediately; no plan cache or schema-version API exists yet.
    [[nodiscard]] bound_statement bind(const statement& ast,
                                       const database_manager& catalog) const;
};

// ---------- Read-only pipeline; DML collects scan_item.id separately ----------

class executor
{
private:
    enum class executor_state
    {
        created,
        opened,
        exhausted,
        closed
    };

    executor_state state_ = executor_state::created;

protected:
    executor() = default;
    virtual void do_open() = 0;
    virtual std::optional<row> do_next() = 0;
    // Must handle unopened and partially opened resources.
    virtual void do_close() noexcept = 0;

public:
    // Derived destructors call close() before their members are destroyed.
    virtual ~executor() noexcept = default;
    executor(const executor&) = delete;
    executor& operator=(const executor&) = delete;
    executor(executor&&) = delete;
    executor& operator=(executor&&) = delete;

    virtual const result_schema& schema() const noexcept = 0;
    virtual void open() final;
    // nullopt is normal EOF only; failures close the pipeline and propagate.
    virtual std::optional<row> next() final;
    virtual void close() noexcept final;
};

class seq_scan_executor final : public executor
{
private:
    database_manager& catalog_;
    bound_table table_;
    result_schema columns_;
    std::optional<table_lease> lease_;
    std::optional<record_scan> scan_;

    void do_open() override;
    std::optional<row> do_next() override;
    void do_close() noexcept override;

public:
    seq_scan_executor(database_manager& catalog, bound_table table);
    ~seq_scan_executor() noexcept override;
    const result_schema& schema() const noexcept override;
};

struct filter_context
{
    // Optional planner-supplied resolver for joined/projected rows and outer
    // scopes. Without it, columns address one full table (source=0, depth=0).
    // Validate mapped references during planning; return an owned value.
    std::function<value(const bound_column&, const row&)> resolve_column;
    // Return a fresh, unopened single-column pipeline for each invocation.
    // The input row may be borrowed until that pipeline closes, never beyond.
    // Captured services must outlive this filter. No subquery result is cached.
    std::function<std::unique_ptr<executor>(const bound_select&, const row&)> make_subquery;
};

class filter_executor final : public executor
{
private:
    std::unique_ptr<executor> child_;
    bound_filter predicates_;
    result_schema columns_;
    filter_context context_;

    void validate_column(const bound_column& column) const;
    void validate_subquery(const bound_subquery& query, data_type type) const;
    value read_column(const bound_column& column, const row& input) const;
    value read_operand(const bound_operand& operand, const row& input) const;
    truth_value evaluate(const bound_predicate& predicate, const row& input) const;
    void do_open() override;
    std::optional<row> do_next() override;
    void do_close() noexcept override;

public:
    // Validate all predicates before reading rows, including on empty input.
    filter_executor(std::unique_ptr<executor> child, bound_filter predicates,
                    filter_context context = {});
    ~filter_executor() noexcept override;
    const result_schema& schema() const noexcept override;
};

class projection_executor final : public executor
{
private:
    std::unique_ptr<executor> child_;
    std::vector<std::size_t> ordinals_;
    result_schema columns_;

    void do_open() override;
    std::optional<row> do_next() override;
    void do_close() noexcept override;

public:
    // Preserve ordinal order and duplicates; output labels may be renamed.
    projection_executor(std::unique_ptr<executor> child,
                        std::vector<std::size_t> ordinals, result_schema columns);
    ~projection_executor() noexcept override;
    const result_schema& schema() const noexcept override;
};

// ---------- All DML uses the caller's one statement_context ----------

struct mutation_result
{
    rid id;
    bool changed = false;
};

class mutation_service
{
private:
    struct cache;
    database_manager* catalog_ = nullptr;
    std::unique_ptr<cache> cache_;
public:
    explicit mutation_service(database_manager* catalog = nullptr);
    ~mutation_service() noexcept;
    mutation_service(const mutation_service&) = delete;
    mutation_service& operator=(const mutation_service&) = delete;
    mutation_service(mutation_service&&) noexcept;
    mutation_service& operator=(mutation_service&&) noexcept;

    // Borrow all arguments until return. Validate before physical changes;
    // increment ctx.completed_rows only after a complete row mutation.
    [[nodiscard]] mutation_result insert(table_lease& table, const row& values,
                                         statement_context& ctx);
    // replacement is a full row; equal values return changed=false without writes.
    [[nodiscard]] mutation_result update(table_lease& table, rid id,
                                         const row& replacement, statement_context& ctx);
    [[nodiscard]] mutation_result erase(table_lease& table, rid id,
                                        statement_context& ctx);
};

// ---------- Bounded staging; Step 4 is memory-only, spill belongs to Step 8 ----------

struct spool_options
{
    std::size_t memory_limit_bytes = 8 * 1024 * 1024;
    // 0 keeps staging strictly in memory; nonzero permits bounded disk spill.
    std::size_t disk_limit_bytes = 0;
    std::filesystem::path temp_directory;

    spool_options(std::size_t mem = 8 * 1024 * 1024,
                  std::size_t disk = 0,
                  std::filesystem::path dir = {})
        : memory_limit_bytes(mem),
          disk_limit_bytes(disk),
          temp_directory(std::move(dir)) {}
};

class result_spool
{
private:
    enum class spool_state
    {
        building,
        sealed,
        exhausted,
        failed,
        finalized,
        moved
    };

    struct spill_state;

    result_schema columns_;
    spool_options options_;
    std::vector<row> rows_;
    std::size_t used_bytes_ = 0;
    std::size_t read_position_ = 0;
    spool_state state_ = spool_state::building;
    std::unique_ptr<spill_state> spill_;

    // Charge capacities, including schema and conservative string capacity+1.
    // Row-vector growth also checks the temporary old/new allocation overlap.
    void release_storage() noexcept;
public:
    result_spool(result_schema columns, spool_options options);
    ~result_spool() noexcept;
    result_spool(const result_spool&) = delete;
    result_spool& operator=(const result_spool&) = delete;
    result_spool(result_spool&&) noexcept;
    result_spool& operator=(result_spool&&) = delete;

    const result_schema& schema() const noexcept;
    void append(const row& values);
    void seal();
    [[nodiscard]] std::optional<row> next();
    // Explicit cleanup before formatter emits @; moved-from objects only destruct.
    void finalize();
};

class rid_spool
{
private:
    enum class spool_state
    {
        building,
        sealed,
        exhausted,
        failed,
        finalized,
        moved
    };

    struct spill_state;

    spool_options options_;
    std::vector<rid> ids_;
    std::size_t read_position_ = 0;
    spool_state state_ = spool_state::building;
    std::unique_ptr<spill_state> spill_;

    void release_storage() noexcept;
public:
    explicit rid_spool(spool_options options);
    ~rid_spool() noexcept;
    rid_spool(const rid_spool&) = delete;
    rid_spool& operator=(const rid_spool&) = delete;
    rid_spool(rid_spool&&) noexcept;
    rid_spool& operator=(rid_spool&&) = delete;

    // Validate RID shape only; table bounds and liveness belong to the caller.
    // Charge vector capacity using sizeof(rid), including overlap during growth.
    void append(rid id);
    // Ascending (page,slot), deduplicated; finish scanning before starting DML.
    void seal_sorted_unique();
    [[nodiscard]] std::optional<rid> next();
    void finalize();
};

struct import_request
{
    table_id table = invalid_table_id;
    std::filesystem::path input;
    char delimiter = ',';
};

class import_service
{
private:
    database_manager& catalog_;
public:
    explicit import_service(database_manager& catalog) noexcept;

    [[nodiscard]] std::uint64_t load(const import_request& request, statement_context& ctx);
};

// ---------- Independent success/failure payloads; no live table borrows ----------

enum class failure_effect
{
    unchanged, completed_prefix, metadata_published, unknown
};

struct failure_info
{
    error_code code = error_code::internal_error;
    std::string message;
    error_context context;
    failure_effect effect = failure_effect::unknown;
    std::uint64_t completed_rows = 0;
    std::optional<std::string> input_path;
    std::optional<std::size_t> input_line;
    bool fatal = true;
};

struct command_result {};
struct affected_rows_result { std::uint64_t rows = 0; };
struct query_result
{
    result_schema columns;
    result_spool rows;
};
// Keep an owned schema snapshot; formatter handles the DESC-specific layout.
struct describe_result
{
    table_schema table;
    // Owned parent snapshots let the formatter resolve foreign-key names offline.
    std::vector<table_schema> referenced_tables{};
};

using statement_result = std::variant<command_result, affected_rows_result,
                                      query_result, describe_result>;
using statement_outcome = std::variant<statement_result, failure_info>;

enum class engine_state { ready, poisoned, closed };

struct engine_options
{
    std::filesystem::path data_root = "./data";
    std::size_t buffer_frames = 64;
    spool_options result_buffer;
    spool_options rid_buffer;
    optimizer_options optimization = [] {
        optimizer_options opts;
        opts.enable_predicate_pushdown = true;
        opts.enable_column_pruning = true;
        opts.enable_index_scan = true;
        opts.enable_index_join = true;
        opts.enable_join_reordering = true;
        opts.enable_hash_join = true;
        opts.enable_runtime_bloom_filter = true;
        return opts;
    }();
    planner_options planning;
};

// Build an executable row-stream pipeline from a validated physical computation graph.
// The returned executor borrows plan and catalog; both must outlive the executor.
[[nodiscard]] std::unique_ptr<executor> make_graph_executor(
    const physical_plan& plan,
    database_manager& catalog,
    std::size_t operator_memory_bytes = 8 * 1024 * 1024,
    std::filesystem::path temp_directory = {});

// Evaluate an index_access specification against constant/parameter/row bindings
// into a concrete bplus_tree index_range. Returns nullopt on empty contradiction or NULL bound.
[[nodiscard]] std::optional<index_range> evaluate_index_access_range(
    const query_graph& graph,
    const index_access& access,
    const std::vector<value>& parameters,
    const std::unordered_map<std::size_t, const row*>& row_bindings);

// Collect target RIDs for UPDATE/DELETE using the planner/optimizer (using safe
// index scans when available, falling back to full record_scan) and return a sealed rid_spool.
[[nodiscard]] rid_spool collect_targets_with_plan(
    table_lease& table,
    const bound_table& bound_tbl,
    bound_filter where,
    database_manager& catalog,
    const engine_options& options);

class engine
{
private:
    struct runtime;
    engine_options options_;
    engine_state state_ = engine_state::closed;
    std::unique_ptr<runtime> runtime_;
public:
    // Lock and load an existing catalog; initialization is a separate action.
    explicit engine(engine_options options);
    ~engine() noexcept;
    engine(const engine&) = delete;
    engine& operator=(const engine&) = delete;
    engine(engine&&) = delete;
    engine& operator=(engine&&) = delete;

    // Separate startup action; never silently initialize during ordinary opening.
    static void initialize(const engine_options& options);
    // CLI -d uses the same name resolution and selection as SQL USE.
    void use_database(std::string_view name);
    [[nodiscard]] statement_outcome execute_sql(std::string_view sql);
    [[nodiscard]] statement_outcome import_file(const import_request& request);
    [[nodiscard]] statement_outcome import_file(std::string_view table_name,
                                                const std::filesystem::path& input_path,
                                                char delimiter = ',');
    [[nodiscard]] engine_state state() const noexcept;
    void shutdown();
};

// Borrow both arguments. Query payloads are consumed once. Output errors escape
// to the process boundary; do not replace a partial block with an error block.
void write_batch(std::ostream& output, statement_outcome& outcome);
void write_interactive(std::ostream& output, statement_outcome& outcome);

}
