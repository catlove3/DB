#pragma once

#include <db/common/types.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace db
{

namespace bloom_detail
{

inline std::uint64_t splitmix64(std::uint64_t x) noexcept
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

inline std::uint64_t hash_bytes(const void* data, std::size_t len, std::uint64_t seed = 0) noexcept
{
    const auto* ptr = static_cast<const unsigned char*>(data);
    std::uint64_t h = seed ^ (static_cast<std::uint64_t>(len) * 0x9e3779b97f4a7c15ULL);
    while(len >= 8)
    {
        std::uint64_t k = 0;
        std::memcpy(&k, ptr, sizeof(k));
        h ^= splitmix64(k);
        h = (h << 27) | (h >> 37);
        h = h * 5 + 0x52dce729ULL;
        ptr += 8;
        len -= 8;
    }
    std::uint64_t tail = 0;
    for(std::size_t i = 0; i < len; ++i)
        tail |= static_cast<std::uint64_t>(ptr[i]) << (8u * i);
    if(len > 0)
        h ^= splitmix64(tail);
    return splitmix64(h);
}

inline std::uint64_t hash_value(const value& v, std::uint64_t seed = 0) noexcept
{
    const std::uint64_t tag = static_cast<std::uint64_t>(v.index());
    std::uint64_t h = splitmix64(seed ^ (tag * 0x9e3779b97f4a7c15ULL));
    if(const auto* i = std::get_if<std::int32_t>(&v))
        return splitmix64(h ^ static_cast<std::uint64_t>(static_cast<std::uint32_t>(*i)));
    if(const auto* d = std::get_if<double>(&v))
    {
        const double canon = (*d == 0.0) ? 0.0 : *d;
        std::uint64_t bits = 0;
        std::memcpy(&bits, &canon, sizeof(bits));
        return splitmix64(h ^ bits);
    }
    if(const auto* s = std::get_if<std::string>(&v))
        return hash_bytes(s->data(), s->size(), h);
    if(const auto* dt = std::get_if<date_value>(&v))
        return splitmix64(h ^ static_cast<std::uint64_t>(static_cast<std::uint32_t>(dt->encoded)));
    return h;
}

} // namespace bloom_detail

// Cache-line Split-Block Bloom Filter (SBBF):
// Every lookup touches exactly one 64-byte (512-bit = 8 x uint64_t) block, setting/testing
// one bit in each of the 8 lanes (~0.3% FPR at 12 bits/key, ~0.8% FPR at 10 bits/key).
class blocked_bloom_filter
{
private:
    struct alignas(64) block
    {
        std::array<std::uint64_t, 8> words{};
    };

    std::vector<block> blocks_;
    std::size_t block_mask_ = 0;
    std::uint64_t count_ = 0;

    static void compute_masks(std::uint64_t h, std::uint64_t masks[8]) noexcept
    {
        const std::uint64_t m1 = bloom_detail::splitmix64(h ^ 0x243f6a8885a308d3ULL);
        const std::uint64_t m2 = bloom_detail::splitmix64(h ^ 0x13198a2e03707344ULL);
        masks[0] = std::uint64_t{1} << (m1 & 63u);
        masks[1] = std::uint64_t{1} << ((m1 >> 8) & 63u);
        masks[2] = std::uint64_t{1} << ((m1 >> 16) & 63u);
        masks[3] = std::uint64_t{1} << ((m1 >> 24) & 63u);
        masks[4] = std::uint64_t{1} << (m2 & 63u);
        masks[5] = std::uint64_t{1} << ((m2 >> 8) & 63u);
        masks[6] = std::uint64_t{1} << ((m2 >> 16) & 63u);
        masks[7] = std::uint64_t{1} << ((m2 >> 24) & 63u);
    }

public:
    blocked_bloom_filter() = default;

    // Allocate a power-of-two number of 64-byte blocks targeting bits_per_key, capped by max_bytes.
    explicit blocked_bloom_filter(std::size_t expected_keys,
                                  std::size_t max_bytes = 2 * 1024 * 1024,
                                  std::size_t bits_per_key = 12)
    {
        reset(expected_keys, max_bytes, bits_per_key);
    }

    void reset(std::size_t expected_keys,
               std::size_t max_bytes = 2 * 1024 * 1024,
               std::size_t bits_per_key = 12)
    {
        const std::size_t safe_max_blocks = std::max<std::size_t>(1, max_bytes / sizeof(block));
        const std::size_t desired_bits = std::max<std::size_t>(512, expected_keys * std::max<std::size_t>(8, bits_per_key));
        const std::size_t desired_blocks = (desired_bits + 511u) / 512u;
        std::size_t num_blocks = 1;
        while(num_blocks < desired_blocks && (num_blocks << 1) <= safe_max_blocks)
            num_blocks <<= 1;
        blocks_.assign(num_blocks, block{});
        block_mask_ = num_blocks - 1;
        count_ = 0;
    }

    [[nodiscard]] bool empty() const noexcept { return blocks_.empty(); }
    [[nodiscard]] std::size_t memory_bytes() const noexcept { return blocks_.size() * sizeof(block); }
    [[nodiscard]] std::uint64_t inserted_count() const noexcept { return count_; }

    void insert_hash(std::uint64_t h) noexcept
    {
        if(blocks_.empty())
            return;
        const std::uint64_t mixed = bloom_detail::splitmix64(h);
        block& b = blocks_[static_cast<std::size_t>(mixed) & block_mask_];
        std::uint64_t masks[8];
        compute_masks(mixed, masks);
        for(std::size_t i = 0; i < 8; ++i)
            b.words[i] |= masks[i];
        ++count_;
    }

    [[nodiscard]] bool might_contain_hash(std::uint64_t h) const noexcept
    {
        if(blocks_.empty())
            return true;
        const std::uint64_t mixed = bloom_detail::splitmix64(h);
        const block& b = blocks_[static_cast<std::size_t>(mixed) & block_mask_];
        std::uint64_t masks[8];
        compute_masks(mixed, masks);
        std::uint64_t hit = 1;
        for(std::size_t i = 0; i < 8; ++i)
            hit &= ((b.words[i] & masks[i]) != 0 ? std::uint64_t{1} : std::uint64_t{0});
        return hit != 0;
    }

    void insert_value(const value& v) noexcept
    {
        insert_hash(bloom_detail::hash_value(v));
    }

    [[nodiscard]] bool might_contain_value(const value& v) const noexcept
    {
        return might_contain_hash(bloom_detail::hash_value(v));
    }

    void insert_bytes(const void* data, std::size_t len) noexcept
    {
        insert_hash(bloom_detail::hash_bytes(data, len));
    }

    [[nodiscard]] bool might_contain_bytes(const void* data, std::size_t len) const noexcept
    {
        return might_contain_hash(bloom_detail::hash_bytes(data, len));
    }
};

} // namespace db
