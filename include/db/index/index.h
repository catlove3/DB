#pragma once

#include <db/common/types.h>
#include <db/record/record.h>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace db
{

class file_manager;
class buffer_pool_manager;
class bplus_tree;
class index_cursor;

// ---------- On-disk IBT1 / IBN1 layout constants ----------

constexpr std::uint32_t index_meta_magic = 0x31544249; // "IBT1"
constexpr std::uint32_t index_node_magic = 0x314e4249; // "IBN1"
constexpr std::uint32_t index_format_version = 1;

// Page 0 belongs to file_manager; page 1 stores IBT1 metadata; nodes start at page 2.
constexpr page_id index_meta_page = 1;
constexpr page_id first_index_node_page = 2;

constexpr std::size_t index_meta_header_bytes = 48;
constexpr std::size_t index_node_header_bytes = 48;
// Per-entry fixed overhead: 12-byte RID (u64 page_id + u32 slot_id) + 8-byte child page_id.
constexpr std::size_t index_entry_overhead_bytes = 20;
// Natural or explicitly configured node capacity below 4 is rejected on initialization.
constexpr std::uint32_t Inode_min_capacity = 4;

// ---------- Keys, bounds, ranges, items and options ----------

// Non-NULL composite key values following the index's row_codec column types.
using index_key = row;

struct index_bound
{
    value key;
    bool inclusive = true;
};

struct index_range
{
    // Leading exact-match key components; empty scans from the first key column.
    index_key equality_prefix;
    // Optional bounds on the next key component immediately after equality_prefix.
    std::optional<index_bound> lower;
    std::optional<index_bound> upper;
};

struct index_item
{
    index_key key;
    rid id;
};

struct bplus_tree_options
{
    // Optional capacity override for small-capacity structural tests (e.g. 4 or 5).
    // When unset, capacity is floor((page_size - 48) / (key_size + 20)).
    std::optional<std::uint32_t> node_capacity;
};


// ---------- Decoded metadata and in-memory node model (BTNode-style) ----------

enum class Inode_type : std::uint32_t
{
    leaf = 1,
    internal = 2,
    free = 3
};

struct index_meta
{
    std::uint32_t key_size = 0;
    std::uint32_t node_capacity = 0;
    page_id root = invalid_page_id;
    page_id first_leaf = invalid_page_id;
    page_id free_head = invalid_page_id;
    std::uint64_t entry_count = 0;
};

struct Inode_entry
{
    index_key key;
    rid id;
    // Always invalid_page_id in leaf nodes; child page ID in internal nodes.
    page_id child = invalid_page_id;
};

// In-memory decoded page analogous to Deng Junhui's BTNode:
// pages are decoded into this struct, mutated with vector operations (allowing
// a temporary capacity+1 entry during overflow before splitting), then written back.
struct Inode
{
    Inode_type kind = Inode_type::leaf;
    page_id parent = invalid_page_id;
    page_id previous = invalid_page_id;
    page_id next = invalid_page_id;
    // Sorted strictly increasing by (key, id).
    // Internal nodes store one (max_physical_key_of_child, child_page) per child.
    std::vector<Inode_entry> entries;

    [[nodiscard]] bool is_leaf() const noexcept;
    [[nodiscard]] bool is_internal() const noexcept;
    [[nodiscard]] bool is_free() const noexcept;
    // First index r in [0, entries.size()] with entries[r] >= (key, id).
    [[nodiscard]] std::size_t lower_bound(const index_key& key, rid id) const;
    // Child slot index in an internal node matching child_pid, or entries.size() if absent.
    [[nodiscard]] std::size_t find_child(page_id child_pid) const noexcept;
};

// ---------- Range cursor borrowing an open bplus_tree ----------

class index_cursor
{
private:
    friend class bplus_tree;

    enum class cursor_state
    {
        active,
        exhausted,
        failed,
        closed,
        moved
    };

    const bplus_tree* tree_ = nullptr;
    index_range range_;
    page_id current_leaf_ = invalid_page_id;
    page_id next_leaf_ = invalid_page_id;
    std::vector<index_item> leaf_items_;
    std::size_t leaf_index_ = 0;
    std::size_t visited_leaves_ = 0;
    cursor_state state_ = cursor_state::closed;

    index_cursor(const bplus_tree& tree, index_range range,
                 page_id current_leaf, page_id next_leaf,
                 std::vector<index_item> leaf_items, std::size_t leaf_index,
                 bool exhausted) noexcept;

    void release_registration() noexcept;

public:
    ~index_cursor() noexcept;
    index_cursor(const index_cursor&) = delete;
    index_cursor& operator=(const index_cursor&) = delete;
    index_cursor(index_cursor&& other) noexcept;
    index_cursor& operator=(index_cursor&& other) noexcept;

    // Return the next owned (key, RID) item in range, or nullopt at normal EOF.
    // Release all buffer-pool page guards before returning.
    [[nodiscard]] std::optional<index_item> next();
    // Idempotent release of cursor registration and cached leaf items.
    void close() noexcept;
    [[nodiscard]] bool active() const noexcept;
};

// ---------- Disk-backed B+ tree (Deng-style search / solveOverflow / solveUnderflow) ----------

class bplus_tree
{
private:
    friend class index_cursor;

    enum class tree_state
    {
        ready,
        failed,
        closed
    };

    file_manager& fm_;
    buffer_pool_manager& bpm_;
    std::filesystem::path path_;
    row_codec codec_;
    std::optional<file_id> fid_;
    std::uint32_t key_size_ = 0;
    std::uint32_t node_capacity_ = 0;
    tree_state state_ = tree_state::closed;
    mutable std::size_t active_cursors_ = 0;

    void register_cursor() const noexcept;
    void unregister_cursor() const noexcept;
    void require_ready(bool for_mutation) const;
    [[nodiscard]] std::uint32_t min_entries() const noexcept;

    // Low-level page I/O and free-page management (short-lived page_guards only).
    index_meta read_meta(bool check_reserved = false) const;
    void write_meta(const index_meta& meta, bool zero_tail = false);
    Inode read_node(page_id pid) const;
    void write_node(page_id pid, const Inode& node);
    void adopt_children(page_id parent_pid, const std::vector<Inode_entry>& entries);
    page_id allocate_node_page(index_meta& meta);
    void recycle_node_page(index_meta& meta, page_id pid);

    // Core navigation and max-key maintenance.
    // Descend from meta.root to the leaf that covers (key, id).
    page_id find_leaf(const index_meta& meta, const index_key& key, rid id) const;
    // Walk up via parent pointers whenever a non-root node's last entry changes.
    void refresh_max_key(page_id child_pid, const Inode_entry& new_max);

    // Deng-style rebalancing after insertion (analogous to BTree::solveOverflow):
    // split node pid (which holds capacity+1 entries in memory) into left/right,
    // link siblings or re-parent children, attach right into parent, and repeat
    // upward if parent overflows (or create a new root when old root splits).
    void solve_overflow(index_meta& meta, page_id pid, Inode overflowed);

    // Deng-style rebalancing after erasure (analogous to BTree::solveUnderflow):
    // dispatch Case 1 (borrow left) -> Case 2 (borrow right) -> Case 3 (merge),
    // then handle root shrinkage or recurse upward on parent underflow.
    void solve_underflow(index_meta& meta, page_id pid);

    // The three concrete rebalancing primitives called by solve_underflow.
    void borrow_from_left(page_id parent_pid, Inode& parent,
                          std::size_t child_rank, page_id left_pid, Inode& left,
                          page_id curr_pid, Inode& curr);
    void borrow_from_right(page_id parent_pid, Inode& parent,
                           std::size_t child_rank, page_id curr_pid, Inode& curr,
                           page_id right_pid, Inode& right);
    // Always keep left_pid and recycle right_pid so first_leaf is never removed.
    void merge_siblings(index_meta& meta, page_id parent_pid, Inode& parent,
                        std::size_t left_rank, page_id left_pid, Inode& left,
                        page_id right_pid, Inode& right);

public:
    // Compute floor((page_size - 48) / (key_size + 20)); reject capacities below 4.
    [[nodiscard]] static std::uint32_t natural_capacity(std::uint32_t key_size);

    // Create a brand-new index file at path, write page 1 metadata and an empty
    // root leaf at page 2, then flush and close the file cleanly.
    static void initialize(file_manager& fm, buffer_pool_manager& bpm,
                           const std::filesystem::path& path,
                           const row_codec& codec,
                           bplus_tree_options options = {});

    // Open an existing IBT1 index file, validate page 1 metadata against codec
    // and verify the root node format. Tree owns the opened file handle.
    bplus_tree(file_manager& fm, buffer_pool_manager& bpm,
               std::filesystem::path path, row_codec codec);

    // Destructor performs best-effort cleanup only; normal paths must call close().
    ~bplus_tree() noexcept;
    bplus_tree(const bplus_tree&) = delete;
    bplus_tree& operator=(const bplus_tree&) = delete;
    bplus_tree(bplus_tree&&) = delete;
    bplus_tree& operator=(bplus_tree&&) = delete;

    // Flush and close the owned file through buffer_pool_manager; idempotent once closed.
    void close();
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] std::uint32_t key_size() const noexcept;
    [[nodiscard]] std::uint32_t node_capacity() const noexcept;
    [[nodiscard]] const row_codec& codec() const noexcept;
    [[nodiscard]] std::uint64_t entry_count() const;

    // Zero-allocation leaf-chain scan yielding each entry's raw encoded key bytes.
    void for_each_raw_key(const std::function<void(const std::byte*, std::uint32_t)>& fn) const;

    // Bottom-up bulk load into an empty tree from a strictly increasing stream of
    // (encoded_key_bytes, rid) items. Preserves all IBT1/IBN1 invariants.
    void bulk_load_empty(const std::function<bool(std::byte* key_out, rid& rid_out)>& next_item);

    // Insert exact (key, id); duplicate user keys with distinct RIDs are allowed,
    // while an identical (key, id) entry raises internal_error.
    void insert(const index_key& key, rid id);
    // Erase exact (key, id); return false when absent, true when removed.
    bool erase(const index_key& key, rid id);

    // Check whether at least one entry matches user key, or whether exact (key, id) exists.
    [[nodiscard]] bool contains(const index_key& key) const;
    [[nodiscard]] bool contains(const index_key& key, rid id) const;
    // Collect all RIDs matching user key in ascending physical RID order.
    [[nodiscard]] std::vector<rid> find(const index_key& key) const;
    // Open a range cursor borrowing this tree; mutations and close are blocked while active.
    [[nodiscard]] index_cursor scan(index_range range = {}) const;

    // Independently validate tree structure, invariants, leaf chain, free list and count.
    void check_tree() const;
};

} // namespace db
