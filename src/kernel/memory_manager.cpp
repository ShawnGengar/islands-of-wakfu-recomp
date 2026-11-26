#include "kernel/memory_manager.h"

#include "kernel/import_stubs.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <cstring>

namespace wakfu {

namespace {

constexpr uint32_t kStatusSuccess = 0x00000000U;
constexpr uint32_t kStatusInvalidParameter = 0xC000000DU;
constexpr uint32_t kStatusNoMemory = 0xC0000017U;
constexpr uint32_t kStatusConflictingAddresses = 0xC0000018U;
constexpr uint32_t kStatusMemoryNotAllocated = 0xC00000A0U;

constexpr uint32_t kMemCommit = 0x00001000U;
constexpr uint32_t kMemReserve = 0x00002000U;
constexpr uint32_t kMemDecommit = 0x00004000U;
constexpr uint32_t kMemRelease = 0x00008000U;
constexpr uint32_t kMemLargePages = 0x20000000U;

uint32_t align_up(uint32_t value, uint32_t alignment) noexcept {
    const uint32_t mask = alignment - 1U;
    return (value + mask) & ~mask;
}

uint32_t align_down(uint32_t value, uint32_t alignment) noexcept {
    const uint32_t mask = alignment - 1U;
    return value & ~mask;
}

MemoryManager& mgr() {
    return Runtime::instance()->memory_manager();
}

// xboxkrnl!NtAllocateVirtualMemory (ord 204):
// NTSTATUS NtAllocateVirtualMemory(PVOID* BaseAddress, PSIZE_T RegionSize,
//                                  ULONG AllocationType, ULONG Protect, ULONG MemoryRegionType)
void hook_NtAllocateVirtualMemory(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mm = mgr();
    auto& mem = mm.guest_memory();
    const uint32_t base_ptr = ctx.r3.u32;
    const uint32_t size_ptr = ctx.r4.u32;
    if (base_ptr == 0 || size_ptr == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    uint32_t guest_base = mem.read_u32_be(base_ptr);
    uint32_t region_size = mem.read_u32_be(size_ptr);
    const int32_t st = mm.nt_allocate_virtual(
        &guest_base, &region_size, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    if (st >= 0) {
        mem.write_u32_be(base_ptr, guest_base);
        mem.write_u32_be(size_ptr, region_size);
    }
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

// xboxkrnl!NtFreeVirtualMemory (ord 220):
// NTSTATUS NtFreeVirtualMemory(PVOID* BaseAddress, PSIZE_T RegionSize, ULONG FreeType, ULONG MemoryRegionType)
void hook_NtFreeVirtualMemory(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mm = mgr();
    auto& mem = mm.guest_memory();
    const uint32_t base_ptr = ctx.r3.u32;
    const uint32_t size_ptr = ctx.r4.u32;
    if (base_ptr == 0 || size_ptr == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    uint32_t guest_base = mem.read_u32_be(base_ptr);
    uint32_t region_size = mem.read_u32_be(size_ptr);
    const int32_t st = mm.nt_free_virtual(&guest_base, &region_size, ctx.r5.u32, ctx.r6.u32);
    if (st >= 0) {
        mem.write_u32_be(base_ptr, guest_base);
        mem.write_u32_be(size_ptr, region_size);
    }
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

// xboxkrnl!NtQueryVirtualMemory (ord 238):
// NTSTATUS NtQueryVirtualMemory(PVOID BaseAddress, PMEMORY_BASIC_INFORMATION MemoryInformation)
void hook_NtQueryVirtualMemory(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mm = mgr();
    auto& mem = mm.guest_memory();
    const uint32_t mbi_va = ctx.r4.u32;
    if (mbi_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    uint32_t out_base = 0;
    uint32_t out_alloc_base = 0;
    uint32_t out_alloc_protect = 0;
    uint32_t out_region_size = 0;
    uint32_t out_state = 0;
    uint32_t out_protect = 0;
    uint32_t out_type = 0;
    const int32_t st = mm.nt_query_virtual(ctx.r3.u32, out_base, out_alloc_base,
                                           out_alloc_protect, out_region_size,
                                           out_state, out_protect, out_type);
    if (st >= 0) {
        mem.write_u32_be(mbi_va + 0x00, out_base);
        mem.write_u32_be(mbi_va + 0x04, out_alloc_base);
        mem.write_u32_be(mbi_va + 0x08, out_alloc_protect);
        mem.write_u32_be(mbi_va + 0x0C, out_region_size);
        mem.write_u32_be(mbi_va + 0x10, out_state);
        mem.write_u32_be(mbi_va + 0x14, out_protect);
        mem.write_u32_be(mbi_va + 0x18, out_type);
    }
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

// xboxkrnl!MmAllocatePhysicalMemoryEx (ord 186)
void hook_MmAllocatePhysicalMemoryEx(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = mgr().mm_allocate_physical(
        ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32);
}

// xboxkrnl!MmFreePhysicalMemory (ord 189)
void hook_MmFreePhysicalMemory(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    mgr().mm_free_physical(ctx.r4.u32);
    ctx.r3.u64 = 0;
}

// xboxkrnl!MmGetPhysicalAddress (ord 190)
void hook_MmGetPhysicalAddress(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = MemoryManager::va_to_physical(ctx.r3.u32);
}

// xboxkrnl!MmMapIoSpace (ord 194):
// PVOID MmMapIoSpace(PHYSICAL_ADDRESS PhysicalAddress (r3:r4 or r3), SIZE_T NumberOfBytes (r5), ULONG Protect (r6))
void hook_MmMapIoSpace(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t phys = (ctx.r4.u32 != 0) ? ctx.r4.u32 : ctx.r3.u32;
    const uint32_t size = (ctx.r5.u32 != 0) ? ctx.r5.u32 : 4096U;
    const uint32_t va = MemoryManager::physical_to_va(phys);
    auto& mem = mgr().guest_memory();
    if (!mem.is_committed(va, size)) {
        mem.commit(va, size, PAGE_READWRITE);
    }
    ctx.r3.u64 = va;
}

// xboxkrnl!MmQueryAddressProtect (ord 196)
void hook_MmQueryAddressProtect(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = mgr().mm_query_address_protect(ctx.r3.u32);
}

// xboxkrnl!MmQueryAllocationSize (ord 197)
void hook_MmQueryAllocationSize(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = mgr().mm_query_allocation_size(ctx.r3.u32);
}

// xboxkrnl!MmQueryStatistics (ord 198)
void hook_MmQueryStatistics(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = mgr().guest_memory();
    const uint32_t stats_va = ctx.r3.u32;
    if (stats_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const uint32_t total_pages = 131072U;  // 512 MB / 4 KB
    const uint32_t avail_pages = 98304U;   // 384 MB free
    std::memset(mem.translate(stats_va), 0, 108);
    mem.write_u32_be(stats_va + 0x00, 108U);  // Length
    mem.write_u32_be(stats_va + 0x04, total_pages);
    mem.write_u32_be(stats_va + 0x08, 4096U);       // KernelPages
    mem.write_u32_be(stats_va + 0x0C, avail_pages); // TitleAvailablePages
    mem.write_u32_be(stats_va + 0x10, avail_pages);
    ctx.r3.u64 = kStatusSuccess;
}

}  // namespace

MemoryManager::MemoryManager(GuestMemory& mem) : mem_(mem) {}

bool MemoryManager::initialize() {
    if (!mem_.commit(kMmioBase, kMmioSize, PAGE_READWRITE)) {
        log::error("MemoryManager: failed to commit MMIO window [0x%08X..0x%08X)",
                   kMmioBase, kMmioBase + kMmioSize);
        return false;
    }
    std::memset(mem_.translate(kMmioBase), 0, kMmioSize);
    if (!mem_.commit(kL2LockBase, kL2LockSize, PAGE_READWRITE)) {
        log::error("MemoryManager: failed to commit L2 cache-locked region [0x%08X..0x%08X)",
                   kL2LockBase, kL2LockBase + kL2LockSize);
        return false;
    }
    std::memset(mem_.translate(kL2LockBase), 0, kL2LockSize);
    return true;
}

void MemoryManager::register_hooks() {
    ImportHooks::register_xboxkrnl(204, &hook_NtAllocateVirtualMemory);
    ImportHooks::register_xboxkrnl(220, &hook_NtFreeVirtualMemory);
    ImportHooks::register_xboxkrnl(238, &hook_NtQueryVirtualMemory);
    ImportHooks::register_xboxkrnl(186, &hook_MmAllocatePhysicalMemoryEx);
    ImportHooks::register_xboxkrnl(189, &hook_MmFreePhysicalMemory);
    ImportHooks::register_xboxkrnl(190, &hook_MmGetPhysicalAddress);
    ImportHooks::register_xboxkrnl(194, &hook_MmMapIoSpace);
    ImportHooks::register_xboxkrnl(196, &hook_MmQueryAddressProtect);
    ImportHooks::register_xboxkrnl(197, &hook_MmQueryAllocationSize);
    ImportHooks::register_xboxkrnl(198, &hook_MmQueryStatistics);
}

void MemoryManager::set_phys_free_callback(std::function<void(uint32_t phys_addr, uint32_t byte_size)> cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    phys_free_cb_ = std::move(cb);
}

void MemoryManager::insert_coalesced_free_block(std::map<uint32_t, uint32_t>& free_map,
                                                uint32_t base,
                                                uint32_t size) {
    if (size == 0) {
        return;
    }
    auto next = free_map.lower_bound(base);
    if (next != free_map.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == base) {
            base = prev->first;
            size += prev->second;
            free_map.erase(prev);
        }
    }
    if (next != free_map.end() && base + size == next->first) {
        size += next->second;
        free_map.erase(next);
    }
    free_map[base] = size;
}

int32_t MemoryManager::nt_allocate_virtual(uint32_t* in_out_base,
                                           uint32_t* in_out_size,
                                           uint32_t alloc_type,
                                           uint32_t protect,
                                           uint32_t /*region_type*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!in_out_base || !in_out_size || *in_out_size == 0) {
        return static_cast<int32_t>(kStatusInvalidParameter);
    }

    const uint32_t page_gran = (alloc_type & kMemLargePages) ? kGranularity : kPageSize;
    uint32_t base = *in_out_base;
    uint32_t size = align_up(*in_out_size, page_gran);

    if (base == 0) {
        const uint32_t slot_size = align_up(size, kGranularity);
        for (auto it = virtual_free_blocks_.begin(); it != virtual_free_blocks_.end(); ++it) {
            const uint32_t fb_base = it->first;
            const uint32_t fb_size = it->second;
            const uint32_t cand = align_up(fb_base, kGranularity);
            if (cand >= fb_base && static_cast<uint64_t>(cand) + slot_size <= static_cast<uint64_t>(fb_base) + fb_size) {
                virtual_free_blocks_.erase(it);
                if (cand > fb_base) {
                    virtual_free_blocks_[fb_base] = cand - fb_base;
                }
                const uint32_t rem_base = cand + slot_size;
                const uint32_t fb_end = fb_base + fb_size;
                if (rem_base < fb_end) {
                    virtual_free_blocks_[rem_base] = fb_end - rem_base;
                }
                base = cand;
                break;
            }
        }
        if (base == 0) {
            const uint32_t aligned_cursor = align_up(virtual_cursor_, kGranularity);
            if (static_cast<uint64_t>(aligned_cursor) + size > kVirtualHeapEnd) {
                return static_cast<int32_t>(kStatusNoMemory);
            }
            base = aligned_cursor;
            virtual_cursor_ = align_up(base + size, kGranularity);
        }
        if (!mem_.commit(base, size, PAGE_READWRITE)) {
            return static_cast<int32_t>(kStatusNoMemory);
        }
        std::memset(mem_.translate(base), 0, size);
        virtual_allocs_[base] = VirtualAllocInfo{
            base, size, protect ? protect : 0x04U, (alloc_type & kMemCommit) != 0};
    } else {
        const uint32_t aligned_base = align_down(base, page_gran);
        const uint32_t aligned_end = align_up(base + *in_out_size, page_gran);
        size = aligned_end - aligned_base;
        // Commit page-by-page without clobbering already-committed pages
        for (uint32_t p = aligned_base; p < aligned_end; p += kPageSize) {
            if (!mem_.is_committed(p, kPageSize)) {
                if (!mem_.commit(p, kPageSize, PAGE_READWRITE)) {
                    return static_cast<int32_t>(kStatusConflictingAddresses);
                }
                std::memset(mem_.translate(p), 0, kPageSize);
            }
        }
        if ((alloc_type & kMemReserve) != 0 && virtual_allocs_.find(aligned_base) == virtual_allocs_.end()) {
            virtual_allocs_[aligned_base] = VirtualAllocInfo{
                aligned_base, size, protect ? protect : 0x04U, (alloc_type & kMemCommit) != 0};
        } else {
            auto it = virtual_allocs_.upper_bound(aligned_base);
            if (it != virtual_allocs_.begin()) {
                --it;
                if (aligned_base >= it->first &&
                    aligned_base + size <= it->first + it->second.size) {
                    it->second.committed = true;
                }
            }
        }
        base = aligned_base;
    }

    *in_out_base = base;
    *in_out_size = size;
    return static_cast<int32_t>(kStatusSuccess);
}

int32_t MemoryManager::nt_free_virtual(uint32_t* in_out_base,
                                       uint32_t* in_out_size,
                                       uint32_t free_type,
                                       uint32_t /*region_type*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!in_out_base || !in_out_size) {
        return static_cast<int32_t>(kStatusInvalidParameter);
    }
    const uint32_t base = *in_out_base;
    if (free_type & kMemRelease) {
        auto it = virtual_allocs_.find(base);
        if (it != virtual_allocs_.end()) {
            const uint32_t rbase = it->second.base;
            const uint32_t rsize = it->second.size;
            *in_out_base = rbase;
            *in_out_size = rsize;
            if (rbase >= kVirtualHeapBase && rbase + rsize <= kVirtualHeapEnd && rsize > 0) {
                mem_.decommit(rbase, rsize);
                if ((rbase & (kGranularity - 1U)) == 0U) {
                    const uint32_t slot_size = align_up(rsize, kGranularity);
                    if (static_cast<uint64_t>(rbase) + slot_size <= kVirtualHeapEnd) {
                        insert_coalesced_free_block(virtual_free_blocks_, rbase, slot_size);
                    }
                }
            }
            virtual_allocs_.erase(it);
        }
        return static_cast<int32_t>(kStatusSuccess);
    }
    if (free_type & kMemDecommit) {
        const uint32_t req_size = *in_out_size;
        if (base != 0 && req_size != 0) {
            const uint32_t aligned_base = align_down(base, kPageSize);
            const uint32_t aligned_end = align_up(base + req_size, kPageSize);
            const uint32_t aligned_size = aligned_end - aligned_base;
            *in_out_base = aligned_base;
            *in_out_size = aligned_size;
            if (aligned_base >= kVirtualHeapBase && aligned_end <= kVirtualHeapEnd && aligned_size > 0) {
                mem_.decommit(aligned_base, aligned_size);
            }
        }
        return static_cast<int32_t>(kStatusSuccess);
    }
    return static_cast<int32_t>(kStatusInvalidParameter);
}

int32_t MemoryManager::nt_query_virtual(uint32_t base_addr,
                                        uint32_t& out_base,
                                        uint32_t& out_alloc_base,
                                        uint32_t& out_alloc_protect,
                                        uint32_t& out_region_size,
                                        uint32_t& out_state,
                                        uint32_t& out_protect,
                                        uint32_t& out_type) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [alloc_base, info] : virtual_allocs_) {
        if (base_addr >= info.base && base_addr < info.base + info.size) {
            out_base = align_down(base_addr, kPageSize);
            out_alloc_base = info.base;
            out_alloc_protect = info.protect;
            out_region_size = info.base + info.size - out_base;
            out_state = info.committed ? kMemCommit : kMemReserve;
            out_protect = info.protect;
            out_type = 0x00020000U;  // MEM_PRIVATE
            return static_cast<int32_t>(kStatusSuccess);
        }
    }
    if (mem_.is_committed(align_down(base_addr, kPageSize), kPageSize)) {
        out_base = align_down(base_addr, kPageSize);
        out_alloc_base = out_base;
        out_alloc_protect = 0x04U;
        out_region_size = kPageSize;
        out_state = kMemCommit;
        out_protect = 0x04U;
        out_type = 0x00020000U;
        return static_cast<int32_t>(kStatusSuccess);
    }
    return static_cast<int32_t>(kStatusMemoryNotAllocated);
}

uint32_t MemoryManager::alloc_virtual_bytes(uint32_t size, uint32_t protect) {
    uint32_t base = 0;
    uint32_t sz = std::max(size, kPageSize);
    if (nt_allocate_virtual(&base, &sz, kMemCommit | kMemReserve, protect, 0) < 0) {
        return 0;
    }
    return base;
}

bool MemoryManager::free_virtual_bytes(uint32_t base_addr) {
    uint32_t base = base_addr;
    uint32_t sz = 0;
    return nt_free_virtual(&base, &sz, kMemRelease, 0) >= 0;
}

uint32_t MemoryManager::mm_allocate_physical(uint32_t /*flags*/,
                                             uint32_t size,
                                             uint32_t protect_bits,
                                             uint32_t /*min_addr*/,
                                             uint32_t /*max_addr*/,
                                             uint32_t alignment) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (size == 0) {
        size = kPageSize;
    }
    uint32_t align = std::max(alignment, kPageSize);
    if ((protect_bits & kMemLargePages) != 0) {
        align = std::max(align, kGranularity);
    }
    // Round align up to power of two if needed
    if ((align & (align - 1U)) != 0) {
        align = kGranularity;
    }
    const uint32_t aligned_size = align_up(size, kPageSize);
    uint32_t va = 0;
    for (auto it = phys_free_blocks_.begin(); it != phys_free_blocks_.end(); ++it) {
        const uint32_t fb_va = it->first;
        const uint32_t fb_sz = it->second;
        const uint32_t cand = align_up(fb_va, align);
        if (cand >= fb_va && static_cast<uint64_t>(cand) + aligned_size <= static_cast<uint64_t>(fb_va) + fb_sz) {
            phys_free_blocks_.erase(it);
            if (cand > fb_va) {
                phys_free_blocks_[fb_va] = cand - fb_va;
            }
            const uint32_t rem_va = cand + aligned_size;
            const uint32_t fb_end = fb_va + fb_sz;
            if (rem_va < fb_end) {
                phys_free_blocks_[rem_va] = fb_end - rem_va;
            }
            va = cand;
            break;
        }
    }
    if (va == 0) {
        const uint32_t bump_va = align_up(phys_cursor_, align);
        if (static_cast<uint64_t>(bump_va) + aligned_size > kPhysHeapEnd) {
            log::error("MmAllocatePhysicalMemoryEx: out of physical heap (size=0x%X)", size);
            return 0;
        }
        if (bump_va > phys_cursor_) {
            insert_coalesced_free_block(phys_free_blocks_, phys_cursor_, bump_va - phys_cursor_);
        }
        va = bump_va;
        phys_cursor_ = align_up(va + aligned_size, kPageSize);
    }
    if (!mem_.commit(va, aligned_size, PAGE_READWRITE)) {
        return 0;
    }
    // Also commit the 0xC0000000 uncached write-combined alias region
    const uint32_t wc_va = va + 0x20000000U;
    if (static_cast<uint64_t>(wc_va) + aligned_size <= 0xE0000000ULL) {
        mem_.commit(wc_va, aligned_size, PAGE_READWRITE);
        if (!mem_.has_aliased_views()) {
            std::memset(mem_.translate(wc_va), 0, aligned_size);
        }
    }
    std::memset(mem_.translate(va), 0, aligned_size);
    phys_allocs_[va] = PhysicalAllocInfo{va, aligned_size, (protect_bits & 0xFFU) ? (protect_bits & 0xFFU) : 0x04U};
    return va;
}

void MemoryManager::mm_free_physical(uint32_t base_addr) {
    uint32_t freed_phys = 0;
    uint32_t freed_size = 0;
    std::function<void(uint32_t, uint32_t)> cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        uint32_t lookup_va = base_addr;
        if (lookup_va >= 0xC4000000U && lookup_va < 0xE0000000U) {
            lookup_va -= 0x20000000U;
        }
        auto it = phys_allocs_.find(lookup_va);
        if (it == phys_allocs_.end()) {
            return;
        }
        const uint32_t va = it->second.va;
        freed_size = it->second.size;
        freed_phys = va_to_physical(va);
        phys_allocs_.erase(it);
        if (va >= kPhysHeapBase && static_cast<uint64_t>(va) + freed_size <= kPhysHeapEnd && freed_size > 0) {
            insert_coalesced_free_block(phys_free_blocks_, va, freed_size);
        }
        cb = phys_free_cb_;
    }
    if (cb && freed_size > 0) {
        cb(freed_phys, freed_size);
    }
}

uint32_t MemoryManager::mm_query_allocation_size(uint32_t base_addr) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = phys_allocs_.find(base_addr);
    return (it != phys_allocs_.end()) ? it->second.size : 0U;
}

uint32_t MemoryManager::mm_query_address_protect(uint32_t base_addr) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = phys_allocs_.find(base_addr);
    return (it != phys_allocs_.end()) ? it->second.protect : 0x04U;
}

uint32_t MemoryManager::va_to_physical(uint32_t va) noexcept {
    if (va >= 0xE0000000U) {
        return (va & 0x1FFFFFFFU) + 0x1000U;
    }
    if (va >= 0x80000000U) {
        return va & 0x1FFFFFFFU;
    }
    return va;
}

uint32_t MemoryManager::physical_to_va(uint32_t phys) noexcept {
    const uint32_t p = phys & 0x1FFFFFFFU;
    if (p < 0x04000000U) {
        return 0x80000000U + p;
    }
    return 0xA0000000U + p;
}

uint32_t MemoryManager::gpu_write_addr_to_va(uint32_t gpu_addr) noexcept {
    // Xbox 360 Xenos GPU bus addresses in [0xC0000000..0xC0FFFFFF] target CPU L2-locked VA 0x7F000000+offset
    // (constructed by D3D9 as va + 0x41000000 | endian_bits, e.g. 0xC0000102 -> 0x7F000100).
    if ((gpu_addr & 0xFF000000U) == 0xC0000000U) {
        return kL2LockBase + (gpu_addr & 0x00FFFFFCU);
    }
    return physical_to_va(gpu_addr & 0x1FFFFFFCU);
}

bool MemoryManager::allocate_thread_block(uint32_t stack_size,
                                          uint32_t& out_stack_top,
                                          uint32_t& out_kpcr_va,
                                          uint32_t& out_kthread_va) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t clamped_stack =
        align_up(std::clamp(stack_size, 0x40000U, 0x200000U), kGranularity);
    // Layout: [guard 64KB][stack][KPCR 4KB][KTHREAD 4KB][pad 56KB]
    const uint32_t meta_size = kGranularity;
    const uint32_t total = kGranularity + clamped_stack + meta_size;
    if (static_cast<uint64_t>(thread_cursor_) + total > kThreadSpaceEnd) {
        log::error("MemoryManager: thread space exhausted");
        return false;
    }
    const uint32_t block_base = thread_cursor_;
    thread_cursor_ += total;

    const uint32_t stack_base = block_base + kGranularity;
    if (!mem_.commit(stack_base, clamped_stack + meta_size, PAGE_READWRITE)) {
        return false;
    }
    std::memset(mem_.translate(stack_base), 0, clamped_stack + meta_size);

    // Leave 512 bytes slack below top of stack (for PPC ABI linkage / redzone)
    out_stack_top = (stack_base + clamped_stack - 512U) & ~0xFU;
    out_kpcr_va = stack_base + clamped_stack;
    out_kthread_va = out_kpcr_va + kPageSize;
    return true;
}

}  // namespace wakfu
