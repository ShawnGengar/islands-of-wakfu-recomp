#include "memory/guest_memory.h"

#include "runtime/log.h"

#include <algorithm>

namespace wakfu {

namespace {

constexpr uint32_t kPhysApertureA = 0xA0000000U;
constexpr uint32_t kPhysApertureC = 0xC0000000U;
constexpr uint32_t kPhysApertureEnd = 0xE0000000U;
constexpr uint32_t kPhysApertureSize = 0x20000000U;

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000UL
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000UL
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002UL
#endif
#ifndef SEC_RESERVE
#define SEC_RESERVE 0x04000000UL
#endif

using FnVirtualAlloc2 = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
using FnMapViewOfFile3 = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);

void resolve_placeholder_apis(FnVirtualAlloc2& out_va2, FnMapViewOfFile3& out_map3) noexcept {
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    if (!kb) {
        kb = LoadLibraryW(L"kernelbase.dll");
    }
    if (!kb) {
        return;
    }
    out_va2 = reinterpret_cast<FnVirtualAlloc2>(GetProcAddress(kb, "VirtualAlloc2"));
    out_map3 = reinterpret_cast<FnMapViewOfFile3>(GetProcAddress(kb, "MapViewOfFile3"));
}

}  // namespace

GuestMemory::~GuestMemory() {
    shutdown();
}

bool GuestMemory::initialize_aliased_views() {
    FnVirtualAlloc2 pVirtualAlloc2 = nullptr;
    FnMapViewOfFile3 pMapViewOfFile3 = nullptr;
    resolve_placeholder_apis(pVirtualAlloc2, pMapViewOfFile3);
    if (!pVirtualAlloc2 || !pMapViewOfFile3) {
        return false;
    }

    auto* reserved = static_cast<uint8_t*>(
        pVirtualAlloc2(nullptr, nullptr, kReservationSize,
                       MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!reserved) {
        return false;
    }

    // Split into:
    //   [0x00000000 .. 0xA0000000) private reserve (supports MEM_DECOMMIT)
    //   [0xA0000000 .. 0xC0000000) mapped view #1 -> shared 512MB section
    //   [0xC0000000 .. 0xE0000000) mapped view #2 -> same shared 512MB section
    //   [0xE0000000 .. 0x100000000) private reserve
    //   [0x100000000 .. 0x100010000) 64 KB guard placeholder
    if (!VirtualFree(reserved + kPhysApertureA, kPhysApertureSize, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
        !VirtualFree(reserved + kPhysApertureC, kPhysApertureSize, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
        !VirtualFree(reserved + kPhysApertureEnd, kPhysApertureSize, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
        VirtualFree(reserved, 0, MEM_RELEASE);
        return false;
    }

    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                    PAGE_READWRITE | SEC_RESERVE, 0, kPhysApertureSize, nullptr);
    if (!sec) {
        VirtualFree(reserved, 0, MEM_RELEASE);
        return false;
    }

    void* low_ok = pVirtualAlloc2(nullptr, reserved, kPhysApertureA,
                                  MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    void* hi_ok = pVirtualAlloc2(nullptr, reserved + kPhysApertureEnd, kPhysApertureSize,
                                 MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    void* view_a = pMapViewOfFile3(sec, nullptr, reserved + kPhysApertureA, 0, kPhysApertureSize,
                                   MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    void* view_c = pMapViewOfFile3(sec, nullptr, reserved + kPhysApertureC, 0, kPhysApertureSize,
                                   MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);

    if (!low_ok || !hi_ok || !view_a || !view_c) {
        if (view_a) UnmapViewOfFile(view_a);
        if (view_c) UnmapViewOfFile(view_c);
        if (low_ok) VirtualFree(low_ok, 0, MEM_RELEASE);
        if (hi_ok) VirtualFree(hi_ok, 0, MEM_RELEASE);
        VirtualFree(reserved + kGuestSpaceSize, 0, MEM_RELEASE);
        CloseHandle(sec);
        return false;
    }

    base_ = reserved;
    phys_section_ = sec;
    using_aliased_views_ = true;
    return true;
}

bool GuestMemory::initialize() {
    if (base_ != nullptr) {
        return true;
    }
    auto bitmap = std::make_unique<std::atomic<uint64_t>[]>(kBitmapWords);
    for (size_t i = 0; i < kBitmapWords; ++i) {
        bitmap[i].store(0ULL, std::memory_order_relaxed);
    }
    if (initialize_aliased_views()) {
        committed_bitmap_ = std::move(bitmap);
        return true;
    }
    void* ptr = VirtualAlloc(nullptr, kReservationSize, MEM_RESERVE, PAGE_NOACCESS);
    if (ptr == nullptr) {
        log::error("GuestMemory VirtualAlloc reserve failed (err=%lu)", GetLastError());
        return false;
    }
    base_ = static_cast<uint8_t*>(ptr);
    using_aliased_views_ = false;
    committed_bitmap_ = std::move(bitmap);
    return true;
}

void GuestMemory::shutdown() {
    committed_bitmap_.reset();
    if (base_ == nullptr) {
        return;
    }
    if (using_aliased_views_) {
        VirtualFree(base_, 0, MEM_RELEASE);
        UnmapViewOfFile(base_ + kPhysApertureA);
        UnmapViewOfFile(base_ + kPhysApertureC);
        VirtualFree(base_ + kPhysApertureEnd, 0, MEM_RELEASE);
        VirtualFree(base_ + kGuestSpaceSize, 0, MEM_RELEASE);
        if (phys_section_) {
            CloseHandle(static_cast<HANDLE>(phys_section_));
            phys_section_ = nullptr;
        }
        using_aliased_views_ = false;
    } else {
        VirtualFree(base_, 0, MEM_RELEASE);
    }
    base_ = nullptr;
}

void GuestMemory::set_committed_range(uint64_t aligned_start, uint64_t aligned_end, bool committed) noexcept {
    if (!committed_bitmap_ || aligned_start >= aligned_end) {
        return;
    }
    size_t p_lo = static_cast<size_t>(aligned_start >> 12U);
    const size_t p_hi = static_cast<size_t>(aligned_end >> 12U);
    while (p_lo < p_hi) {
        const size_t word_idx = p_lo >> 6U;
        const uint32_t bit_lo = static_cast<uint32_t>(p_lo & 63U);
        const size_t chunk = std::min<size_t>(64U - bit_lo, p_hi - p_lo);
        const uint64_t mask = (chunk == 64U) ? ~0ULL : (((1ULL << chunk) - 1ULL) << bit_lo);
        if (committed) {
            committed_bitmap_[word_idx].fetch_or(mask, std::memory_order_release);
        } else {
            committed_bitmap_[word_idx].fetch_and(~mask, std::memory_order_release);
        }
        p_lo += chunk;
    }
}

bool GuestMemory::commit(uint32_t guest_va, size_t size, uint32_t win_protect) {
    if (base_ == nullptr || size == 0) {
        return false;
    }
    const uint64_t range_end = static_cast<uint64_t>(guest_va) + static_cast<uint64_t>(size);
    if (range_end > kGuestSpaceSize) {
        return false;
    }
    const uint64_t aligned_start = static_cast<uint64_t>(guest_va) & ~static_cast<uint64_t>(kPageSize - 1);
    const uint64_t aligned_end =
        (range_end + static_cast<uint64_t>(kPageSize - 1)) & ~static_cast<uint64_t>(kPageSize - 1);
    const bool is_accessible = (win_protect != PAGE_NOACCESS);

    if (!using_aliased_views_) {
        const size_t aligned_size = static_cast<size_t>(aligned_end - aligned_start);
        void* committed = VirtualAlloc(base_ + aligned_start, aligned_size, MEM_COMMIT, win_protect);
        if (committed == nullptr) {
            log::error("GuestMemory commit failed at 0x%08X size=0x%zx (err=%lu)",
                       guest_va, size, GetLastError());
            return false;
        }
        set_committed_range(aligned_start, aligned_end, is_accessible);
        return true;
    }

    // Commit per region boundary ([0..0xA0000000), [0xA0000000..0xC0000000),
    // [0xC0000000..0xE0000000), [0xE0000000..0x100000000)) so VirtualAlloc
    // never crosses independent allocation bases.
    static constexpr uint64_t kBounds[] = {
        0x00000000ULL, 0xA0000000ULL, 0xC0000000ULL, 0xE0000000ULL, 0x100000000ULL
    };
    for (int i = 0; i < 4; ++i) {
        const uint64_t seg_lo = std::max(aligned_start, kBounds[i]);
        const uint64_t seg_hi = std::min(aligned_end, kBounds[i + 1]);
        if (seg_lo >= seg_hi) {
            continue;
        }
        const size_t seg_sz = static_cast<size_t>(seg_hi - seg_lo);
        void* committed = VirtualAlloc(base_ + seg_lo, seg_sz, MEM_COMMIT, win_protect);
        if (committed == nullptr) {
            log::error("GuestMemory commit failed at 0x%08llX size=0x%zx (err=%lu)",
                       static_cast<unsigned long long>(seg_lo), seg_sz, GetLastError());
            return false;
        }
        set_committed_range(seg_lo, seg_hi, is_accessible);
        // Mirror commit between [0xA0000000..0xC0000000) and [0xC0000000..0xE0000000)
        if (i == 1) {
            if (VirtualAlloc(base_ + seg_lo + kPhysApertureSize, seg_sz, MEM_COMMIT, win_protect) != nullptr) {
                set_committed_range(seg_lo + kPhysApertureSize, seg_hi + kPhysApertureSize, is_accessible);
            }
        } else if (i == 2) {
            if (VirtualAlloc(base_ + seg_lo - kPhysApertureSize, seg_sz, MEM_COMMIT, win_protect) != nullptr) {
                set_committed_range(seg_lo - kPhysApertureSize, seg_hi - kPhysApertureSize, is_accessible);
            }
        }
    }
    return true;
}

bool GuestMemory::decommit(uint32_t guest_va, size_t size) {
    if (base_ == nullptr || size == 0) {
        return false;
    }
    const uint64_t range_end = static_cast<uint64_t>(guest_va) + static_cast<uint64_t>(size);
    if (range_end > kGuestSpaceSize) {
        return false;
    }
    const uint64_t aligned_start = static_cast<uint64_t>(guest_va) & ~static_cast<uint64_t>(kPageSize - 1);
    const uint64_t aligned_end =
        (range_end + static_cast<uint64_t>(kPageSize - 1)) & ~static_cast<uint64_t>(kPageSize - 1);
    set_committed_range(aligned_start, aligned_end, false);
    VirtualFree(base_ + aligned_start, static_cast<size_t>(aligned_end - aligned_start), MEM_DECOMMIT);
    return true;
}

bool GuestMemory::is_committed(uint32_t guest_va, size_t size) const {
    if (base_ == nullptr || !committed_bitmap_ || size == 0) {
        return false;
    }
    const uint64_t range_end = static_cast<uint64_t>(guest_va) + static_cast<uint64_t>(size);
    if (range_end > kGuestSpaceSize) {
        return false;
    }
    size_t p_lo = static_cast<size_t>(guest_va >> 12U);
    const size_t p_hi = static_cast<size_t>((range_end + kPageSize - 1ULL) >> 12U);
    while (p_lo < p_hi) {
        const size_t word_idx = p_lo >> 6U;
        const uint32_t bit_lo = static_cast<uint32_t>(p_lo & 63U);
        const size_t chunk = std::min<size_t>(64U - bit_lo, p_hi - p_lo);
        const uint64_t mask = (chunk == 64U) ? ~0ULL : (((1ULL << chunk) - 1ULL) << bit_lo);
        if ((committed_bitmap_[word_idx].load(std::memory_order_acquire) & mask) != mask) {
            return false;
        }
        p_lo += chunk;
    }
    return true;
}

bool GuestMemory::write_bytes(uint32_t guest_va, const void* src, size_t size) {
    if (src == nullptr && size > 0) {
        return false;
    }
    if (!is_committed(guest_va, size)) {
        return false;
    }
    if (size > 0) {
        std::memcpy(translate(guest_va), src, size);
    }
    return true;
}

bool GuestMemory::read_bytes(uint32_t guest_va, void* dst, size_t size) const {
    if (dst == nullptr && size > 0) {
        return false;
    }
    if (!is_committed(guest_va, size)) {
        return false;
    }
    if (size > 0) {
        std::memcpy(dst, translate(guest_va), size);
    }
    return true;
}

}  // namespace wakfu
