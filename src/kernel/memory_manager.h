#pragma once

#include "ppc_context.h"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_map>

namespace wakfu {

class GuestMemory;

class MemoryManager {
public:
    // Virtual heap range: [0x20000000 .. 0x70000000) (1.25 GB)
    static constexpr uint32_t kVirtualHeapBase = 0x20000000U;
    static constexpr uint32_t kVirtualHeapEnd = 0x70000000U;

    // Thread stack + KPCR/KTHREAD range: [0x70000000 .. 0x78000000) (128 MB)
    static constexpr uint32_t kThreadSpaceBase = 0x70000000U;
    static constexpr uint32_t kThreadSpaceEnd = 0x78000000U;

    // Xenos / XMA MMIO window: [0x7FC00000 .. 0x80000000) (4 MB)
    static constexpr uint32_t kMmioBase = 0x7FC00000U;
    static constexpr uint32_t kMmioSize = 0x00400000U;

    // Xbox 360 L2 cache-locked GPU-to-CPU writeback / predicated-tiling region: [0x7F000000 .. 0x7F200000) (2 MB)
    static constexpr uint32_t kL2LockBase = 0x7F000000U;
    static constexpr uint32_t kL2LockSize = 0x00200000U;

    // Physical contiguous heap range: [0xA4000000 .. 0xC0000000)
    // Phys address = va & 0x1FFFFFFF -> [0x04000000 .. 0x20000000)
    // Uncached alias = 0xC0000000 + phys (also committed on allocation)
    static constexpr uint32_t kPhysHeapBase = 0xA4000000U;
    static constexpr uint32_t kPhysHeapEnd = 0xC0000000U;

    static constexpr uint32_t kPageSize = 4096U;
    static constexpr uint32_t kGranularity = 65536U;

    explicit MemoryManager(GuestMemory& mem);

    bool initialize();
    void register_hooks();

    // Virtual allocator (NT / XamAlloc)
    int32_t nt_allocate_virtual(uint32_t* in_out_base,
                                uint32_t* in_out_size,
                                uint32_t alloc_type,
                                uint32_t protect,
                                uint32_t region_type);
    int32_t nt_free_virtual(uint32_t* in_out_base,
                            uint32_t* in_out_size,
                            uint32_t free_type,
                            uint32_t region_type);
    int32_t nt_query_virtual(uint32_t base_addr,
                             uint32_t& out_base,
                             uint32_t& out_alloc_base,
                             uint32_t& out_alloc_protect,
                             uint32_t& out_region_size,
                             uint32_t& out_state,
                             uint32_t& out_protect,
                             uint32_t& out_type);

    uint32_t alloc_virtual_bytes(uint32_t size, uint32_t protect = 0x04U);
    bool free_virtual_bytes(uint32_t base_addr);

    // Physical contiguous allocator
    uint32_t mm_allocate_physical(uint32_t flags,
                                  uint32_t size,
                                  uint32_t protect_bits,
                                  uint32_t min_addr,
                                  uint32_t max_addr,
                                  uint32_t alignment);
    void mm_free_physical(uint32_t base_addr);
    uint32_t mm_query_allocation_size(uint32_t base_addr) const;
    uint32_t mm_query_address_protect(uint32_t base_addr) const;

    static uint32_t va_to_physical(uint32_t va) noexcept;
    static uint32_t physical_to_va(uint32_t phys) noexcept;
    static uint32_t gpu_write_addr_to_va(uint32_t gpu_addr) noexcept;

    // Allocate [stack_bottom, stack_top, kpcr_va, kthread_va] in thread space
    bool allocate_thread_block(uint32_t stack_size,
                               uint32_t& out_stack_top,
                               uint32_t& out_kpcr_va,
                               uint32_t& out_kthread_va);

    // Direct access to guest memory mirror if an access happens in uncached 0xC0000000 alias
    GuestMemory& guest_memory() noexcept { return mem_; }

    // Register optional listener invoked (outside lock) when physical memory [phys_addr, phys_addr+size) is freed.
    void set_phys_free_callback(std::function<void(uint32_t phys_addr, uint32_t byte_size)> cb);

private:
    static void insert_coalesced_free_block(std::map<uint32_t, uint32_t>& free_map,
                                            uint32_t base,
                                            uint32_t size);

    struct VirtualAllocInfo {
        uint32_t base = 0;
        uint32_t size = 0;
        uint32_t protect = 0x04;
        bool committed = false;
    };

    struct PhysicalAllocInfo {
        uint32_t va = 0;
        uint32_t size = 0;
        uint32_t protect = 0x04;
    };

    GuestMemory& mem_;
    mutable std::mutex mutex_;

    uint32_t virtual_cursor_ = kVirtualHeapBase;
    std::map<uint32_t, VirtualAllocInfo> virtual_allocs_;
    std::map<uint32_t, uint32_t> virtual_free_blocks_;

    uint32_t phys_cursor_ = kPhysHeapBase;
    std::unordered_map<uint32_t, PhysicalAllocInfo> phys_allocs_;
    std::map<uint32_t, uint32_t> phys_free_blocks_;
    std::function<void(uint32_t, uint32_t)> phys_free_cb_;

    uint32_t thread_cursor_ = kThreadSpaceBase;
};

}  // namespace wakfu
