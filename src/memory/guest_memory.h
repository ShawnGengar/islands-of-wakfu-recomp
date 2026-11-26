#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <windows.h>

namespace wakfu {

class GuestMemory {
public:
    static constexpr size_t kGuestSpaceSize = 0x100000000ULL;   // 4 GB
    static constexpr size_t kReservationSize = 0x100010000ULL;  // 4 GB + 64 KB guard
    static constexpr uint32_t kPageSize = 4096;
    static constexpr size_t kNumPages = kGuestSpaceSize / kPageSize;
    static constexpr size_t kBitmapWords = kNumPages / 64U;

    GuestMemory() = default;
    ~GuestMemory();

    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    bool initialize();
    void shutdown();

    bool commit(uint32_t guest_va, size_t size, uint32_t win_protect = PAGE_READWRITE);
    bool decommit(uint32_t guest_va, size_t size);
    bool is_committed(uint32_t guest_va, size_t size = 1) const;
    bool has_aliased_views() const noexcept { return using_aliased_views_; }

    uint8_t* base() const noexcept { return base_; }

    uint8_t* translate(uint32_t guest_va) noexcept {
        return base_ + static_cast<size_t>(guest_va);
    }

    const uint8_t* translate(uint32_t guest_va) const noexcept {
        return base_ + static_cast<size_t>(guest_va);
    }

    uint8_t read_u8(uint32_t guest_va) const noexcept {
        return *translate(guest_va);
    }

    uint16_t read_u16_be(uint32_t guest_va) const noexcept {
        uint16_t raw = 0;
        std::memcpy(&raw, translate(guest_va), sizeof(raw));
        return __builtin_bswap16(raw);
    }

    uint32_t read_u32_be(uint32_t guest_va) const noexcept {
        uint32_t raw = 0;
        std::memcpy(&raw, translate(guest_va), sizeof(raw));
        return __builtin_bswap32(raw);
    }

    uint64_t read_u64_be(uint32_t guest_va) const noexcept {
        uint64_t raw = 0;
        std::memcpy(&raw, translate(guest_va), sizeof(raw));
        return __builtin_bswap64(raw);
    }

    void write_u8(uint32_t guest_va, uint8_t value) noexcept {
        *translate(guest_va) = value;
    }

    void write_u16_be(uint32_t guest_va, uint16_t value) noexcept {
        const uint16_t be = __builtin_bswap16(value);
        std::memcpy(translate(guest_va), &be, sizeof(be));
    }

    void write_u32_be(uint32_t guest_va, uint32_t value) noexcept {
        const uint32_t be = __builtin_bswap32(value);
        std::memcpy(translate(guest_va), &be, sizeof(be));
    }

    void write_u64_be(uint32_t guest_va, uint64_t value) noexcept {
        const uint64_t be = __builtin_bswap64(value);
        std::memcpy(translate(guest_va), &be, sizeof(be));
    }

    bool write_bytes(uint32_t guest_va, const void* src, size_t size);
    bool read_bytes(uint32_t guest_va, void* dst, size_t size) const;

private:
    bool initialize_aliased_views();
    void set_committed_range(uint64_t aligned_start, uint64_t aligned_end, bool committed) noexcept;

    uint8_t* base_ = nullptr;
    void* phys_section_ = nullptr;
    bool using_aliased_views_ = false;
    std::unique_ptr<std::atomic<uint64_t>[]> committed_bitmap_;
};

}  // namespace wakfu
