#include <db/index/index.h>
#include <db/common/error.h>
#include <db/storage/buffer_pool.h>
#include <db/storage/file_manager.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_set>
#include <utility>

namespace
{
	using namespace db;

	constexpr std::size_t meta_magic_offset = 0;
	constexpr std::size_t meta_version_offset = 4;
	constexpr std::size_t meta_key_size_offset = 8;
	constexpr std::size_t meta_node_capacity_offset = 12;
	constexpr std::size_t meta_root_offset = 16;
	constexpr std::size_t meta_first_leaf_offset = 24;
	constexpr std::size_t meta_free_head_offset = 32;
	constexpr std::size_t meta_entry_count_offset = 40;

	constexpr std::size_t node_magic_offset = 0;
	constexpr std::size_t node_kind_offset = 4;
	constexpr std::size_t node_count_offset = 8;
	constexpr std::size_t node_reserved1_offset = 12;
	constexpr std::size_t node_parent_offset = 16;
	constexpr std::size_t node_previous_offset = 24;
	constexpr std::size_t node_next_offset = 32;
	constexpr std::size_t node_reserved2_offset = 40;

	void require(bool condition, error_code code, const char* msg)
	{
		if(!condition)
			throw db_error(
				code,
				msg
			);
	}

	bool is_valid_rid_shape(const db::rid& id) noexcept
	{
		return id.pid != db::invalid_page_id &&
		       id.sid != db::invalid_slot_id &&
		       id.pid >= db::first_record_data_page;
	}

	void valid_rid(const db::rid & id)
	{
		require(is_valid_rid_shape(id), db::error_code::invalid_rid, "invalid rid");
	}


	void valid_value(const db::value & v)
	{
		if(std::holds_alternative<std::monostate>(v))
			throw db_error(
				error_code::invalid_argument,
				"null is not indexable"
			);
		
		if(
			std::holds_alternative<double>(v) 		&&
			!std::isfinite(std::get<double>(v))
		)
			throw db_error(
				error_code::value_out_of_range,
				"infinite float value occurs"
			);
	}

	void match_type(const value& left, const value& right)
	{
		if(left.index() != right.index())
			throw db_error(
				error_code::type_mismatch,
				"value type mismatch"
			);
	}

	template<class T>
	int compare_value(const value& left, const value& right)
	{
		decltype(auto) left_ = std::get<T>(left);
		decltype(auto) right_ = std::get<T>(right);

		if(left_ < right_)
			return -1;
		if(left_ > right_)
			return 1;

		return 0;
	}

	[[nodiscard]] int compare_index_value(const value& left, const value& right)
	{
		valid_value(left);
		valid_value(right);
		match_type(left,right);

		
		switch(left.index())
		{
			case 1:
			{
				return compare_value<std::int32_t>(left,right);
			}
			case 2:
			{
				return compare_value<double>(left,right);
			}
			case 3:
			{
				return compare_value<std::string>(left,right);
			}
			case 4:
			{
				return compare_value<date_value>(left,right);
			}
		}

		throw db_error(
			error_code::internal_error,
			"unexpected index value type"
		);
	}




	[[nodiscard]] int compare_index_key(const index_key& left, const index_key& right)
	{
		require(
			!left.empty() && left.size() == right.size(),
			error_code::invalid_argument,
			"invalid key argument" 
		);

		for(std::size_t i = 0;i < left.size();++i)
		{
			int res = compare_index_value(left[i],right[i]);
			if(res != 0)
				return res;
		}

		return 0;
	}


	[[nodiscard]] int compare_physical_key(const index_key& left_key, rid left_rid,
                                       	   const index_key& right_key, rid right_rid)
	{
		int res = compare_index_key(left_key,right_key);
		if(res != 0)
			return res;
		
		if(left_rid.pid < right_rid.pid)
			return -1;
		if(left_rid.pid > right_rid.pid)
			return 1;
		if(left_rid.sid < right_rid.sid)
			return -1;
		if(left_rid.sid > right_rid.sid)
			return 1;
		
		return 0;
	}


    bool is_valid_node_page(page_id pid, page_id num_pages) noexcept
    {
        return  pid != invalid_page_id          &&
                pid >= first_index_node_page    &&
                pid < num_pages;
    }

    void require_zero_bytes(const page& p, std::size_t begin, std::size_t end)
    {
        require(begin <= end && end <= p.size(),
                error_code::internal_error,
                "invalid page zero-check range");
        const std::byte* ptr = p.data() + begin;
        std::size_t len = end - begin;
        std::uint64_t acc = 0;
        while(len >= 8)
        {
            std::uint64_t w = 0;
            std::memcpy(&w, ptr, sizeof(w));
            acc |= w;
            ptr += 8;
            len -= 8;
        }
        while(len > 0)
        {
            acc |= static_cast<std::uint64_t>(std::to_integer<unsigned char>(*ptr));
            ++ptr;
            --len;
        }
        if(acc != 0)
        {
            throw db_error(
                error_code::invalid_format,
                "non-zero reserved or trailing bytes in index page"
            );
        }
    }

    void require_stored_key_valid(const index_key& key)
    {
        require(!key.empty(), error_code::invalid_format, "empty decoded index key");
        for(const value& v : key)
        {
            if(std::holds_alternative<std::monostate>(v))
                throw db_error(
                    error_code::invalid_format,
                    "null value stored in index key"
                );
            if(std::holds_alternative<double>(v) && !std::isfinite(std::get<double>(v)))
                throw db_error(
                    error_code::invalid_format,
                    "non-finite float stored in index key"
                );
        }
    }

    void encode_meta_page(page& p, const index_meta& meta, bool zero_tail = false)
    {
        require(meta.key_size > 0,
                error_code::internal_error,
                "index metadata key_size must be positive");
        const std::uint32_t max_cap = bplus_tree::natural_capacity(meta.key_size);
        require(meta.node_capacity >= Inode_min_capacity && meta.node_capacity <= max_cap,
                error_code::internal_error,
                "index metadata node_capacity out of range");
        require(meta.root != invalid_page_id && meta.root >= first_index_node_page,
                error_code::internal_error,
                "invalid index metadata root page");
        require(meta.first_leaf != invalid_page_id && meta.first_leaf >= first_index_node_page,
                error_code::internal_error,
                "invalid index metadata first_leaf page");
        require(meta.free_head == invalid_page_id || meta.free_head >= first_index_node_page,
                error_code::internal_error,
                "invalid index metadata free_head page");

        if(zero_tail)
            p.fill(std::byte{0});
        write_u32(p.data() + meta_magic_offset, index_meta_magic);
        write_u32(p.data() + meta_version_offset, index_format_version);
        write_u32(p.data() + meta_key_size_offset, meta.key_size);
        write_u32(p.data() + meta_node_capacity_offset, meta.node_capacity);
        write_u64(p.data() + meta_root_offset, meta.root);
        write_u64(p.data() + meta_first_leaf_offset, meta.first_leaf);
        write_u64(p.data() + meta_free_head_offset, meta.free_head);
        write_u64(p.data() + meta_entry_count_offset, meta.entry_count);
    }

    index_meta decode_meta_page(const page& p, std::uint32_t expected_key_size,
                                page_id num_pages, bool check_reserved = false)
    {
        require(expected_key_size > 0,
                error_code::invalid_argument,
                "expected index key_size must be positive");
        const std::uint32_t max_cap = bplus_tree::natural_capacity(expected_key_size);

        const std::uint32_t magic = read_u32(p.data() + meta_magic_offset);
        const std::uint32_t version = read_u32(p.data() + meta_version_offset);
        index_meta meta;
        meta.key_size = read_u32(p.data() + meta_key_size_offset);
        meta.node_capacity = read_u32(p.data() + meta_node_capacity_offset);
        meta.root = read_u64(p.data() + meta_root_offset);
        meta.first_leaf = read_u64(p.data() + meta_first_leaf_offset);
        meta.free_head = read_u64(p.data() + meta_free_head_offset);
        meta.entry_count = read_u64(p.data() + meta_entry_count_offset);

        require(magic == index_meta_magic,
                error_code::invalid_format,
                "invalid index metadata magic");
        require(version == index_format_version,
                error_code::invalid_format,
                "unsupported index format version");
        require(meta.key_size == expected_key_size,
                error_code::invalid_format,
                "index metadata key_size does not match codec");
        require(meta.node_capacity >= Inode_min_capacity && meta.node_capacity <= max_cap,
                error_code::invalid_format,
                "invalid index metadata node_capacity");
        require(is_valid_node_page(meta.root, num_pages),
                error_code::invalid_format,
                "index metadata root page out of range");
        require(is_valid_node_page(meta.first_leaf, num_pages),
                error_code::invalid_format,
                "index metadata first_leaf page out of range");
        require(meta.free_head == invalid_page_id || is_valid_node_page(meta.free_head, num_pages),
                error_code::invalid_format,
                "index metadata free_head page out of range");
        if(check_reserved)
            require_zero_bytes(p, index_meta_header_bytes, page_size);

        return meta;
    }

    void encode_node_page(page& p, const Inode& node, const row_codec& codec, std::uint32_t node_capacity)
    {
        const std::uint32_t key_size = codec.record_size();
        const std::size_t entry_stride = static_cast<std::size_t>(key_size) + index_entry_overhead_bytes;

        require(node.is_leaf() || node.is_internal() || node.is_free(),
                error_code::internal_error,
                "invalid index node kind");
        require(node.entries.size() <= node_capacity,
                error_code::internal_error,
                "index node entry count exceeds node_capacity");
        require(index_node_header_bytes + node.entries.size() * entry_stride <= page_size,
                error_code::internal_error,
                "index node entries exceed page size");
        require(node.parent == invalid_page_id || node.parent >= first_index_node_page,
                error_code::internal_error,
                "invalid index node parent page");

        if(node.is_free())
        {
            require(node.entries.empty() &&
                    node.parent == invalid_page_id &&
                    node.previous == invalid_page_id &&
                    (node.next == invalid_page_id || node.next >= first_index_node_page),
                    error_code::internal_error,
                    "invalid free index node header");
        }
        else if(node.is_internal())
        {
            require(node.previous == invalid_page_id && node.next == invalid_page_id,
                    error_code::internal_error,
                    "internal index node must not have sibling links");
        }
        else
        {
            require((node.previous == invalid_page_id || node.previous >= first_index_node_page) &&
                    (node.next == invalid_page_id || node.next >= first_index_node_page),
                    error_code::internal_error,
                    "invalid leaf index node sibling links");
        }

        // Validate and encode all entries before mutating the destination page.
        std::vector<record_bytes> encoded_keys;
        encoded_keys.reserve(node.entries.size());
        for(std::size_t i = 0; i < node.entries.size(); ++i)
        {
            const Inode_entry& entry = node.entries[i];
            require(!entry.key.empty(), error_code::internal_error, "empty index entry key");
            for(const value& v : entry.key)
                valid_value(v);

            record_bytes encoded = codec.encode(entry.key);
            require(encoded.size() == key_size,
                    error_code::internal_error,
                    "encoded index key size mismatch");
            require(is_valid_rid_shape(entry.id),
                    error_code::internal_error,
                    "invalid index entry rid");

            if(node.is_leaf())
            {
                require(entry.child == invalid_page_id,
                        error_code::internal_error,
                        "leaf index entry must have invalid child page");
            }
            else
            {
                require(entry.child != invalid_page_id && entry.child >= first_index_node_page,
                        error_code::internal_error,
                        "internal index entry must have valid child page");
            }

            if(i > 0)
            {
                const Inode_entry& prev = node.entries[i - 1];
                require(compare_physical_key(prev.key, prev.id, entry.key, entry.id) < 0,
                        error_code::internal_error,
                        "index node entries must be strictly ordered");
            }

            encoded_keys.push_back(std::move(encoded));
        }

        p.fill(std::byte{0});
        write_u32(p.data() + node_magic_offset, index_node_magic);
        write_u32(p.data() + node_kind_offset, static_cast<std::uint32_t>(node.kind));
        write_u32(p.data() + node_count_offset, static_cast<std::uint32_t>(node.entries.size()));
        write_u64(p.data() + node_parent_offset, node.parent);
        write_u64(p.data() + node_previous_offset, node.previous);
        write_u64(p.data() + node_next_offset, node.next);

        for(std::size_t i = 0; i < node.entries.size(); ++i)
        {
            const std::size_t off = index_node_header_bytes + i * entry_stride;
            std::memcpy(p.data() + off, encoded_keys[i].data(), key_size);
            write_u64(p.data() + off + key_size, node.entries[i].id.pid);
            write_u32(p.data() + off + key_size + 8, node.entries[i].id.sid);
            write_u64(p.data() + off + key_size + 12, node.entries[i].child);
        }
    }

    Inode decode_node_page(const page& p, const row_codec& codec,
                           std::uint32_t node_capacity, page_id num_pages)
    {
        const std::uint32_t key_size = codec.record_size();
        const std::size_t entry_stride = static_cast<std::size_t>(key_size) + index_entry_overhead_bytes;

        const std::uint32_t magic = read_u32(p.data() + node_magic_offset);
        const std::uint32_t raw_kind = read_u32(p.data() + node_kind_offset);
        const std::uint32_t count = read_u32(p.data() + node_count_offset);
        require(magic == index_node_magic,
                error_code::invalid_format,
                "invalid index node magic");
        require(raw_kind == static_cast<std::uint32_t>(Inode_type::leaf) ||
                raw_kind == static_cast<std::uint32_t>(Inode_type::internal) ||
                raw_kind == static_cast<std::uint32_t>(Inode_type::free),
                error_code::invalid_format,
                "invalid index node kind");
        require(count <= node_capacity,
                error_code::invalid_format,
                "index node entry count exceeds node_capacity");
        require(index_node_header_bytes + static_cast<std::size_t>(count) * entry_stride <= page_size,
                error_code::invalid_format,
                "index node entries exceed page size");
        require_zero_bytes(p, node_reserved1_offset, node_parent_offset);

        Inode node;
        node.kind = static_cast<Inode_type>(raw_kind);
        node.parent = read_u64(p.data() + node_parent_offset);
        node.previous = read_u64(p.data() + node_previous_offset);
        node.next = read_u64(p.data() + node_next_offset);
        require_zero_bytes(p, node_reserved2_offset, index_node_header_bytes);

        require(node.parent == invalid_page_id || is_valid_node_page(node.parent, num_pages),
                error_code::invalid_format,
                "index node parent page out of range");

        if(node.is_free())
        {
            require(count == 0 &&
                    node.parent == invalid_page_id &&
                    node.previous == invalid_page_id &&
                    (node.next == invalid_page_id || is_valid_node_page(node.next, num_pages)),
                    error_code::invalid_format,
                    "corrupt free index node header");
        }
        else if(node.is_internal())
        {
            require(node.previous == invalid_page_id && node.next == invalid_page_id,
                    error_code::invalid_format,
                    "internal index node has sibling links");
        }
        else
        {
            require((node.previous == invalid_page_id || is_valid_node_page(node.previous, num_pages)) &&
                    (node.next == invalid_page_id || is_valid_node_page(node.next, num_pages)),
                    error_code::invalid_format,
                    "leaf index node sibling link out of range");
        }

        const std::size_t used_bytes = index_node_header_bytes + static_cast<std::size_t>(count) * entry_stride;
        require_zero_bytes(p, used_bytes, page_size);

        node.entries.reserve(count);
        record_bytes key_bytes(key_size);
        for(std::size_t i = 0; i < count; ++i)
        {
            const std::size_t off = index_node_header_bytes + i * entry_stride;
            std::memcpy(key_bytes.data(), p.data() + off, key_size);

            Inode_entry entry;
            entry.key = codec.decode(key_bytes);
            require_stored_key_valid(entry.key);

            entry.id.pid = read_u64(p.data() + off + key_size);
            entry.id.sid = read_u32(p.data() + off + key_size + 8);
            require(is_valid_rid_shape(entry.id),
                    error_code::invalid_format,
                    "corrupt rid in index node entry");

            entry.child = read_u64(p.data() + off + key_size + 12);
            if(node.is_leaf())
            {
                require(entry.child == invalid_page_id,
                        error_code::invalid_format,
                        "leaf entry has non-invalid child page");
            }
            else
            {
                require(is_valid_node_page(entry.child, num_pages),
                        error_code::invalid_format,
                        "internal entry child page out of range");
            }

            if(i > 0)
            {
                const Inode_entry& prev = node.entries.back();
                require(compare_physical_key(prev.key, prev.id, entry.key, entry.id) < 0,
                        error_code::invalid_format,
                        "index node entries are not strictly ordered");
            }

            node.entries.push_back(std::move(entry));
        }

        return node;
    }

    void validate_value_for_column(const value& v, const column_spec& col, bool check_max_length)
    {
        valid_value(v);
        const bool type_ok =
            (col.type == data_type::INT && std::holds_alternative<std::int32_t>(v)) ||
            (col.type == data_type::FLOAT && std::holds_alternative<double>(v)) ||
            (col.type == data_type::VARCHAR && std::holds_alternative<std::string>(v)) ||
            (col.type == data_type::DATE && std::holds_alternative<date_value>(v));
        require(type_ok, error_code::type_mismatch, "index value type does not match column type");
        if(col.type == data_type::DATE)
        {
            require(is_valid_date(std::get<date_value>(v)),
                    error_code::value_out_of_range,
                    "index date value is invalid");
        }
        if(check_max_length && col.type == data_type::VARCHAR)
        {
            require(std::get<std::string>(v).size() <= col.max_length,
                    error_code::value_out_of_range,
                    "index string value exceeds column maximum length");
        }
    }

    void validate_full_key(const index_key& key, const row_codec& codec)
    {
        const std::vector<column_spec>& cols = codec.columns();
        require(key.size() == cols.size(),
                error_code::invalid_argument,
                "index key column count does not match codec");
        for(std::size_t i = 0; i < cols.size(); ++i)
            validate_value_for_column(key[i], cols[i], true);
        // Verify full codec compatibility before touching pages.
        (void)codec.encode(key);
    }

    // ---------- Zero-allocation raw-page helpers for hot B+ tree paths ----------

    std::size_t compute_col_offsets(const std::vector<column_spec>& cols,
                                    std::size_t* offsets, std::size_t cap) noexcept
    {
        std::size_t off = (cols.size() + 7u) / 8u;
        const std::size_t n = cols.size() < cap ? cols.size() : cap;
        for(std::size_t i = 0; i < n; ++i)
        {
            offsets[i] = off;
            switch(cols[i].type)
            {
                case data_type::INT:
                case data_type::DATE:
                    off += 4;
                    break;
                case data_type::FLOAT:
                    off += 8;
                    break;
                case data_type::VARCHAR:
                    off += static_cast<std::size_t>(cols[i].max_length) + 2u;
                    break;
            }
        }
        return n;
    }

    int compare_raw_key_to_target(const std::byte* raw_key,
                                  const index_key& target,
                                  const std::vector<column_spec>& cols,
                                  const std::size_t* col_offsets)
    {
        const std::size_t bitmap_bytes = (cols.size() + 7u) / 8u;
        for(std::size_t b = 0; b < bitmap_bytes; ++b)
        {
            require(raw_key[b] == std::byte{0},
                    error_code::invalid_format,
                    "null bitmap nonzero in stored index key");
        }
        for(std::size_t i = 0; i < cols.size(); ++i)
        {
            const std::byte* ptr = raw_key + col_offsets[i];
            switch(cols[i].type)
            {
                case data_type::INT:
                {
                    const std::uint32_t bits = read_u32(ptr);
                    const std::int32_t lv = static_cast<std::int32_t>(bits);
                    const std::int32_t rv = std::get<std::int32_t>(target[i]);
                    if(lv < rv) return -1;
                    if(lv > rv) return 1;
                    break;
                }
                case data_type::DATE:
                {
                    const std::uint32_t bits = read_u32(ptr);
                    require(bits <= 0x7fffffffu, error_code::invalid_format, "corrupt date in index key");
                    const date_value lv{static_cast<std::int32_t>(bits)};
                    require(is_valid_date(lv), error_code::invalid_format, "corrupt date in index key");
                    const date_value rv = std::get<date_value>(target[i]);
                    if(lv.encoded < rv.encoded) return -1;
                    if(lv.encoded > rv.encoded) return 1;
                    break;
                }
                case data_type::FLOAT:
                {
                    const std::uint64_t bits = read_u64(ptr);
                    double lv = 0.0;
                    std::memcpy(&lv, &bits, sizeof(lv));
                    require(std::isfinite(lv), error_code::invalid_format, "non-finite float in index key");
                    const double rv = std::get<double>(target[i]);
                    if(lv < rv) return -1;
                    if(lv > rv) return 1;
                    break;
                }
                case data_type::VARCHAR:
                {
                    const std::uint16_t len = static_cast<std::uint16_t>(
                        static_cast<std::uint16_t>(ptr[0]) |
                        (static_cast<std::uint16_t>(ptr[1]) << 8));
                    require(len <= cols[i].max_length,
                            error_code::invalid_format,
                            "corrupt varchar length in index key");
                    const std::string_view lsv(reinterpret_cast<const char*>(ptr + 2), len);
                    const std::string& rsv = std::get<std::string>(target[i]);
                    const int cmp = lsv.compare(rsv);
                    if(cmp < 0) return -1;
                    if(cmp > 0) return 1;
                    break;
                }
            }
        }
        return 0;
    }

    int compare_raw_entry_to_physical(const std::byte* entry_ptr,
                                      std::uint32_t key_size,
                                      const index_key& target_key,
                                      rid target_id,
                                      const std::vector<column_spec>& cols,
                                      const std::size_t* col_offsets)
    {
        const int kc = compare_raw_key_to_target(entry_ptr, target_key, cols, col_offsets);
        if(kc != 0)
            return kc;
        rid entry_id;
        entry_id.pid = read_u64(entry_ptr + key_size);
        entry_id.sid = read_u32(entry_ptr + key_size + 8);
        if(entry_id.pid < target_id.pid) return -1;
        if(entry_id.pid > target_id.pid) return 1;
        if(entry_id.sid < target_id.sid) return -1;
        if(entry_id.sid > target_id.sid) return 1;
        return 0;
    }

    void validate_raw_header(const page& p,
                             std::uint32_t node_capacity,
                             page_id num_pages,
                             Inode_type& kind,
                             std::uint32_t& count,
                             page_id& parent,
                             page_id& prev,
                             page_id& next)
    {
        require(read_u32(p.data() + node_magic_offset) == index_node_magic,
                error_code::invalid_format,
                "invalid index node magic");
        const std::uint32_t raw_kind = read_u32(p.data() + node_kind_offset);
        require(raw_kind == static_cast<std::uint32_t>(Inode_type::leaf) ||
                raw_kind == static_cast<std::uint32_t>(Inode_type::internal) ||
                raw_kind == static_cast<std::uint32_t>(Inode_type::free),
                error_code::invalid_format,
                "unknown index node kind");
        kind = static_cast<Inode_type>(raw_kind);
        count = read_u32(p.data() + node_count_offset);
        require(read_u32(p.data() + node_reserved1_offset) == 0 &&
                read_u64(p.data() + node_reserved2_offset) == 0,
                error_code::invalid_format,
                "nonzero reserved index node header bytes");
        parent = read_u64(p.data() + node_parent_offset);
        prev = read_u64(p.data() + node_previous_offset);
        next = read_u64(p.data() + node_next_offset);
        require(count <= node_capacity,
                error_code::invalid_format,
                "index node entry count exceeds capacity");
        if(kind == Inode_type::internal)
        {
            require(parent == invalid_page_id || is_valid_node_page(parent, num_pages),
                    error_code::invalid_format,
                    "internal node parent out of range");
            require(prev == invalid_page_id && next == invalid_page_id,
                    error_code::invalid_format,
                    "internal node must not have sibling links");
        }
        else if(kind == Inode_type::leaf)
        {
            require(parent == invalid_page_id || is_valid_node_page(parent, num_pages),
                    error_code::invalid_format,
                    "leaf node parent out of range");
            require((prev == invalid_page_id || is_valid_node_page(prev, num_pages)) &&
                    (next == invalid_page_id || is_valid_node_page(next, num_pages)),
                    error_code::invalid_format,
                    "leaf node sibling link out of range");
        }
    }

    std::size_t raw_lower_bound_physical(const page& p,
                                         std::uint32_t count,
                                         std::uint32_t key_size,
                                         const index_key& key,
                                         rid id,
                                         const std::vector<column_spec>& cols,
                                         const std::size_t* col_offsets)
    {
        const std::size_t stride = static_cast<std::size_t>(key_size) + index_entry_overhead_bytes;
        std::size_t lo = 0;
        std::size_t hi = count;
        while(lo < hi)
        {
            const std::size_t mid = lo + (hi - lo) / 2;
            const std::byte* ptr = p.data() + index_node_header_bytes + mid * stride;
            if(compare_raw_entry_to_physical(ptr, key_size, key, id, cols, col_offsets) < 0)
                lo = mid + 1;
            else
                hi = mid;
        }
        return lo;
    }

    std::size_t raw_lower_bound_user_key(const page& p,
                                         std::uint32_t count,
                                         std::uint32_t key_size,
                                         const index_key& key,
                                         const std::vector<column_spec>& cols,
                                         const std::size_t* col_offsets)
    {
        const std::size_t stride = static_cast<std::size_t>(key_size) + index_entry_overhead_bytes;
        std::size_t lo = 0;
        std::size_t hi = count;
        while(lo < hi)
        {
            const std::size_t mid = lo + (hi - lo) / 2;
            const std::byte* ptr = p.data() + index_node_header_bytes + mid * stride;
            if(compare_raw_key_to_target(ptr, key, cols, col_offsets) < 0)
                lo = mid + 1;
            else
                hi = mid;
        }
        return lo;
    }

    int compare_raw_keys_pair(const std::byte* lhs,
                              const std::byte* rhs,
                              const std::vector<column_spec>& cols,
                              const std::vector<std::size_t>& col_offsets)
    {
        const std::size_t bitmap_bytes = (cols.size() + 7u) / 8u;
        for(std::size_t b = 0; b < bitmap_bytes; ++b)
        {
            require(lhs[b] == std::byte{0} && rhs[b] == std::byte{0},
                    error_code::invalid_format,
                    "null bitmap nonzero in raw index key");
        }
        for(std::size_t i = 0; i < cols.size(); ++i)
        {
            const std::byte* lp = lhs + col_offsets[i];
            const std::byte* rp = rhs + col_offsets[i];
            switch(cols[i].type)
            {
                case data_type::INT:
                {
                    const auto lv = static_cast<std::int32_t>(read_u32(lp));
                    const auto rv = static_cast<std::int32_t>(read_u32(rp));
                    if(lv < rv) return -1;
                    if(lv > rv) return 1;
                    break;
                }
                case data_type::DATE:
                {
                    const std::uint32_t lb = read_u32(lp);
                    const std::uint32_t rb = read_u32(rp);
                    require(lb <= 0x7fffffffu && rb <= 0x7fffffffu,
                            error_code::invalid_format,
                            "corrupt date in raw index key");
                    const date_value lv{static_cast<std::int32_t>(lb)};
                    const date_value rv{static_cast<std::int32_t>(rb)};
                    if(lv.encoded < rv.encoded) return -1;
                    if(lv.encoded > rv.encoded) return 1;
                    break;
                }
                case data_type::FLOAT:
                {
                    const std::uint64_t lb = read_u64(lp);
                    const std::uint64_t rb = read_u64(rp);
                    double lv = 0.0, rv = 0.0;
                    std::memcpy(&lv, &lb, sizeof(lv));
                    std::memcpy(&rv, &rb, sizeof(rv));
                    require(std::isfinite(lv) && std::isfinite(rv),
                            error_code::invalid_format,
                            "non-finite float in raw index key");
                    if(lv < rv) return -1;
                    if(lv > rv) return 1;
                    break;
                }
                case data_type::VARCHAR:
                {
                    const std::uint16_t llen = static_cast<std::uint16_t>(
                        static_cast<std::uint16_t>(lp[0]) | (static_cast<std::uint16_t>(lp[1]) << 8));
                    const std::uint16_t rlen = static_cast<std::uint16_t>(
                        static_cast<std::uint16_t>(rp[0]) | (static_cast<std::uint16_t>(rp[1]) << 8));
                    require(llen <= cols[i].max_length && rlen <= cols[i].max_length,
                            error_code::invalid_format,
                            "corrupt varchar length in raw index key");
                    const std::string_view lsv(reinterpret_cast<const char*>(lp + 2), llen);
                    const std::string_view rsv(reinterpret_cast<const char*>(rp + 2), rlen);
                    const int cmp = lsv.compare(rsv);
                    if(cmp < 0) return -1;
                    if(cmp > 0) return 1;
                    break;
                }
            }
        }
        return 0;
    }

    int compare_raw_entries_pair(const std::byte* lhs,
                                 const std::byte* rhs,
                                 std::uint32_t key_size,
                                 const std::vector<column_spec>& cols,
                                 const std::vector<std::size_t>& col_offsets)
    {
        const int kc = compare_raw_keys_pair(lhs, rhs, cols, col_offsets);
        if(kc != 0)
            return kc;
        const page_id lpid = read_u64(lhs + key_size);
        const page_id rpid = read_u64(rhs + key_size);
        if(lpid < rpid) return -1;
        if(lpid > rpid) return 1;
        const slot_id lsid = read_u32(lhs + key_size + 8);
        const slot_id rsid = read_u32(rhs + key_size + 8);
        if(lsid < rsid) return -1;
        if(lsid > rsid) return 1;
        return 0;
    }

    // Validate index_range against codec columns. Return false if the range is
    // logically contradictory (valid empty range), true if it may match entries.
    bool validate_range(const index_range& range, const row_codec& codec)
    {
        const std::vector<column_spec>& cols = codec.columns();
        require(range.equality_prefix.size() <= cols.size(),
                error_code::invalid_argument,
                "index range prefix exceeds key column count");
        for(std::size_t i = 0; i < range.equality_prefix.size(); ++i)
            validate_value_for_column(range.equality_prefix[i], cols[i], false);

        if(range.lower || range.upper)
        {
            require(range.equality_prefix.size() < cols.size(),
                    error_code::invalid_argument,
                    "index range bound has no remaining key column");
            const column_spec& bound_col = cols[range.equality_prefix.size()];
            if(range.lower)
                validate_value_for_column(range.lower->key, bound_col, false);
            if(range.upper)
                validate_value_for_column(range.upper->key, bound_col, false);
            if(range.lower && range.upper)
            {
                const int cmp = compare_index_value(range.lower->key, range.upper->key);
                if(cmp > 0 || (cmp == 0 && !(range.lower->inclusive && range.upper->inclusive)))
                    return false;
            }
        }
        return true;
    }

    // Monotonic predicate: true once entry_key reaches or passes the range's lower edge.
    bool satisfies_lower(const index_key& entry_key, const index_range& range)
    {
        const std::size_t prefix_len = range.equality_prefix.size();
        for(std::size_t i = 0; i < prefix_len; ++i)
        {
            const int cmp = compare_index_value(entry_key[i], range.equality_prefix[i]);
            if(cmp < 0)
                return false;
            if(cmp > 0)
                return true;
        }
        if(!range.lower)
            return true;
        const int cmp = compare_index_value(entry_key[prefix_len], range.lower->key);
        if(cmp < 0)
            return false;
        if(cmp > 0)
            return true;
        return range.lower->inclusive;
    }

    // Monotonic predicate: true while entry_key stays at or before the range's upper edge.
    bool satisfies_upper(const index_key& entry_key, const index_range& range)
    {
        const std::size_t prefix_len = range.equality_prefix.size();
        for(std::size_t i = 0; i < prefix_len; ++i)
        {
            const int cmp = compare_index_value(entry_key[i], range.equality_prefix[i]);
            if(cmp < 0)
                return true;
            if(cmp > 0)
                return false;
        }
        if(!range.upper)
            return true;
        const int cmp = compare_index_value(entry_key[prefix_len], range.upper->key);
        if(cmp < 0)
            return true;
        if(cmp > 0)
            return false;
        return range.upper->inclusive;
    }

    // Populate buffered matching items from one leaf node. Sets hit_upper=true if
    // any entry exceeded the range's upper bound (so subsequent leaves can be skipped).
    void collect_matching_leaf_items(const Inode& leaf, const index_range& range,
                                     std::vector<index_item>& out, bool& hit_upper)
    {
        out.clear();
        hit_upper = false;
        for(const Inode_entry& entry : leaf.entries)
        {
            if(!satisfies_lower(entry.key, range))
                continue;
            if(!satisfies_upper(entry.key, range))
            {
                hit_upper = true;
                break;
            }
            out.push_back(index_item{entry.key, entry.id});
        }
    }

    int compare_raw_col_to_value(const std::byte* ptr, const column_spec& col, const value& target)
    {
        switch(col.type)
        {
            case data_type::INT:
            {
                const auto lv = static_cast<std::int32_t>(read_u32(ptr));
                const auto rv = std::get<std::int32_t>(target);
                return lv < rv ? -1 : (lv > rv ? 1 : 0);
            }
            case data_type::DATE:
            {
                const std::uint32_t bits = read_u32(ptr);
                require(bits <= 0x7fffffffu, error_code::invalid_format, "corrupt date in index key");
                const date_value lv{static_cast<std::int32_t>(bits)};
                require(is_valid_date(lv), error_code::invalid_format, "corrupt date in index key");
                const date_value rv = std::get<date_value>(target);
                return lv.encoded < rv.encoded ? -1 : (lv.encoded > rv.encoded ? 1 : 0);
            }
            case data_type::FLOAT:
            {
                const std::uint64_t bits = read_u64(ptr);
                double lv = 0.0;
                std::memcpy(&lv, &bits, sizeof(lv));
                require(std::isfinite(lv), error_code::invalid_format, "non-finite float in index key");
                const double rv = std::get<double>(target);
                return lv < rv ? -1 : (lv > rv ? 1 : 0);
            }
            case data_type::VARCHAR:
            {
                const auto len = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(ptr[0]) | (static_cast<std::uint16_t>(ptr[1]) << 8));
                require(len <= col.max_length, error_code::invalid_format, "corrupt varchar length in index key");
                const std::string_view lsv(reinterpret_cast<const char*>(ptr + 2), len);
                const std::string& rsv = std::get<std::string>(target);
                const int cmp = lsv.compare(rsv);
                return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
            }
        }
        throw db_error(error_code::internal_error, "unexpected index column type");
    }

    bool raw_satisfies_lower(const std::byte* raw_key, const index_range& range,
                             const std::vector<column_spec>& cols, const std::size_t* col_offsets)
    {
        const std::size_t prefix_len = range.equality_prefix.size();
        for(std::size_t i = 0; i < prefix_len; ++i)
        {
            const int cmp = compare_raw_col_to_value(raw_key + col_offsets[i], cols[i], range.equality_prefix[i]);
            if(cmp < 0) return false;
            if(cmp > 0) return true;
        }
        if(!range.lower)
            return true;
        const int cmp = compare_raw_col_to_value(raw_key + col_offsets[prefix_len], cols[prefix_len], range.lower->key);
        if(cmp < 0) return false;
        if(cmp > 0) return true;
        return range.lower->inclusive;
    }

    bool raw_satisfies_upper(const std::byte* raw_key, const index_range& range,
                             const std::vector<column_spec>& cols, const std::size_t* col_offsets)
    {
        const std::size_t prefix_len = range.equality_prefix.size();
        for(std::size_t i = 0; i < prefix_len; ++i)
        {
            const int cmp = compare_raw_col_to_value(raw_key + col_offsets[i], cols[i], range.equality_prefix[i]);
            if(cmp < 0) return true;
            if(cmp > 0) return false;
        }
        if(!range.upper)
            return true;
        const int cmp = compare_raw_col_to_value(raw_key + col_offsets[prefix_len], cols[prefix_len], range.upper->key);
        if(cmp < 0) return true;
        if(cmp > 0) return false;
        return range.upper->inclusive;
    }

    void collect_matching_raw_leaf_items(const page& p, std::uint32_t count,
                                         std::uint32_t key_size, const row_codec& codec,
                                         const index_range& range,
                                         const std::vector<column_spec>& cols,
                                         const std::size_t* col_offsets,
                                         std::vector<index_item>& out, bool& hit_upper)
    {
        const std::size_t stride = static_cast<std::size_t>(key_size) + index_entry_overhead_bytes;
        const std::size_t used_bytes = index_node_header_bytes + static_cast<std::size_t>(count) * stride;
        require_zero_bytes(p, used_bytes, page_size);

        out.clear();
        hit_upper = false;
        if(count == 0)
            return;

        std::size_t lo = 0;
        if(!range.equality_prefix.empty() || range.lower.has_value())
        {
            std::size_t hi = count;
            while(lo < hi)
            {
                const std::size_t mid = lo + (hi - lo) / 2;
                const std::byte* ptr = p.data() + index_node_header_bytes + mid * stride;
                if(!raw_satisfies_lower(ptr, range, cols, col_offsets))
                    lo = mid + 1;
                else
                    hi = mid;
            }
        }

        for(std::size_t i = lo; i < count; ++i)
        {
            const std::byte* ptr = p.data() + index_node_header_bytes + i * stride;
            if(!raw_satisfies_upper(ptr, range, cols, col_offsets))
            {
                hit_upper = true;
                break;
            }
            index_item item;
            item.key = codec.decode_raw(ptr, key_size);
            require_stored_key_valid(item.key);
            item.id.pid = read_u64(ptr + key_size);
            item.id.sid = read_u32(ptr + key_size + 8);
            require(is_valid_rid_shape(item.id),
                    error_code::invalid_format,
                    "corrupt rid in index leaf entry");
            require(read_u64(ptr + key_size + 12) == invalid_page_id,
                    error_code::invalid_format,
                    "leaf entry has non-invalid child page");
            out.push_back(std::move(item));
        }
    }

}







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
             mutates their std::vector<Inode_entry> cleanly, and writes them
             back through short-lived buffer-pool page_guards.
*/


/*
    STRUCT : INDEX NODE (BTNode-STYLE IN-MEMORY MODEL)
    docs:
        In-memory representation of one IBN1 disk page. Mirrors Deng's BTNode
        so callers manipulate entries with std::vector instead of raw byte offsets.

    methods:
        is_leaf     : kind == Inode_type::leaf.
        is_internal : kind == Inode_type::internal.
        is_free     : kind == Inode_type::free.
        lower_bound : Binary search entries for the first rank r in [0, entries.size()]
                      such that compare_physical_key(entries[r], (key, id)) >= 0.
                      In internal nodes, if r == entries.size(), descend to the last
                      child (entries.size() - 1) since target exceeds all max keys.
        find_child  : Locate the rank r in an internal node where entries[r].child ==
                      child_pid, or return entries.size() if not found.

    errors:
        lower_bound assumes entries have already been validated; find_child is noexcept.
*/


[[nodiscard]] bool Inode::is_leaf() const noexcept
{
	return this->kind == Inode_type::leaf;
}

[[nodiscard]] bool Inode::is_internal() const noexcept
{
	return this->kind == Inode_type::internal;
}

[[nodiscard]] bool Inode::is_free() const noexcept
{
	return this->kind == Inode_type::free;
}


[[nodiscard]] std::size_t Inode::lower_bound(const index_key& key, rid id) const
{
	std::size_t lo = 0;
	std::size_t hi = this->entries.size();

	while(lo < hi)
	{
		std::size_t mid = lo + (hi - lo) / 2;
		if(compare_physical_key(entries[mid].key,entries[mid].id,key,id) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}

	return lo;
}


[[nodiscard]] std::size_t Inode::find_child(page_id child_pid) const noexcept
{
	decltype(auto) it = std::find_if(entries.begin(),entries.end(),[&](const Inode_entry & inode_entry){
		return inode_entry.child == child_pid;
	});

	if(it == entries.end())
		return entries.size();
	
	return it - entries.begin();
}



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

index_cursor::index_cursor(const bplus_tree& tree, index_range range,
                           page_id current_leaf, page_id next_leaf,
                           std::vector<index_item> leaf_items, std::size_t leaf_index,
                           bool exhausted) noexcept
    : tree_(&tree),
      range_(std::move(range)),
      current_leaf_(current_leaf),
      next_leaf_(next_leaf),
      leaf_items_(std::move(leaf_items)),
      leaf_index_(leaf_index),
      visited_leaves_(exhausted ? 0 : 1),
      state_(exhausted ? cursor_state::exhausted : cursor_state::active)
{
    if(state_ == cursor_state::active)
        tree_->register_cursor();
}

void index_cursor::release_registration() noexcept
{
    if(tree_ != nullptr && state_ == cursor_state::active)
        tree_->unregister_cursor();
}

index_cursor::~index_cursor() noexcept
{
    close();
}

index_cursor::index_cursor(index_cursor&& other) noexcept
    : tree_(other.tree_),
      range_(std::move(other.range_)),
      current_leaf_(other.current_leaf_),
      next_leaf_(other.next_leaf_),
      leaf_items_(std::move(other.leaf_items_)),
      leaf_index_(other.leaf_index_),
      visited_leaves_(other.visited_leaves_),
      state_(other.state_)
{
    other.tree_ = nullptr;
    other.current_leaf_ = invalid_page_id;
    other.next_leaf_ = invalid_page_id;
    other.leaf_items_.clear();
    other.leaf_index_ = 0;
    other.visited_leaves_ = 0;
    other.state_ = cursor_state::moved;
}

index_cursor& index_cursor::operator=(index_cursor&& other) noexcept
{
    if(this == &other)
        return *this;
    close();
    tree_ = other.tree_;
    range_ = std::move(other.range_);
    current_leaf_ = other.current_leaf_;
    next_leaf_ = other.next_leaf_;
    leaf_items_ = std::move(other.leaf_items_);
    leaf_index_ = other.leaf_index_;
    visited_leaves_ = other.visited_leaves_;
    state_ = other.state_;

    other.tree_ = nullptr;
    other.current_leaf_ = invalid_page_id;
    other.next_leaf_ = invalid_page_id;
    other.leaf_items_.clear();
    other.leaf_index_ = 0;
    other.visited_leaves_ = 0;
    other.state_ = cursor_state::moved;
    return *this;
}

void index_cursor::close() noexcept
{
    if(state_ == cursor_state::active)
        release_registration();
    leaf_items_.clear();
    leaf_index_ = 0;
    current_leaf_ = invalid_page_id;
    next_leaf_ = invalid_page_id;
    if(state_ != cursor_state::moved)
        state_ = cursor_state::closed;
}

bool index_cursor::active() const noexcept
{
    return state_ == cursor_state::active;
}

std::optional<index_item> index_cursor::next()
{
    if(state_ == cursor_state::exhausted)
        return std::nullopt;
    if(state_ == cursor_state::failed)
        throw db_error(error_code::invalid_argument, "cannot advance failed index cursor");
    if(state_ != cursor_state::active || tree_ == nullptr)
        throw db_error(error_code::invalid_argument, "cannot advance closed index cursor");

    while(true)
    {
        if(leaf_index_ < leaf_items_.size())
            return leaf_items_[leaf_index_++];

        if(next_leaf_ == invalid_page_id)
        {
            release_registration();
            leaf_items_.clear();
            leaf_index_ = 0;
            current_leaf_ = invalid_page_id;
            state_ = cursor_state::exhausted;
            return std::nullopt;
        }

        try
        {
            tree_->require_ready(false);
            const page_id num_pages = tree_->fm_.get_file(*tree_->fid_).get_num_pages();
            require(num_pages >= first_index_node_page + 1,
                    error_code::invalid_format,
                    "index file truncated during scan");
            const std::size_t max_leaves = static_cast<std::size_t>(num_pages - first_index_node_page);
            require(visited_leaves_ < max_leaves,
                    error_code::invalid_format,
                    "leaf chain cycle detected during index scan");

            const page_id expected_prev = current_leaf_;
            const page_id target_pid = next_leaf_;
            const std::vector<column_spec>& cols = tree_->codec_.columns();
            if(cols.size() <= 16)
            {
                std::size_t col_offsets[16];
                compute_col_offsets(cols, col_offsets, 16);
                const page_guard guard = tree_->bpm_.fetch_page(*tree_->fid_, target_pid, access_type::read);
                const page& p = *guard.view();
                Inode_type kind = Inode_type::leaf;
                std::uint32_t count = 0;
                page_id parent = invalid_page_id;
                page_id prev = invalid_page_id;
                page_id next = invalid_page_id;
                validate_raw_header(p, tree_->node_capacity_, num_pages, kind, count, parent, prev, next);
                require(kind == Inode_type::leaf,
                        error_code::invalid_format,
                        "leaf chain points to non-leaf page");
                require(prev == expected_prev,
                        error_code::invalid_format,
                        "leaf chain previous pointer mismatch");

                bool hit_upper = false;
                collect_matching_raw_leaf_items(p, count, tree_->key_size_, tree_->codec_,
                                                range_, cols, col_offsets, leaf_items_, hit_upper);
                leaf_index_ = 0;
                current_leaf_ = target_pid;
                next_leaf_ = hit_upper ? invalid_page_id : next;
                ++visited_leaves_;
                continue;
            }

            Inode leaf = tree_->read_node(target_pid);
            require(leaf.is_leaf(),
                    error_code::invalid_format,
                    "leaf chain points to non-leaf page");
            require(leaf.previous == expected_prev,
                    error_code::invalid_format,
                    "leaf chain previous pointer mismatch");

            bool hit_upper = false;
            collect_matching_leaf_items(leaf, range_, leaf_items_, hit_upper);
            leaf_index_ = 0;
            current_leaf_ = target_pid;
            next_leaf_ = hit_upper ? invalid_page_id : leaf.next;
            ++visited_leaves_;
        }
        catch(...)
        {
            release_registration();
            leaf_items_.clear();
            leaf_index_ = 0;
            current_leaf_ = invalid_page_id;
            next_leaf_ = invalid_page_id;
            state_ = cursor_state::failed;
            throw;
        }
    }
}


/*
    CLASS : BPLUS TREE — LIFECYCLE AND PAGE IO
    docs:
        Manage a disk-backed B+ tree stored in one dedicated file.
        Borrow file_manager and buffer_pool_manager; own the open file_id handle.

    capacity:
        natural_capacity(key_size) = floor((page_size - 48) / (key_size + 20)).
        Reject key_size == 0 or natural_capacity < Inode_min_capacity (4).
        Optional test override node_capacity must satisfy:
            Inode_min_capacity <= node_capacity <= natural_capacity(key_size).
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

[[nodiscard]] std::uint32_t bplus_tree::natural_capacity(std::uint32_t key_size)
{
	require(key_size != 0,error_code::invalid_argument,"invalid key size");
	
	std::size_t entry_bytes = (std::size_t)key_size + index_entry_overhead_bytes;
	std::size_t cap = (page_size - index_node_header_bytes) / entry_bytes;

	require(cap >= Inode_min_capacity,error_code::value_out_of_range,"index node id underflow");

	return (std::uint32_t)cap;
}


uint32_t bplus_tree::min_entries() const noexcept
{
	return (node_capacity_ + 1u)/2u;
}

void bplus_tree::register_cursor() const noexcept
{
    ++active_cursors_;
}

void bplus_tree::unregister_cursor() const noexcept
{
    if(active_cursors_ > 0)
        --active_cursors_;
}

void bplus_tree::require_ready(bool for_mutation) const
{
    require(state_ == tree_state::ready && fid_.has_value(),
            state_ == tree_state::failed ? error_code::invalid_format : error_code::invalid_argument,
            state_ == tree_state::failed ? "bplus_tree is in failed state" : "bplus_tree is closed");
    if(for_mutation)
    {
        require(active_cursors_ == 0,
                error_code::resource_busy,
                "cannot mutate bplus_tree while index cursors are active");
    }
}

index_meta bplus_tree::read_meta(bool check_reserved) const
{
    const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
    require(num_pages >= first_index_node_page + 1,
            error_code::invalid_format,
            "index file has fewer than 3 pages");
    const page_guard guard = bpm_.fetch_page(*fid_, index_meta_page, access_type::read);
    return decode_meta_page(*guard.view(), key_size_, num_pages, check_reserved);
}

void bplus_tree::write_meta(const index_meta& meta, bool zero_tail)
{
    page_guard guard = bpm_.fetch_page(*fid_, index_meta_page, access_type::write);
    encode_meta_page(*guard.get(), meta, zero_tail);
}

Inode bplus_tree::read_node(page_id pid) const
{
    const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
    require(is_valid_node_page(pid, num_pages),
            error_code::invalid_format,
            "index node page_id out of range");
    const page_guard guard = bpm_.fetch_page(*fid_, pid, access_type::read);
    return decode_node_page(*guard.view(), codec_, node_capacity_, num_pages);
}

void bplus_tree::write_node(page_id pid, const Inode& node)
{
    const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
    require(is_valid_node_page(pid, num_pages),
            error_code::internal_error,
            "write_node target page_id out of range");
    page_guard guard = bpm_.fetch_page(*fid_, pid, access_type::write);
    encode_node_page(*guard.get(), node, codec_, node_capacity_);
}

void bplus_tree::adopt_children(page_id parent_pid, const std::vector<Inode_entry>& entries)
{
    for(const Inode_entry& entry : entries)
    {
        Inode child = read_node(entry.child);
        require(!child.is_free(),
                error_code::invalid_format,
                "internal entry points to free page during re-parenting");
        child.parent = parent_pid;
        write_node(entry.child, child);
    }
}

page_id bplus_tree::allocate_node_page(index_meta& meta)
{
    if(meta.free_head != invalid_page_id)
    {
        const page_id reused = meta.free_head;
        Inode free_node = read_node(reused);
        require(free_node.is_free(),
                error_code::invalid_format,
                "free_head points to non-free index page");
        meta.free_head = free_node.next;
        return reused;
    }

    page_guard guard = bpm_.new_page(*fid_);
    const page_id pid = guard.page_no();
    require(pid >= first_index_node_page,
            error_code::internal_error,
            "allocated index page has reserved page_id");
    return pid;
}

void bplus_tree::recycle_node_page(index_meta& meta, page_id pid)
{
    Inode free_node;
    free_node.kind = Inode_type::free;
    free_node.parent = invalid_page_id;
    free_node.previous = invalid_page_id;
    free_node.next = meta.free_head;
    write_node(pid, free_node);
    meta.free_head = pid;
}

void bplus_tree::initialize(file_manager& fm, buffer_pool_manager& bpm,
                            const std::filesystem::path& path,
                            const row_codec& codec,
                            bplus_tree_options options)
{
    require(!path.empty() && path.native().find('\0') == std::string::npos,
            error_code::invalid_argument,
            "index file path must not be empty");
    const std::uint32_t key_size = codec.record_size();
    const std::uint32_t max_cap = natural_capacity(key_size);
    std::uint32_t capacity = max_cap;
    if(options.node_capacity.has_value())
    {
        require(*options.node_capacity >= Inode_min_capacity && *options.node_capacity <= max_cap,
                error_code::invalid_argument,
                "configured index node_capacity is out of range");
        capacity = *options.node_capacity;
    }

    const std::string path_str = path.string();
    fm.create_file(path_str);
    std::optional<file_id> fid;
    try
    {
        fid = fm.open_file(path_str);
        require(fm.get_file(*fid).get_num_pages() == 1,
                error_code::invalid_argument,
                "cannot initialize non-empty index file");

        {
            page_guard meta_guard = bpm.new_page(*fid);
            require(meta_guard.page_no() == index_meta_page,
                    error_code::internal_error,
                    "unexpected index metadata page number");
            index_meta meta;
            meta.key_size = key_size;
            meta.node_capacity = capacity;
            meta.root = first_index_node_page;
            meta.first_leaf = first_index_node_page;
            meta.free_head = invalid_page_id;
            meta.entry_count = 0;
            encode_meta_page(*meta_guard.get(), meta, true);
        }

        {
            page_guard root_guard = bpm.new_page(*fid);
            require(root_guard.page_no() == first_index_node_page,
                    error_code::internal_error,
                    "unexpected index root leaf page number");
            Inode empty_root;
            empty_root.kind = Inode_type::leaf;
            empty_root.parent = invalid_page_id;
            empty_root.previous = invalid_page_id;
            empty_root.next = invalid_page_id;
            encode_node_page(*root_guard.get(), empty_root, codec, capacity);
        }

        bpm.close_file(*fid);
        fid.reset();
    }
    catch(...)
    {
        if(fid)
        {
            try
            {
                bpm.close_file(*fid);
            }
            catch(...)
            {
            }
        }
        try
        {
            fm.remove_file(path_str);
        }
        catch(...)
        {
        }
        throw;
    }
}

bplus_tree::bplus_tree(file_manager& fm, buffer_pool_manager& bpm,
                       std::filesystem::path path, row_codec codec)
    : fm_(fm),
      bpm_(bpm),
      path_(std::move(path)),
      codec_(std::move(codec))
{
    require(!path_.empty() && path_.native().find('\0') == std::string::npos,
            error_code::invalid_argument,
            "index file path must not be empty");
    key_size_ = codec_.record_size();
    (void)natural_capacity(key_size_);

    fid_ = fm_.open_file(path_.string());
    try
    {
        const index_meta meta = read_meta(true);
        node_capacity_ = meta.node_capacity;

        const Inode root_node = read_node(meta.root);
        require(!root_node.is_free(),
                error_code::invalid_format,
                "index root page is marked free");
        require(root_node.parent == invalid_page_id,
                error_code::invalid_format,
                "index root page has non-invalid parent");
        if(root_node.is_internal())
        {
            require(root_node.entries.size() >= 2,
                    error_code::invalid_format,
                    "internal index root must have at least two children");
        }
        else
        {
            require(meta.first_leaf == meta.root &&
                    root_node.previous == invalid_page_id &&
                    root_node.next == invalid_page_id,
                    error_code::invalid_format,
                    "single-leaf root metadata mismatch");
        }

        if(meta.first_leaf != meta.root)
        {
            const Inode first = read_node(meta.first_leaf);
            require(first.is_leaf() && first.previous == invalid_page_id,
                    error_code::invalid_format,
                    "invalid index first_leaf page");
        }

        state_ = tree_state::ready;
    }
    catch(...)
    {
        if(fid_)
        {
            try
            {
                bpm_.close_file(*fid_);
            }
            catch(...)
            {
            }
            fid_.reset();
        }
        state_ = tree_state::closed;
        throw;
    }
}

bplus_tree::~bplus_tree() noexcept
{
    try
    {
        close();
    }
    catch(...)
    {
        std::fprintf(stderr, "[WARN] Failed to close bplus_tree '%s'.\n",
                     path_.string().c_str());
    }
}

void bplus_tree::close()
{
    if(state_ == tree_state::closed && !fid_)
        return;
    require(active_cursors_ == 0,
            error_code::resource_busy,
            "cannot close bplus_tree while index cursors are active");
    const std::optional<file_id> target = fid_;
    fid_.reset();
    state_ = tree_state::closed;
    if(target)
        bpm_.close_file(*target);
}

bool bplus_tree::is_open() const noexcept
{
    return fid_.has_value() && state_ != tree_state::closed;
}

std::uint32_t bplus_tree::key_size() const noexcept
{
    return key_size_;
}

std::uint32_t bplus_tree::node_capacity() const noexcept
{
    return node_capacity_;
}

const row_codec& bplus_tree::codec() const noexcept
{
    return codec_;
}

std::uint64_t bplus_tree::entry_count() const
{
    require_ready(false);
    return read_meta().entry_count;
}

void bplus_tree::for_each_raw_key(const std::function<void(const std::byte*, std::uint32_t)>& fn) const
{
    require_ready(false);
    const index_meta meta = read_meta();
    if(meta.entry_count == 0)
        return;

    const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
    const std::size_t max_leaves = static_cast<std::size_t>(num_pages - first_index_node_page);
    const std::size_t stride = static_cast<std::size_t>(key_size_) + index_entry_overhead_bytes;

    page_id curr_pid = meta.first_leaf;
    page_id expected_prev = invalid_page_id;
    for(std::size_t hops = 0; curr_pid != invalid_page_id; ++hops)
    {
        require(hops < max_leaves, error_code::invalid_format, "leaf chain cycle during raw scan");
        const page_guard guard = bpm_.fetch_page(*fid_, curr_pid, access_type::read);
        const page& p = *guard.view();
        Inode_type kind = Inode_type::leaf;
        std::uint32_t count = 0;
        page_id parent = invalid_page_id;
        page_id prev = invalid_page_id;
        page_id next = invalid_page_id;
        validate_raw_header(p, node_capacity_, num_pages, kind, count, parent, prev, next);
        require(kind == Inode_type::leaf && prev == expected_prev,
                error_code::invalid_format,
                "broken leaf chain during raw scan");
        for(std::uint32_t i = 0; i < count; ++i)
            fn(p.data() + index_node_header_bytes + i * stride, key_size_);
        expected_prev = curr_pid;
        curr_pid = next;
    }
}

void bplus_tree::bulk_load_empty(const std::function<bool(std::byte* key_out, rid& rid_out)>& next_item)
{
    require_ready(true);
    index_meta meta = read_meta();
    require(meta.entry_count == 0 &&
            meta.root == first_index_node_page &&
            meta.first_leaf == first_index_node_page &&
            meta.free_head == invalid_page_id,
            error_code::invalid_argument,
            "bulk_load_empty requires a brand-new empty bplus_tree");

    const std::vector<column_spec>& cols = codec_.columns();
    std::vector<std::size_t> col_offsets(cols.size(), 0);
    {
        std::size_t off = (cols.size() + 7u) / 8u;
        for(std::size_t i = 0; i < cols.size(); ++i)
        {
            col_offsets[i] = off;
            switch(cols[i].type)
            {
                case data_type::INT:
                case data_type::DATE:
                    off += 4;
                    break;
                case data_type::FLOAT:
                    off += 8;
                    break;
                case data_type::VARCHAR:
                    off += static_cast<std::size_t>(cols[i].max_length) + 2u;
                    break;
            }
        }
    }

    const std::size_t stride = static_cast<std::size_t>(key_size_) + index_entry_overhead_bytes;
    const std::uint32_t target = (node_capacity_ >= 20u)
        ? std::max<std::uint32_t>(min_entries(), (node_capacity_ * 95u) / 100u)
        : node_capacity_;

    auto write_raw_node_page = [&](page_id pid, Inode_type kind, page_id parent,
                                   page_id prev, page_id next,
                                   const std::byte* entries_data, std::uint32_t count)
    {
        page_guard guard = bpm_.fetch_page(*fid_, pid, access_type::write);
        page& p = *guard.get();
        write_u32(p.data() + node_magic_offset, index_node_magic);
        write_u32(p.data() + node_kind_offset, static_cast<std::uint32_t>(kind));
        write_u32(p.data() + node_count_offset, count);
        write_u32(p.data() + node_reserved1_offset, 0);
        write_u64(p.data() + node_parent_offset, parent);
        write_u64(p.data() + node_previous_offset, prev);
        write_u64(p.data() + node_next_offset, next);
        write_u64(p.data() + node_reserved2_offset, 0);
        const std::size_t payload_bytes = static_cast<std::size_t>(count) * stride;
        if(payload_bytes > 0)
            std::memcpy(p.data() + index_node_header_bytes, entries_data, payload_bytes);
        const std::size_t used = index_node_header_bytes + payload_bytes;
        if(used < page_size)
            std::memset(p.data() + used, 0, page_size - used);
    };

    auto alloc_fresh_page = [&](bool reuse_first_leaf) -> page_id
    {
        if(reuse_first_leaf)
            return first_index_node_page;
        page_guard g = bpm_.new_page(*fid_);
        const page_id pid = g.page_no();
        require(pid >= first_index_node_page, error_code::internal_error, "invalid allocated index page");
        return pid;
    };

    std::vector<std::byte> prev_buf(static_cast<std::size_t>(node_capacity_) * stride);
    std::vector<std::byte> curr_buf(static_cast<std::size_t>(node_capacity_) * stride);
    std::uint32_t prev_count = 0;
    std::uint32_t curr_count = 0;
    bool has_prev = false;

    std::vector<std::byte> last_seen(stride);
    bool has_last_seen = false;
    std::uint64_t total_entries = 0;

    bool used_first_leaf = false;
    page_id prev_leaf_pid = invalid_page_id;
    std::vector<std::byte> parent_level;
    std::uint64_t parent_count = 0;

    auto flush_leaf = [&](const std::byte* data, std::uint32_t count)
    {
        const page_id pid = alloc_fresh_page(!used_first_leaf);
        used_first_leaf = true;
        if(prev_leaf_pid != invalid_page_id)
        {
            page_guard pg = bpm_.fetch_page(*fid_, prev_leaf_pid, access_type::write);
            write_u64(pg.get()->data() + node_next_offset, pid);
        }
        write_raw_node_page(pid, Inode_type::leaf, invalid_page_id, prev_leaf_pid, invalid_page_id, data, count);
        prev_leaf_pid = pid;

        const std::size_t old_sz = parent_level.size();
        parent_level.resize(old_sz + stride);
        std::memcpy(parent_level.data() + old_sz, data + static_cast<std::size_t>(count - 1) * stride, stride);
        write_u64(parent_level.data() + old_sz + key_size_ + 12, pid);
        ++parent_count;
    };

    std::vector<std::byte> item_key(key_size_);
    rid item_rid;
    try
    {
        while(next_item(item_key.data(), item_rid))
        {
            valid_rid(item_rid);
            if(curr_count == target)
            {
                if(has_prev)
                    flush_leaf(prev_buf.data(), prev_count);
                prev_buf.swap(curr_buf);
                prev_count = curr_count;
                has_prev = true;
                curr_count = 0;
            }
            std::byte* dst = curr_buf.data() + static_cast<std::size_t>(curr_count) * stride;
            std::memcpy(dst, item_key.data(), key_size_);
            write_u64(dst + key_size_, item_rid.pid);
            write_u32(dst + key_size_ + 8, item_rid.sid);
            write_u64(dst + key_size_ + 12, invalid_page_id);

            if(has_last_seen)
            {
                require(compare_raw_entries_pair(last_seen.data(), dst, key_size_, cols, col_offsets) < 0,
                        error_code::internal_error,
                        "bulk_load_empty input is not strictly ordered");
            }
            std::memcpy(last_seen.data(), dst, stride);
            has_last_seen = true;

            ++curr_count;
            ++total_entries;
        }

        if(total_entries == 0)
            return;

        if(has_prev)
        {
            if(curr_count == 0)
            {
                flush_leaf(prev_buf.data(), prev_count);
            }
            else if(curr_count < min_entries())
            {
                const std::uint32_t total = prev_count + curr_count;
                if(total <= node_capacity_)
                {
                    std::memcpy(prev_buf.data() + static_cast<std::size_t>(prev_count) * stride,
                                curr_buf.data(), static_cast<std::size_t>(curr_count) * stride);
                    flush_leaf(prev_buf.data(), total);
                }
                else
                {
                    std::vector<std::byte> combined(static_cast<std::size_t>(total) * stride);
                    std::memcpy(combined.data(), prev_buf.data(), static_cast<std::size_t>(prev_count) * stride);
                    std::memcpy(combined.data() + static_cast<std::size_t>(prev_count) * stride,
                                curr_buf.data(), static_cast<std::size_t>(curr_count) * stride);
                    const std::uint32_t left_n = total / 2u;
                    const std::uint32_t right_n = total - left_n;
                    flush_leaf(combined.data(), left_n);
                    flush_leaf(combined.data() + static_cast<std::size_t>(left_n) * stride, right_n);
                }
            }
            else
            {
                flush_leaf(prev_buf.data(), prev_count);
                flush_leaf(curr_buf.data(), curr_count);
            }
        }
        else
        {
            flush_leaf(curr_buf.data(), curr_count);
        }

        // Build internal levels bottom-up until a single root remains.
        while(parent_count > 1)
        {
            std::vector<std::byte> next_level;
            std::uint64_t next_count = 0;

            auto flush_internal = [&](const std::byte* data, std::uint32_t count)
            {
                const page_id pid = alloc_fresh_page(false);
                write_raw_node_page(pid, Inode_type::internal, invalid_page_id,
                                    invalid_page_id, invalid_page_id, data, count);
                for(std::uint32_t i = 0; i < count; ++i)
                {
                    const page_id child_pid = read_u64(data + static_cast<std::size_t>(i) * stride + key_size_ + 12);
                    page_guard cg = bpm_.fetch_page(*fid_, child_pid, access_type::write);
                    write_u64(cg.get()->data() + node_parent_offset, pid);
                }
                const std::size_t old_sz = next_level.size();
                next_level.resize(old_sz + stride);
                std::memcpy(next_level.data() + old_sz, data + static_cast<std::size_t>(count - 1) * stride, stride);
                write_u64(next_level.data() + old_sz + key_size_ + 12, pid);
                ++next_count;
            };

            prev_count = 0;
            curr_count = 0;
            has_prev = false;

            for(std::uint64_t i = 0; i < parent_count; ++i)
            {
                if(curr_count == target)
                {
                    if(has_prev)
                        flush_internal(prev_buf.data(), prev_count);
                    prev_buf.swap(curr_buf);
                    prev_count = curr_count;
                    has_prev = true;
                    curr_count = 0;
                }
                std::memcpy(curr_buf.data() + static_cast<std::size_t>(curr_count) * stride,
                            parent_level.data() + static_cast<std::size_t>(i) * stride,
                            stride);
                ++curr_count;
            }

            if(has_prev)
            {
                if(curr_count == 0)
                {
                    flush_internal(prev_buf.data(), prev_count);
                }
                else if(curr_count < min_entries())
                {
                    const std::uint32_t total = prev_count + curr_count;
                    if(total <= node_capacity_)
                    {
                        std::memcpy(prev_buf.data() + static_cast<std::size_t>(prev_count) * stride,
                                    curr_buf.data(), static_cast<std::size_t>(curr_count) * stride);
                        flush_internal(prev_buf.data(), total);
                    }
                    else
                    {
                        std::vector<std::byte> combined(static_cast<std::size_t>(total) * stride);
                        std::memcpy(combined.data(), prev_buf.data(), static_cast<std::size_t>(prev_count) * stride);
                        std::memcpy(combined.data() + static_cast<std::size_t>(prev_count) * stride,
                                    curr_buf.data(), static_cast<std::size_t>(curr_count) * stride);
                        const std::uint32_t left_n = total / 2u;
                        const std::uint32_t right_n = total - left_n;
                        flush_internal(combined.data(), left_n);
                        flush_internal(combined.data() + static_cast<std::size_t>(left_n) * stride, right_n);
                    }
                }
                else
                {
                    flush_internal(prev_buf.data(), prev_count);
                    flush_internal(curr_buf.data(), curr_count);
                }
            }
            else
            {
                flush_internal(curr_buf.data(), curr_count);
            }

            parent_level.swap(next_level);
            parent_count = next_count;
        }

        meta.root = read_u64(parent_level.data() + key_size_ + 12);
        meta.first_leaf = first_index_node_page;
        meta.entry_count = total_entries;
        write_meta(meta);
    }
    catch(...)
    {
        if(used_first_leaf)
            state_ = tree_state::failed;
        throw;
    }
}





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

page_id bplus_tree::find_leaf(const index_meta& meta, const index_key& key, rid id) const
{
    const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
    const std::size_t max_steps = static_cast<std::size_t>(num_pages - first_index_node_page);
    const std::vector<column_spec>& cols = codec_.columns();
    if(cols.size() <= 16)
    {
        std::size_t col_offsets[16];
        compute_col_offsets(cols, col_offsets, 16);
        const std::size_t stride = static_cast<std::size_t>(key_size_) + index_entry_overhead_bytes;

        page_id curr_pid = meta.root;
        page_id expected_parent = invalid_page_id;
        for(std::size_t step = 0; step < max_steps; ++step)
        {
            const page_guard guard = bpm_.fetch_page(*fid_, curr_pid, access_type::read);
            const page& p = *guard.view();
            Inode_type kind = Inode_type::leaf;
            std::uint32_t count = 0;
            page_id parent = invalid_page_id;
            page_id prev = invalid_page_id;
            page_id next = invalid_page_id;
            validate_raw_header(p, node_capacity_, num_pages, kind, count, parent, prev, next);
            require(kind != Inode_type::free,
                    error_code::invalid_format,
                    "tree descent reached free page");
            require(parent == expected_parent,
                    error_code::invalid_format,
                    "parent pointer mismatch during tree descent");
            if(kind == Inode_type::leaf)
                return curr_pid;

            require(count > 0,
                    error_code::invalid_format,
                    "internal node has zero entries");
            std::size_t r = raw_lower_bound_physical(p, count, key_size_, key, id, cols, col_offsets);
            if(r == count)
                r = count - 1;
            const std::byte* chosen = p.data() + index_node_header_bytes + r * stride;
            const page_id child_pid = read_u64(chosen + key_size_ + 12);
            require(is_valid_node_page(child_pid, num_pages),
                    error_code::invalid_format,
                    "internal entry child page out of range");
            expected_parent = curr_pid;
            curr_pid = child_pid;
        }
        throw db_error(error_code::invalid_format, "cycle detected during B+ tree descent");
    }

    page_id curr_pid = meta.root;
    page_id expected_parent = invalid_page_id;
    for(std::size_t step = 0; step < max_steps; ++step)
    {
        Inode node = read_node(curr_pid);
        require(!node.is_free(),
                error_code::invalid_format,
                "tree descent reached free page");
        require(node.parent == expected_parent,
                error_code::invalid_format,
                "parent pointer mismatch during tree descent");
        if(node.is_leaf())
            return curr_pid;

        require(!node.entries.empty(),
                error_code::invalid_format,
                "internal node has zero entries");
        std::size_t r = node.lower_bound(key, id);
        if(r == node.entries.size())
            r = node.entries.size() - 1;
        expected_parent = curr_pid;
        curr_pid = node.entries[r].child;
    }

    throw db_error(error_code::invalid_format, "cycle detected during B+ tree descent");
}

bool bplus_tree::contains(const index_key& key) const
{
    require_ready(false);
    validate_full_key(key, codec_);

    const std::vector<column_spec>& cols = codec_.columns();
    if(cols.size() <= 16)
    {
        const index_meta meta = read_meta();
        if(meta.entry_count == 0)
            return false;

        std::size_t col_offsets[16];
        compute_col_offsets(cols, col_offsets, 16);
        const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
        const std::size_t max_steps = static_cast<std::size_t>(num_pages - first_index_node_page);
        const std::size_t stride = static_cast<std::size_t>(key_size_) + index_entry_overhead_bytes;

        page_id curr_pid = meta.root;
        page_id expected_parent = invalid_page_id;
        for(std::size_t step = 0; step < max_steps; ++step)
        {
            const page_guard guard = bpm_.fetch_page(*fid_, curr_pid, access_type::read);
            const page& p = *guard.view();
            Inode_type kind = Inode_type::leaf;
            std::uint32_t count = 0;
            page_id parent = invalid_page_id;
            page_id prev = invalid_page_id;
            page_id next = invalid_page_id;
            validate_raw_header(p, node_capacity_, num_pages, kind, count, parent, prev, next);
            require(kind != Inode_type::free,
                    error_code::invalid_format,
                    "tree descent reached free page");
            require(parent == expected_parent,
                    error_code::invalid_format,
                    "parent pointer mismatch during contains");
            if(kind == Inode_type::leaf)
            {
                const std::size_t r = raw_lower_bound_user_key(p, count, key_size_, key, cols, col_offsets);
                if(r < count)
                {
                    const std::byte* ptr = p.data() + index_node_header_bytes + r * stride;
                    return compare_raw_key_to_target(ptr, key, cols, col_offsets) == 0;
                }
                return false;
            }
            require(count > 0, error_code::invalid_format, "internal node has zero entries");
            const std::size_t r = raw_lower_bound_user_key(p, count, key_size_, key, cols, col_offsets);
            if(r == count)
                return false;
            const std::byte* chosen = p.data() + index_node_header_bytes + r * stride;
            const page_id child_pid = read_u64(chosen + key_size_ + 12);
            require(is_valid_node_page(child_pid, num_pages),
                    error_code::invalid_format,
                    "internal entry child page out of range");
            expected_parent = curr_pid;
            curr_pid = child_pid;
        }
        throw db_error(error_code::invalid_format, "cycle detected during B+ tree contains");
    }

    index_range range;
    range.equality_prefix = key;
    index_cursor cursor = scan(std::move(range));
    return cursor.next().has_value();
}

bool bplus_tree::contains(const index_key& key, rid id) const
{
    require_ready(false);
    validate_full_key(key, codec_);
    valid_rid(id);

    const index_meta meta = read_meta();
    const page_id leaf_pid = find_leaf(meta, key, id);
    const std::vector<column_spec>& cols = codec_.columns();
    if(cols.size() <= 16)
    {
        std::size_t col_offsets[16];
        compute_col_offsets(cols, col_offsets, 16);
        const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
        const std::size_t stride = static_cast<std::size_t>(key_size_) + index_entry_overhead_bytes;
        const page_guard guard = bpm_.fetch_page(*fid_, leaf_pid, access_type::read);
        const page& p = *guard.view();
        Inode_type kind = Inode_type::leaf;
        std::uint32_t count = 0;
        page_id parent = invalid_page_id;
        page_id prev = invalid_page_id;
        page_id next = invalid_page_id;
        validate_raw_header(p, node_capacity_, num_pages, kind, count, parent, prev, next);
        require(kind == Inode_type::leaf, error_code::invalid_format, "expected leaf node");
        const std::size_t r = raw_lower_bound_physical(p, count, key_size_, key, id, cols, col_offsets);
        if(r >= count)
            return false;
        const std::byte* ptr = p.data() + index_node_header_bytes + r * stride;
        return compare_raw_entry_to_physical(ptr, key_size_, key, id, cols, col_offsets) == 0;
    }

    const Inode leaf = read_node(leaf_pid);
    const std::size_t r = leaf.lower_bound(key, id);
    return r < leaf.entries.size() &&
           compare_physical_key(leaf.entries[r].key, leaf.entries[r].id, key, id) == 0;
}

std::vector<rid> bplus_tree::find(const index_key& key) const
{
    require_ready(false);
    validate_full_key(key, codec_);

    index_range range;
    range.equality_prefix = key;
    index_cursor cursor = scan(std::move(range));
    std::vector<rid> result;
    while(std::optional<index_item> item = cursor.next())
        result.push_back(item->id);
    return result;
}

index_cursor bplus_tree::scan(index_range range) const
{
    require_ready(false);
    if(!validate_range(range, codec_))
        return index_cursor(*this, std::move(range), invalid_page_id, invalid_page_id, {}, 0, true);

    const index_meta meta = read_meta();
    if(meta.entry_count == 0)
        return index_cursor(*this, std::move(range), invalid_page_id, invalid_page_id, {}, 0, true);

    const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
    const std::size_t max_steps = static_cast<std::size_t>(num_pages - first_index_node_page);
    const std::vector<column_spec>& cols = codec_.columns();

    // Zero-allocation raw-page fast path for range scans (up to 16 key columns).
    if(cols.size() <= 16)
    {
        std::size_t col_offsets[16];
        compute_col_offsets(cols, col_offsets, 16);
        const std::size_t stride = static_cast<std::size_t>(key_size_) + index_entry_overhead_bytes;

        page_id curr_pid = invalid_page_id;
        page_id next_pid_val = invalid_page_id;
        std::vector<index_item> items;
        bool hit_upper = false;

        if(range.equality_prefix.empty() && !range.lower)
        {
            curr_pid = meta.first_leaf;
            const page_guard guard = bpm_.fetch_page(*fid_, curr_pid, access_type::read);
            const page& p = *guard.view();
            Inode_type kind = Inode_type::leaf;
            std::uint32_t count = 0;
            page_id parent = invalid_page_id;
            page_id prev = invalid_page_id;
            validate_raw_header(p, node_capacity_, num_pages, kind, count, parent, prev, next_pid_val);
            require(kind == Inode_type::leaf && prev == invalid_page_id,
                    error_code::invalid_format,
                    "invalid first_leaf during index scan");
            collect_matching_raw_leaf_items(p, count, key_size_, codec_, range, cols, col_offsets, items, hit_upper);
        }
        else
        {
            page_id pid = meta.root;
            page_id expected_parent = invalid_page_id;
            bool reached_leaf = false;
            for(std::size_t step = 0; step < max_steps; ++step)
            {
                const page_guard guard = bpm_.fetch_page(*fid_, pid, access_type::read);
                const page& p = *guard.view();
                Inode_type kind = Inode_type::leaf;
                std::uint32_t count = 0;
                page_id parent = invalid_page_id;
                page_id prev = invalid_page_id;
                page_id next = invalid_page_id;
                validate_raw_header(p, node_capacity_, num_pages, kind, count, parent, prev, next);
                require(kind != Inode_type::free,
                        error_code::invalid_format,
                        "range scan reached free page");
                require(parent == expected_parent,
                        error_code::invalid_format,
                        "parent pointer mismatch during range scan");
                if(kind == Inode_type::leaf)
                {
                    curr_pid = pid;
                    next_pid_val = next;
                    collect_matching_raw_leaf_items(p, count, key_size_, codec_, range, cols, col_offsets, items, hit_upper);
                    reached_leaf = true;
                    break;
                }

                require(count > 0,
                        error_code::invalid_format,
                        "internal node has zero entries during range scan");
                std::size_t lo = 0;
                std::size_t hi = count;
                while(lo < hi)
                {
                    const std::size_t mid = lo + (hi - lo) / 2;
                    const std::byte* ptr = p.data() + index_node_header_bytes + mid * stride;
                    if(!raw_satisfies_lower(ptr, range, cols, col_offsets))
                        lo = mid + 1;
                    else
                        hi = mid;
                }
                if(lo == count)
                    return index_cursor(*this, std::move(range), invalid_page_id, invalid_page_id, {}, 0, true);
                const page_id child_pid = read_u64(p.data() + index_node_header_bytes + lo * stride + key_size_ + 12);
                require(is_valid_node_page(child_pid, num_pages),
                        error_code::invalid_format,
                        "internal entry child page out of range");
                expected_parent = pid;
                pid = child_pid;
            }
            require(reached_leaf,
                    error_code::invalid_format,
                    "cycle detected during range scan descent");
        }

        std::size_t leaf_hops = 1;
        while(true)
        {
            if(!items.empty())
            {
                const page_id next_pid = hit_upper ? invalid_page_id : next_pid_val;
                return index_cursor(*this, std::move(range), curr_pid, next_pid, std::move(items), 0, false);
            }
            if(hit_upper || next_pid_val == invalid_page_id)
                return index_cursor(*this, std::move(range), invalid_page_id, invalid_page_id, {}, 0, true);

            require(leaf_hops < max_steps,
                    error_code::invalid_format,
                    "leaf chain cycle detected during initial range scan");
            const page_id prev_pid = curr_pid;
            curr_pid = next_pid_val;
            const page_guard guard = bpm_.fetch_page(*fid_, curr_pid, access_type::read);
            const page& p = *guard.view();
            Inode_type kind = Inode_type::leaf;
            std::uint32_t count = 0;
            page_id parent = invalid_page_id;
            page_id prev = invalid_page_id;
            validate_raw_header(p, node_capacity_, num_pages, kind, count, parent, prev, next_pid_val);
            require(kind == Inode_type::leaf && prev == prev_pid,
                    error_code::invalid_format,
                    "broken leaf chain during range scan");
            collect_matching_raw_leaf_items(p, count, key_size_, codec_, range, cols, col_offsets, items, hit_upper);
            ++leaf_hops;
        }
    }

    page_id curr_pid = invalid_page_id;
    Inode leaf;
    if(range.equality_prefix.empty() && !range.lower)
    {
        curr_pid = meta.first_leaf;
        leaf = read_node(curr_pid);
        require(leaf.is_leaf() && leaf.previous == invalid_page_id,
                error_code::invalid_format,
                "invalid first_leaf during index scan");
    }
    else
    {
        page_id pid = meta.root;
        page_id expected_parent = invalid_page_id;
        bool reached_leaf = false;
        for(std::size_t step = 0; step < max_steps; ++step)
        {
            Inode node = read_node(pid);
            require(!node.is_free(),
                    error_code::invalid_format,
                    "range scan reached free page");
            require(node.parent == expected_parent,
                    error_code::invalid_format,
                    "parent pointer mismatch during range scan");
            if(node.is_leaf())
            {
                curr_pid = pid;
                leaf = std::move(node);
                reached_leaf = true;
                break;
            }

            require(!node.entries.empty(),
                    error_code::invalid_format,
                    "internal node has zero entries during range scan");
            // Find the first child whose maximum key satisfies the lower edge.
            std::size_t lo = 0;
            std::size_t hi = node.entries.size();
            while(lo < hi)
            {
                const std::size_t mid = lo + (hi - lo) / 2;
                if(!satisfies_lower(node.entries[mid].key, range))
                    lo = mid + 1;
                else
                    hi = mid;
            }
            if(lo == node.entries.size())
            {
                // Even the largest key in the entire tree is below the lower bound.
                return index_cursor(*this, std::move(range), invalid_page_id, invalid_page_id, {}, 0, true);
            }
            expected_parent = pid;
            pid = node.entries[lo].child;
        }
        require(reached_leaf,
                error_code::invalid_format,
                "cycle detected during range scan descent");
    }

    // Buffer the first leaf containing matching entries, advancing if needed.
    std::vector<index_item> items;
    bool hit_upper = false;
    std::size_t leaf_hops = 1;
    while(true)
    {
        collect_matching_leaf_items(leaf, range, items, hit_upper);
        if(!items.empty())
        {
            const page_id next_pid = hit_upper ? invalid_page_id : leaf.next;
            return index_cursor(*this, std::move(range), curr_pid, next_pid, std::move(items), 0, false);
        }
        if(hit_upper || leaf.next == invalid_page_id)
            return index_cursor(*this, std::move(range), invalid_page_id, invalid_page_id, {}, 0, true);

        require(leaf_hops < max_steps,
                error_code::invalid_format,
                "leaf chain cycle detected during initial range scan");
        const page_id prev_pid = curr_pid;
        curr_pid = leaf.next;
        leaf = read_node(curr_pid);
        require(leaf.is_leaf() && leaf.previous == prev_pid,
                error_code::invalid_format,
                "broken leaf chain during range scan");
        ++leaf_hops;
    }
}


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

void bplus_tree::refresh_max_key(page_id child_pid, const Inode_entry& new_max)
{
    const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
    const std::size_t max_steps = static_cast<std::size_t>(num_pages - first_index_node_page);

    page_id curr_pid = child_pid;
    Inode_entry propagated = new_max;
    Inode curr = read_node(curr_pid);
    page_id parent_pid = curr.parent;

    for(std::size_t step = 0; parent_pid != invalid_page_id; ++step)
    {
        require(step < max_steps,
                error_code::invalid_format,
                "parent cycle detected while refreshing max key");
        Inode parent = read_node(parent_pid);
        require(parent.is_internal(),
                error_code::invalid_format,
                "child parent pointer targets non-internal node");
        const std::size_t r = parent.find_child(curr_pid);
        require(r < parent.entries.size(),
                error_code::invalid_format,
                "child page missing from parent entries");

        parent.entries[r].key = propagated.key;
        parent.entries[r].id = propagated.id;
        parent.entries[r].child = curr_pid;
        write_node(parent_pid, parent);

        if(r + 1 < parent.entries.size())
            return;

        curr_pid = parent_pid;
        propagated = parent.entries.back();
        parent_pid = parent.parent;
    }
}

void bplus_tree::solve_overflow(index_meta& meta, page_id pid, Inode overflowed)
{
    while(true)
    {
        const std::size_t split = overflowed.entries.size() / 2;
        const page_id right_pid = allocate_node_page(meta);

        Inode right;
        right.kind = overflowed.kind;
        right.parent = overflowed.parent;
        right.previous = invalid_page_id;
        right.next = invalid_page_id;
        right.entries.reserve(overflowed.entries.size() - split);
        for(std::size_t i = split; i < overflowed.entries.size(); ++i)
            right.entries.push_back(std::move(overflowed.entries[i]));
        overflowed.entries.resize(split);

        if(overflowed.is_leaf())
        {
            const page_id old_next = overflowed.next;
            right.previous = pid;
            right.next = old_next;
            overflowed.next = right_pid;
            if(old_next != invalid_page_id)
            {
                Inode next_leaf = read_node(old_next);
                require(next_leaf.is_leaf() && next_leaf.previous == pid,
                        error_code::invalid_format,
                        "broken leaf previous link during split");
                next_leaf.previous = right_pid;
                write_node(old_next, next_leaf);
            }
        }
        else
        {
            adopt_children(right_pid, right.entries);
        }

        Inode_entry left_max = overflowed.entries.back();
        left_max.child = pid;
        Inode_entry right_max = right.entries.back();
        right_max.child = right_pid;

        if(overflowed.parent == invalid_page_id)
        {
            const page_id new_root_pid = allocate_node_page(meta);
            overflowed.parent = new_root_pid;
            right.parent = new_root_pid;
            write_node(pid, overflowed);
            write_node(right_pid, right);

            Inode new_root;
            new_root.kind = Inode_type::internal;
            new_root.parent = invalid_page_id;
            new_root.entries.reserve(2);
            new_root.entries.push_back(std::move(left_max));
            new_root.entries.push_back(std::move(right_max));
            write_node(new_root_pid, new_root);

            meta.root = new_root_pid;
            return;
        }

        const page_id parent_pid = overflowed.parent;
        write_node(pid, overflowed);
        write_node(right_pid, right);

        Inode parent = read_node(parent_pid);
        require(parent.is_internal(),
                error_code::invalid_format,
                "parent of split node is not internal");
        const std::size_t r = parent.find_child(pid);
        require(r < parent.entries.size(),
                error_code::invalid_format,
                "split node missing from parent entries");

        parent.entries[r] = std::move(left_max);
        parent.entries.insert(parent.entries.begin() + static_cast<std::ptrdiff_t>(r + 1),
                              std::move(right_max));

        if(parent.entries.size() <= node_capacity_)
        {
            write_node(parent_pid, parent);
            if(r + 2 == parent.entries.size() && parent.parent != invalid_page_id)
                refresh_max_key(parent_pid, parent.entries.back());
            return;
        }

        pid = parent_pid;
        overflowed = std::move(parent);
    }
}

void bplus_tree::insert(const index_key& key, rid id)
{
    require_ready(true);
    const std::vector<column_spec>& cols = codec_.columns();
    require(key.size() == cols.size(),
            error_code::invalid_argument,
            "index key column count does not match codec");
    for(std::size_t i = 0; i < cols.size(); ++i)
        validate_value_for_column(key[i], cols[i], true);
    const record_bytes encoded_key = codec_.encode(key);
    valid_rid(id);

    index_meta meta = read_meta();
    const page_id leaf_pid = find_leaf(meta, key, id);

    // Zero-allocation in-place fast path when leaf does not overflow.
    if(cols.size() <= 16)
    {
        std::size_t col_offsets[16];
        compute_col_offsets(cols, col_offsets, 16);
        const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
        const std::size_t stride = static_cast<std::size_t>(key_size_) + index_entry_overhead_bytes;

        bool did_fast_insert = false;
        bool need_refresh_max = false;
        page_id leaf_parent = invalid_page_id;
        {
            page_guard guard = bpm_.fetch_page(*fid_, leaf_pid, access_type::write);
            const page& cp = *guard.view();
            Inode_type kind = Inode_type::leaf;
            std::uint32_t count = 0;
            page_id prev = invalid_page_id;
            page_id next = invalid_page_id;
            validate_raw_header(cp, node_capacity_, num_pages, kind, count, leaf_parent, prev, next);
            require(kind == Inode_type::leaf, error_code::invalid_format, "expected leaf node on insert");
            if(count < node_capacity_)
            {
                const std::size_t r = raw_lower_bound_physical(cp, count, key_size_, key, id, cols, col_offsets);
                if(r < count)
                {
                    const std::byte* ptr = cp.data() + index_node_header_bytes + r * stride;
                    if(compare_raw_entry_to_physical(ptr, key_size_, key, id, cols, col_offsets) == 0)
                        throw db_error(error_code::internal_error, "duplicate physical index entry");
                }

                // Physical mutation begins.
                try
                {
                    page& p = *guard.get();
                    std::byte* slot_ptr = p.data() + index_node_header_bytes + r * stride;
                    if(r < count)
                        std::memmove(slot_ptr + stride, slot_ptr, (count - r) * stride);
                    std::memcpy(slot_ptr, encoded_key.data(), key_size_);
                    write_u64(slot_ptr + key_size_, id.pid);
                    write_u32(slot_ptr + key_size_ + 8, id.sid);
                    write_u64(slot_ptr + key_size_ + 12, invalid_page_id);
                    write_u32(p.data() + node_count_offset, count + 1);
                    did_fast_insert = true;
                    need_refresh_max = (r == count && leaf_parent != invalid_page_id);
                }
                catch(...)
                {
                    state_ = tree_state::failed;
                    throw;
                }
            }
        }

        if(did_fast_insert)
        {
            try
            {
                if(need_refresh_max)
                {
                    const std::size_t max_steps = static_cast<std::size_t>(num_pages - first_index_node_page);
                    page_id curr_pid = leaf_pid;
                    page_id parent_pid = leaf_parent;
                    for(std::size_t step = 0; parent_pid != invalid_page_id; ++step)
                    {
                        require(step < max_steps,
                                error_code::invalid_format,
                                "parent cycle detected while refreshing max key");
                        page_guard pguard = bpm_.fetch_page(*fid_, parent_pid, access_type::write);
                        const page& cpp = *pguard.view();
                        Inode_type pkind = Inode_type::internal;
                        std::uint32_t pcount = 0;
                        page_id grand_parent = invalid_page_id;
                        page_id pprev = invalid_page_id;
                        page_id pnext = invalid_page_id;
                        validate_raw_header(cpp, node_capacity_, num_pages, pkind, pcount, grand_parent, pprev, pnext);
                        require(pkind == Inode_type::internal,
                                error_code::invalid_format,
                                "child parent pointer targets non-internal node");
                        std::size_t r = pcount;
                        for(std::size_t i = pcount; i-- > 0;)
                        {
                            const std::byte* eptr = cpp.data() + index_node_header_bytes + i * stride;
                            if(read_u64(eptr + key_size_ + 12) == curr_pid)
                            {
                                r = i;
                                break;
                            }
                        }
                        require(r < pcount,
                                error_code::invalid_format,
                                "child page missing from parent entries");
                        page& pp = *pguard.get();
                        std::byte* eptr = pp.data() + index_node_header_bytes + r * stride;
                        std::memcpy(eptr, encoded_key.data(), key_size_);
                        write_u64(eptr + key_size_, id.pid);
                        write_u32(eptr + key_size_ + 8, id.sid);

                        if(r + 1 < pcount)
                            break;
                        curr_pid = parent_pid;
                        parent_pid = grand_parent;
                    }
                }
                ++meta.entry_count;
                write_meta(meta);
                return;
            }
            catch(...)
            {
                state_ = tree_state::failed;
                throw;
            }
        }
    }

    Inode leaf = read_node(leaf_pid);
    const std::size_t r = leaf.lower_bound(key, id);
    if(r < leaf.entries.size() &&
       compare_physical_key(leaf.entries[r].key, leaf.entries[r].id, key, id) == 0)
    {
        throw db_error(error_code::internal_error, "duplicate physical index entry");
    }

    Inode_entry inserted;
    inserted.key = key;
    inserted.id = id;
    inserted.child = invalid_page_id;
    leaf.entries.reserve(leaf.entries.size() + 1);
    leaf.entries.insert(leaf.entries.begin() + static_cast<std::ptrdiff_t>(r),
                        std::move(inserted));

    try
    {
        if(leaf.entries.size() <= node_capacity_)
        {
            write_node(leaf_pid, leaf);
            if(r + 1 == leaf.entries.size() && leaf.parent != invalid_page_id)
                refresh_max_key(leaf_pid, leaf.entries.back());
        }
        else
        {
            solve_overflow(meta, leaf_pid, std::move(leaf));
        }

        ++meta.entry_count;
        write_meta(meta);
    }
    catch(...)
    {
        state_ = tree_state::failed;
        throw;
    }
}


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

void bplus_tree::borrow_from_left(page_id parent_pid, Inode& parent,
                                  std::size_t child_rank, page_id left_pid, Inode& left,
                                  page_id curr_pid, Inode& curr)
{
    Inode_entry moved = std::move(left.entries.back());
    left.entries.pop_back();
    curr.entries.insert(curr.entries.begin(), std::move(moved));

    if(curr.is_internal())
    {
        Inode child = read_node(curr.entries.front().child);
        require(!child.is_free() && child.parent == left_pid,
                error_code::invalid_format,
                "borrowed child parent mismatch during left borrow");
        child.parent = curr_pid;
        write_node(curr.entries.front().child, child);
    }

    parent.entries[child_rank - 1].key = left.entries.back().key;
    parent.entries[child_rank - 1].id = left.entries.back().id;
    parent.entries[child_rank - 1].child = left_pid;

    parent.entries[child_rank].key = curr.entries.back().key;
    parent.entries[child_rank].id = curr.entries.back().id;
    parent.entries[child_rank].child = curr_pid;

    write_node(left_pid, left);
    write_node(curr_pid, curr);
    write_node(parent_pid, parent);
}

void bplus_tree::borrow_from_right(page_id parent_pid, Inode& parent,
                                   std::size_t child_rank, page_id curr_pid, Inode& curr,
                                   page_id right_pid, Inode& right)
{
    Inode_entry moved = std::move(right.entries.front());
    right.entries.erase(right.entries.begin());
    curr.entries.push_back(std::move(moved));

    if(curr.is_internal())
    {
        Inode child = read_node(curr.entries.back().child);
        require(!child.is_free() && child.parent == right_pid,
                error_code::invalid_format,
                "borrowed child parent mismatch during right borrow");
        child.parent = curr_pid;
        write_node(curr.entries.back().child, child);
    }

    parent.entries[child_rank].key = curr.entries.back().key;
    parent.entries[child_rank].id = curr.entries.back().id;
    parent.entries[child_rank].child = curr_pid;

    parent.entries[child_rank + 1].key = right.entries.back().key;
    parent.entries[child_rank + 1].id = right.entries.back().id;
    parent.entries[child_rank + 1].child = right_pid;

    write_node(curr_pid, curr);
    write_node(right_pid, right);
    write_node(parent_pid, parent);
}

void bplus_tree::merge_siblings(index_meta& meta, page_id parent_pid, Inode& parent,
                                std::size_t left_rank, page_id left_pid, Inode& left,
                                page_id right_pid, Inode& right)
{
    const std::size_t old_left_size = left.entries.size();
    left.entries.reserve(old_left_size + right.entries.size());
    for(Inode_entry& entry : right.entries)
        left.entries.push_back(std::move(entry));
    right.entries.clear();

    if(left.is_leaf())
    {
        left.next = right.next;
        if(right.next != invalid_page_id)
        {
            Inode next_leaf = read_node(right.next);
            require(next_leaf.is_leaf() && next_leaf.previous == right_pid,
                    error_code::invalid_format,
                    "broken leaf previous link during merge");
            next_leaf.previous = left_pid;
            write_node(right.next, next_leaf);
        }
    }
    else
    {
        for(std::size_t i = old_left_size; i < left.entries.size(); ++i)
        {
            const page_id child_pid = left.entries[i].child;
            Inode child = read_node(child_pid);
            require(!child.is_free() && child.parent == right_pid,
                    error_code::invalid_format,
                    "merged child parent mismatch");
            child.parent = left_pid;
            write_node(child_pid, child);
        }
    }

    write_node(left_pid, left);
    recycle_node_page(meta, right_pid);

    parent.entries[left_rank].key = left.entries.back().key;
    parent.entries[left_rank].id = left.entries.back().id;
    parent.entries[left_rank].child = left_pid;
    parent.entries.erase(parent.entries.begin() + static_cast<std::ptrdiff_t>(left_rank + 1));
    write_node(parent_pid, parent);

    if(parent.parent != invalid_page_id && left_rank + 1 == parent.entries.size())
        refresh_max_key(parent_pid, parent.entries.back());
}

void bplus_tree::solve_underflow(index_meta& meta, page_id pid)
{
    while(true)
    {
        Inode curr = read_node(pid);
        if(curr.parent == invalid_page_id)
        {
            if(curr.is_internal() && curr.entries.size() == 1)
            {
                const page_id sole_child_pid = curr.entries[0].child;
                Inode sole_child = read_node(sole_child_pid);
                require(!sole_child.is_free() && sole_child.parent == pid,
                        error_code::invalid_format,
                        "root shrinkage child parent mismatch");
                sole_child.parent = invalid_page_id;
                write_node(sole_child_pid, sole_child);
                meta.root = sole_child_pid;
                recycle_node_page(meta, pid);
            }
            return;
        }

        if(curr.entries.size() >= min_entries())
            return;

        const page_id parent_pid = curr.parent;
        Inode parent = read_node(parent_pid);
        require(parent.is_internal(),
                error_code::invalid_format,
                "underflowing node parent is not internal");
        const std::size_t r = parent.find_child(pid);
        require(r < parent.entries.size(),
                error_code::invalid_format,
                "underflowing node missing from parent entries");

        // Case 1: borrow from left sibling under the same parent.
        page_id left_pid = invalid_page_id;
        Inode left;
        if(r > 0)
        {
            left_pid = parent.entries[r - 1].child;
            left = read_node(left_pid);
            require(left.kind == curr.kind && left.parent == parent_pid,
                    error_code::invalid_format,
                    "left sibling metadata mismatch");
            if(left.entries.size() > min_entries())
            {
                borrow_from_left(parent_pid, parent, r, left_pid, left, pid, curr);
                return;
            }
        }

        // Case 2: borrow from right sibling under the same parent.
        page_id right_pid = invalid_page_id;
        Inode right;
        if(r + 1 < parent.entries.size())
        {
            right_pid = parent.entries[r + 1].child;
            right = read_node(right_pid);
            require(right.kind == curr.kind && right.parent == parent_pid,
                    error_code::invalid_format,
                    "right sibling metadata mismatch");
            if(right.entries.size() > min_entries())
            {
                borrow_from_right(parent_pid, parent, r, pid, curr, right_pid, right);
                return;
            }
        }

        // Case 3: merge with an adjacent sibling (always keep left, recycle right).
        if(r > 0)
        {
            merge_siblings(meta, parent_pid, parent, r - 1, left_pid, left, pid, curr);
        }
        else
        {
            require(r + 1 < parent.entries.size(),
                    error_code::invalid_format,
                    "internal parent has no sibling for merge");
            merge_siblings(meta, parent_pid, parent, r, pid, curr, right_pid, right);
        }

        pid = parent_pid;
    }
}

bool bplus_tree::erase(const index_key& key, rid id)
{
    require_ready(true);
    validate_full_key(key, codec_);
    valid_rid(id);

    index_meta meta = read_meta();
    const page_id leaf_pid = find_leaf(meta, key, id);
    Inode leaf = read_node(leaf_pid);
    const std::size_t r = leaf.lower_bound(key, id);
    if(r == leaf.entries.size() ||
       compare_physical_key(leaf.entries[r].key, leaf.entries[r].id, key, id) != 0)
    {
        return false;
    }

    require(meta.entry_count > 0,
            error_code::invalid_format,
            "index metadata entry_count is zero while erasing existing entry");

    const bool removed_max = (r + 1 == leaf.entries.size());
    leaf.entries.erase(leaf.entries.begin() + static_cast<std::ptrdiff_t>(r));

    try
    {
        write_node(leaf_pid, leaf);
        if(leaf.parent != invalid_page_id)
        {
            if(removed_max && !leaf.entries.empty())
                refresh_max_key(leaf_pid, leaf.entries.back());
            if(leaf.entries.size() < min_entries())
                solve_underflow(meta, leaf_pid);
        }

        --meta.entry_count;
        write_meta(meta);
        return true;
    }
    catch(...)
    {
        state_ = tree_state::failed;
        throw;
    }
}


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

void bplus_tree::check_tree() const
{
    require_ready(false);
    const page_id num_pages = fm_.get_file(*fid_).get_num_pages();
    require(num_pages >= first_index_node_page + 1,
            error_code::invalid_format,
            "index file truncated");
    const index_meta meta = read_meta(true);

    std::unordered_set<page_id> tree_pages;
    std::vector<page_id> dfs_leaves;
    std::optional<std::size_t> leaf_depth;
    std::optional<Inode_entry> prev_leaf_entry;
    std::uint64_t total_leaf_entries = 0;

    std::function<std::optional<Inode_entry>(page_id, page_id, std::size_t)> verify_subtree =
        [&](page_id pid, page_id expected_parent, std::size_t depth) -> std::optional<Inode_entry>
    {
        require(is_valid_node_page(pid, num_pages),
                error_code::invalid_format,
                "tree references out-of-range page");
        require(tree_pages.insert(pid).second,
                error_code::invalid_format,
                "cycle or shared page in B+ tree");

        const Inode node = read_node(pid);
        require(!node.is_free(),
                error_code::invalid_format,
                "tree references free page");
        require(node.parent == expected_parent,
                error_code::invalid_format,
                "node parent pointer mismatch");

        if(node.is_leaf())
        {
            if(!leaf_depth.has_value())
                leaf_depth = depth;
            else
                require(*leaf_depth == depth,
                        error_code::invalid_format,
                        "leaves are not at uniform depth");

            if(expected_parent != invalid_page_id)
            {
                require(node.entries.size() >= min_entries(),
                        error_code::invalid_format,
                        "non-root leaf underflow");
            }

            for(const Inode_entry& entry : node.entries)
            {
                if(prev_leaf_entry.has_value())
                {
                    require(compare_physical_key(prev_leaf_entry->key, prev_leaf_entry->id,
                                                 entry.key, entry.id) < 0,
                            error_code::invalid_format,
                            "leaf entries are not globally strictly increasing");
                }
                prev_leaf_entry = entry;
            }

            total_leaf_entries += node.entries.size();
            dfs_leaves.push_back(pid);
            if(node.entries.empty())
                return std::nullopt;
            return node.entries.back();
        }

        if(expected_parent == invalid_page_id)
        {
            require(node.entries.size() >= 2,
                    error_code::invalid_format,
                    "internal root must have at least two children");
        }
        else
        {
            require(node.entries.size() >= min_entries(),
                    error_code::invalid_format,
                    "non-root internal node underflow");
        }

        for(const Inode_entry& entry : node.entries)
        {
            const std::optional<Inode_entry> child_max = verify_subtree(entry.child, pid, depth + 1);
            require(child_max.has_value(),
                    error_code::invalid_format,
                    "internal node points to empty leaf");
            require(compare_physical_key(entry.key, entry.id,
                                         child_max->key, child_max->id) == 0,
                    error_code::invalid_format,
                    "internal max physical key does not match child subtree max");
        }

        return node.entries.back();
    };

    (void)verify_subtree(meta.root, invalid_page_id, 0);
    require(total_leaf_entries == meta.entry_count,
            error_code::invalid_format,
            "metadata entry_count does not match leaf total");
    require(!dfs_leaves.empty() && dfs_leaves.front() == meta.first_leaf,
            error_code::invalid_format,
            "metadata first_leaf does not match leftmost DFS leaf");

    // Verify doubly-linked leaf chain matches DFS leaf sequence exactly.
    page_id curr_leaf = meta.first_leaf;
    page_id prev_leaf = invalid_page_id;
    std::size_t leaf_idx = 0;
    while(curr_leaf != invalid_page_id)
    {
        require(leaf_idx < dfs_leaves.size() && curr_leaf == dfs_leaves[leaf_idx],
                error_code::invalid_format,
                "leaf chain does not match tree leaf order");
        const Inode node = read_node(curr_leaf);
        require(node.is_leaf() && node.previous == prev_leaf,
                error_code::invalid_format,
                "leaf chain previous link mismatch");
        prev_leaf = curr_leaf;
        curr_leaf = node.next;
        ++leaf_idx;
    }
    require(leaf_idx == dfs_leaves.size(),
            error_code::invalid_format,
            "leaf chain ended before visiting all leaves");

    // Verify free list is cycle-free, disjoint from tree_pages, and contains only free nodes.
    std::unordered_set<page_id> free_pages;
    page_id curr_free = meta.free_head;
    while(curr_free != invalid_page_id)
    {
        require(is_valid_node_page(curr_free, num_pages),
                error_code::invalid_format,
                "free list references out-of-range page");
        require(tree_pages.count(curr_free) == 0,
                error_code::invalid_format,
                "page appears in both B+ tree and free list");
        require(free_pages.insert(curr_free).second,
                error_code::invalid_format,
                "cycle detected in index free list");
        const Inode node = read_node(curr_free);
        require(node.is_free(),
                error_code::invalid_format,
                "non-free page found in index free list");
        curr_free = node.next;
    }

    const std::size_t expected_node_pages = static_cast<std::size_t>(num_pages - first_index_node_page);
    require(tree_pages.size() + free_pages.size() == expected_node_pages,
            error_code::invalid_format,
            "orphaned page detected in index file");
}

} // namespace db
