#include <db/index/index.h>
#include <db/storage/buffer_pool.h>
#include <db/storage/file_manager.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <unistd.h>

using namespace db;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

#define CHECK(condition)                                                     \
    do                                                                       \
    {                                                                        \
        if(!(condition))                                                     \
        {                                                                    \
            std::cerr << __FILE__ << ":" << __LINE__                         \
                      << ": CHECK failed: " #condition << '\n';              \
            ++failures;                                                      \
        }                                                                    \
    } while(false)

template<class F>
void expect_error(error_code expected, F&& fn)
{
    try
    {
        fn();
        std::cerr << "Expected error_code=" << error_code_name(expected)
                  << " but succeeded\n";
        ++failures;
    }
    catch(const db_error& error)
    {
        if(error.code() != expected)
        {
            std::cerr << "Expected error_code=" << error_code_name(expected)
                      << " got " << error_code_name(error.code())
                      << " (" << error.what() << ")\n";
            ++failures;
        }
    }
}

struct temp_dir
{
    fs::path path;
    temp_dir()
    {
        path = fs::temp_directory_path() / ("idbs_index_" + std::to_string(getpid()));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~temp_dir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

row_codec int_codec()
{
    return row_codec({column_spec{data_type::INT, 0, false}});
}

row_codec composite_int_varchar_codec()
{
    return row_codec({
        column_spec{data_type::INT, 0, false},
        column_spec{data_type::VARCHAR, 16, false}
    });
}

row_codec float_int_codec()
{
    return row_codec({
        column_spec{data_type::FLOAT, 0, false},
        column_spec{data_type::INT, 0, false}
    });
}

rid make_rid(page_id pid, slot_id sid)
{
    rid id;
    id.pid = pid;
    id.sid = sid;
    return id;
}

using int_entry = std::tuple<std::int32_t, page_id, slot_id>;

std::vector<int_entry> scan_all_int(const bplus_tree& tree, index_range range = {})
{
    std::vector<int_entry> out;
    index_cursor cur = tree.scan(std::move(range));
    while(std::optional<index_item> item = cur.next())
    {
        CHECK(item->key.size() == 1);
        out.emplace_back(std::get<std::int32_t>(item->key[0]), item->id.pid, item->id.sid);
    }
    CHECK(!cur.active());
    CHECK(!cur.next().has_value());
    return out;
}

void verify_against_oracle(const bplus_tree& tree, const std::set<int_entry>& oracle)
{
    tree.check_tree();
    CHECK(tree.entry_count() == oracle.size());
    const std::vector<int_entry> actual = scan_all_int(tree);
    CHECK(actual.size() == oracle.size());
    std::size_t idx = 0;
    for(const int_entry& expected : oracle)
    {
        if(idx >= actual.size())
            break;
        CHECK(actual[idx] == expected);
        ++idx;
    }
}

void test_capacity_and_initialize(temp_dir& tmp)
{
    expect_error(error_code::invalid_argument, [] { (void)bplus_tree::natural_capacity(0); });
    expect_error(error_code::value_out_of_range, [] { (void)bplus_tree::natural_capacity(3000); });

    const row_codec codec = int_codec();
    CHECK(codec.record_size() == 5); // 1 null-bitmap byte + 4 INT bytes
    const std::uint32_t expected_cap =
        static_cast<std::uint32_t>((page_size - index_node_header_bytes) /
                                   (codec.record_size() + index_entry_overhead_bytes));
    CHECK(bplus_tree::natural_capacity(codec.record_size()) == expected_cap);

    file_manager fm;
    buffer_pool_manager bpm(fm, 8);
    const fs::path p = tmp.path / "init.idx";

    expect_error(error_code::invalid_argument, [&] {
        bplus_tree::initialize(fm, bpm, "", codec);
    });
    expect_error(error_code::invalid_argument, [&] {
        bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{3});
    });
    expect_error(error_code::invalid_argument, [&] {
        bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{expected_cap + 1});
    });
    CHECK(!fs::exists(p));

    bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});
    CHECK(fs::exists(p));

    // Re-initializing an existing path fails without destroying it.
    expect_error(error_code::object_exists, [&] {
        bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});
    });

    // Opening with a mismatched key_size codec fails cleanly.
    expect_error(error_code::invalid_format, [&] {
        bplus_tree bad(fm, bpm, p, composite_int_varchar_codec());
    });

    bplus_tree tree(fm, bpm, p, codec);
    CHECK(tree.is_open());
    CHECK(tree.key_size() == codec.record_size());
    CHECK(tree.node_capacity() == 4);
    CHECK(tree.entry_count() == 0);
    tree.check_tree();

    CHECK(!tree.contains({std::int32_t{42}}));
    CHECK(!tree.contains({std::int32_t{42}}, make_rid(2, 0)));
    CHECK(tree.find({std::int32_t{42}}).empty());

    index_cursor empty_cur = tree.scan();
    CHECK(!empty_cur.active());
    CHECK(!empty_cur.next().has_value());
    CHECK(!empty_cur.next().has_value());

    tree.close();
    CHECK(!tree.is_open());
    // close() is idempotent.
    tree.close();
    expect_error(error_code::invalid_argument, [&] { (void)tree.entry_count(); });
}

void test_validation_and_cursor_locking(temp_dir& tmp)
{
    file_manager fm;
    buffer_pool_manager bpm(fm, 6);
    const fs::path p = tmp.path / "validate.idx";
    const row_codec codec = int_codec();
    bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});

    bplus_tree tree(fm, bpm, p, codec);

    // Invalid key / RID arguments leave tree unchanged.
    expect_error(error_code::invalid_argument, [&] { tree.insert({std::monostate{}}, make_rid(2, 0)); });
    expect_error(error_code::invalid_argument, [&] { tree.insert({}, make_rid(2, 0)); });
    expect_error(error_code::invalid_argument, [&] { tree.insert({std::int32_t{1}, std::int32_t{2}}, make_rid(2, 0)); });
    expect_error(error_code::type_mismatch, [&] { tree.insert({std::string("hi")}, make_rid(2, 0)); });
    expect_error(error_code::invalid_rid, [&] { tree.insert({std::int32_t{1}}, make_rid(0, 0)); });
    expect_error(error_code::invalid_rid, [&] { tree.insert({std::int32_t{1}}, make_rid(1, 0)); });
    expect_error(error_code::invalid_rid, [&] { tree.insert({std::int32_t{1}}, make_rid(invalid_page_id, 0)); });
    expect_error(error_code::invalid_rid, [&] { tree.insert({std::int32_t{1}}, make_rid(2, invalid_slot_id)); });
    CHECK(tree.entry_count() == 0);

    // Insert duplicate user keys with distinct RIDs; reject exact duplicate.
    tree.insert({std::int32_t{10}}, make_rid(2, 5));
    tree.insert({std::int32_t{10}}, make_rid(2, 1));
    tree.insert({std::int32_t{10}}, make_rid(3, 0));
    expect_error(error_code::internal_error, [&] {
        tree.insert({std::int32_t{10}}, make_rid(2, 5));
    });
    CHECK(tree.entry_count() == 3);
    CHECK(tree.contains({std::int32_t{10}}));
    CHECK(tree.contains({std::int32_t{10}}, make_rid(2, 1)));
    CHECK(!tree.contains({std::int32_t{10}}, make_rid(2, 2)));

    const std::vector<rid> rids = tree.find({std::int32_t{10}});
    CHECK(rids.size() == 3);
    CHECK(rids[0] == make_rid(2, 1));
    CHECK(rids[1] == make_rid(2, 5));
    CHECK(rids[2] == make_rid(3, 0));

    // Missing erase returns false without mutating.
    CHECK(!tree.erase({std::int32_t{10}}, make_rid(2, 99)));
    CHECK(!tree.erase({std::int32_t{99}}, make_rid(2, 1)));
    CHECK(tree.entry_count() == 3);

    // Active cursor blocks mutations and close.
    {
        index_cursor cur = tree.scan();
        CHECK(cur.active());
        expect_error(error_code::resource_busy, [&] { tree.insert({std::int32_t{20}}, make_rid(2, 0)); });
        expect_error(error_code::resource_busy, [&] { (void)tree.erase({std::int32_t{10}}, make_rid(2, 1)); });
        expect_error(error_code::resource_busy, [&] { tree.close(); });

        // Move construction preserves active registration.
        index_cursor moved(std::move(cur));
        CHECK(!cur.active());
        CHECK(moved.active());
        expect_error(error_code::invalid_argument, [&] { (void)cur.next(); });
        expect_error(error_code::resource_busy, [&] { tree.insert({std::int32_t{20}}, make_rid(2, 0)); });

        std::optional<index_item> first = moved.next();
        CHECK(first.has_value() && first->id == make_rid(2, 1));
        moved.close();
        CHECK(!moved.active());
        expect_error(error_code::invalid_argument, [&] { (void)moved.next(); });
    }

    // Mutations work again after cursor closes.
    tree.insert({std::int32_t{20}}, make_rid(2, 0));
    CHECK(tree.entry_count() == 4);
    tree.check_tree();
    tree.close();
}

void test_small_capacity_oracle(temp_dir& tmp, std::uint32_t capacity)
{
    file_manager fm;
    // Small 4-frame buffer pool forces frequent evictions and writebacks.
    buffer_pool_manager bpm(fm, 4);
    const fs::path p = tmp.path / ("oracle_cap_" + std::to_string(capacity) + ".idx");
    const row_codec codec = int_codec();
    bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{capacity});

    bplus_tree tree(fm, bpm, p, codec);
    std::set<int_entry> oracle;

    // Phase A: Ascending inserts with duplicates (multi-level splits).
    for(std::int32_t k = 0; k < 60; ++k)
    {
        const rid id = make_rid(static_cast<page_id>(2 + (k / 10)), static_cast<slot_id>(k % 10));
        tree.insert({k / 2}, id);
        oracle.emplace(k / 2, id.pid, id.sid);
        if(k % 5 == 0)
            verify_against_oracle(tree, oracle);
    }
    verify_against_oracle(tree, oracle);

    // Phase B: Descending inserts.
    for(std::int32_t k = 120; k >= 70; --k)
    {
        const rid id = make_rid(10, static_cast<slot_id>(k));
        tree.insert({k}, id);
        oracle.emplace(k, id.pid, id.sid);
    }
    verify_against_oracle(tree, oracle);

    // Phase C: Deterministic random interleaved inserts & erases.
    std::mt19937 rng(capacity * 1337u + 42u);
    std::uniform_int_distribution<std::int32_t> key_dist(-20, 140);
    std::uniform_int_distribution<slot_id> slot_dist(0, 7);
    std::uniform_int_distribution<int> op_dist(0, 99);

    for(int step = 0; step < 300; ++step)
    {
        const int op = op_dist(rng);
        if(op < 55 || oracle.empty())
        {
            const std::int32_t k = key_dist(rng);
            const rid id = make_rid(static_cast<page_id>(2 + (step % 15)), slot_dist(rng));
            const int_entry entry{k, id.pid, id.sid};
            if(oracle.count(entry) != 0)
            {
                expect_error(error_code::internal_error, [&] { tree.insert({k}, id); });
            }
            else
            {
                tree.insert({k}, id);
                oracle.insert(entry);
            }
        }
        else
        {
            std::uniform_int_distribution<std::size_t> pick(0, oracle.size() - 1);
            auto it = oracle.begin();
            std::advance(it, static_cast<std::ptrdiff_t>(pick(rng)));
            const auto [k, pid, sid] = *it;
            CHECK(tree.erase({k}, make_rid(pid, sid)));
            CHECK(!tree.erase({k}, make_rid(pid, sid)));
            oracle.erase(it);
        }

        if(step % 10 == 0)
            verify_against_oracle(tree, oracle);
    }
    verify_against_oracle(tree, oracle);

    // Phase D: Erase every remaining entry down to empty root leaf (triggers borrow, merge, root shrink).
    std::vector<int_entry> remaining(oracle.begin(), oracle.end());
    std::shuffle(remaining.begin(), remaining.end(), rng);
    for(const int_entry& e : remaining)
    {
        const auto [k, pid, sid] = e;
        CHECK(tree.erase({k}, make_rid(pid, sid)));
        oracle.erase(e);
        tree.check_tree();
        CHECK(tree.entry_count() == oracle.size());
    }
    CHECK(tree.entry_count() == 0);
    CHECK(scan_all_int(tree).empty());

    // Record file size before re-inserting to verify free-page reuse.
    tree.close();
    const std::uintmax_t size_after_drain = fs::file_size(p);

    bplus_tree reopened(fm, bpm, p, codec);
    reopened.check_tree();
    for(std::int32_t k = 0; k < 40; ++k)
    {
        const rid id = make_rid(2, static_cast<slot_id>(k));
        reopened.insert({k}, id);
        oracle.emplace(k, id.pid, id.sid);
    }
    verify_against_oracle(reopened, oracle);
    reopened.close();
    // Free pages from the drained tree should have been reused without growing the file.
    CHECK(fs::file_size(p) == size_after_drain);
}

void test_int_extremes_and_ranges(temp_dir& tmp)
{
    file_manager fm;
    buffer_pool_manager bpm(fm, 6);
    const fs::path p = tmp.path / "extremes.idx";
    const row_codec codec = int_codec();
    bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});

    bplus_tree tree(fm, bpm, p, codec);
    const std::int32_t imin = std::numeric_limits<std::int32_t>::min();
    const std::int32_t imax = std::numeric_limits<std::int32_t>::max();
    const std::vector<std::int32_t> keys = {imin, imin + 1, -1, 0, 1, 3, 5, 7, imax - 1, imax};
    for(std::int32_t k : keys)
    {
        tree.insert({k}, make_rid(2, 0));
        tree.insert({k}, make_rid(2, 1));
    }
    tree.check_tree();

    // (3, 7] -> 5, 7 (two RIDs each)
    {
        index_range r;
        r.lower = index_bound{std::int32_t{3}, false};
        r.upper = index_bound{std::int32_t{7}, true};
        const auto res = scan_all_int(tree, r);
        CHECK(res.size() == 4);
        CHECK(std::get<0>(res[0]) == 5 && std::get<2>(res[0]) == 0);
        CHECK(std::get<0>(res[1]) == 5 && std::get<2>(res[1]) == 1);
        CHECK(std::get<0>(res[2]) == 7 && std::get<2>(res[2]) == 0);
        CHECK(std::get<0>(res[3]) == 7 && std::get<2>(res[3]) == 1);
    }

    // (INT_MAX, +inf) -> empty without overflow
    {
        index_range r;
        r.lower = index_bound{imax, false};
        CHECK(scan_all_int(tree, r).empty());
    }

    // (-inf, INT_MIN) -> empty without overflow
    {
        index_range r;
        r.upper = index_bound{imin, false};
        CHECK(scan_all_int(tree, r).empty());
    }

    // [INT_MIN, INT_MIN] -> 2 entries
    {
        index_range r;
        r.lower = index_bound{imin, true};
        r.upper = index_bound{imin, true};
        const auto res = scan_all_int(tree, r);
        CHECK(res.size() == 2);
        CHECK(std::get<0>(res[0]) == imin);
    }

    // Contradictory ranges -> empty
    {
        index_range r1;
        r1.lower = index_bound{std::int32_t{7}, true};
        r1.upper = index_bound{std::int32_t{3}, true};
        CHECK(scan_all_int(tree, r1).empty());

        index_range r2;
        r2.lower = index_bound{std::int32_t{5}, false};
        r2.upper = index_bound{std::int32_t{5}, true};
        CHECK(scan_all_int(tree, r2).empty());
    }

    tree.close();
}

void test_composite_and_float_keys(temp_dir& tmp)
{
    file_manager fm;
    buffer_pool_manager bpm(fm, 6);

    // Composite (INT, VARCHAR(16))
    {
        const fs::path p = tmp.path / "comp.idx";
        const row_codec codec = composite_int_varchar_codec();
        bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});
        bplus_tree tree(fm, bpm, p, codec);

        // Validate bad range errors even on empty tree.
        expect_error(error_code::invalid_argument, [&] {
            index_range bad;
            bad.equality_prefix = {std::int32_t{1}, std::string("a"), std::int32_t{2}};
            (void)tree.scan(bad);
        });
        expect_error(error_code::invalid_argument, [&] {
            index_range bad;
            bad.equality_prefix = {std::int32_t{1}, std::string("a")};
            bad.lower = index_bound{std::int32_t{0}, true};
            (void)tree.scan(bad);
        });
        expect_error(error_code::type_mismatch, [&] {
            index_range bad;
            bad.equality_prefix = {std::int32_t{1}};
            bad.lower = index_bound{std::int32_t{9}, true};
            (void)tree.scan(bad);
        });

        const std::vector<std::pair<std::int32_t, std::string>> rows = {
            {1, ""}, {1, "alpha"}, {1, "beta"}, {1, "gamma"},
            {2, "alpha"}, {2, "delta"}, {2, "omega"},
            {3, "aaa"}, {3, "zzz"}
        };
        for(std::size_t i = 0; i < rows.size(); ++i)
        {
            tree.insert({rows[i].first, rows[i].second},
                        make_rid(2, static_cast<slot_id>(i)));
        }
        tree.check_tree();

        // Prefix {1} with ("alpha", "gamma"] -> "beta", "gamma"
        index_range r;
        r.equality_prefix = {std::int32_t{1}};
        r.lower = index_bound{std::string("alpha"), false};
        r.upper = index_bound{std::string("gamma"), true};
        index_cursor cur = tree.scan(r);
        std::vector<std::string> got;
        while(std::optional<index_item> item = cur.next())
        {
            CHECK(std::get<std::int32_t>(item->key[0]) == 1);
            got.push_back(std::get<std::string>(item->key[1]));
        }
        CHECK(got.size() == 2 && got[0] == "beta" && got[1] == "gamma");
        tree.close();
    }

    // Float + Int (-0.0 == +0.0, NaN/Inf rejected)
    {
        const fs::path p = tmp.path / "float.idx";
        const row_codec codec = float_int_codec();
        bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});
        bplus_tree tree(fm, bpm, p, codec);

        expect_error(error_code::value_out_of_range, [&] {
            tree.insert({std::numeric_limits<double>::quiet_NaN(), std::int32_t{1}}, make_rid(2, 0));
        });
        expect_error(error_code::value_out_of_range, [&] {
            tree.insert({std::numeric_limits<double>::infinity(), std::int32_t{1}}, make_rid(2, 0));
        });

        tree.insert({-0.0, std::int32_t{1}}, make_rid(2, 0));
        // +0.0 equals -0.0 with same second key and same RID -> duplicate physical entry.
        expect_error(error_code::internal_error, [&] {
            tree.insert({+0.0, std::int32_t{1}}, make_rid(2, 0));
        });
        CHECK(tree.contains({+0.0, std::int32_t{1}}, make_rid(2, 0)));
        tree.check_tree();
        tree.close();
    }
}

void test_reopen_persistence(temp_dir& tmp)
{
    const fs::path p = tmp.path / "reopen.idx";
    const row_codec codec = int_codec();
    std::set<int_entry> oracle;

    {
        file_manager fm;
        buffer_pool_manager bpm(fm, 5);
        bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});
        bplus_tree tree(fm, bpm, p, codec);
        for(std::int32_t k = 0; k < 50; ++k)
        {
            const rid id = make_rid(2, static_cast<slot_id>(k));
            tree.insert({k * 3 - 50}, id);
            oracle.emplace(k * 3 - 50, id.pid, id.sid);
        }
        for(std::int32_t k = 0; k < 20; ++k)
        {
            const rid id = make_rid(2, static_cast<slot_id>(k * 2));
            const std::int32_t key = (k * 2) * 3 - 50;
            CHECK(tree.erase({key}, id));
            oracle.erase(int_entry{key, id.pid, id.sid});
        }
        verify_against_oracle(tree, oracle);
        tree.close();
    }

    // Reopen in completely fresh file_manager and buffer_pool_manager.
    {
        file_manager fm;
        buffer_pool_manager bpm(fm, 4);
        bplus_tree tree(fm, bpm, p, codec);
        verify_against_oracle(tree, oracle);
        tree.insert({999}, make_rid(5, 7));
        oracle.emplace(999, 5, 7);
        verify_against_oracle(tree, oracle);
        tree.close();
    }
}

void test_corruption_detection(temp_dir& tmp)
{
    const row_codec codec = int_codec();

    // Case 1: Bad metadata entry_count detected by check_tree().
    {
        const fs::path p = tmp.path / "corrupt_count.idx";
        {
            file_manager fm;
            buffer_pool_manager bpm(fm, 6);
            bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});
            bplus_tree tree(fm, bpm, p, codec);
            for(std::int32_t k = 1; k <= 12; ++k)
                tree.insert({k}, make_rid(2, static_cast<slot_id>(k)));
            tree.close();
        }
        {
            file_manager fm;
            buffer_pool_manager bpm(fm, 6);
            const file_id fid = fm.open_file(p.string());
            {
                page_guard g = bpm.fetch_page(fid, index_meta_page, access_type::write);
                write_u64(g.get()->data() + 40, 999);
            }
            bpm.close_file(fid);
        }
        {
            file_manager fm;
            buffer_pool_manager bpm(fm, 6);
            bplus_tree tree(fm, bpm, p, codec);
            expect_error(error_code::invalid_format, [&] { tree.check_tree(); });
            tree.close();
        }
    }

    // Case 2: Corrupt next leaf encountered mid-scan marks cursor failed & releases lock.
    {
        const fs::path p = tmp.path / "corrupt_leaf.idx";
        page_id second_leaf = invalid_page_id;
        {
            file_manager fm;
            buffer_pool_manager bpm(fm, 6);
            bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});
            bplus_tree tree(fm, bpm, p, codec);
            for(std::int32_t k = 1; k <= 10; ++k)
                tree.insert({k}, make_rid(2, static_cast<slot_id>(k)));
            tree.close();
        }
        {
            file_manager fm;
            buffer_pool_manager bpm(fm, 6);
            const file_id fid = fm.open_file(p.string());
            page_id first_leaf = invalid_page_id;
            {
                page_guard mg = bpm.fetch_page(fid, index_meta_page, access_type::read);
                first_leaf = read_u64(mg.view()->data() + 24);
            }
            {
                page_guard fg = bpm.fetch_page(fid, first_leaf, access_type::read);
                second_leaf = read_u64(fg.view()->data() + 32);
            }
            CHECK(second_leaf != invalid_page_id);
            // Corrupt trailing reserved zero byte in second_leaf.
            {
                page_guard sg = bpm.fetch_page(fid, second_leaf, access_type::write);
                (*sg.get())[page_size - 1] = std::byte{0xFF};
            }
            bpm.close_file(fid);
        }
        {
            file_manager fm;
            buffer_pool_manager bpm(fm, 6);
            bplus_tree tree(fm, bpm, p, codec);
            index_cursor cur = tree.scan();
            CHECK(cur.active());
            bool saw_corrupt = false;
            try
            {
                while(cur.next().has_value())
                {
                }
            }
            catch(const db_error& error)
            {
                CHECK(error.code() == error_code::invalid_format);
                saw_corrupt = true;
            }
            CHECK(saw_corrupt);
            CHECK(!cur.active());
            // Subsequent next() on a failed cursor must keep throwing, never return nullopt.
            expect_error(error_code::invalid_argument, [&] { (void)cur.next(); });
            // Cursor registration was released on failure, so close() succeeds cleanly.
            tree.close();
        }
    }

    // Case 3: Bad magic on page 1 fails constructor and releases file handle.
    {
        const fs::path p = tmp.path / "corrupt_magic.idx";
        {
            file_manager fm;
            buffer_pool_manager bpm(fm, 4);
            bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{4});
            const file_id fid = fm.open_file(p.string());
            {
                page_guard g = bpm.fetch_page(fid, index_meta_page, access_type::write);
                write_u32(g.get()->data(), 0xDEADBEEF);
            }
            bpm.close_file(fid);
        }
        {
            file_manager fm;
            buffer_pool_manager bpm(fm, 4);
            expect_error(error_code::invalid_format, [&] {
                bplus_tree bad(fm, bpm, p, codec);
            });
            // File handle must have been closed on constructor failure, so fm can remove it.
            fm.remove_file(p.string());
        }
    }
}

void test_bulk_load_and_raw_scan(temp_dir& tmp)
{
    const row_codec codec = int_codec();
    const std::uint32_t capacities[] = {4, 5, 7};
    const std::size_t counts[] = {0, 1, 4, 5, 6, 17, 65, 257};

    for(std::uint32_t cap : capacities)
    {
        for(std::size_t n : counts)
        {
            const fs::path p = tmp.path / ("bulk_" + std::to_string(cap) + "_" + std::to_string(n) + ".idx");
            file_manager fm;
            buffer_pool_manager bpm(fm, 6);
            bplus_tree::initialize(fm, bpm, p, codec, bplus_tree_options{cap});
            bplus_tree tree(fm, bpm, p, codec);

            std::size_t pos = 0;
            tree.bulk_load_empty([&](std::byte* key_out, rid& rid_out) -> bool
            {
                if(pos >= n)
                    return false;
                const record_bytes enc = codec.encode({static_cast<std::int32_t>(pos * 2)});
                std::memcpy(key_out, enc.data(), enc.size());
                rid_out = make_rid(static_cast<page_id>(first_record_data_page + (pos / 10)),
                                   static_cast<slot_id>(pos % 10));
                ++pos;
                return true;
            });

            tree.check_tree();
            CHECK(tree.entry_count() == n);

            // Verify raw leaf scan count and order.
            std::size_t raw_seen = 0;
            tree.for_each_raw_key([&](const std::byte*, std::uint32_t ksz)
            {
                CHECK(ksz == codec.record_size());
                ++raw_seen;
            });
            CHECK(raw_seen == n);

            // Verify range scan via raw-page fast path.
            std::size_t scan_seen = 0;
            {
                index_cursor cur = tree.scan();
                while(std::optional<index_item> item = cur.next())
                {
                    CHECK(std::get<std::int32_t>(item->key[0]) == static_cast<std::int32_t>(scan_seen * 2));
                    ++scan_seen;
                }
            }
            CHECK(scan_seen == n);

            // Verify subsequent mutations on bulk-loaded tree preserve all invariants.
            if(n > 0)
            {
                tree.insert({static_cast<std::int32_t>(1)}, make_rid(100, 1));
                CHECK(tree.contains({static_cast<std::int32_t>(1)}));
                CHECK(tree.erase({static_cast<std::int32_t>(0)}, make_rid(first_record_data_page, 0)));
                tree.check_tree();
            }
            tree.close();
        }
    }
}

} // namespace

int main()
{
    temp_dir tmp;
    test_capacity_and_initialize(tmp);
    test_validation_and_cursor_locking(tmp);
    test_small_capacity_oracle(tmp, 4);
    test_small_capacity_oracle(tmp, 5);
    test_int_extremes_and_ranges(tmp);
    test_composite_and_float_keys(tmp);
    test_reopen_persistence(tmp);
    test_corruption_detection(tmp);
    test_bulk_load_and_raw_scan(tmp);

    if(failures != 0)
    {
        std::cerr << failures << " check(s) failed.\n";
        return 1;
    }
    return 0;
}
