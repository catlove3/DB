#pragma once

#include<db/common/types.h>
#include<optional>

namespace db
{
class file_manager;
class buffer_pool_manager;

class record_file;
class record_scan;

class record_page_helper
{
private:
    friend class record_file;
    friend class record_scan;
    static void check_page(const page & p);
    static void assess(const page & p,slot_id id,bool should_exist);
    static void get_offset_and_resid(slot_id slot,slot_id & byte_offset,slot_id& bit_offset) noexcept;
    static std::size_t get_record_offset(const page & p,slot_id slot) noexcept;
    static std::optional<slot_id> find_free(const page & p) noexcept;
    static bool occupied_validated(const page& p, slot_id slot);
    static record_bytes read_validated(const page& p, slot_id slot);
    static std::optional<slot_id> insert_validated(page& p, const record_bytes& bytes);
    static void update_validated(page& p, slot_id slot, const record_bytes& bytes);
    static void erase_validated(page& p, slot_id slot);
public:
    static void clear(page&p);
    static slot_id capacity(slot_id record_size);
    static void init(page& p, slot_id record_size);
    static void validate(const page& p,std::uint32_t expected_record_size);
    static slot_id record_count(const page& p);
    static bool occupied(const page& p, slot_id slot);
    static std::optional<slot_id> first_free(const page& p);
    static record_bytes read(const page& p, slot_id slot);
    static std::optional<slot_id> insert(page& p,const record_bytes& bytes);
    static void update(page& p,slot_id slot,const record_bytes& bytes);
    static void erase(page& p, slot_id slot);
};

class record_scan;

class record_file {
private:
    friend class record_scan;

    file_manager& fm_;
    buffer_pool_manager& bpm_;
    file_id fid_;

    std::uint32_t record_size_;
    std::uint32_t slots_per_page_;

    #pragma pack(push,1)
    struct meta_data{
        uint32_t rm;
        uint32_t v;
        uint32_t rs;
        uint32_t ns;
        uint64_t nfp;
        uint64_t tr;
        meta_data(uint32_t _rs,uint32_t _ns,uint64_t _nfp = invalid_page_id,uint64_t _tr = 0);
    };
    #pragma pack(pop)

    static void encode(
        page & p,
        const meta_data& md
    ) noexcept;

    meta_data decode(
        const page & p,
        bool check_reserved = false
    )const;

    meta_data decode()const;

public:
    static void initialize(
        file_manager& fm,
        buffer_pool_manager& bpm,
        file_id fid,
        std::uint32_t record_size
    );

    record_file(
        file_manager& fm,
        buffer_pool_manager& bpm,
        file_id fid
    );

    std::uint32_t record_size() const noexcept;
    std::uint64_t record_count() const;

    rid insert(const record_bytes& bytes);

    record_bytes get(rid id) const;
    void update(rid id, const record_bytes& bytes);
    void erase(rid id);

    record_scan scan() const;

    record_file(const record_file&) = delete;
    record_file& operator=(const record_file&) = delete;
    record_file(record_file&&) = delete;
    record_file& operator=(record_file&&) = delete;
};

class record_scan {
private:
    enum class scan_state {
        active,
        exhausted,
        failed,
        moved
    };

    const record_file* file_ = nullptr;

    page_id next_page_ = first_record_data_page;
    slot_id next_slot_ = 0;

    page_id end_page_ = first_record_data_page;

    page_id buffered_page_ = invalid_page_id;
    std::vector<slot_id> buffered_slots_;
    std::vector<std::byte> buffered_bytes_;
    std::size_t buffered_pos_ = 0;

    scan_state state_ = scan_state::active;

    bool refill_page();

public:
    explicit record_scan(const record_file& file);

    std::optional<scan_item> next();
    // Zero-copy advance: data_out points into the scan's internal page buffer
    // (valid until the next call to next()/next_raw() or scan destruction).
    bool next_raw(rid& id_out, const std::byte*& data_out);

    record_scan(const record_scan&) = delete;
    record_scan& operator=(const record_scan&) = delete;

    record_scan(record_scan&& other) noexcept;
    record_scan& operator=(record_scan&&) = delete;
};

struct column_spec {
    data_type type;

    // Maximum VARCHAR bytes; numeric columns require 0.
    std::uint32_t max_length = 0;

    bool nullable = true;
};

class row_codec {
private:
    std::vector<column_spec> columns_;
    std::vector<std::uint32_t> offsets_;
    std::uint32_t record_size_;
public:
    explicit row_codec(std::vector<column_spec> columns);

    std::uint32_t record_size() const noexcept;
    const std::vector<column_spec>& columns() const noexcept;

    record_bytes encode(const row& values) const;

    row decode(const record_bytes& bytes) const;
    row decode_raw(const std::byte* data, std::size_t len) const;
    void validate_raw_header(const std::byte* data, std::size_t len) const;
    value decode_column_raw(const std::byte* data, std::size_t len, std::size_t col_idx) const;
};
};
