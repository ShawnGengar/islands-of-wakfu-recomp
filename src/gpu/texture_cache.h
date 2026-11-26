#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include "gpu/xenos_regs.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace wakfu {

class GuestMemory;
class VulkanBackend;

struct CachedTexture {
    uint64_t key = 0;
    uint32_t base_phys = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t guest_width = 0;
    uint32_t guest_height = 0;
    uint32_t depth = 1;
    uint32_t dimension = 1;
    uint32_t descriptor_index = 0;
    uint32_t guest_byte_size = 0;
    uint32_t xenos_format = 0;
    uint32_t upload_count = 0;
    uint64_t content_hash = 0;
    uint64_t full_content_hash = 0;
    uint64_t last_validated_epoch = 0;
    uint64_t resolve_generation = 0;
    bool has_full_hash = false;
    bool is_resolved_rt = false;
    bool is_depth = false;
    bool is_dynamic = false;

    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat vk_format = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

class TextureCache {
public:
    TextureCache() = default;
    ~TextureCache();

    TextureCache(const TextureCache&) = delete;
    TextureCache& operator=(const TextureCache&) = delete;

    void initialize(VulkanBackend* vk, GuestMemory* mem);
    void shutdown();

    // Thread-safe notification from CPU threads when MmFreePhysicalMemory releases [phys_addr, phys_addr+byte_size).
    void notify_physical_free(uint32_t phys_addr, uint32_t byte_size);

    // Called on GPU worker thread at the start of each frame after fence wait to retire & recycle freed slots.
    void on_begin_frame();

    // Lookup or decode/upload a texture from Xenos fetch constant.
    // Returns descriptor slot index in set 0/1/2/3 (0 = dummy fallback on failure).
    uint32_t resolve_texture(const xenos::DecodedTextureFetch& fetch, VkCommandBuffer cmd);

    // Register or return an existing GPU-resident resolved render target at base_phys
    // so subsequent eDRAM resolves write directly into it and texture fetches sample it
    // without overwriting from stale CPU memory.
    CachedTexture* acquire_resolved_rt(uint32_t base_phys,
                                       uint32_t width,
                                       uint32_t height,
                                       VkFormat vk_format,
                                       uint32_t xenos_format,
                                       uint32_t swizzle,
                                       VkCommandBuffer cmd,
                                       bool is_depth = false,
                                       uint32_t guest_width = 0,
                                       uint32_t guest_height = 0);

    // Find a previously resolved RT by physical address (used at VdSwap to present frontbuffer).
    CachedTexture* find_resolved_rt_at(uint32_t base_phys) noexcept;
    bool is_resolved_depth_at(uint32_t base_phys) noexcept;
    CachedTexture* most_recent_resolved_rt() noexcept;
    uint64_t next_resolve_generation() noexcept { return ++next_resolve_gen_; }

    const CachedTexture* find_cached_texture(const xenos::DecodedTextureFetch& fetch) const noexcept;
    size_t cached_count() const noexcept { return textures_.size(); }
    uint32_t next_slot_2d() const noexcept { return next_slot_[1]; }
    uint64_t total_uploads() const noexcept { return total_uploads_; }
    uint64_t epoch_skips() const noexcept { return epoch_skips_; }

private:
    struct PhysRange {
        uint32_t base_phys = 0;
        uint32_t byte_size = 0;
    };

    struct RetiredTexture {
        CachedTexture tex;
        uint32_t set_idx = 1;
        uint64_t retire_epoch = 0;
    };

    static uint32_t set_index_for_dimension(uint32_t dimension) noexcept;
    uint32_t alloc_descriptor_slot(uint32_t set_idx, uint32_t max_slots);
    void retire_texture(CachedTexture&& tex);
    void drain_pending_invalidations();

    CachedTexture* find_by_key(uint64_t key) noexcept;
    bool upload_guest_texture(CachedTexture& tex,
                              const xenos::DecodedTextureFetch& fetch,
                              VkCommandBuffer cmd);
    void destroy_texture(CachedTexture& tex);

    VulkanBackend* vk_ = nullptr;
    GuestMemory* mem_ = nullptr;

    std::unordered_map<uint64_t, CachedTexture> textures_;
    std::unordered_map<uint32_t, uint64_t> resolved_by_phys_;
    uint64_t last_resolved_key_ = 0;

    uint32_t next_slot_[4] = {1, 1, 1, 1};
    std::vector<uint32_t> free_slots_[4];
    std::vector<RetiredTexture> retired_textures_;
    uint64_t frame_epoch_ = 0;
    uint64_t total_uploads_ = 0;
    uint64_t epoch_skips_ = 0;
    uint64_t next_resolve_gen_ = 1;
    uint32_t trace_budget_ = 0;

    std::mutex invalidation_mutex_;
    std::vector<PhysRange> pending_invalidations_;
    std::atomic<bool> has_pending_invalidations_{false};
};

}  // namespace wakfu
