#include <db/execution/execution.h>
#include <db/common/bloom_filter.h>
#include <db/common/error.h>
#include <db/index/index.h>
#include <db/planner/planner.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace db
{

namespace
{

// ---------- Value comparison, hashing, and LIKE matching ----------

double canonical_double(double v) noexcept
{
    return v == 0.0 ? 0.0 : v;
}

struct canonical_value_hash
{
    std::size_t operator()(const value& v) const noexcept
    {
        std::size_t h = std::hash<std::size_t>{}(v.index());
        if (const auto* i = std::get_if<std::int32_t>(&v))
            return h ^ (std::hash<std::int32_t>{}(*i) + 0x9e3779b9u + (h << 6) + (h >> 2));
        if (const auto* d = std::get_if<double>(&v))
            return h ^ (std::hash<double>{}(canonical_double(*d)) + 0x9e3779b9u + (h << 6) + (h >> 2));
        if (const auto* s = std::get_if<std::string>(&v))
            return h ^ (std::hash<std::string>{}(*s) + 0x9e3779b9u + (h << 6) + (h >> 2));
        if (const auto* dt = std::get_if<date_value>(&v))
            return h ^ (std::hash<std::int32_t>{}(dt->encoded) + 0x9e3779b9u + (h << 6) + (h >> 2));
        return h;
    }
};

struct canonical_value_equal
{
    bool operator()(const value& a, const value& b) const noexcept
    {
        if (a.index() != b.index())
            return false;
        if (const auto* da = std::get_if<double>(&a))
            return canonical_double(*da) == canonical_double(std::get<double>(b));
        return a == b;
    }
};

void check_value_matches_type(const value& input, data_type type)
{
    if (std::holds_alternative<std::monostate>(input))
        return;
    bool matches = (type == data_type::INT && std::holds_alternative<std::int32_t>(input)) ||
                   (type == data_type::FLOAT && std::holds_alternative<double>(input)) ||
                   (type == data_type::VARCHAR && std::holds_alternative<std::string>(input)) ||
                   (type == data_type::DATE && std::holds_alternative<date_value>(input));
    if (!matches)
        throw db_error(error_code::type_mismatch, "value type does not match expression descriptor");
    if (const auto* d = std::get_if<double>(&input))
        if (!std::isfinite(*d))
            throw db_error(error_code::value_out_of_range, "non-finite floating value");
    if (const auto* dt = std::get_if<date_value>(&input))
        if (!is_valid_date(*dt))
            throw db_error(error_code::value_out_of_range, "invalid date value");
}

int compare_non_null_values(const value& left, const value& right)
{
    if (left.index() != right.index())
        throw db_error(error_code::type_mismatch, "incompatible values in comparison");
    if (const auto* a = std::get_if<std::int32_t>(&left))
    {
        const auto b = std::get<std::int32_t>(right);
        return *a < b ? -1 : (*a > b ? 1 : 0);
    }
    if (const auto* a = std::get_if<double>(&left))
    {
        const double ca = canonical_double(*a);
        const double cb = canonical_double(std::get<double>(right));
        return ca < cb ? -1 : (ca > cb ? 1 : 0);
    }
    if (const auto* a = std::get_if<std::string>(&left))
    {
        const auto& b = std::get<std::string>(right);
        return *a < b ? -1 : (*a > b ? 1 : 0);
    }
    if (const auto* a = std::get_if<date_value>(&left))
    {
        const auto b = std::get<date_value>(right);
        return a->encoded < b.encoded ? -1 : (a->encoded > b.encoded ? 1 : 0);
    }
    throw db_error(error_code::internal_error, "invalid value alternative");
}

truth_value compare_sql_values(const value& left, const value& right, comparison_operator op)
{
    if (std::holds_alternative<std::monostate>(left) || std::holds_alternative<std::monostate>(right))
        return truth_value::unknown;
    const int cmp = compare_non_null_values(left, right);
    bool res = false;
    switch (op)
    {
        case comparison_operator::equal: res = (cmp == 0); break;
        case comparison_operator::not_equal: res = (cmp != 0); break;
        case comparison_operator::less: res = (cmp < 0); break;
        case comparison_operator::less_equal: res = (cmp <= 0); break;
        case comparison_operator::greater: res = (cmp > 0); break;
        case comparison_operator::greater_equal: res = (cmp >= 0); break;
    }
    return res ? truth_value::true_value : truth_value::false_value;
}

// SQL sort ordering: ASC places NULL first; DESC places NULL last.
bool sort_key_less(const value& a, const value& b, sort_direction dir)
{
    const bool a_null = std::holds_alternative<std::monostate>(a);
    const bool b_null = std::holds_alternative<std::monostate>(b);
    if (a_null && b_null)
        return false;
    if (a_null)
        return dir == sort_direction::ascending;
    if (b_null)
        return dir == sort_direction::descending;
    const int cmp = compare_non_null_values(a, b);
    return dir == sort_direction::ascending ? (cmp < 0) : (cmp > 0);
}

std::size_t next_utf8_char(const std::string& text, std::size_t pos) noexcept
{
    const auto lead = static_cast<unsigned char>(text[pos]);
    std::size_t width = 1;
    if ((lead & 0xe0u) == 0xc0u) width = 2;
    else if ((lead & 0xf0u) == 0xe0u) width = 3;
    else if ((lead & 0xf8u) == 0xf0u) width = 4;
    if (width == 1 || pos + width > text.size())
        return pos + 1;
    for (std::size_t i = 1; i < width; ++i)
    {
        if ((static_cast<unsigned char>(text[pos + i]) & 0xc0u) != 0x80u)
            return pos + 1;
    }
    return pos + width;
}

bool sql_like_match(const std::string& text, const std::string& pattern) noexcept
{
    std::size_t ti = 0;
    std::size_t pi = 0;
    std::size_t star_p = std::string::npos;
    std::size_t star_t = 0;
    while (ti < text.size())
    {
        if (pi < pattern.size() && pattern[pi] == '%')
        {
            star_p = pi++;
            star_t = ti;
        }
        else if (pi < pattern.size() && pattern[pi] == '_')
        {
            ti = next_utf8_char(text, ti);
            ++pi;
        }
        else if (pi < pattern.size() && pattern[pi] == text[ti])
        {
            ++ti;
            ++pi;
        }
        else if (star_p != std::string::npos)
        {
            star_t = next_utf8_char(text, star_t);
            ti = star_t;
            pi = star_p + 1;
        }
        else
        {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '%')
        ++pi;
    return pi == pattern.size();
}

std::size_t estimate_value_bytes(const value& v) noexcept
{
    if (const auto* s = std::get_if<std::string>(&v))
        return sizeof(value) + s->capacity() + 1;
    return sizeof(value);
}

std::size_t estimate_row_bytes(const row& r) noexcept
{
    std::size_t total = sizeof(row) + r.capacity() * sizeof(value);
    for (const value& v : r)
        if (const auto* s = std::get_if<std::string>(&v))
            total += s->capacity() + 1;
    return total;
}

// ---------- Binary serialization for external sort spill runs ----------

void write_exact(std::ostream& out, const void* data, std::size_t size, const std::filesystem::path& path)
{
    if (size == 0)
        return;
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    if (!out)
    {
        error_context ctx;
        ctx.operation = "sort.spill.write";
        ctx.path = path.string();
        throw db_error(error_code::io_error, "failed writing sort spill file", std::move(ctx));
    }
}

bool read_exact(std::istream& in, void* data, std::size_t size, const std::filesystem::path& path, bool allow_eof_start)
{
    if (size == 0)
        return true;
    in.read(static_cast<char*>(data), static_cast<std::streamsize>(size));
    if (in.gcount() == 0 && in.eof() && allow_eof_start)
        return false;
    if (!in || static_cast<std::size_t>(in.gcount()) != size)
    {
        error_context ctx;
        ctx.operation = "sort.spill.read";
        ctx.path = path.string();
        throw db_error(error_code::io_error, "failed reading sort spill file", std::move(ctx));
    }
    return true;
}

void serialize_value(std::ostream& out, const value& v, const std::filesystem::path& path)
{
    const auto tag = static_cast<std::uint8_t>(v.index());
    write_exact(out, &tag, 1, path);
    switch (tag)
    {
        case 0:
            break;
        case 1:
        {
            const std::int32_t x = std::get<std::int32_t>(v);
            write_exact(out, &x, sizeof(x), path);
            break;
        }
        case 2:
        {
            const double x = std::get<double>(v);
            write_exact(out, &x, sizeof(x), path);
            break;
        }
        case 3:
        {
            const std::string& s = std::get<std::string>(v);
            const auto len = static_cast<std::uint32_t>(s.size());
            write_exact(out, &len, sizeof(len), path);
            write_exact(out, s.data(), len, path);
            break;
        }
        case 4:
        {
            const std::int32_t x = std::get<date_value>(v).encoded;
            write_exact(out, &x, sizeof(x), path);
            break;
        }
        default:
            throw db_error(error_code::internal_error, "invalid value tag during spill");
    }
}

bool deserialize_value(std::istream& in, value& out_val, const std::filesystem::path& path, bool allow_eof_start)
{
    std::uint8_t tag = 0;
    if (!read_exact(in, &tag, 1, path, allow_eof_start))
        return false;
    switch (tag)
    {
        case 0:
            out_val = std::monostate{};
            return true;
        case 1:
        {
            std::int32_t x = 0;
            read_exact(in, &x, sizeof(x), path, false);
            out_val = x;
            return true;
        }
        case 2:
        {
            double x = 0.0;
            read_exact(in, &x, sizeof(x), path, false);
            out_val = x;
            return true;
        }
        case 3:
        {
            std::uint32_t len = 0;
            read_exact(in, &len, sizeof(len), path, false);
            std::string s(len, '\0');
            if (len > 0)
                read_exact(in, s.data(), len, path, false);
            out_val = std::move(s);
            return true;
        }
        case 4:
        {
            std::int32_t x = 0;
            read_exact(in, &x, sizeof(x), path, false);
            out_val = date_value{x};
            return true;
        }
        default:
            throw db_error(error_code::invalid_format, "corrupt value tag in sort spill file");
    }
}

std::filesystem::path make_temp_run_path(const std::filesystem::path& dir)
{
    static std::atomic<std::uint64_t> counter{0};
    std::filesystem::path base = dir.empty() ? std::filesystem::temp_directory_path() : dir;
    std::filesystem::create_directories(base);
    const std::uint64_t seq = ++counter;
    return base / ("idbs_sort_run_" + std::to_string(seq) + ".tmp");
}

// ---------- Shared execution environment ----------

struct exec_env
{
    const physical_plan& plan;
    database_manager& catalog;
    std::size_t memory_limit_bytes;
    std::filesystem::path temp_directory;
};

using exec_env_ptr = std::shared_ptr<const exec_env>;

std::unique_ptr<executor> build_query_executor(
    const exec_env_ptr& env,
    query_id qid,
    std::vector<value> parameters);

// ---------- Zero-allocation row binding table (replaces per-row unordered_map) ----------

struct row_bindings
{
    std::array<std::pair<std::size_t, const row*>, 4> inline_entries{};
    std::size_t count = 0;
    std::vector<std::pair<std::size_t, const row*>> overflow;

    void set(std::size_t rel_id, const row* r)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            if (inline_entries[i].first == rel_id)
            {
                inline_entries[i].second = r;
                return;
            }
        }
        if (count < inline_entries.size())
        {
            inline_entries[count++] = {rel_id, r};
            return;
        }
        for (auto& kv : overflow)
        {
            if (kv.first == rel_id)
            {
                kv.second = r;
                return;
            }
        }
        overflow.emplace_back(rel_id, r);
    }

    const row* find(std::size_t rel_id) const noexcept
    {
        for (std::size_t i = 0; i < count; ++i)
            if (inline_entries[i].first == rel_id)
                return inline_entries[i].second;
        for (const auto& kv : overflow)
            if (kv.first == rel_id)
                return kv.second;
        return nullptr;
    }

    void clear() noexcept
    {
        count = 0;
        overflow.clear();
    }
};

// Runtime Bloom Filter descriptor pushed from Hash Join Build side to Probe Scan/Filter.
struct runtime_bloom_pushdown
{
    const blocked_bloom_filter* filter = nullptr;
    std::vector<std::size_t> probe_ordinals;
};

std::uint64_t hash_join_key_row(const row& r, const std::vector<std::size_t>& ordinals, bool& has_null) noexcept
{
    std::uint64_t h = 0x9e3779b97f4a7c15ULL ^ static_cast<std::uint64_t>(ordinals.size());
    for (std::size_t ord : ordinals)
    {
        const value& v = r[ord];
        if (std::holds_alternative<std::monostate>(v))
        {
            has_null = true;
            return 0;
        }
        h = bloom_detail::hash_value(v, h);
    }
    has_null = false;
    return h;
}

bool hash_join_key_raw(const row_codec& codec, const std::byte* raw, std::size_t len,
                       const std::vector<std::size_t>& ordinals, std::uint64_t& hash_out)
{
    std::uint64_t h = 0x9e3779b97f4a7c15ULL ^ static_cast<std::uint64_t>(ordinals.size());
    for (std::size_t ord : ordinals)
    {
        const value v = codec.decode_column_raw(raw, len, ord);
        if (std::holds_alternative<std::monostate>(v))
            return false;
        h = bloom_detail::hash_value(v, h);
    }
    hash_out = h;
    return true;
}

// ---------- Demand-driven expression & subquery evaluator ----------

class graph_evaluator
{
private:
    struct in_cache_entry
    {
        bool is_empty = true;
        bool has_null = false;
        bool is_exact = true;
        std::unordered_set<value, canonical_value_hash, canonical_value_equal> values;
        blocked_bloom_filter bloom;
    };

    exec_env_ptr env_;
    const query_graph& graph_;
    std::vector<value> parameters_;
    std::unordered_map<std::size_t, value> scalar_cache_;
    std::unordered_map<std::size_t, in_cache_entry> in_cache_;

public:
    graph_evaluator(exec_env_ptr env, query_id qid, std::vector<value> parameters)
        : env_(std::move(env)),
          graph_(env_->plan.graph.queries[qid.value]),
          parameters_(std::move(parameters))
    {
    }

    void clear_caches() noexcept
    {
        scalar_cache_.clear();
        in_cache_.clear();
    }

    value eval_scalar(node_id id, const row_bindings& bindings)
    {
        const graph_node& node = graph_.at(id);
        switch (node.kind())
        {
            case node_kind::literal:
                return node.get<literal_node>().item;
            case node_kind::column:
            {
                const auto& col = node.get<column_node>();
                const row* r = bindings.find(col.input.value);
                if (!r)
                    throw db_error(error_code::internal_error, "missing row binding for column_node");
                if (col.ordinal >= r->size())
                    throw db_error(error_code::internal_error, "column_node ordinal out of range");
                return (*r)[col.ordinal];
            }
            case node_kind::parameter:
            {
                const auto& param = node.get<parameter_node>();
                if (param.ordinal >= parameters_.size())
                    throw db_error(error_code::internal_error, "parameter_node ordinal out of range");
                return parameters_[param.ordinal];
            }
            case node_kind::scalar_subquery:
            {
                const auto& sq = node.get<scalar_subquery_node>();
                const bool uncorrelated = sq.call.arguments.empty();
                if (uncorrelated)
                {
                    auto cached = scalar_cache_.find(id.value);
                    if (cached != scalar_cache_.end())
                        return cached->second;
                }

                std::vector<value> args;
                args.reserve(sq.call.arguments.size());
                for (node_id arg_id : sq.call.arguments)
                    args.push_back(eval_scalar(arg_id, bindings));

                std::unique_ptr<executor> sub = build_query_executor(env_, sq.call.query, std::move(args));
                const data_type expected_type = node.output->get<scalar_output>().type;
                sub->open();
                std::optional<row> first = sub->next();
                value result = std::monostate{};
                if (first)
                {
                    if (first->size() != 1)
                    {
                        sub->close();
                        throw db_error(error_code::internal_error, "scalar subquery returned non-scalar row");
                    }
                    result = std::move((*first)[0]);
                    check_value_matches_type(result, expected_type);
                    if (sub->next())
                    {
                        sub->close();
                        throw db_error(error_code::invalid_argument, "scalar subquery returned more than one row");
                    }
                }
                sub->close();

                if (uncorrelated)
                    scalar_cache_.emplace(id.value, result);
                return result;
            }
            default:
                throw db_error(error_code::internal_error, "node is not a scalar expression");
        }
    }

    truth_value eval_truth(node_id id, const row_bindings& bindings)
    {
        const graph_node& node = graph_.at(id);
        switch (node.kind())
        {
            case node_kind::truth_literal:
                return node.get<truth_literal_node>().item;
            case node_kind::comparison:
            {
                const auto& cmp = node.get<comparison_node>();
                const value lhs = eval_scalar(cmp.left, bindings);
                const value rhs = eval_scalar(cmp.right, bindings);
                return compare_sql_values(lhs, rhs, cmp.operation);
            }
            case node_kind::null_check:
            {
                const auto& nc = node.get<null_check_node>();
                const bool is_null = std::holds_alternative<std::monostate>(eval_scalar(nc.input, bindings));
                return (is_null != nc.negated) ? truth_value::true_value : truth_value::false_value;
            }
            case node_kind::like:
            {
                const auto& lk = node.get<like_node>();
                const value val = eval_scalar(lk.input, bindings);
                if (std::holds_alternative<std::monostate>(val))
                    return truth_value::unknown;
                const auto* text = std::get_if<std::string>(&val);
                if (!text)
                    throw db_error(error_code::type_mismatch, "LIKE requires VARCHAR input");
                return sql_like_match(*text, lk.pattern) ? truth_value::true_value : truth_value::false_value;
            }
            case node_kind::in_values:
            {
                const auto& iv = node.get<in_values_node>();
                const value lhs = eval_scalar(iv.input, bindings);
                truth_value res = truth_value::false_value;
                for (const value& candidate : iv.values)
                {
                    const truth_value m = compare_sql_values(lhs, candidate, comparison_operator::equal);
                    if (m == truth_value::true_value)
                        return truth_value::true_value;
                    if (m == truth_value::unknown)
                        res = truth_value::unknown;
                }
                return res;
            }
            case node_kind::in_subquery:
            {
                const auto& in_sq = node.get<in_subquery_node>();
                const value lhs = eval_scalar(in_sq.input, bindings);
                const data_type expected_type = graph_.at(in_sq.input).output->get<scalar_output>().type;
                const bool uncorrelated = in_sq.call.arguments.empty();

                if (uncorrelated)
                {
                    auto cached = in_cache_.find(id.value);
                    if (cached == in_cache_.end())
                    {
                        in_cache_entry entry;
                        const std::size_t budget = std::max<std::size_t>(env_->memory_limit_bytes / 2, 64 * 1024);
                        std::size_t used = 0;

                        std::unique_ptr<executor> sub = build_query_executor(env_, in_sq.call.query, {});
                        sub->open();
                        while (std::optional<row> r = sub->next())
                        {
                            if (r->size() != 1)
                            {
                                sub->close();
                                throw db_error(error_code::internal_error, "IN subquery returned non-scalar row");
                            }
                            const value& v = (*r)[0];
                            check_value_matches_type(v, expected_type);
                            entry.is_empty = false;
                            if (std::holds_alternative<std::monostate>(v))
                            {
                                entry.has_null = true;
                            }
                            else if (entry.is_exact)
                            {
                                if (entry.values.find(v) == entry.values.end())
                                {
                                    used += estimate_value_bytes(v) + 32;
                                    if (used > budget)
                                    {
                                        // Overflow exact set -> switch to fixed-size Blocked Bloom Filter
                                        // so non-matching probes still reject in O(1) without re-running subquery.
                                        entry.is_exact = false;
                                        entry.bloom.reset(
                                            std::max<std::size_t>(65536, entry.values.size() * 4),
                                            std::min<std::size_t>(budget, 2 * 1024 * 1024), 12);
                                        for (const value& existing : entry.values)
                                            entry.bloom.insert_value(existing);
                                        entry.values.clear();
                                        entry.bloom.insert_value(v);
                                    }
                                    else
                                    {
                                        entry.values.insert(v);
                                    }
                                }
                            }
                            else
                            {
                                entry.bloom.insert_value(v);
                            }
                        }
                        sub->close();
                        cached = in_cache_.emplace(id.value, std::move(entry)).first;
                    }

                    if (cached != in_cache_.end())
                    {
                        const in_cache_entry& entry = cached->second;
                        if (entry.is_empty)
                            return truth_value::false_value;
                        if (std::holds_alternative<std::monostate>(lhs))
                            return truth_value::unknown;
                        if (entry.is_exact)
                        {
                            if (entry.values.find(lhs) != entry.values.end())
                                return truth_value::true_value;
                            return entry.has_null ? truth_value::unknown : truth_value::false_value;
                        }
                        // Bloom overflow mode: negative lookup is 100% exact without re-scanning subquery.
                        if (!entry.bloom.might_contain_value(lhs))
                            return entry.has_null ? truth_value::unknown : truth_value::false_value;
                    }
                }

                // Streaming fallback (correlated or too large to cache).
                std::vector<value> args;
                args.reserve(in_sq.call.arguments.size());
                for (node_id arg_id : in_sq.call.arguments)
                    args.push_back(eval_scalar(arg_id, bindings));

                std::unique_ptr<executor> sub = build_query_executor(env_, in_sq.call.query, std::move(args));
                sub->open();
                truth_value res = truth_value::false_value;
                while (std::optional<row> r = sub->next())
                {
                    if (r->size() != 1)
                    {
                        sub->close();
                        throw db_error(error_code::internal_error, "IN subquery returned non-scalar row");
                    }
                    check_value_matches_type((*r)[0], expected_type);
                    const truth_value m = compare_sql_values(lhs, (*r)[0], comparison_operator::equal);
                    if (m == truth_value::true_value)
                    {
                        sub->close();
                        return truth_value::true_value;
                    }
                    if (m == truth_value::unknown)
                        res = truth_value::unknown;
                }
                sub->close();
                return res;
            }
            case node_kind::logical_and:
            {
                const auto& conj = node.get<and_node>();
                truth_value res = truth_value::true_value;
                for (node_id term : conj.terms)
                {
                    const truth_value t = eval_truth(term, bindings);
                    if (t == truth_value::false_value)
                        return truth_value::false_value;
                    if (t == truth_value::unknown)
                        res = truth_value::unknown;
                }
                return res;
            }
            default:
                throw db_error(error_code::internal_error, "node is not a predicate expression");
        }
    }
};

// ---------- Index range evaluation ----------

std::optional<index_range> evaluate_index_access_with_eval(
    const index_access& access,
    const std::function<value(node_id)>& eval_operand)
{
    const std::size_t key_width = access.index.columns.size();
    if (key_width == 0)
        throw db_error(error_code::internal_error, "empty index access columns");

    struct pos_bounds
    {
        std::optional<value> eq;
        std::optional<index_bound> lower;
        std::optional<index_bound> upper;
    };
    std::vector<pos_bounds> bounds(key_width);

    for (const index_condition& cond : access.conditions)
    {
        if (cond.key_position >= key_width)
            throw db_error(error_code::internal_error, "index condition key_position out of range");
        value operand = eval_operand(cond.operand);
        if (std::holds_alternative<std::monostate>(operand))
            return std::nullopt; // Comparison with NULL is unknown -> no matching rows.

        pos_bounds& pb = bounds[cond.key_position];
        auto tighten_lower = [&](const value& v, bool inc)
        {
            if (!pb.lower)
            {
                pb.lower = index_bound{v, inc};
                return;
            }
            const int cmp = compare_non_null_values(v, pb.lower->key);
            if (cmp > 0 || (cmp == 0 && !inc && pb.lower->inclusive))
                pb.lower = index_bound{v, inc};
        };
        auto tighten_upper = [&](const value& v, bool inc)
        {
            if (!pb.upper)
            {
                pb.upper = index_bound{v, inc};
                return;
            }
            const int cmp = compare_non_null_values(v, pb.upper->key);
            if (cmp < 0 || (cmp == 0 && !inc && pb.upper->inclusive))
                pb.upper = index_bound{v, inc};
        };

        switch (cond.operation)
        {
            case comparison_operator::equal:
                if (pb.eq && compare_non_null_values(*pb.eq, operand) != 0)
                    return std::nullopt;
                pb.eq = operand;
                tighten_lower(operand, true);
                tighten_upper(operand, true);
                break;
            case comparison_operator::greater:
                tighten_lower(operand, false);
                break;
            case comparison_operator::greater_equal:
                tighten_lower(operand, true);
                break;
            case comparison_operator::less:
                tighten_upper(operand, false);
                break;
            case comparison_operator::less_equal:
                tighten_upper(operand, true);
                break;
            case comparison_operator::not_equal:
                break;
        }
    }

    for (pos_bounds& pb : bounds)
    {
        if (pb.lower && pb.upper)
        {
            const int cmp = compare_non_null_values(pb.lower->key, pb.upper->key);
            if (cmp > 0)
                return std::nullopt;
            if (cmp == 0)
            {
                if (!pb.lower->inclusive || !pb.upper->inclusive)
                    return std::nullopt;
                pb.eq = pb.lower->key;
            }
            else if (!pb.lower->inclusive && !pb.upper->inclusive)
            {
                if (const auto* lo = std::get_if<std::int32_t>(&pb.lower->key))
                {
                    const auto hi = std::get<std::int32_t>(pb.upper->key);
                    if (static_cast<std::int64_t>(*lo) + 1 == static_cast<std::int64_t>(hi))
                        return std::nullopt;
                }
            }
        }
    }

    index_range result;
    for (std::size_t p = 0; p < key_width; ++p)
    {
        if (bounds[p].eq)
        {
            result.equality_prefix.push_back(*bounds[p].eq);
        }
        else
        {
            result.lower = bounds[p].lower;
            result.upper = bounds[p].upper;
            break;
        }
    }
    return result;
}

// ---------- Relation executors ----------

class graph_index_scan_executor final : public executor
{
private:
    exec_env_ptr env_;
    const scan_node& scan_;
    index_access access_;
    result_schema columns_;
    graph_evaluator eval_;
    std::optional<table_lease> lease_;
    std::optional<index_cursor> cursor_;
    bool empty_ = false;

    void do_open() override
    {
        empty_ = false;
        const row_bindings no_bindings;
        std::optional<index_range> range = evaluate_index_access_with_eval(
            access_, [&](node_id op_id) { return eval_.eval_scalar(op_id, no_bindings); });
        if (!range)
        {
            empty_ = true;
            return;
        }
        lease_.emplace(env_->catalog.open_table(scan_.table.schema.id));
        cursor_.emplace(lease_->index(access_.index.id).scan(*range));
    }

    std::optional<row> do_next() override
    {
        if (empty_ || !cursor_)
            return std::nullopt;
        std::optional<index_item> item = cursor_->next();
        if (!item)
            return std::nullopt;
        return lease_->codec().decode(lease_->records().get(item->id));
    }

    void do_close() noexcept override
    {
        eval_.clear_caches();
        cursor_.reset();
        lease_.reset();
    }

public:
    graph_index_scan_executor(exec_env_ptr env, query_id qid, const scan_node& scan,
                              index_access access, std::vector<value> parameters)
        : env_(std::move(env)),
          scan_(scan),
          access_(std::move(access)),
          columns_(scan.output->get<rows_output>().columns),
          eval_(env_, qid, std::move(parameters))
    {
    }

    ~graph_index_scan_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

// Fused sequential Scan + optional Filter + optional Runtime Blocked Bloom Filter pushdown.
// Decodes ONLY predicate / bloom columns lazily per row, avoiding full-row & VARCHAR decoding
// on rejected rows while still validating raw row headers and preserving SQL error ordering.
class graph_fused_scan_filter_executor final : public executor
{
private:
    struct term_plan
    {
        node_id id;
        std::vector<std::size_t> col_ordinals;
        bool has_subquery = false;
    };

    exec_env_ptr env_;
    const scan_node& scan_;
    node_id scan_id_;
    std::optional<node_id> condition_id_;
    result_schema columns_;
    graph_evaluator eval_;
    const runtime_bloom_pushdown* bloom_pushdown_ = nullptr;

    std::vector<term_plan> terms_;
    std::vector<bool> later_has_subquery_;

    std::optional<table_lease> lease_;
    std::optional<record_scan> scan_cursor_;
    row scratch_row_;
    std::vector<std::uint64_t> col_gen_;
    std::uint64_t row_gen_ = 0;
    row_bindings bindings_;

    static void collect_term_info(const query_graph& graph, node_id expr, node_id target_rel,
                                  std::vector<std::size_t>& ords, bool& has_sq)
    {
        const graph_node& n = graph.at(expr);
        switch (n.kind())
        {
            case node_kind::column:
            {
                const auto& c = n.get<column_node>();
                if (c.input.value == target_rel.value &&
                    std::find(ords.begin(), ords.end(), c.ordinal) == ords.end())
                    ords.push_back(c.ordinal);
                break;
            }
            case node_kind::comparison:
            {
                const auto& cmp = n.get<comparison_node>();
                collect_term_info(graph, cmp.left, target_rel, ords, has_sq);
                collect_term_info(graph, cmp.right, target_rel, ords, has_sq);
                break;
            }
            case node_kind::null_check:
                collect_term_info(graph, n.get<null_check_node>().input, target_rel, ords, has_sq);
                break;
            case node_kind::like:
                collect_term_info(graph, n.get<like_node>().input, target_rel, ords, has_sq);
                break;
            case node_kind::in_values:
                collect_term_info(graph, n.get<in_values_node>().input, target_rel, ords, has_sq);
                break;
            case node_kind::logical_and:
                for (node_id t : n.get<and_node>().terms)
                    collect_term_info(graph, t, target_rel, ords, has_sq);
                break;
            case node_kind::scalar_subquery:
                has_sq = true;
                for (node_id arg : n.get<scalar_subquery_node>().call.arguments)
                    collect_term_info(graph, arg, target_rel, ords, has_sq);
                break;
            case node_kind::in_subquery:
                has_sq = true;
                collect_term_info(graph, n.get<in_subquery_node>().input, target_rel, ords, has_sq);
                for (node_id arg : n.get<in_subquery_node>().call.arguments)
                    collect_term_info(graph, arg, target_rel, ords, has_sq);
                break;
            default:
                break;
        }
    }

    static void flatten_conjuncts(const query_graph& graph, node_id cond, std::vector<node_id>& out)
    {
        if (const auto* conj = graph.at(cond).get_if<and_node>())
        {
            for (node_id t : conj->terms)
                flatten_conjuncts(graph, t, out);
        }
        else
        {
            out.push_back(cond);
        }
    }

    void do_open() override
    {
        lease_.emplace(env_->catalog.open_table(scan_.table.schema.id));
        scan_cursor_.emplace(lease_->records().scan());
        const std::size_t ncols = lease_->codec().columns().size();
        scratch_row_.resize(ncols);
        col_gen_.assign(ncols, 0);
        row_gen_ = 0;
    }

    std::optional<row> do_next() override
    {
        const row_codec& codec = lease_->codec();
        const std::size_t rec_size = codec.record_size();
        const std::size_t ncols = codec.columns().size();
        rid id_val;
        const std::byte* raw = nullptr;

        while (scan_cursor_->next_raw(id_val, raw))
        {
            codec.validate_raw_header(raw, rec_size);

            if (bloom_pushdown_ && bloom_pushdown_->filter)
            {
                std::uint64_t bh = 0;
                if (!hash_join_key_raw(codec, raw, rec_size, bloom_pushdown_->probe_ordinals, bh))
                    continue;
                if (!bloom_pushdown_->filter->might_contain_hash(bh))
                    continue;
            }

            if (!condition_id_.has_value())
                return codec.decode_raw(raw, rec_size);

            ++row_gen_;
            if (row_gen_ == 0)
            {
                std::fill(col_gen_.begin(), col_gen_.end(), 0);
                row_gen_ = 1;
            }

            bindings_.clear();
            bindings_.set(scan_id_.value, &scratch_row_);

            truth_value overall = truth_value::true_value;
            for (std::size_t i = 0; i < terms_.size(); ++i)
            {
                const term_plan& tp = terms_[i];
                for (std::size_t ord : tp.col_ordinals)
                {
                    if (col_gen_[ord] != row_gen_)
                    {
                        scratch_row_[ord] = codec.decode_column_raw(raw, rec_size, ord);
                        col_gen_[ord] = row_gen_;
                    }
                }
                const truth_value tv = eval_.eval_truth(tp.id, bindings_);
                if (tv == truth_value::false_value)
                {
                    overall = truth_value::false_value;
                    break;
                }
                if (tv == truth_value::unknown)
                {
                    overall = truth_value::unknown;
                    if (!later_has_subquery_[i])
                        break;
                }
            }
            bindings_.clear();

            if (overall != truth_value::true_value)
                continue;

            row out(ncols);
            for (std::size_t c = 0; c < ncols; ++c)
            {
                if (col_gen_[c] == row_gen_)
                    out[c] = std::move(scratch_row_[c]);
                else
                    out[c] = codec.decode_column_raw(raw, rec_size, c);
            }
            return out;
        }
        return std::nullopt;
    }

    void do_close() noexcept override
    {
        bindings_.clear();
        eval_.clear_caches();
        scan_cursor_.reset();
        lease_.reset();
    }

public:
    graph_fused_scan_filter_executor(exec_env_ptr env, query_id qid,
                                     const scan_node& scan, node_id scan_id,
                                     std::optional<node_id> condition_id,
                                     result_schema columns,
                                     std::vector<value> parameters,
                                     const runtime_bloom_pushdown* bloom_pushdown = nullptr)
        : env_(std::move(env)),
          scan_(scan),
          scan_id_(scan_id),
          condition_id_(condition_id),
          columns_(std::move(columns)),
          eval_(env_, qid, std::move(parameters)),
          bloom_pushdown_(bloom_pushdown)
    {
        if (condition_id_.has_value())
        {
            const query_graph& graph = env_->plan.graph.queries[qid.value];
            std::vector<node_id> flat;
            flatten_conjuncts(graph, *condition_id_, flat);
            terms_.reserve(flat.size());
            for (node_id tid : flat)
            {
                term_plan tp;
                tp.id = tid;
                collect_term_info(graph, tid, scan_id_, tp.col_ordinals, tp.has_subquery);
                terms_.push_back(std::move(tp));
            }
            later_has_subquery_.assign(terms_.size(), false);
            bool seen_sq = false;
            for (std::size_t i = terms_.size(); i-- > 0;)
            {
                later_has_subquery_[i] = seen_sq;
                seen_sq = seen_sq || terms_[i].has_subquery;
            }
        }
    }

    ~graph_fused_scan_filter_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

class graph_filter_executor final : public executor
{
private:
    std::unique_ptr<executor> child_;
    node_id input_id_;
    node_id condition_id_;
    result_schema columns_;
    graph_evaluator eval_;
    row_bindings bindings_;

    void do_open() override
    {
        child_->open();
    }

    std::optional<row> do_next() override
    {
        while (std::optional<row> r = child_->next())
        {
            bindings_.set(input_id_.value, &*r);
            const truth_value verdict = eval_.eval_truth(condition_id_, bindings_);
            bindings_.clear();
            if (verdict == truth_value::true_value)
                return r;
        }
        return std::nullopt;
    }

    void do_close() noexcept override
    {
        bindings_.clear();
        eval_.clear_caches();
        if (child_)
            child_->close();
    }

public:
    graph_filter_executor(exec_env_ptr env, query_id qid, std::unique_ptr<executor> child,
                          node_id input_id, node_id condition_id, result_schema columns,
                          std::vector<value> parameters)
        : child_(std::move(child)),
          input_id_(input_id),
          condition_id_(condition_id),
          columns_(std::move(columns)),
          eval_(std::move(env), qid, std::move(parameters))
    {
    }

    ~graph_filter_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

class graph_project_executor final : public executor
{
private:
    std::unique_ptr<executor> child_;
    node_id input_id_;
    std::vector<node_id> exprs_;
    result_schema columns_;
    graph_evaluator eval_;
    row_bindings bindings_;

    void do_open() override
    {
        child_->open();
    }

    std::optional<row> do_next() override
    {
        std::optional<row> input = child_->next();
        if (!input)
            return std::nullopt;
        bindings_.set(input_id_.value, &*input);
        row out;
        out.reserve(exprs_.size());
        for (node_id expr : exprs_)
            out.push_back(eval_.eval_scalar(expr, bindings_));
        bindings_.clear();
        return out;
    }

    void do_close() noexcept override
    {
        bindings_.clear();
        eval_.clear_caches();
        if (child_)
            child_->close();
    }

public:
    graph_project_executor(exec_env_ptr env, query_id qid, std::unique_ptr<executor> child,
                           node_id input_id, std::vector<node_id> exprs, result_schema columns,
                           std::vector<value> parameters)
        : child_(std::move(child)),
          input_id_(input_id),
          exprs_(std::move(exprs)),
          columns_(std::move(columns)),
          eval_(std::move(env), qid, std::move(parameters))
    {
    }

    ~graph_project_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

class graph_nlj_executor final : public executor
{
private:
    std::unique_ptr<executor> left_;
    std::function<std::unique_ptr<executor>()> make_right_;
    result_schema columns_;
    std::optional<row> current_left_;
    std::unique_ptr<executor> right_;

    void do_open() override
    {
        left_->open();
    }

    std::optional<row> do_next() override
    {
        while (true)
        {
            if (right_)
            {
                if (std::optional<row> r = right_->next())
                {
                    row combined;
                    combined.reserve(current_left_->size() + r->size());
                    combined.insert(combined.end(), current_left_->begin(), current_left_->end());
                    combined.insert(combined.end(), std::make_move_iterator(r->begin()),
                                    std::make_move_iterator(r->end()));
                    return combined;
                }
                right_->close();
                right_.reset();
            }

            current_left_ = left_->next();
            if (!current_left_)
                return std::nullopt;
            right_ = make_right_();
            right_->open();
        }
    }

    void do_close() noexcept override
    {
        if (right_)
        {
            right_->close();
            right_.reset();
        }
        current_left_.reset();
        if (left_)
            left_->close();
    }

public:
    graph_nlj_executor(std::unique_ptr<executor> left,
                       std::function<std::unique_ptr<executor>()> make_right,
                       result_schema columns)
        : left_(std::move(left)),
          make_right_(std::move(make_right)),
          columns_(std::move(columns))
    {
    }

    ~graph_nlj_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

class graph_bnlj_executor final : public executor
{
private:
    std::unique_ptr<executor> left_;
    std::function<std::unique_ptr<executor>()> make_right_;
    result_schema columns_;
    std::size_t block_budget_bytes_;

    std::vector<row> block_;
    bool left_exhausted_ = false;
    std::unique_ptr<executor> right_;
    std::optional<row> current_right_;
    std::size_t block_idx_ = 0;

    bool load_next_block()
    {
        block_.clear();
        if (left_exhausted_)
            return false;
        std::size_t used = 0;
        while (true)
        {
            std::optional<row> r = left_->next();
            if (!r)
            {
                left_exhausted_ = true;
                break;
            }
            used += estimate_row_bytes(*r);
            block_.push_back(std::move(*r));
            if (used >= block_budget_bytes_)
                break;
        }
        return !block_.empty();
    }

    void do_open() override
    {
        left_->open();
    }

    std::optional<row> do_next() override
    {
        while (true)
        {
            if (current_right_)
            {
                if (block_idx_ < block_.size())
                {
                    const row& l = block_[block_idx_++];
                    row combined;
                    combined.reserve(l.size() + current_right_->size());
                    combined.insert(combined.end(), l.begin(), l.end());
                    combined.insert(combined.end(), current_right_->begin(), current_right_->end());
                    return combined;
                }
                current_right_.reset();
                block_idx_ = 0;
            }

            if (right_)
            {
                current_right_ = right_->next();
                if (current_right_)
                {
                    block_idx_ = 0;
                    continue;
                }
                right_->close();
                right_.reset();
            }

            if (!load_next_block())
                return std::nullopt;
            right_ = make_right_();
            right_->open();
        }
    }

    void do_close() noexcept override
    {
        if (right_)
        {
            right_->close();
            right_.reset();
        }
        current_right_.reset();
        block_.clear();
        if (left_)
            left_->close();
    }

public:
    graph_bnlj_executor(std::unique_ptr<executor> left,
                        std::function<std::unique_ptr<executor>()> make_right,
                        result_schema columns,
                        std::size_t block_budget_bytes)
        : left_(std::move(left)),
          make_right_(std::move(make_right)),
          columns_(std::move(columns)),
          block_budget_bytes_(std::max<std::size_t>(block_budget_bytes, 4096))
    {
    }

    ~graph_bnlj_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

class graph_inlj_executor final : public executor
{
private:
    exec_env_ptr env_;
    std::unique_ptr<executor> left_;
    node_id left_id_;
    node_id inner_scan_id_;
    std::optional<node_id> inner_filter_cond_id_;
    const scan_node& inner_scan_;
    index_access inner_access_;
    result_schema columns_;
    graph_evaluator eval_;
    row_bindings bindings_;

    std::optional<table_lease> inner_lease_;
    std::optional<index_cursor> inner_cursor_;
    std::optional<row> current_left_;

    void do_open() override
    {
        left_->open();
        inner_lease_.emplace(env_->catalog.open_table(inner_scan_.table.schema.id));
    }

    std::optional<row> do_next() override
    {
        while (true)
        {
            while (inner_cursor_)
            {
                std::optional<index_item> item = inner_cursor_->next();
                if (!item)
                {
                    inner_cursor_.reset();
                    break;
                }
                row inner_row = inner_lease_->codec().decode(inner_lease_->records().get(item->id));
                if (inner_filter_cond_id_)
                {
                    bindings_.clear();
                    bindings_.set(inner_scan_id_.value, &inner_row);
                    const truth_value verdict = eval_.eval_truth(*inner_filter_cond_id_, bindings_);
                    bindings_.clear();
                    if (verdict != truth_value::true_value)
                        continue;
                }
                row combined;
                combined.reserve(current_left_->size() + inner_row.size());
                combined.insert(combined.end(), current_left_->begin(), current_left_->end());
                combined.insert(combined.end(), std::make_move_iterator(inner_row.begin()),
                                std::make_move_iterator(inner_row.end()));
                return combined;
            }

            current_left_ = left_->next();
            if (!current_left_)
                return std::nullopt;

            bindings_.clear();
            bindings_.set(left_id_.value, &*current_left_);
            std::optional<index_range> range = evaluate_index_access_with_eval(
                inner_access_, [&](node_id op_id) { return eval_.eval_scalar(op_id, bindings_); });
            bindings_.clear();
            if (range)
                inner_cursor_.emplace(inner_lease_->index(inner_access_.index.id).scan(*range));
        }
    }

    void do_close() noexcept override
    {
        bindings_.clear();
        eval_.clear_caches();
        inner_cursor_.reset();
        inner_lease_.reset();
        current_left_.reset();
        if (left_)
            left_->close();
    }

public:
    graph_inlj_executor(exec_env_ptr env, query_id qid,
                        std::unique_ptr<executor> left, node_id left_id,
                        node_id inner_scan_id, std::optional<node_id> inner_filter_cond_id,
                        const scan_node& inner_scan, index_access inner_access,
                        result_schema columns, std::vector<value> parameters)
        : env_(std::move(env)),
          left_(std::move(left)),
          left_id_(left_id),
          inner_scan_id_(inner_scan_id),
          inner_filter_cond_id_(inner_filter_cond_id),
          inner_scan_(inner_scan),
          inner_access_(std::move(inner_access)),
          columns_(std::move(columns)),
          eval_(env_, qid, std::move(parameters))
    {
    }

    ~graph_inlj_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

// Bounded-memory Chunked Hash Join with optional Cache-Line Blocked Bloom Filter pushdown.
class graph_hash_join_executor final : public executor
{
private:
    std::unique_ptr<executor> left_;
    std::function<std::unique_ptr<executor>(const runtime_bloom_pushdown*)> make_right_;
    std::vector<join_key_pair> hash_keys_;
    std::vector<std::size_t> left_ordinals_;
    std::vector<std::size_t> right_ordinals_;
    result_schema columns_;
    std::size_t build_budget_bytes_;
    bool enable_bloom_;

    std::vector<row> build_rows_;
    std::unordered_map<std::uint64_t, std::vector<std::size_t>> hash_buckets_;
    blocked_bloom_filter bloom_;
    runtime_bloom_pushdown pushdown_;
    bool left_exhausted_ = false;

    std::unique_ptr<executor> right_;
    std::optional<row> current_right_;
    const std::vector<std::size_t>* current_bucket_ = nullptr;
    std::size_t bucket_idx_ = 0;

    bool keys_equal(const row& l, const row& r) const noexcept
    {
        canonical_value_equal eq;
        for (const join_key_pair& kp : hash_keys_)
            if (!eq(l[kp.left_ordinal], r[kp.right_ordinal]))
                return false;
        return true;
    }

    bool load_next_build_chunk()
    {
        while (!left_exhausted_)
        {
            build_rows_.clear();
            hash_buckets_.clear();
            std::size_t used = 0;

            while (true)
            {
                std::optional<row> l = left_->next();
                if (!l)
                {
                    left_exhausted_ = true;
                    break;
                }
                bool has_null = false;
                const std::uint64_t h = hash_join_key_row(*l, left_ordinals_, has_null);
                if (has_null)
                    continue; // NULL join key can never match an inner equi-join.
                const std::size_t row_idx = build_rows_.size();
                used += estimate_row_bytes(*l) + 32;
                build_rows_.push_back(std::move(*l));
                hash_buckets_[h].push_back(row_idx);
                if (used >= build_budget_bytes_)
                    break;
            }

            if (!build_rows_.empty())
            {
                if (enable_bloom_)
                {
                    bloom_.reset(hash_buckets_.size(),
                                 std::min<std::size_t>(build_budget_bytes_ / 4, 1024 * 1024), 12);
                    for (const auto& kv : hash_buckets_)
                        bloom_.insert_hash(kv.first);
                    pushdown_.filter = &bloom_;
                    pushdown_.probe_ordinals = right_ordinals_;
                }
                return true;
            }
        }
        return false;
    }

    void do_open() override
    {
        left_->open();
    }

    std::optional<row> do_next() override
    {
        while (true)
        {
            while (current_bucket_ && bucket_idx_ < current_bucket_->size())
            {
                const row& l = build_rows_[(*current_bucket_)[bucket_idx_++]];
                if (!keys_equal(l, *current_right_))
                    continue;
                row combined;
                combined.reserve(l.size() + current_right_->size());
                combined.insert(combined.end(), l.begin(), l.end());
                combined.insert(combined.end(), current_right_->begin(), current_right_->end());
                return combined;
            }
            current_bucket_ = nullptr;
            current_right_.reset();
            bucket_idx_ = 0;

            if (right_)
            {
                while (std::optional<row> r = right_->next())
                {
                    bool has_null = false;
                    const std::uint64_t h = hash_join_key_row(*r, right_ordinals_, has_null);
                    if (has_null)
                        continue;
                    if (enable_bloom_ && !bloom_.might_contain_hash(h))
                        continue;
                    auto it = hash_buckets_.find(h);
                    if (it == hash_buckets_.end())
                        continue;
                    current_right_ = std::move(*r);
                    current_bucket_ = &it->second;
                    bucket_idx_ = 0;
                    break;
                }
                if (current_bucket_)
                    continue;
                right_->close();
                right_.reset();
            }

            if (!load_next_build_chunk())
                return std::nullopt;
            right_ = make_right_(enable_bloom_ ? &pushdown_ : nullptr);
            right_->open();
        }
    }

    void do_close() noexcept override
    {
        if (right_)
        {
            right_->close();
            right_.reset();
        }
        current_bucket_ = nullptr;
        current_right_.reset();
        bucket_idx_ = 0;
        hash_buckets_.clear();
        build_rows_.clear();
        if (left_)
            left_->close();
    }

public:
    graph_hash_join_executor(std::unique_ptr<executor> left,
                             std::function<std::unique_ptr<executor>(const runtime_bloom_pushdown*)> make_right,
                             std::vector<join_key_pair> hash_keys,
                             result_schema columns,
                             std::size_t build_budget_bytes,
                             bool enable_bloom)
        : left_(std::move(left)),
          make_right_(std::move(make_right)),
          hash_keys_(std::move(hash_keys)),
          columns_(std::move(columns)),
          build_budget_bytes_(std::max<std::size_t>(build_budget_bytes, 4096)),
          enable_bloom_(enable_bloom)
    {
        left_ordinals_.reserve(hash_keys_.size());
        right_ordinals_.reserve(hash_keys_.size());
        for (const join_key_pair& kp : hash_keys_)
        {
            left_ordinals_.push_back(kp.left_ordinal);
            right_ordinals_.push_back(kp.right_ordinal);
        }
    }

    ~graph_hash_join_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

class graph_aggregate_executor final : public executor
{
private:
    struct accum_state
    {
        aggregate_function fn = aggregate_function::count;
        data_type arg_type = data_type::INT;
        std::uint64_t count = 0;
        std::int64_t int_sum = 0;
        double float_sum = 0.0;
        std::optional<value> extremum;

        void add(const value& v, bool is_star)
        {
            if (is_star)
            {
                ++count;
                return;
            }
            if (std::holds_alternative<std::monostate>(v))
                return;
            ++count;
            switch (fn)
            {
                case aggregate_function::count:
                    break;
                case aggregate_function::sum:
                    if (arg_type == data_type::INT)
                        int_sum += std::get<std::int32_t>(v);
                    else
                        float_sum += std::get<double>(v);
                    break;
                case aggregate_function::average:
                    if (arg_type == data_type::INT)
                        float_sum += static_cast<double>(std::get<std::int32_t>(v));
                    else
                        float_sum += std::get<double>(v);
                    break;
                case aggregate_function::minimum:
                    if (!extremum || compare_non_null_values(v, *extremum) < 0)
                        extremum = v;
                    break;
                case aggregate_function::maximum:
                    if (!extremum || compare_non_null_values(v, *extremum) > 0)
                        extremum = v;
                    break;
            }
        }

        value finish() const
        {
            switch (fn)
            {
                case aggregate_function::count:
                    if (count > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()))
                        throw db_error(error_code::value_out_of_range, "COUNT result exceeds INT range");
                    return static_cast<std::int32_t>(count);
                case aggregate_function::sum:
                    if (count == 0)
                        return std::monostate{};
                    if (arg_type == data_type::INT)
                    {
                        if (int_sum < std::numeric_limits<std::int32_t>::min() ||
                            int_sum > std::numeric_limits<std::int32_t>::max())
                            throw db_error(error_code::value_out_of_range, "SUM result exceeds INT range");
                        return static_cast<std::int32_t>(int_sum);
                    }
                    if (!std::isfinite(float_sum))
                        throw db_error(error_code::value_out_of_range, "SUM result is not finite");
                    return float_sum;
                case aggregate_function::average:
                {
                    if (count == 0)
                        return std::monostate{};
                    double avg = float_sum / static_cast<double>(count);
                    if (!std::isfinite(avg))
                        throw db_error(error_code::value_out_of_range, "AVG result is not finite");
                    return avg;
                }
                case aggregate_function::minimum:
                case aggregate_function::maximum:
                    return extremum.value_or(value{std::monostate{}});
            }
            throw db_error(error_code::internal_error, "unknown aggregate function");
        }
    };

    struct group_bucket
    {
        value key;
        std::vector<accum_state> aggs;
        std::vector<value> deps;
        bool has_deps = false;
    };

    std::unique_ptr<executor> child_;
    const aggregate_node& node_;
    result_schema columns_;
    graph_evaluator eval_;
    std::vector<data_type> arg_types_;
    std::vector<row> results_;
    std::size_t pos_ = 0;

    std::vector<accum_state> make_accumulators() const
    {
        std::vector<accum_state> states;
        states.reserve(node_.aggregates.size());
        for (std::size_t i = 0; i < node_.aggregates.size(); ++i)
        {
            accum_state s;
            s.fn = node_.aggregates[i].function;
            s.arg_type = arg_types_[i];
            states.push_back(std::move(s));
        }
        return states;
    }

    void do_open() override
    {
        results_.clear();
        pos_ = 0;
        child_->open();

        row_bindings bindings;
        if (!node_.group_key.has_value())
        {
            group_bucket bucket;
            bucket.aggs = make_accumulators();
            bucket.deps.assign(node_.dependent_columns.size(), std::monostate{});
            while (std::optional<row> r = child_->next())
            {
                bindings.set(node_.input.value, &*r);
                for (std::size_t i = 0; i < node_.aggregates.size(); ++i)
                {
                    if (node_.aggregates[i].argument)
                        bucket.aggs[i].add(eval_.eval_scalar(*node_.aggregates[i].argument, bindings), false);
                    else
                        bucket.aggs[i].add(std::monostate{}, true);
                }
                if (!bucket.has_deps && !node_.dependent_columns.empty())
                {
                    for (std::size_t d = 0; d < node_.dependent_columns.size(); ++d)
                        bucket.deps[d] = eval_.eval_scalar(node_.dependent_columns[d], bindings);
                    bucket.has_deps = true;
                }
                bindings.clear();
            }
            child_->close();

            row out;
            out.reserve(bucket.aggs.size() + bucket.deps.size());
            for (const auto& a : bucket.aggs)
                out.push_back(a.finish());
            for (auto& d : bucket.deps)
                out.push_back(std::move(d));
            results_.push_back(std::move(out));
            return;
        }

        // Grouped aggregation.
        std::unordered_map<value, std::size_t, canonical_value_hash, canonical_value_equal> group_map;
        std::vector<group_bucket> buckets;
        while (std::optional<row> r = child_->next())
        {
            bindings.set(node_.input.value, &*r);
            value key = eval_.eval_scalar(*node_.group_key, bindings);
            auto it = group_map.find(key);
            if (it == group_map.end())
            {
                std::size_t idx = buckets.size();
                group_bucket b;
                b.key = key;
                b.aggs = make_accumulators();
                b.deps.reserve(node_.dependent_columns.size());
                for (node_id dep_id : node_.dependent_columns)
                    b.deps.push_back(eval_.eval_scalar(dep_id, bindings));
                b.has_deps = true;
                buckets.push_back(std::move(b));
                it = group_map.emplace(std::move(key), idx).first;
            }
            group_bucket& b = buckets[it->second];
            for (std::size_t i = 0; i < node_.aggregates.size(); ++i)
            {
                if (node_.aggregates[i].argument)
                    b.aggs[i].add(eval_.eval_scalar(*node_.aggregates[i].argument, bindings), false);
                else
                    b.aggs[i].add(std::monostate{}, true);
            }
            bindings.clear();
        }
        child_->close();

        results_.reserve(buckets.size());
        for (group_bucket& b : buckets)
        {
            row out;
            out.reserve(1 + b.aggs.size() + b.deps.size());
            out.push_back(std::move(b.key));
            for (const auto& a : b.aggs)
                out.push_back(a.finish());
            for (auto& d : b.deps)
                out.push_back(std::move(d));
            results_.push_back(std::move(out));
        }
    }

    std::optional<row> do_next() override
    {
        if (pos_ >= results_.size())
            return std::nullopt;
        return std::move(results_[pos_++]);
    }

    void do_close() noexcept override
    {
        eval_.clear_caches();
        results_.clear();
        pos_ = 0;
        if (child_)
            child_->close();
    }

public:
    graph_aggregate_executor(exec_env_ptr env, query_id qid, std::unique_ptr<executor> child,
                             const aggregate_node& node, std::vector<value> parameters)
        : child_(std::move(child)),
          node_(node),
          columns_(node.output->get<rows_output>().columns),
          eval_(env, qid, std::move(parameters))
    {
        arg_types_.reserve(node_.aggregates.size());
        const query_graph& g = env->plan.graph.queries[qid.value];
        for (const auto& term : node_.aggregates)
        {
            if (term.argument)
                arg_types_.push_back(g.at(*term.argument).output->get<scalar_output>().type);
            else
                arg_types_.push_back(data_type::INT);
        }
    }

    ~graph_aggregate_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

class graph_sort_executor final : public executor
{
private:
    struct sort_item
    {
        value key;
        row data;
        std::uint64_t seq = 0;
    };

    struct run_reader
    {
        std::filesystem::path path;
        std::ifstream stream;
        std::optional<sort_item> head;

        bool advance(std::size_t col_count)
        {
            sort_item item;
            if (!deserialize_value(stream, item.key, path, true))
            {
                head.reset();
                return false;
            }
            read_exact(stream, &item.seq, sizeof(item.seq), path, false);
            item.data.resize(col_count);
            for (std::size_t c = 0; c < col_count; ++c)
                deserialize_value(stream, item.data[c], path, false);
            head = std::move(item);
            return true;
        }
    };

    exec_env_ptr env_;
    std::unique_ptr<executor> child_;
    const sort_node& node_;
    result_schema columns_;
    graph_evaluator eval_;

    std::vector<sort_item> mem_items_;
    std::size_t mem_pos_ = 0;
    std::vector<std::unique_ptr<run_reader>> runs_;
    bool spilled_ = false;

    void cleanup_runs() noexcept
    {
        for (auto& r : runs_)
        {
            if (r)
            {
                r->stream.close();
                std::error_code ec;
                std::filesystem::remove(r->path, ec);
            }
        }
        runs_.clear();
        spilled_ = false;
    }

    void flush_run()
    {
        std::sort(mem_items_.begin(), mem_items_.end(), [&](const sort_item& a, const sort_item& b)
        {
            if (sort_key_less(a.key, b.key, node_.direction))
                return true;
            if (sort_key_less(b.key, a.key, node_.direction))
                return false;
            return a.seq < b.seq;
        });

        std::filesystem::path run_path = make_temp_run_path(env_->temp_directory);
        {
            std::ofstream out(run_path, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                error_context ctx;
                ctx.operation = "sort.spill.open";
                ctx.path = run_path.string();
                throw db_error(error_code::io_error, "failed creating sort spill file", std::move(ctx));
            }
            for (const sort_item& item : mem_items_)
            {
                serialize_value(out, item.key, run_path);
                write_exact(out, &item.seq, sizeof(item.seq), run_path);
                for (const value& v : item.data)
                    serialize_value(out, v, run_path);
            }
            out.flush();
            if (!out)
            {
                error_context ctx;
                ctx.operation = "sort.spill.flush";
                ctx.path = run_path.string();
                throw db_error(error_code::io_error, "failed flushing sort spill file", std::move(ctx));
            }
        }

        auto reader = std::make_unique<run_reader>();
        reader->path = std::move(run_path);
        runs_.push_back(std::move(reader));
        mem_items_.clear();
        spilled_ = true;
    }

    void do_open() override
    {
        cleanup_runs();
        mem_items_.clear();
        mem_pos_ = 0;

        child_->open();
        row_bindings bindings;
        std::size_t used_bytes = 0;
        const std::size_t budget = std::max<std::size_t>(env_->memory_limit_bytes, 64 * 1024);
        std::uint64_t seq = 0;

        while (std::optional<row> r = child_->next())
        {
            bindings.set(node_.input.value, &*r);
            value key = eval_.eval_scalar(node_.key, bindings);
            bindings.clear();

            used_bytes += estimate_row_bytes(*r) + estimate_value_bytes(key) + sizeof(sort_item);
            mem_items_.push_back({std::move(key), std::move(*r), seq++});
            if (used_bytes >= budget)
            {
                flush_run();
                used_bytes = 0;
            }
        }
        child_->close();

        if (!spilled_)
        {
            std::sort(mem_items_.begin(), mem_items_.end(), [&](const sort_item& a, const sort_item& b)
            {
                if (sort_key_less(a.key, b.key, node_.direction))
                    return true;
                if (sort_key_less(b.key, a.key, node_.direction))
                    return false;
                return a.seq < b.seq;
            });
            return;
        }

        if (!mem_items_.empty())
            flush_run();

        for (auto& reader : runs_)
        {
            reader->stream.open(reader->path, std::ios::binary);
            if (!reader->stream)
            {
                error_context ctx;
                ctx.operation = "sort.spill.open_read";
                ctx.path = reader->path.string();
                throw db_error(error_code::io_error, "failed opening sort spill file", std::move(ctx));
            }
            reader->advance(columns_.size());
        }
    }

    std::optional<row> do_next() override
    {
        if (!spilled_)
        {
            if (mem_pos_ >= mem_items_.size())
                return std::nullopt;
            return std::move(mem_items_[mem_pos_++].data);
        }

        std::size_t best_idx = runs_.size();
        for (std::size_t i = 0; i < runs_.size(); ++i)
        {
            if (!runs_[i]->head.has_value())
                continue;
            if (best_idx == runs_.size())
            {
                best_idx = i;
            }
            else
            {
                const sort_item& cand = *runs_[i]->head;
                const sort_item& best = *runs_[best_idx]->head;
                if (sort_key_less(cand.key, best.key, node_.direction) ||
                    (!sort_key_less(best.key, cand.key, node_.direction) && cand.seq < best.seq))
                {
                    best_idx = i;
                }
            }
        }
        if (best_idx == runs_.size())
            return std::nullopt;

        row out = std::move(runs_[best_idx]->head->data);
        runs_[best_idx]->advance(columns_.size());
        return out;
    }

    void do_close() noexcept override
    {
        eval_.clear_caches();
        mem_items_.clear();
        mem_pos_ = 0;
        cleanup_runs();
        if (child_)
            child_->close();
    }

public:
    graph_sort_executor(exec_env_ptr env, query_id qid, std::unique_ptr<executor> child,
                        const sort_node& node, std::vector<value> parameters)
        : env_(std::move(env)),
          child_(std::move(child)),
          node_(node),
          columns_(node.output->get<rows_output>().columns),
          eval_(env_, qid, std::move(parameters))
    {
    }

    ~graph_sort_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

class graph_limit_executor final : public executor
{
private:
    std::unique_ptr<executor> child_;
    bound_limit bounds_;
    std::uint64_t skipped_ = 0;
    std::uint64_t emitted_ = 0;

    void do_open() override
    {
        skipped_ = 0;
        emitted_ = 0;
        child_->open();
    }

    std::optional<row> do_next() override
    {
        if (emitted_ >= bounds_.count)
            return std::nullopt;
        while (skipped_ < bounds_.offset)
        {
            if (!child_->next())
                return std::nullopt;
            ++skipped_;
        }
        std::optional<row> r = child_->next();
        if (r)
            ++emitted_;
        return r;
    }

    void do_close() noexcept override
    {
        if (child_)
            child_->close();
    }

public:
    graph_limit_executor(std::unique_ptr<executor> child, bound_limit bounds)
        : child_(std::move(child)), bounds_(bounds)
    {
    }

    ~graph_limit_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return child_->schema(); }
};

// ---------- Recursive graph-to-executor factory ----------

const scan_choice& find_scan_choice(const query_implementation& impl, node_id id)
{
    for (const auto& s : impl.scans)
        if (s.node.value == id.value)
            return s;
    throw db_error(error_code::internal_error, "missing physical scan choice");
}

const join_choice& find_join_choice(const query_implementation& impl, node_id id)
{
    for (const auto& j : impl.joins)
        if (j.node.value == id.value)
            return j;
    throw db_error(error_code::internal_error, "missing physical join choice");
}

std::unique_ptr<executor> build_relation_executor(
    const exec_env_ptr& env,
    query_id qid,
    node_id id,
    const std::vector<value>& parameters,
    const runtime_bloom_pushdown* bloom_pushdown = nullptr)
{
    const query_graph& graph = env->plan.graph.queries[qid.value];
    const query_implementation& impl = env->plan.queries[qid.value];
    const graph_node& node = graph.at(id);
    const result_schema& schema = node.output->get<rows_output>().columns;

    switch (node.kind())
    {
        case node_kind::scan:
        {
            const auto& scan = node.get<scan_node>();
            const scan_choice& choice = find_scan_choice(impl, id);
            if (const auto* idx = std::get_if<index_access>(&choice.access))
                return std::make_unique<graph_index_scan_executor>(env, qid, scan, *idx, parameters);
            if (bloom_pushdown && bloom_pushdown->filter)
            {
                return std::make_unique<graph_fused_scan_filter_executor>(
                    env, qid, scan, id, std::nullopt, schema, parameters, bloom_pushdown);
            }
            return std::make_unique<seq_scan_executor>(env->catalog, scan.table);
        }
        case node_kind::filter:
        {
            const auto& flt = node.get<filter_node>();
            // Fuse Filter directly on top of a sequential Scan for lazy per-column raw decoding
            // and pre-decode Runtime Blocked Bloom Filter pushdown.
            if (const auto* scan = graph.at(flt.input).get_if<scan_node>())
            {
                const scan_choice& choice = find_scan_choice(impl, flt.input);
                if (std::holds_alternative<sequential_access>(choice.access))
                {
                    return std::make_unique<graph_fused_scan_filter_executor>(
                        env, qid, *scan, flt.input, flt.condition, schema, parameters, bloom_pushdown);
                }
            }
            auto child = build_relation_executor(env, qid, flt.input, parameters, bloom_pushdown);
            return std::make_unique<graph_filter_executor>(
                env, qid, std::move(child), flt.input, flt.condition, schema, parameters);
        }
        case node_kind::project:
        {
            const auto& proj = node.get<project_node>();
            auto child = build_relation_executor(env, qid, proj.input, parameters);
            return std::make_unique<graph_project_executor>(
                env, qid, std::move(child), proj.input, proj.columns, schema, parameters);
        }
        case node_kind::join:
        {
            const auto& join = node.get<join_node>();
            const join_choice& choice = find_join_choice(impl, id);
            auto left = build_relation_executor(env, qid, join.left, parameters);

            if (choice.algorithm == join_algorithm::index_nested_loop)
            {
                if (!choice.inner_access.has_value())
                    throw db_error(error_code::internal_error, "index nested-loop join missing inner_access");
                node_id inner_scan_id = join.right;
                std::optional<node_id> inner_filter_cond_id;
                if (const auto* inner_flt = graph.at(inner_scan_id).get_if<filter_node>())
                {
                    inner_filter_cond_id = inner_flt->condition;
                    inner_scan_id = inner_flt->input;
                }
                const auto& inner_scan = graph.at(inner_scan_id).get<scan_node>();
                return std::make_unique<graph_inlj_executor>(
                    env, qid, std::move(left), join.left,
                    inner_scan_id, inner_filter_cond_id,
                    inner_scan, *choice.inner_access, schema, parameters);
            }

            node_id right_id = join.right;
            if (choice.algorithm == join_algorithm::hash_join)
            {
                const std::size_t budget = std::min<std::size_t>(env->memory_limit_bytes / 2, 4 * 1024 * 1024);
                auto make_right_bloom = [env, qid, right_id, parameters](
                                            const runtime_bloom_pushdown* push) -> std::unique_ptr<executor>
                {
                    return build_relation_executor(env, qid, right_id, parameters, push);
                };
                return std::make_unique<graph_hash_join_executor>(
                    std::move(left), std::move(make_right_bloom),
                    choice.hash_keys, schema, budget, choice.enable_bloom_filter);
            }

            auto make_right = [env, qid, right_id, parameters]() -> std::unique_ptr<executor>
            {
                return build_relation_executor(env, qid, right_id, parameters);
            };
            if (choice.algorithm == join_algorithm::block_nested_loop)
            {
                const std::size_t budget = std::min<std::size_t>(env->memory_limit_bytes / 2, 2 * 1024 * 1024);
                return std::make_unique<graph_bnlj_executor>(
                    std::move(left), std::move(make_right), schema, budget);
            }
            return std::make_unique<graph_nlj_executor>(
                std::move(left), std::move(make_right), schema);
        }
        case node_kind::aggregate:
        {
            const auto& agg = node.get<aggregate_node>();
            auto child = build_relation_executor(env, qid, agg.input, parameters);
            return std::make_unique<graph_aggregate_executor>(env, qid, std::move(child), agg, parameters);
        }
        case node_kind::sort:
        {
            const auto& sort = node.get<sort_node>();
            auto child = build_relation_executor(env, qid, sort.input, parameters);
            return std::make_unique<graph_sort_executor>(env, qid, std::move(child), sort, parameters);
        }
        case node_kind::limit:
        {
            const auto& lim = node.get<limit_node>();
            auto child = build_relation_executor(env, qid, lim.input, parameters);
            return std::make_unique<graph_limit_executor>(std::move(child), lim.bounds);
        }
        default:
            throw db_error(error_code::internal_error, "node is not a relation operator");
    }
}

std::unique_ptr<executor> build_query_executor(
    const exec_env_ptr& env,
    query_id qid,
    std::vector<value> parameters)
{
    const query_graph& graph = env->plan.graph.queries[qid.value];
    if (parameters.size() != graph.parameters.size())
        throw db_error(error_code::internal_error, "subquery parameter count mismatch");
    return build_relation_executor(env, qid, graph.result, parameters);
}

} // namespace

std::optional<index_range> evaluate_index_access_range(
    const query_graph& graph,
    const index_access& access,
    const std::vector<value>& parameters,
    const std::unordered_map<std::size_t, const row*>& row_bindings)
{
    auto eval_simple = [&](node_id id) -> value
    {
        const graph_node& node = graph.at(id);
        switch (node.kind())
        {
            case node_kind::literal:
                return node.get<literal_node>().item;
            case node_kind::parameter:
            {
                const auto& p = node.get<parameter_node>();
                if (p.ordinal >= parameters.size())
                    throw db_error(error_code::internal_error, "parameter ordinal out of range");
                return parameters[p.ordinal];
            }
            case node_kind::column:
            {
                const auto& c = node.get<column_node>();
                auto it = row_bindings.find(c.input.value);
                if (it == row_bindings.end() || !it->second || c.ordinal >= it->second->size())
                    throw db_error(error_code::internal_error, "missing row binding in evaluate_index_access_range");
                return (*it->second)[c.ordinal];
            }
            default:
                throw db_error(error_code::internal_error, "unsupported operand in evaluate_index_access_range");
        }
    };
    return evaluate_index_access_with_eval(access, eval_simple);
}

std::unique_ptr<executor> make_graph_executor(
    const physical_plan& plan,
    database_manager& catalog,
    std::size_t operator_memory_bytes,
    std::filesystem::path temp_directory)
{
    if (plan.graph.root.value >= plan.graph.queries.size() ||
        plan.queries.size() != plan.graph.queries.size())
        throw db_error(error_code::internal_error, "invalid physical plan for execution");
    exec_env_ptr env = std::make_shared<exec_env>(
        exec_env{plan, catalog, operator_memory_bytes, std::move(temp_directory)});
    return build_query_executor(env, plan.graph.root, {});
}

rid_spool collect_targets_with_plan(
    table_lease& table,
    const bound_table& bound_tbl,
    bound_filter where,
    database_manager& catalog,
    const engine_options& options)
{
    bound_select synthetic;
    synthetic.tables.push_back(bound_tbl);
    synthetic.where = std::move(where);
    const column_schema& first_col = bound_tbl.schema.columns[0];
    bool first_nullable = first_col.declared_nullable;
    if (bound_tbl.schema.primary_key)
    {
        for (column_id cid : bound_tbl.schema.primary_key->columns)
            if (cid == first_col.id)
                first_nullable = false;
    }
    synthetic.projection.push_back(bound_column{bound_tbl.schema.id, 0, first_col.type, first_nullable, 0, 0});
    synthetic.columns.push_back({first_col.name, first_col.type, first_nullable});

    query_plan logical = planner{}.build(std::move(synthetic), options.planning);
    physical_plan physical = optimizer{}.optimize(std::move(logical), options.optimization, options.planning);

    const query_id root_qid = physical.graph.root;
    const query_graph& graph = physical.graph.queries[root_qid.value];
    const query_implementation& impl = physical.queries[root_qid.value];

    node_id scan_id;
    std::optional<node_id> filter_input_id;
    std::optional<node_id> filter_cond_id;
    for (std::size_t i = 0; i < graph.nodes.size(); ++i)
    {
        if (graph.nodes[i]->is<scan_node>())
            scan_id = node_id{i};
        else if (const auto* flt = graph.nodes[i]->get_if<filter_node>())
        {
            filter_input_id = flt->input;
            filter_cond_id = flt->condition;
        }
    }

    const scan_choice& choice = find_scan_choice(impl, scan_id);
    exec_env_ptr env = std::make_shared<exec_env>(
        exec_env{physical, catalog, options.result_buffer.memory_limit_bytes, {}});
    graph_evaluator eval(env, root_qid, {});
    row_bindings bindings;

    rid_spool targets(options.rid_buffer);
    if (const auto* idx_access = std::get_if<index_access>(&choice.access))
    {
        const row_bindings no_bindings;
        std::optional<index_range> range = evaluate_index_access_with_eval(
            *idx_access, [&](node_id op_id) { return eval.eval_scalar(op_id, no_bindings); });
        if (range)
        {
            index_cursor cursor = table.index(idx_access->index.id).scan(*range);
            while (std::optional<index_item> item = cursor.next())
            {
                if (filter_cond_id)
                {
                    row decoded = table.codec().decode(table.records().get(item->id));
                    bindings.set(filter_input_id->value, &decoded);
                    const truth_value verdict = eval.eval_truth(*filter_cond_id, bindings);
                    bindings.clear();
                    if (verdict != truth_value::true_value)
                        continue;
                }
                targets.append(item->id);
            }
            cursor.close();
        }
    }
    else
    {
        record_scan scan = table.records().scan();
        const row_codec& codec = table.codec();
        const std::size_t rec_size = codec.record_size();
        rid id_val;
        const std::byte* raw = nullptr;
        while (scan.next_raw(id_val, raw))
        {
            if (filter_cond_id)
            {
                row decoded = codec.decode_raw(raw, rec_size);
                bindings.set(filter_input_id->value, &decoded);
                const truth_value verdict = eval.eval_truth(*filter_cond_id, bindings);
                bindings.clear();
                if (verdict != truth_value::true_value)
                    continue;
            }
            targets.append(id_val);
        }
    }

    eval.clear_caches();
    targets.seal_sorted_unique();
    return targets;
}

} // namespace db
