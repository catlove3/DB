#include <db/index/index.h>
#include <db/common/error.h>
#include <db/storage/buffer_pool.h>
#include <db/storage/file_manager.h>

namespace db
{

/*
    ARCHITECTURE NOTE : DENG-STYLE B-TREE STRUCTURE ADAPTED TO DISK B+ TREE
    docs:
        Follows the classic Deng Junhui B-Tree decomposition:
            search (find_leaf) -> local vector mutation -> solve_overflow / solve_underflow
        with three adaptations required by a disk-backed IBT1 B+ tree:
          1. All real (key, RID) entries live in leaves (doubly linked for range scan).
             Erase therefore always deletes directly in a leaf; no internal successor
             replacement step is needed.
          2. Internal nodes store one (max_physical_key, child_page) entry per child
             (C children == C entries) instead of (C-1 keys, C children). Because
             split/borrow/merge never pull down a separator key from parent, vector
             manipulation is simpler; the only extra invariant is calling
             refresh_max_key() whenever a non-root node's last entry changes.
          3. Nodes live on disk pages (IBN1). Every structural operation decodes
             affected pages into in-memory index_node structs (analogous to BTNode),
             mutates their std::vector<index_node_entry> cleanly, and writes them
             back through short-lived buffer-pool page_guards.
*/


/*
    HELPERS : KEY COMPARISON AND RANGE MATCHING
    docs:
        Provide total ordering over non-NULL index values, composite user keys
        and physical (user_key, RID) entries, plus range boundary predicates.
        Key types follow row_codec (INT, FLOAT, VARCHAR); stored index entries
        never contain SQL NULL (catalog omits NULL keys under skip_nulls).

    functions:
        compare_index_value  : Compare two non-NULL values of matching type.
                               INT uses signed int32 order, FLOAT uses finite
                               double order (-0.0 == +0.0), VARCHAR uses byte
                               lexicographical order. Never use raw little-endian
                               memcmp on integers or floats.
        compare_index_key    : Compare two equal-arity composite keys element by
                               element from column 0 upward.
        compare_physical_key : Compare user keys first; break ties by RID page_id,
                               then RID slot_id. Allows duplicate user keys with
                               distinct RIDs while keeping physical entries unique.

    range rules:
        index_range specifies equality_prefix (length P <= K) and optional lower
        and upper bounds (each with inclusive flag) on component P when P < K.
        Never rewrite open bounds (x > v) as (x >= v + 1): INT max overflows and
        composite/non-integer keys have no uniform successor operation.
        An inverted or contradictory range (e.g. lower > upper, or lower == upper
        with either bound exclusive) is valid and yields an empty cursor.
        Validate every bound value against non-NULL and column type before scanning.

    errors:
        NULL key/bound value, NaN/Inf float, mismatched value alternatives or
        mismatched key arity -> invalid_argument or type_mismatch before I/O.
        Invalid RID shape (pid < first_record_data_page or invalid_page_id /
        invalid_slot_id) -> invalid_rid before accessing tree pages.
*/


/*
    STRUCT : INDEX NODE (BTNode-STYLE IN-MEMORY MODEL)
    docs:
        In-memory representation of one IBN1 disk page. Mirrors Deng's BTNode
        so callers manipulate entries with std::vector instead of raw byte offsets.

    methods:
        is_leaf     : kind == index_node_kind::leaf.
        is_internal : kind == index_node_kind::internal.
        is_free     : kind == index_node_kind::free.
        lower_bound : Binary search entries for the first rank r in [0, entries.size()]
                      such that compare_physical_key(entries[r], (key, id)) >= 0.
                      In internal nodes, if r == entries.size(), descend to the last
                      child (entries.size() - 1) since target exceeds all max keys.
        find_child  : Locate the rank r in an internal node where entries[r].child ==
                      child_pid, or return entries.size() if not found.

    errors:
        lower_bound assumes entries have already been validated; find_child is noexcept.
*/


/*
    HELPERS : IBT1 / IBN1 PAGE ENCODING AND DECODING
    docs:
        Keep all binary page serialization and format validation private to this
        translation unit. Use existing file_manager little-endian helpers
        (read_u32, read_u64, write_u32, write_u64) and row_codec for key bytes.

    meta page layout (page 1, 8192 bytes):
        offset  0..3   : u32 magic = index_meta_magic (0x31544249, "IBT1")
        offset  4..7   : u32 version = index_format_version (1)
        offset  8..11  : u32 key_size (encoded bytes from row_codec::record_size)
        offset 12..15  : u32 node_capacity (>= 4 and <= natural_capacity(key_size))
        offset 16..23  : u64 root (valid data page >= 2)
        offset 24..31  : u64 first_leaf (valid data page >= 2)
        offset 32..39  : u64 free_head (invalid_page_id or valid data page >= 2)
        offset 40..47  : u64 entry_count
        offset 48..8191: reserved, must be all zero bytes

    node page layout (pages 2..N-1, 8192 bytes):
        offset  0..3   : u32 magic = index_node_magic (0x314e4249, "IBN1")
        offset  4..7   : u32 kind (1 = leaf, 2 = internal, 3 = free)
        offset  8..11  : u32 entry_count (0..node_capacity)
        offset 12..15  : u32 reserved = 0
        offset 16..23  : u64 parent (invalid_page_id for root and free pages)
        offset 24..31  : u64 previous (leaf prev pointer; invalid on internal/free)
        offset 32..39  : u64 next (leaf next pointer; free-list link on free pages;
                         invalid on internal pages)
        offset 40..47  : u64 reserved = 0
        offset 48..    : entry_count fixed-width entries of size (key_size + 20):
                           [0 .. key_size-1]       : row_codec encoded key bytes
                           [key_size .. +7]        : u64 rid.pid
                           [key_size+8 .. +11]     : u32 rid.sid
                           [key_size+12 .. +19]    : u64 child page_id
        trailing bytes : unused slot area after entry_count entries must be zero.

    validation invariants:
        - Page 0 is owned by file_manager; index code never reads or writes page 0.
        - Leaf entries must have child == invalid_page_id and valid RID shape.
        - Internal entries must have valid child page ID (>= 2 and < num_pages),
          valid RID shape, and previous == next == invalid_page_id.
        - Free pages must have entry_count == 0, parent == invalid_page_id,
          previous == invalid_page_id, and next == invalid_page_id or valid page >= 2.
        - Entries inside every leaf and internal node must be strictly increasing
          under compare_physical_key; duplicate physical keys on disk are invalid_format.
        - Decoded key bytes must contain no NULLs and match the tree's row_codec.

    errors:
        Any bad magic, version, capacity, page reference, non-zero reserved/trailing
        bytes, unordered/duplicate entries, or invalid key encoding -> invalid_format.
        Never repair corrupt pages silently or disguise corruption as EOF/not-found.
*/


/*
    CLASS : INDEX CURSOR
    docs:
        Stream owned (key, RID) items across a single index_range in ascending
        physical order. Borrows an open bplus_tree whose lifetime must outlive
        the cursor. While active, the tree rejects mutations and close().

    state:
        active    : Registered on tree_; holds decoded items of current_leaf_
                    and the next_leaf_ page ID. Does not hold any page_guard
                    between next() calls.
        exhausted : Normal range end reached; registration already released.
                    Repeated next() calls keep returning nullopt.
        failed    : A page-read or format error occurred; registration released.
                    Subsequent next() calls throw rather than pretending EOF.
        closed    : Explicitly closed; registration released.
        moved     : Source of a move operation; inert until destruction.

    methods:
        index_cursor : Private constructor called by bplus_tree::scan after
                       locating the first candidate leaf and buffering its items.
        ~index_cursor: Call close() noexcept so registration is always released.
        move ops     : Transfer ownership of registration and buffered leaf state;
                       leave moved-from cursor in moved state with tree_ = nullptr.
        next         : Yield the next buffered item within upper bound; when the
                       current leaf buffer finishes, fetch next_leaf_ with a short-
                       lived guard, decode into leaf_items_, release the guard,
                       and continue. On EOF transition to exhausted and unregister.
                       Detect leaf-chain cycles (e.g. visited-page cap <= num_pages).
        close        : Idempotent; clear buffered items, unregister if active,
                       and set state to closed.
        active       : Return true iff state_ == cursor_state::active.

    errors:
        I/O or corrupt leaf page during next() -> unregister cursor, mark failed,
        and propagate the db_error. Calling next() on a failed or closed cursor ->
        invalid_argument / internal_error (never silent nullopt).
*/


/*
    CLASS : BPLUS TREE — LIFECYCLE AND PAGE IO
    docs:
        Manage a disk-backed B+ tree stored in one dedicated file.
        Borrow file_manager and buffer_pool_manager; own the open file_id handle.

    capacity:
        natural_capacity(key_size) = floor((page_size - 48) / (key_size + 20)).
        Reject key_size == 0 or natural_capacity < min_index_node_capacity (4).
        Optional test override node_capacity must satisfy:
            min_index_node_capacity <= node_capacity <= natural_capacity(key_size).
        min_entries() = (node_capacity_ + 1) / 2  (i.e. ceil(M / 2)).
        Empty tree retains one empty root leaf (root == first_leaf == page 2).
        An internal root must always have at least 2 children; shrink when 1 remains.

    methods:
        natural_capacity : Pure arithmetic check; invalid/too-large key_size ->
                           invalid_argument / value_out_of_range.
        initialize       : Validate codec key_size and options.node_capacity before
                           creating the file. Verify new file has only page 0,
                           allocate page 1 (IBT1 meta: root=2, first_leaf=2,
                           free_head=invalid, entry_count=0) and page 2 (empty leaf),
                           flush and close via bpm. On failure after creation,
                           close and remove the unpublished file on best effort.
        bplus_tree(...)  : Validate codec, open existing file via fm.open_file,
                           read and validate page 1 metadata (key_size must match
                           codec.record_size()) and validate root page format.
                           Leave state_ = ready only after all checks succeed;
                           on failure close the file handle before rethrowing.
        ~bplus_tree      : Best-effort close() without throwing.
        close            : Reject with resource_busy if active_cursors_ > 0.
                           Flush and close fid_ via bpm.close_file(*fid_), reset
                           fid_ and mark closed. Idempotent once closed.
                           Even when state_ == failed, close() still attempts
                           normal flush/close and reports any flush/close error.
        is_open          : Return fid_.has_value() && state_ != tree_state::closed.
        key_size         : Return cached encoded key width in bytes.
        node_capacity    : Return cached uniform node capacity M.
        entry_count      : Require ready; read page 1 metadata and return count.

    internal helpers:
        require_ready      : Check state_ == ready and fid_.has_value(); if
                             for_mutation is true, also reject active_cursors_ > 0
                             with resource_busy.
        read_meta/write_meta   : Short-lived read/write page_guard on page 1.
        read_node/write_node   : Short-lived read/write page_guard on page pid.
        adopt_children         : For each internal entry in entries, read child page,
                                 set child.parent = parent_pid, and write it back.
        allocate_node_page     : Pop and validate free_head if non-empty, updating
                                 meta.free_head; otherwise allocate via bpm.new_page.
        recycle_node_page      : Overwrite pid as a clean free node pointing to old
                                 meta.free_head, then set meta.free_head = pid.
                                 Do not shrink the physical file.

    errors:
        Invalid arguments/options -> invalid_argument; busy cursor -> resource_busy;
        corrupt metadata/node -> invalid_format; I/O or buffer errors propagate.
        Any failure after physical page modification marks state_ = failed; the
        tree does not promise rollback and rejects further operations until close().
*/


/*
    CLASS : BPLUS TREE — SEARCH AND RANGE SCAN (Deng BTree::search analogue)
    docs:
        Read-only tree navigation and range cursor creation. Never mutate pages
        or retain long-lived page_guards across calls.

    methods:
        find_leaf : Start at pid = meta.root. While node = read_node(pid) is internal:
                      r = node.lower_bound(key, id);
                      if (r == node.entries.size()) r = node.entries.size() - 1;
                      pid = node.entries[r].child;
                    Guard loop steps <= num_pages to catch corrupt cycles and verify
                    expected parent links along the descent. Return leaf pid.
        contains(key) : Validate non-NULL key via codec. Locate the leftmost leaf
                        covering (key, min_rid); advance to next leaf if rank hits
                        leaf end, then test whether the entry's user key equals key.
        contains(key, id) : Validate key and RID shape. Locate leaf via find_leaf
                            and check whether entries[r] matches exact (key, id).
        find(key)     : Validate key. Scan all entries matching exact user key
                        in ascending RID order and return owned vector<rid>.
        scan(range)   : Validate range prefix and optional bounds. Handle empty
                        tree or contradictory range by returning an exhausted
                        cursor immediately. Otherwise locate the first leaf
                        potentially intersecting the lower bound, advance across
                        leaves until a matching entry or upper bound/EOF is found,
                        buffer that leaf's remaining items, register the cursor,
                        and return index_cursor with all page_guards released.

    errors:
        Normal missing key / empty range -> false, empty vector, or exhausted
        cursor. Corrupt pages or I/O failures always throw; never mask them as
        absent keys or empty scan results.
*/


/*
    CLASS : BPLUS TREE — INSERTION AND SOLVE_OVERFLOW (Deng BTree::insert / solveOverflow)
    docs:
        Mirrors Deng's two-step pattern:
          insert()         : locate leaf -> insert into node.entries -> update max
                             or call solve_overflow() -> increment entry_count.
          solve_overflow() : loop/recurse upward while a node has capacity + 1 entries.

    insert logic:
        1. require_ready(true); validate key via codec_.encode(key) (rejecting NULL
           or type/range errors before touching pages) and validate RID shape.
        2. Read meta; locate leaf_pid = find_leaf(meta, key, id) and decode leaf.
        3. r = leaf.lower_bound(key, id). If r < leaf.entries.size() and exact
           (key, id) already exists, throw internal_error without modifying pages.
        4. Insert {key, id, invalid_page_id} into leaf.entries at position r.
        5. If leaf.entries.size() <= node_capacity_:
           - write_node(leaf_pid, leaf).
           - If r + 1 == leaf.entries.size() and leaf.parent != invalid_page_id:
             refresh_max_key(leaf_pid, leaf.entries.back()).
        6. Else (leaf.entries.size() == node_capacity_ + 1):
           - solve_overflow(meta, leaf_pid, std::move(leaf)).
        7. Increment meta.entry_count and write_meta(meta).

    refresh_max_key logic:
        Walk upward from curr_pid = child_pid while parent_pid != invalid_page_id:
          - Read parent, locate r = parent.find_child(curr_pid) (missing -> invalid_format).
          - Update parent.entries[r].key and .id to new_max (keeping .child = curr_pid).
          - write_node(parent_pid, parent).
          - If r + 1 < parent.entries.size(), stop (parent's own max did not change).
          - Otherwise continue upward with curr_pid = parent_pid, new_max = parent.entries.back().

    solve_overflow(meta, pid, overflowed) logic:
        1. Split point s = overflowed.entries.size() / 2 (gives floor((M+1)/2) on
           left and ceil((M+1)/2) on right; both >= ceil(M/2) for M >= 4).
        2. Allocate right_pid = allocate_node_page(meta).
        3. Construct right node with same kind and parent = overflowed.parent; move
           entries[s .. end) into right.entries and truncate overflowed.entries to s.
        4. Maintain sibling / child links:
           - If leaf: wire doubly-linked list (right.previous = pid,
             right.next = overflowed.next, overflowed.next = right_pid; if old_next
             is valid, read old_next, set old_next.previous = right_pid, write back).
           - If internal: adopt_children(right_pid, right.entries) so every moved
             child points to parent = right_pid.
        5. Attach (left_max, pid) and (right_max, right_pid) into parent:
           - Root split case (overflowed.parent == invalid_page_id):
             allocate new_root = allocate_node_page(meta); build internal root
             containing {left_max, pid} and {right_max, right_pid}; set
             overflowed.parent = right.parent = new_root; write left, right,
             new_root; set meta.root = new_root; return.
           - Non-root case:
             write left (pid) and right (right_pid); read parent; find rank r =
             parent.find_child(pid); update parent.entries[r] to left_max (child=pid)
             and insert right_max (child=right_pid) at position r + 1.
             If parent.entries.size() <= node_capacity_:
               write_node(parent_pid, parent);
               if (r + 2 == parent.entries.size() && parent.parent != invalid_page_id)
                 refresh_max_key(parent_pid, parent.entries.back());
             Else:
               recurse/loop solve_overflow(meta, parent_pid, std::move(parent)).

    errors:
        Duplicate exact (key, id) -> internal_error (no page modified).
        Validation errors leave the tree unchanged.
        Any failure after physical writes begin marks state_ = failed and propagates.
*/


/*
    CLASS : BPLUS TREE — ERASURE AND SOLVE_UNDERFLOW (Deng BTree::remove / solveUnderflow)
    docs:
        Mirrors Deng's remove + solveUnderflow three-case structure:
          Case 1: Borrow from left sibling  (borrow_from_left)
          Case 2: Borrow from right sibling (borrow_from_right)
          Case 3: Merge with adjacent sibling (merge_siblings, always keeping left)
                  then shrink root if internal root drops to 1 child, or recurse
                  solve_underflow on parent.

    erase logic:
        1. require_ready(true); validate key and RID shape before reading pages.
        2. Read meta; locate leaf_pid = find_leaf(meta, key, id) and decode leaf.
        3. r = leaf.lower_bound(key, id). If absent (r == size or key/id differs),
           return false without modifying any page.
        4. bool removed_max = (r + 1 == leaf.entries.size());
           Erase entries[r] from leaf.entries.
        5. write_node(leaf_pid, leaf).
        6. If leaf.parent == invalid_page_id (root leaf may become empty):
           decrement meta.entry_count, write_meta(meta), return true.
        7. If removed_max && !leaf.entries.empty():
           refresh_max_key(leaf_pid, leaf.entries.back()).
        8. If leaf.entries.size() < min_entries():
           solve_underflow(meta, leaf_pid).
        9. Decrement meta.entry_count, write_meta(meta), return true.

    solve_underflow(meta, pid) logic:
        1. Read curr = read_node(pid). If curr.entries.size() >= min_entries(): return.
        2. If curr.parent == invalid_page_id (root):
           - If curr.is_internal() && curr.entries.size() == 1:
             root shrinkage: child_pid = curr.entries[0].child; read child,
             set child.parent = invalid_page_id, write child; set meta.root = child_pid;
             recycle_node_page(meta, pid).
           - Return (root leaf may have < min_entries; internal root with >= 2 is valid).
        3. Read parent = read_node(parent_pid); find r = parent.find_child(pid).
           (Only siblings under the same parent at r - 1 or r + 1 are eligible.)
        4. Case 1 — Left sibling exists (r > 0):
           Read left = read_node(parent.entries[r - 1].child).
           If left.entries.size() > min_entries():
             borrow_from_left(parent_pid, parent, r, left_pid, left, pid, curr);
             return.
        5. Case 2 — Right sibling exists (r + 1 < parent.entries.size()):
           Read right = read_node(parent.entries[r + 1].child).
           If right.entries.size() > min_entries():
             borrow_from_right(parent_pid, parent, r, pid, curr, right_pid, right);
             return.
        6. Case 3 — Neither sibling can spare an entry -> Merge (always keep left):
           - If r > 0: merge_siblings(meta, parent_pid, parent, r - 1, left_pid, left, pid, curr).
           - Else    : merge_siblings(meta, parent_pid, parent, r, pid, curr, right_pid, right).
           - Recurse/loop solve_underflow(meta, parent_pid) because parent lost 1 entry.

    borrow_from_left logic:
        Move moved = left.entries.back() from left to curr.entries.front().
        If curr.is_internal(): update moved.child's parent = curr_pid.
        Update parent.entries[r - 1] max key to left.entries.back() (and parent.entries[r]
        if curr was empty, though for M >= 4 curr has >= 1 entry).
        Write left, curr, parent. (Parent's own max key did not change unless r was
        last and curr was empty; refresh_max_key if needed.)

    borrow_from_right logic:
        Move moved = right.entries.front() from right to curr.entries.back().
        If curr.is_internal(): update moved.child's parent = curr_pid.
        Update parent.entries[r] max key to curr.entries.back().
        Write curr, right, parent.

    merge_siblings(meta, parent_pid, parent, left_rank, left_pid, left, right_pid, right) logic:
        Append right.entries onto left.entries.
        - If left.is_leaf():
          left.next = right.next; if right.next is valid, read next_leaf, set
          next_leaf.previous = left_pid, write next_leaf.
        - If left.is_internal():
          adopt_children(left_pid, moved entries from right).
        write_node(left_pid, left);
        recycle_node_page(meta, right_pid);
        Update parent.entries[left_rank] max key to left.entries.back();
        Erase parent.entries[left_rank + 1] (right_pid's slot);
        write_node(parent_pid, parent);
        If parent.parent != invalid_page_id && left_rank + 1 == parent.entries.size():
          refresh_max_key(parent_pid, parent.entries.back()).

    errors:
        Missing exact entry -> return false without mutating any page.
        Invalid key/RID or active cursor -> throw before mutating any page.
        Structural I/O or format failures mid-mutation mark state_ = failed and
        propagate without claiming rollback.
*/


/*
    CLASS : BPLUS TREE — TREE VALIDATOR
    docs:
        Independently traverse the entire on-disk B+ tree and free list to verify
        every structural invariant. Read-only: never modifies or repairs pages.

    checks:
        1. require_ready(false); read and validate page 1 metadata and num_pages.
        2. Traverse from meta.root down to leaves, tracking visited page IDs to
           detect cycles or shared/aliased pages:
           - Root has parent == invalid_page_id; internal root has >= 2 entries.
           - Every non-root node has min_entries() <= entries.size() <= node_capacity_.
           - Every child's stored parent equals its parent's page_id.
           - Every internal entry's (key, id) equals the exact maximum physical
             entry of its child subtree.
           - All leaves lie at identical depth from root.
           - Global leaf entries across all leaves are strictly increasing under
             compare_physical_key.
        3. Walk the doubly-linked leaf chain starting from meta.first_leaf:
           - Verify previous/next symmetry, cycle freedom, exact match with the
             left-to-right leaves discovered during DFS, and total entry count
             equal to meta.entry_count.
        4. Walk meta.free_head:
           - Verify every page is a valid free node, cycle-free, and disjoint
             from all tree pages.
        5. Verify that every page in [2, num_pages - 1] is accounted for (either
           in the tree or in the free list), rejecting orphaned/leaked pages.

    errors:
        Any invariant violation -> invalid_format.
        Underlying I/O errors propagate directly.
*/

} // namespace db
