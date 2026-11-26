#include "gpu/texture_cache.h"

#include "gpu/perf_stats.h"
#include "gpu/shader_cache.h"
#include "gpu/vulkan_backend.h"
#include "kernel/memory_manager.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace wakfu {

namespace {

uint64_t make_texture_key(const xenos::DecodedTextureFetch& f) noexcept {
    uint64_t h = f.base_phys;
    h ^= static_cast<uint64_t>(f.width & 0x3FFFU) << 30;
    h ^= static_cast<uint64_t>(f.height & 0x3FFFU) << 44;
    h ^= static_cast<uint64_t>(f.format & 0x3FU) << 58;
    h ^= static_cast<uint64_t>(f.dimension & 0x3U) << 26;
    h ^= static_cast<uint64_t>(f.tiled ? 1U : 0U) << 28;
    h ^= static_cast<uint64_t>(f.swizzle & 0xFFFU) * 0x9E3779B185EBCA87ULL;
    return h;
}

VkComponentSwizzle map_xenos_swizzle(uint32_t code, uint32_t channel_default) noexcept {
    const uint32_t c = (code == 7U) ? channel_default : code;
    switch (c) {
    case 0U: return VK_COMPONENT_SWIZZLE_R;
    case 1U: return VK_COMPONENT_SWIZZLE_G;
    case 2U: return VK_COMPONENT_SWIZZLE_B;
    case 3U: return VK_COMPONENT_SWIZZLE_A;
    case 4U: return VK_COMPONENT_SWIZZLE_ZERO;
    case 5U: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}

struct FormatDesc {
    VkFormat vk_format = VK_FORMAT_UNDEFINED;
    uint32_t block_w = 1;
    uint32_t block_h = 1;
    uint32_t bytes_per_block = 4;
    uint32_t log2_bpb = 2;
    bool decode_to_rgba8 = false;
    uint32_t src_bytes_per_elem = 4;
    uint32_t src_log2_bpb = 2;
};

FormatDesc describe_xenos_format(uint32_t fmt) noexcept {
    switch (fmt) {
    case xenos::FMT_8:
    case xenos::FMT_8_A:
    case xenos::FMT_8_B:
        return {VK_FORMAT_R8_UNORM, 1, 1, 1, 0, false, 1, 0};
    case xenos::FMT_8_8:
        return {VK_FORMAT_R8G8_UNORM, 1, 1, 2, 1, false, 2, 1};
    case xenos::FMT_8_8_8_8:
    case xenos::FMT_8_8_8_8_A:
    case xenos::FMT_8_8_8_8_GAMMA_EDRAM:
    case xenos::FMT_8_8_8_8_AS_16_16_16_16:
        return {VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 4, 2, false, 4, 2};
    case xenos::FMT_1_5_5_5:
    case xenos::FMT_5_6_5:
    case xenos::FMT_4_4_4_4:
        return {VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 4, 2, true, 2, 1};
    case xenos::FMT_2_10_10_10:
    case xenos::FMT_2_10_10_10_AS_16_16_16_16:
    case xenos::FMT_2_10_10_10_FLOAT_EDRAM:
        return {VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 4, 2, true, 4, 2};
    case xenos::FMT_DXT1:
    case xenos::FMT_DXT1_AS_16_16_16_16:
        return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 4, 4, 8, 3, false, 8, 3};
    case xenos::FMT_DXT2_3:
    case xenos::FMT_DXT2_3_AS_16_16_16_16:
        return {VK_FORMAT_BC2_UNORM_BLOCK, 4, 4, 16, 4, false, 16, 4};
    case xenos::FMT_DXT4_5:
    case xenos::FMT_DXT4_5_AS_16_16_16_16:
        return {VK_FORMAT_BC3_UNORM_BLOCK, 4, 4, 16, 4, false, 16, 4};
    case xenos::FMT_DXT3A:
    case xenos::FMT_DXT3A_AS_1_1_1_1:
        return {VK_FORMAT_R8G8B8A8_UNORM, 4, 4, 4, 2, false, 8, 3};
    case xenos::FMT_DXT5A:
        return {VK_FORMAT_BC4_UNORM_BLOCK, 4, 4, 8, 3, false, 8, 3};
    case xenos::FMT_DXN:
        return {VK_FORMAT_BC5_UNORM_BLOCK, 4, 4, 16, 4, false, 16, 4};
    case xenos::FMT_16_FLOAT:
        return {VK_FORMAT_R16_SFLOAT, 1, 1, 2, 1, false, 2, 1};
    case xenos::FMT_16_16_FLOAT:
        return {VK_FORMAT_R16G16_SFLOAT, 1, 1, 4, 2, false, 4, 2};
    case xenos::FMT_16_16_16_16_FLOAT:
        return {VK_FORMAT_R16G16B16A16_SFLOAT, 1, 1, 8, 3, false, 8, 3};
    case xenos::FMT_32_FLOAT:
        return {VK_FORMAT_R32_SFLOAT, 1, 1, 4, 2, false, 4, 2};
    case xenos::FMT_32_32_FLOAT:
        return {VK_FORMAT_R32G32_SFLOAT, 1, 1, 8, 3, false, 8, 3};
    case xenos::FMT_32_32_32_32_FLOAT:
        return {VK_FORMAT_R32G32B32A32_SFLOAT, 1, 1, 16, 4, false, 16, 4};
    default:
        return {VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 4, 2, true, 4, 2};
    }
}

void decode_to_rgba8_pixel(uint32_t fmt, const uint8_t* src, uint8_t dst[4]) noexcept {
    if (fmt == xenos::FMT_5_6_5) {
        uint16_t v = 0;
        std::memcpy(&v, src, 2);
        const uint32_t r = (v & 0x1FU);
        const uint32_t g = (v >> 5U) & 0x3FU;
        const uint32_t b = (v >> 11U) & 0x1FU;
        dst[0] = static_cast<uint8_t>((r << 3U) | (r >> 2U));
        dst[1] = static_cast<uint8_t>((g << 2U) | (g >> 4U));
        dst[2] = static_cast<uint8_t>((b << 3U) | (b >> 2U));
        dst[3] = 255U;
    } else if (fmt == xenos::FMT_1_5_5_5) {
        uint16_t v = 0;
        std::memcpy(&v, src, 2);
        const uint32_t r = (v & 0x1FU);
        const uint32_t g = (v >> 5U) & 0x1FU;
        const uint32_t b = (v >> 10U) & 0x1FU;
        const uint32_t a = (v >> 15U) & 0x1U;
        dst[0] = static_cast<uint8_t>((r << 3U) | (r >> 2U));
        dst[1] = static_cast<uint8_t>((g << 3U) | (g >> 2U));
        dst[2] = static_cast<uint8_t>((b << 3U) | (b >> 2U));
        dst[3] = a ? 255U : 0U;
    } else if (fmt == xenos::FMT_4_4_4_4) {
        uint16_t v = 0;
        std::memcpy(&v, src, 2);
        dst[0] = static_cast<uint8_t>(((v >> 0U) & 0xFU) * 17U);
        dst[1] = static_cast<uint8_t>(((v >> 4U) & 0xFU) * 17U);
        dst[2] = static_cast<uint8_t>(((v >> 8U) & 0xFU) * 17U);
        dst[3] = static_cast<uint8_t>(((v >> 12U) & 0xFU) * 17U);
    } else if (fmt == xenos::FMT_2_10_10_10 || fmt == xenos::FMT_2_10_10_10_AS_16_16_16_16 ||
               fmt == xenos::FMT_2_10_10_10_FLOAT_EDRAM) {
        uint32_t v = 0;
        std::memcpy(&v, src, 4);
        dst[0] = static_cast<uint8_t>(((v >> 0U) & 0x3FFU) >> 2U);
        dst[1] = static_cast<uint8_t>(((v >> 10U) & 0x3FFU) >> 2U);
        dst[2] = static_cast<uint8_t>(((v >> 20U) & 0x3FFU) >> 2U);
        dst[3] = static_cast<uint8_t>(((v >> 30U) & 0x3U) * 85U);
    } else {
        std::memcpy(dst, src, 4);
    }
}

uint32_t align_up(uint32_t v, uint32_t a) noexcept {
    return (v + a - 1U) & ~(a - 1U);
}

bool is_block_compressed_format(uint32_t fmt) noexcept {
    switch (fmt) {
    case xenos::FMT_DXT1:
    case xenos::FMT_DXT1_AS_16_16_16_16:
    case xenos::FMT_DXT2_3:
    case xenos::FMT_DXT2_3_AS_16_16_16_16:
    case xenos::FMT_DXT4_5:
    case xenos::FMT_DXT4_5_AS_16_16_16_16:
    case xenos::FMT_DXN:
    case xenos::FMT_DXT5A:
    case xenos::FMT_DXT3A:
    case xenos::FMT_DXT3A_AS_1_1_1_1:
        return true;
    default:
        return false;
    }
}

bool is_alpha_or_small_format(uint32_t fmt) noexcept {
    switch (fmt) {
    case xenos::FMT_8:
    case xenos::FMT_8_A:
    case xenos::FMT_8_B:
    case xenos::FMT_8_8:
    case xenos::FMT_4_4_4_4:
    case xenos::FMT_1_5_5_5:
    case xenos::FMT_5_6_5:
    case xenos::FMT_DXT3A:
    case xenos::FMT_DXT3A_AS_1_1_1_1:
    case xenos::FMT_DXT5A:
        return true;
    default:
        return false;
    }
}

bool is_pow2(uint32_t v) noexcept {
    return v > 0U && (v & (v - 1U)) == 0U;
}

bool is_glyph_atlas_format(uint32_t fmt) noexcept {
    switch (fmt) {
    case xenos::FMT_8:
    case xenos::FMT_8_A:
    case xenos::FMT_8_B:
    case xenos::FMT_8_8:
    case xenos::FMT_DXT3A:
    case xenos::FMT_DXT3A_AS_1_1_1_1:
        return true;
    default:
        return false;
    }
}

bool is_intra_frame_dynamic_candidate(const xenos::DecodedTextureFetch& fetch,
                                      const CachedTexture* existing) noexcept {
    if (!existing || existing->is_resolved_rt) {
        return false;
    }
    if (is_glyph_atlas_format(fetch.format) && existing->guest_byte_size <= 1024U * 1024U) {
        return true;
    }
    const bool pot = is_pow2(fetch.width) && is_pow2(fetch.height);
    if (existing->is_dynamic && !is_block_compressed_format(fetch.format) &&
        pot && existing->guest_byte_size <= 4U * 1024U * 1024U) {
        return true;
    }
    return false;
}

// Dilate RGB from opaque/semi-opaque neighbors into alpha==0 border texels (2 passes,
// 8-connected) without modifying alpha or any alpha>0 texel. Prevents bilinear black halo
// and UV-edge bleed on RGBA cutout assets (e.g., 3D temple PNG textures).
void dilate_transparent_rgb_borders(uint8_t* slice_rgba, uint32_t w, uint32_t h, uint32_t alpha_ch) {
    if (!slice_rgba || w < 2U || h < 2U || alpha_ch >= 4U) {
        return;
    }
    const size_t n = static_cast<size_t>(w) * h;
    bool has_zero = false;
    bool has_opaque = false;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t a = slice_rgba[i * 4U + alpha_ch];
        if (a == 0U) {
            has_zero = true;
        } else if (a >= 128U) {
            has_opaque = true;
        }
        if (has_zero && has_opaque) {
            break;
        }
    }
    if (!has_zero || !has_opaque) {
        return;
    }

    std::vector<uint8_t> valid(n, 0U);
    for (size_t i = 0; i < n; ++i) {
        if (slice_rgba[i * 4U + alpha_ch] >= 128U) {
            valid[i] = 1U;
        }
    }

    for (uint32_t pass = 1U; pass <= 2U; ++pass) {
        const uint8_t mark = static_cast<uint8_t>(pass + 1U);
        bool any_filled = false;
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t y0 = (y > 0U) ? (y - 1U) : 0U;
            const uint32_t y1 = std::min(h - 1U, y + 1U);
            for (uint32_t x = 0; x < w; ++x) {
                const size_t idx = static_cast<size_t>(y) * w + x;
                if (slice_rgba[idx * 4U + alpha_ch] != 0U || valid[idx] != 0U) {
                    continue;
                }
                const uint32_t x0 = (x > 0U) ? (x - 1U) : 0U;
                const uint32_t x1 = std::min(w - 1U, x + 1U);
                uint32_t sum[4]{};
                uint32_t count = 0U;
                for (uint32_t ny = y0; ny <= y1; ++ny) {
                    const size_t row = static_cast<size_t>(ny) * w;
                    for (uint32_t nx = x0; nx <= x1; ++nx) {
                        const size_t nidx = row + nx;
                        const uint8_t v = valid[nidx];
                        if (v != 0U && v < mark) {
                            const uint8_t* np = slice_rgba + nidx * 4U;
                            for (uint32_t c = 0; c < 4U; ++c) {
                                sum[c] += np[c];
                            }
                            ++count;
                        }
                    }
                }
                if (count > 0U) {
                    uint8_t* dp = slice_rgba + idx * 4U;
                    for (uint32_t c = 0; c < 4U; ++c) {
                        if (c != alpha_ch) {
                            dp[c] = static_cast<uint8_t>((sum[c] + (count / 2U)) / count);
                        }
                    }
                    valid[idx] = mark;
                    any_filled = true;
                }
            }
        }
        if (!any_filled) {
            break;
        }
    }
}

}  // namespace

TextureCache::~TextureCache() {
    shutdown();
}

void TextureCache::initialize(VulkanBackend* vk, GuestMemory* mem) {
    vk_ = vk;
    mem_ = mem;
    const char* t = std::getenv("WAKFU_TEX_TRACE");
    if (t != nullptr && t[0] != '\0' && t[0] != '0') {
        const unsigned long n = std::strtoul(t, nullptr, 10);
        trace_budget_ = (n > 1UL) ? static_cast<uint32_t>(std::min<unsigned long>(n, 4096UL)) : 16U;
    } else {
        trace_budget_ = 0U;
    }
}

void TextureCache::shutdown() {
    if (!vk_ || vk_->device() == VK_NULL_HANDLE) {
        textures_.clear();
        resolved_by_phys_.clear();
        retired_textures_.clear();
        for (auto& fs : free_slots_) fs.clear();
        return;
    }
    for (auto& [k, tex] : textures_) {
        destroy_texture(tex);
    }
    for (auto& rt : retired_textures_) {
        destroy_texture(rt.tex);
    }
    textures_.clear();
    resolved_by_phys_.clear();
    retired_textures_.clear();
    {
        std::lock_guard<std::mutex> lock(invalidation_mutex_);
        pending_invalidations_.clear();
        has_pending_invalidations_.store(false, std::memory_order_release);
    }
    last_resolved_key_ = 0;
    frame_epoch_ = 0;
    total_uploads_ = 0;
    epoch_skips_ = 0;
    for (int i = 0; i < 4; ++i) {
        next_slot_[i] = 1;
        free_slots_[i].clear();
    }
}

uint32_t TextureCache::set_index_for_dimension(uint32_t dimension) noexcept {
    switch (dimension) {
    case 0U: return 0U;
    case 2U: return 2U;
    case 3U: return 3U;
    default: return 1U;
    }
}

uint32_t TextureCache::alloc_descriptor_slot(uint32_t set_idx, uint32_t max_slots) {
    if (set_idx > 3U) {
        return 0U;
    }
    auto& fl = free_slots_[set_idx];
    if (!fl.empty()) {
        const uint32_t slot = fl.back();
        fl.pop_back();
        return slot;
    }
    if (next_slot_[set_idx] < max_slots) {
        return next_slot_[set_idx]++;
    }
    return 0U;
}

void TextureCache::retire_texture(CachedTexture&& tex) {
    const uint32_t set_idx = set_index_for_dimension(tex.dimension);
    // Keep descriptor pointing to tex.view until all in-flight command buffers finish
    // (UPDATE_AFTER_BIND updates take effect immediately for already-recorded draws).
    retired_textures_.push_back(RetiredTexture{std::move(tex), set_idx, frame_epoch_});
}

void TextureCache::notify_physical_free(uint32_t phys_addr, uint32_t byte_size) {
    if (byte_size == 0U) {
        return;
    }
    const uint32_t aligned_phys = phys_addr & 0x1FFFF000U;
    const uint32_t aligned_size = align_up(byte_size + ((phys_addr & 0xFFFU)), 4096U);
    std::lock_guard<std::mutex> lock(invalidation_mutex_);
    pending_invalidations_.push_back(PhysRange{aligned_phys, aligned_size});
    has_pending_invalidations_.store(true, std::memory_order_release);
}

void TextureCache::drain_pending_invalidations() {
    if (!has_pending_invalidations_.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<PhysRange> ranges;
    {
        std::lock_guard<std::mutex> lock(invalidation_mutex_);
        ranges.swap(pending_invalidations_);
        has_pending_invalidations_.store(false, std::memory_order_release);
    }
    if (ranges.empty() || textures_.empty()) {
        return;
    }

    for (auto it = textures_.begin(); it != textures_.end();) {
        CachedTexture& tex = it->second;
        const uint64_t t_start = tex.base_phys & 0x1FFFF000U;
        const uint64_t t_end = t_start + std::max<uint32_t>(tex.guest_byte_size, 4096U);
        bool overlaps = false;
        for (const auto& r : ranges) {
            const uint64_t r_start = r.base_phys;
            const uint64_t r_end = r_start + r.byte_size;
            if (t_start < r_end && r_start < t_end) {
                overlaps = true;
                break;
            }
        }
        if (overlaps) {
            if (tex.is_resolved_rt) {
                auto rit = resolved_by_phys_.find(tex.base_phys & 0x1FFFF000U);
                if (rit != resolved_by_phys_.end() && rit->second == tex.key) {
                    resolved_by_phys_.erase(rit);
                }
                if (last_resolved_key_ == tex.key) {
                    last_resolved_key_ = 0;
                }
            }
            retire_texture(std::move(tex));
            it = textures_.erase(it);
        } else {
            ++it;
        }
    }
}

void TextureCache::on_begin_frame() {
    ++frame_epoch_;
    drain_pending_invalidations();

    if (retired_textures_.empty()) {
        return;
    }
    size_t write_idx = 0;
    for (size_t i = 0; i < retired_textures_.size(); ++i) {
        auto& rt = retired_textures_[i];
        if (frame_epoch_ >= rt.retire_epoch + VulkanBackend::kFramesInFlight + 1U) {
            if (rt.tex.descriptor_index != 0U && rt.set_idx < 4U) {
                if (vk_) {
                    VkImageView dummy = vk_->dummy_image_view(rt.set_idx);
                    if (dummy != VK_NULL_HANDLE) {
                        vk_->update_sampled_image_descriptor(rt.set_idx, rt.tex.descriptor_index, dummy);
                    }
                }
                free_slots_[rt.set_idx].push_back(rt.tex.descriptor_index);
            }
            destroy_texture(rt.tex);
        } else {
            if (write_idx != i) {
                retired_textures_[write_idx] = std::move(rt);
            }
            ++write_idx;
        }
    }
    retired_textures_.resize(write_idx);
}

void TextureCache::destroy_texture(CachedTexture& tex) {
    VkDevice dev = vk_ ? vk_->device() : VK_NULL_HANDLE;
    if (dev == VK_NULL_HANDLE) {
        return;
    }
    if (tex.view != VK_NULL_HANDLE) {
        vkDestroyImageView(dev, tex.view, nullptr);
        tex.view = VK_NULL_HANDLE;
    }
    if (tex.image != VK_NULL_HANDLE) {
        vkDestroyImage(dev, tex.image, nullptr);
        tex.image = VK_NULL_HANDLE;
    }
    if (tex.memory != VK_NULL_HANDLE) {
        vkFreeMemory(dev, tex.memory, nullptr);
        tex.memory = VK_NULL_HANDLE;
    }
}

CachedTexture* TextureCache::find_by_key(uint64_t key) noexcept {
    auto it = textures_.find(key);
    return (it != textures_.end()) ? &it->second : nullptr;
}

const CachedTexture* TextureCache::find_cached_texture(const xenos::DecodedTextureFetch& fetch) const noexcept {
    const uint64_t key = make_texture_key(fetch);
    auto it = textures_.find(key);
    return (it != textures_.end()) ? &it->second : nullptr;
}

CachedTexture* TextureCache::find_resolved_rt_at(uint32_t base_phys) noexcept {
    drain_pending_invalidations();
    auto it = resolved_by_phys_.find(base_phys & 0x1FFFF000U);
    if (it == resolved_by_phys_.end()) {
        return nullptr;
    }
    return find_by_key(it->second);
}

bool TextureCache::is_resolved_depth_at(uint32_t base_phys) noexcept {
    const CachedTexture* rt = find_resolved_rt_at(base_phys);
    return rt != nullptr && rt->is_depth;
}

CachedTexture* TextureCache::most_recent_resolved_rt() noexcept {
    return (last_resolved_key_ != 0) ? find_by_key(last_resolved_key_) : nullptr;
}

uint32_t TextureCache::resolve_texture(const xenos::DecodedTextureFetch& fetch, VkCommandBuffer cmd) {
    if (!vk_ || !mem_ || fetch.base_phys == 0 || fetch.width == 0 || fetch.height == 0) {
        return 0;
    }
    const bool prof = PerfStats::enabled();
    auto& ps = PerfStats::instance();
    const auto t_resolve0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (prof) {
        ++ps.tex_calls;
    }
    drain_pending_invalidations();

    // If a texture was resolved in GPU from eDRAM to base_phys, return it directly without re-reading stale CPU RAM.
    if (auto* rt = find_resolved_rt_at(fetch.base_phys)) {
        if (rt->dimension == fetch.dimension) {
            const uint32_t rt_gw = (rt->guest_width != 0U) ? rt->guest_width : rt->width;
            const uint32_t rt_gh = (rt->guest_height != 0U) ? rt->guest_height : rt->height;
            if (rt_gw == fetch.width && rt_gh == fetch.height) {
                if (prof) {
                    ++ps.tex_epoch_skips;
                    ps.tex_resolve_ns += static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t_resolve0).count());
                }
                return rt->descriptor_index;
            }
            // Non-32-aligned offscreen RTs (e.g. 250x200 / 373x410 APB props) are resolved with
            // 32-pixel tile-aligned RB_COPY_DEST_PITCH (e.g. 256x224 / 384x416) — optionally scaled
            // by internal_resolution_scale — and sampled with their exact logical width/height.
            // Maintain a GPU-cropped view proportional to the resolved RT's scale so normalized UVs [0..1]
            // map pixel-exact with no squashing or black border.
            if (!rt->is_depth && fetch.dimension == 1U &&
                fetch.width > 0U && fetch.height > 0U &&
                rt_gw > 0U && rt_gh > 0U &&
                fetch.width <= rt_gw && fetch.height <= rt_gh) {
                const double sx = static_cast<double>(rt->width) / static_cast<double>(rt_gw);
                const double sy = static_cast<double>(rt->height) / static_cast<double>(rt_gh);
                const uint32_t crop_w = std::clamp(
                    static_cast<uint32_t>(std::lround(static_cast<double>(fetch.width) * sx)),
                    1U, rt->width);
                const uint32_t crop_h = std::clamp(
                    static_cast<uint32_t>(std::lround(static_cast<double>(fetch.height) * sy)),
                    1U, rt->height);
                const uint64_t crop_key = make_texture_key(fetch);
                CachedTexture* cropped = find_by_key(crop_key);
                if (!cropped || !cropped->is_resolved_rt ||
                    cropped->width != crop_w || cropped->height != crop_h ||
                    cropped->guest_width != fetch.width || cropped->guest_height != fetch.height ||
                    cropped->vk_format != rt->vk_format) {
                    if (cropped) {
                        retire_texture(std::move(*cropped));
                        textures_.erase(crop_key);
                        cropped = nullptr;
                    }
                    const uint32_t slot = alloc_descriptor_slot(1U, 16384U);
                    if (slot != 0U) {
                        CachedTexture ctex{};
                        ctex.key = crop_key;
                        ctex.base_phys = fetch.base_phys & 0x1FFFF000U;
                        ctex.width = crop_w;
                        ctex.height = crop_h;
                        ctex.guest_width = fetch.width;
                        ctex.guest_height = fetch.height;
                        ctex.depth = 1;
                        ctex.dimension = 1;
                        ctex.vk_format = rt->vk_format;
                        ctex.guest_byte_size = align_up(fetch.width, 32U) * align_up(fetch.height, 32U) * 4U;
                        ctex.is_resolved_rt = true;
                        ctex.is_depth = false;
                        ctex.descriptor_index = slot;
                        ctex.resolve_generation = 0;

                        const VkImageUsageFlags usage =
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT;
                        if (vk_->create_image(crop_w, crop_h, 1, 1, VK_IMAGE_TYPE_2D,
                                              rt->vk_format, usage, 0, ctex.image, ctex.memory)) {
                            VkImageViewCreateInfo vci{};
                            vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                            vci.image = ctex.image;
                            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                            vci.format = rt->vk_format;
                            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                            if (vkCreateImageView(vk_->device(), &vci, nullptr, &ctex.view) == VK_SUCCESS) {
                                vk_->update_sampled_image_descriptor(1, ctex.descriptor_index, ctex.view);
                                auto [ins, ok] = textures_.emplace(crop_key, std::move(ctex));
                                cropped = &ins->second;
                            } else {
                                free_slots_[1].push_back(slot);
                                destroy_texture(ctex);
                            }
                        } else {
                            free_slots_[1].push_back(slot);
                        }
                    }
                }
                if (cropped) {
                    if (cropped->resolve_generation != rt->resolve_generation && cmd != VK_NULL_HANDLE) {
                        vk_->end_rendering_if_active();
                        vk_->transition_image(cmd, rt->image, rt->layout,
                                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                        vk_->transition_image(cmd, cropped->image, cropped->layout,
                                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                        VkImageCopy region{};
                        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        region.srcOffset = {0, 0, 0};
                        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        region.dstOffset = {0, 0, 0};
                        region.extent = {crop_w, crop_h, 1};
                        vkCmdCopyImage(cmd, rt->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       cropped->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                        vk_->transition_image(cmd, rt->image, rt->layout,
                                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                        vk_->transition_image(cmd, cropped->image, cropped->layout,
                                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                        cropped->resolve_generation = rt->resolve_generation;
                    }
                    if (prof) {
                        ++ps.tex_epoch_skips;
                        ps.tex_resolve_ns += static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - t_resolve0).count());
                    }
                    return cropped->descriptor_index;
                }
            }
        }
    }

    const uint64_t key = make_texture_key(fetch);
    CachedTexture* existing = find_by_key(key);
    if (existing) {
        if (existing->is_resolved_rt ||
            (existing->last_validated_epoch == frame_epoch_ &&
             !is_intra_frame_dynamic_candidate(fetch, existing))) {
            if (!existing->is_resolved_rt) {
                ++epoch_skips_;
            }
            if (prof) {
                ++ps.tex_epoch_skips;
                ps.tex_resolve_ns += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - t_resolve0).count());
            }
            return existing->descriptor_index;
        }
    }

    const FormatDesc fdesc = describe_xenos_format(fetch.format);
    const uint32_t blocks_w = std::max(1U, (fetch.width + fdesc.block_w - 1U) / fdesc.block_w);
    const uint32_t blocks_h = std::max(1U, (fetch.height + fdesc.block_h - 1U) / fdesc.block_h);
    uint32_t pitch_blocks = std::max(blocks_w, fetch.pitch_texels / fdesc.block_w);
    if (fetch.tiled) {
        pitch_blocks = align_up(pitch_blocks, 32U);
    }
    const uint32_t tile_rows = fetch.tiled ? align_up(blocks_h, 32U) : blocks_h;
    const uint32_t slices = (fetch.dimension == 3U) ? 6U : std::max(1U, fetch.depth);
    const size_t guest_bytes = static_cast<size_t>(pitch_blocks) * tile_rows *
                               fdesc.src_bytes_per_elem * slices;
    const uint32_t va = MemoryManager::physical_to_va(fetch.base_phys);
    if (!mem_->is_committed(va, std::min<size_t>(guest_bytes, 4096U))) {
        return 0;
    }
    const uint8_t* src_ptr = mem_->translate(va);
    const size_t hash_len = mem_->is_committed(va, guest_bytes)
                                ? guest_bytes
                                : static_cast<size_t>(blocks_w) * blocks_h * fdesc.src_bytes_per_elem;

    const bool is_block_comp = is_block_compressed_format(fetch.format);
    const bool is_small_fmt = is_alpha_or_small_format(fetch.format);
    const bool is_glyph_fmt = is_glyph_atlas_format(fetch.format);
    const bool pot_dims = is_pow2(fetch.width) && is_pow2(fetch.height);
    // Full-hash uncompressed small textures (<=256 KB), glyph/alpha/DXT3A atlases (<=1 MB),
    // power-of-two uncompressed/alpha atlases, and already-proven dynamic uncompressed POT atlases.
    // Static block-compressed DXT1/DXT3/DXT5 textures use fast_sample_hash64 + physical-free invalidation.
    const bool always_full_hash =
        (!is_block_comp && hash_len <= 262144U) ||
        (is_glyph_fmt && hash_len <= 1024U * 1024U) ||
        (pot_dims && is_small_fmt && !is_block_comp && hash_len <= 4U * 1024U * 1024U) ||
        (pot_dims && !is_block_comp && hash_len <= 1024U * 1024U) ||
        (existing != nullptr && existing->is_dynamic && !is_block_comp && pot_dims &&
         hash_len <= 4U * 1024U * 1024U);
    const bool periodic_full_audit =
        !always_full_hash && !is_block_comp &&
        existing != nullptr && existing->has_full_hash &&
        hash_len <= 2U * 1024U * 1024U &&
        (((frame_epoch_ + (fetch.base_phys >> 12U)) & 31ULL) == 0ULL);

    const auto t_hash0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t cur_hash = always_full_hash
                                  ? xenos::fast_hash64(src_ptr, hash_len)
                                  : (periodic_full_audit
                                         ? xenos::fast_hash64(src_ptr, hash_len)
                                         : xenos::fast_sample_hash64(src_ptr, hash_len));
    if (prof) {
        ps.tex_hashed_bytes += (always_full_hash || periodic_full_audit || hash_len <= 16384U) ? hash_len : 5120U;
        ps.tex_hash_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t_hash0).count());
    }

    if (existing) {
        const bool unchanged = periodic_full_audit
                                   ? (existing->full_content_hash == cur_hash)
                                   : (existing->content_hash == cur_hash);
        if (existing->is_resolved_rt || unchanged) {
            existing->last_validated_epoch = frame_epoch_;
            if (prof) {
                ++ps.tex_hash_hits;
                ps.tex_resolve_ns += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - t_resolve0).count());
            }
            return existing->descriptor_index;
        }
        existing->is_dynamic = true;
        if (always_full_hash) {
            existing->content_hash = cur_hash;
            existing->full_content_hash = cur_hash;
            existing->has_full_hash = true;
        } else if (periodic_full_audit) {
            existing->content_hash = xenos::fast_sample_hash64(src_ptr, hash_len);
            existing->full_content_hash = cur_hash;
            existing->has_full_hash = true;
        } else {
            existing->content_hash = cur_hash;
            if (!is_block_comp && hash_len <= 8U * 1024U * 1024U) {
                existing->full_content_hash = xenos::fast_hash64(src_ptr, hash_len);
                existing->has_full_hash = true;
            }
        }
        existing->last_validated_epoch = frame_epoch_;
        ++existing->upload_count;
        ++total_uploads_;
        if (trace_budget_ > 0U && existing->upload_count <= 4U) {
            --trace_budget_;
            log::info("[TEX] update phys=0x%08X fmt=%u %ux%u tiled=%d endian=%u bytes=%zu uploads=%u",
                      fetch.base_phys, fetch.format, fetch.width, fetch.height,
                      fetch.tiled ? 1 : 0, fetch.endianness, hash_len, existing->upload_count);
        }
        {
            ScopedPerfNs up_timer(ps.tex_upload_ns);
            ++ps.tex_uploads;
            upload_guest_texture(*existing, fetch, cmd);
        }
        if (prof) {
            ps.tex_resolve_ns += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t_resolve0).count());
        }
        return existing->descriptor_index;
    }

    CachedTexture tex{};
    tex.key = key;
    tex.base_phys = fetch.base_phys;
    tex.width = fetch.width;
    tex.height = fetch.height;
    tex.guest_width = fetch.width;
    tex.guest_height = fetch.height;
    tex.depth = (fetch.dimension == 2U) ? fetch.depth : 1U;
    tex.dimension = fetch.dimension;
    tex.vk_format = fdesc.vk_format;
    tex.guest_byte_size = static_cast<uint32_t>(std::min<size_t>(guest_bytes, 0x20000000ULL));
    tex.xenos_format = fetch.format;
    tex.upload_count = 1U;
    tex.content_hash = cur_hash;
    if (always_full_hash) {
        tex.full_content_hash = cur_hash;
        tex.has_full_hash = true;
    } else if (!is_block_comp && hash_len <= 8U * 1024U * 1024U) {
        tex.full_content_hash = xenos::fast_hash64(src_ptr, hash_len);
        tex.has_full_hash = true;
    }
    tex.last_validated_epoch = frame_epoch_;
    tex.is_resolved_rt = false;
    tex.is_dynamic = false;

    uint32_t set_idx = 1;
    uint32_t max_slots = 16384;
    VkImageType img_type = VK_IMAGE_TYPE_2D;
    VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;
    uint32_t layers = 1;
    VkImageCreateFlags flags = 0;

    if (fetch.dimension == 0U) {
        set_idx = 0;
        max_slots = 256;
        img_type = VK_IMAGE_TYPE_1D;
        view_type = VK_IMAGE_VIEW_TYPE_1D;
    } else if (fetch.dimension == 2U) {
        set_idx = 2;
        max_slots = 128;
        img_type = VK_IMAGE_TYPE_3D;
        view_type = VK_IMAGE_VIEW_TYPE_3D;
    } else if (fetch.dimension == 3U) {
        set_idx = 3;
        max_slots = 128;
        img_type = VK_IMAGE_TYPE_2D;
        view_type = VK_IMAGE_VIEW_TYPE_CUBE;
        layers = 6;
        flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    } else {
        set_idx = 1;
        max_slots = 16384;
        img_type = VK_IMAGE_TYPE_2D;
        view_type = VK_IMAGE_VIEW_TYPE_2D;
    }
    tex.descriptor_index = alloc_descriptor_slot(set_idx, max_slots);
    if (tex.descriptor_index == 0) {
        return 0;
    }

    const auto t_up0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk_->physical_device(), tex.vk_format, &fp);
    VkImageUsageFlags img_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) != 0U) {
        img_usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    if (!vk_->create_image(tex.width, tex.height, tex.depth, layers, img_type, tex.vk_format,
                           img_usage, flags,
                           tex.image, tex.memory)) {
        free_slots_[set_idx].push_back(tex.descriptor_index);
        return 0;
    }

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = tex.image;
    vci.viewType = view_type;
    vci.format = tex.vk_format;
    vci.components.r = map_xenos_swizzle((fetch.swizzle >> 0U) & 0x7U, 0);
    vci.components.g = map_xenos_swizzle((fetch.swizzle >> 3U) & 0x7U, 1);
    vci.components.b = map_xenos_swizzle((fetch.swizzle >> 6U) & 0x7U, 2);
    vci.components.a = map_xenos_swizzle((fetch.swizzle >> 9U) & 0x7U, 3);
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    if (vkCreateImageView(vk_->device(), &vci, nullptr, &tex.view) != VK_SUCCESS) {
        free_slots_[set_idx].push_back(tex.descriptor_index);
        destroy_texture(tex);
        return 0;
    }

    if (!upload_guest_texture(tex, fetch, cmd)) {
        free_slots_[set_idx].push_back(tex.descriptor_index);
        destroy_texture(tex);
        return 0;
    }

    vk_->update_sampled_image_descriptor(set_idx, tex.descriptor_index, tex.view);
    ++total_uploads_;
    if (trace_budget_ > 0U) {
        --trace_budget_;
        log::info("[TEX] create phys=0x%08X fmt=%u %ux%u pitch=%u tiled=%d endian=%u swz=0x%03X bytes=%zu full=%d",
                  fetch.base_phys, fetch.format, fetch.width, fetch.height, fetch.pitch_texels,
                  fetch.tiled ? 1 : 0, fetch.endianness, fetch.swizzle, hash_len, always_full_hash ? 1 : 0);
    }
    if (prof) {
        ++ps.tex_uploads;
        const auto now = std::chrono::steady_clock::now();
        ps.tex_upload_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - t_up0).count());
        ps.tex_resolve_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - t_resolve0).count());
    }
    auto [it, inserted] = textures_.emplace(key, std::move(tex));
    return it->second.descriptor_index;
}

bool TextureCache::upload_guest_texture(CachedTexture& tex,
                                        const xenos::DecodedTextureFetch& fetch,
                                        VkCommandBuffer cmd) {
    const FormatDesc fdesc = describe_xenos_format(fetch.format);
    const uint32_t blocks_w = std::max(1U, (fetch.width + fdesc.block_w - 1U) / fdesc.block_w);
    const uint32_t blocks_h = std::max(1U, (fetch.height + fdesc.block_h - 1U) / fdesc.block_h);
    const uint32_t slices = (fetch.dimension == 3U) ? 6U : std::max(1U, fetch.depth);
    const bool is_dxt3a =
        (fetch.format == xenos::FMT_DXT3A || fetch.format == xenos::FMT_DXT3A_AS_1_1_1_1);

    uint32_t pitch_blocks = std::max(blocks_w, fetch.pitch_texels / fdesc.block_w);
    if (fetch.tiled) {
        pitch_blocks = align_up(pitch_blocks, 32U);
    }

    const size_t dst_slice_bytes = is_dxt3a
        ? (static_cast<size_t>(tex.width) * tex.height * 4U)
        : (static_cast<size_t>(blocks_w) * blocks_h * fdesc.bytes_per_block);
    const size_t dst_total_bytes = dst_slice_bytes * slices;

    RingAllocation alloc{};
    if (!vk_->alloc_upload(dst_total_bytes, 16U, alloc)) {
        return false;
    }

    const uint32_t va = MemoryManager::physical_to_va(fetch.base_phys);
    const uint8_t* guest_base = mem_->translate(va);

    // Safe upper bound of committed guest bytes for clamping tiled accesses
    size_t max_avail_bytes = 0;
    const size_t src_pitch_bytes = static_cast<size_t>(pitch_blocks) * fdesc.src_bytes_per_elem;
    const size_t slice_stride_bytes =
        src_pitch_bytes * (fetch.tiled ? align_up(blocks_h, 32U) : blocks_h);
    const size_t est_src_bytes = slice_stride_bytes * slices;
    if (mem_->is_committed(va, est_src_bytes)) {
        max_avail_bytes = est_src_bytes;
    } else {
        size_t page = 4096U;
        while (page <= est_src_bytes && mem_->is_committed(va, page)) {
            max_avail_bytes = page;
            page += 4096U;
        }
    }

    auto* out_bytes = static_cast<uint8_t*>(alloc.cpu_ptr);
    const size_t dst_row_bytes = static_cast<size_t>(blocks_w) * fdesc.bytes_per_block;
    const bool bulk_eligible =
        !fetch.tiled && !is_dxt3a && !fdesc.decode_to_rgba8 &&
        fdesc.src_bytes_per_elem == fdesc.bytes_per_block &&
        (fetch.endianness == 0U ||
         ((src_pitch_bytes % 4U) == 0U && (dst_row_bytes % 4U) == 0U));

    for (uint32_t z = 0; z < slices; ++z) {
        const size_t src_slice_off = static_cast<size_t>(z) * slice_stride_bytes;
        uint8_t* dst_slice = out_bytes + static_cast<size_t>(z) * dst_slice_bytes;
        const size_t needed_end =
            (blocks_h > 0U)
                ? (src_slice_off + static_cast<size_t>(blocks_h - 1U) * src_pitch_bytes + dst_row_bytes)
                : src_slice_off;
        const bool can_bulk_copy =
            bulk_eligible && (needed_end <= max_avail_bytes) &&
            (fetch.endianness == 0U || (src_slice_off % 4U) == 0U);

        if (can_bulk_copy) {
            if (src_pitch_bytes == dst_row_bytes) {
                if (fetch.endianness == 0U) {
                    std::memcpy(dst_slice, guest_base + src_slice_off, dst_slice_bytes);
                } else {
                    xenos::swap_endian_words(dst_slice, guest_base + src_slice_off,
                                             dst_slice_bytes, fetch.endianness);
                }
            } else {
                for (uint32_t by = 0; by < blocks_h; ++by) {
                    const uint8_t* src_row =
                        guest_base + src_slice_off + static_cast<size_t>(by) * src_pitch_bytes;
                    uint8_t* dst_row = dst_slice + static_cast<size_t>(by) * dst_row_bytes;
                    if (fetch.endianness == 0U) {
                        std::memcpy(dst_row, src_row, dst_row_bytes);
                    } else {
                        xenos::swap_endian_words(dst_row, src_row, dst_row_bytes, fetch.endianness);
                    }
                }
            }
        } else {
            std::memset(dst_slice, 0, dst_slice_bytes);
            for (uint32_t by = 0; by < blocks_h; ++by) {
                for (uint32_t bx = 0; bx < blocks_w; ++bx) {
                    const uint32_t src_idx = fetch.tiled
                        ? xenos::xg_address_2d_tiled_offset(bx, by, pitch_blocks, fdesc.src_log2_bpb)
                        : (by * pitch_blocks + bx);
                    const size_t src_byte_off = src_slice_off + static_cast<size_t>(src_idx) * fdesc.src_bytes_per_elem;
                    if (src_byte_off + fdesc.src_bytes_per_elem > max_avail_bytes) {
                        continue;
                    }
                    uint8_t swapped[16]{};
                    xenos::read_swapped_element(swapped, guest_base, src_byte_off,
                                                fdesc.src_bytes_per_elem, fetch.endianness, max_avail_bytes);
                    if (is_dxt3a) {
                        for (uint32_t py = 0; py < 4U; ++py) {
                            const uint32_t y = by * 4U + py;
                            if (y >= tex.height) break;
                            const uint16_t row16 =
                                static_cast<uint16_t>(swapped[py * 2U]) |
                                (static_cast<uint16_t>(swapped[py * 2U + 1U]) << 8U);
                            for (uint32_t px = 0; px < 4U; ++px) {
                                const uint32_t x = bx * 4U + px;
                                if (x >= tex.width) break;
                                const uint8_t a8 = static_cast<uint8_t>(((row16 >> (px * 4U)) & 0xFU) * 17U);
                                uint8_t* p = dst_slice + (static_cast<size_t>(y) * tex.width + x) * 4U;
                                p[0] = a8;
                                p[1] = a8;
                                p[2] = a8;
                                p[3] = a8;
                            }
                        }
                        continue;
                    }
                    uint8_t* dst_elem = dst_slice +
                                        (static_cast<size_t>(by) * blocks_w + bx) * fdesc.bytes_per_block;
                    if (fdesc.decode_to_rgba8) {
                        decode_to_rgba8_pixel(fetch.format, swapped, dst_elem);
                    } else {
                        std::memcpy(dst_elem, swapped, fdesc.bytes_per_block);
                    }
                }
            }
        }

        const uint32_t alpha_ch = (fetch.swizzle >> 9U) & 0x7U;
        if (!tex.is_dynamic && fetch.width >= 4U && fetch.height >= 4U &&
            tex.vk_format == VK_FORMAT_R8G8B8A8_UNORM &&
            fdesc.block_w == 1U && fdesc.block_h == 1U &&
            !is_dxt3a && !is_glyph_atlas_format(fetch.format) && alpha_ch < 4U) {
            dilate_transparent_rgb_borders(dst_slice, tex.width, tex.height, alpha_ch);
        }
    }

    vk_->end_rendering_if_active();
    vk_->transition_image(cmd, tex.image, tex.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_ASPECT_COLOR_BIT, slices);

    VkBufferImageCopy region{};
    region.bufferOffset = alloc.offset;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, slices};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {tex.width, tex.height, tex.depth};
    vkCmdCopyBufferToImage(cmd, alloc.buffer, tex.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    vk_->transition_image(cmd, tex.image, tex.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_IMAGE_ASPECT_COLOR_BIT, slices);
    return true;
}

CachedTexture* TextureCache::acquire_resolved_rt(uint32_t base_phys,
                                                 uint32_t width,
                                                 uint32_t height,
                                                 VkFormat vk_format,
                                                 uint32_t /*xenos_format*/,
                                                 uint32_t swizzle,
                                                 VkCommandBuffer cmd,
                                                 bool is_depth,
                                                 uint32_t guest_width,
                                                 uint32_t guest_height) {
    if (!vk_ || base_phys == 0 || width == 0 || height == 0) {
        return nullptr;
    }
    drain_pending_invalidations();
    const uint32_t gw = (guest_width != 0U) ? guest_width : width;
    const uint32_t gh = (guest_height != 0U) ? guest_height : height;
    const uint32_t aligned_phys = base_phys & 0x1FFFF000U;
    if (auto* existing = find_resolved_rt_at(aligned_phys)) {
        if (existing->width == width && existing->height == height &&
            existing->guest_width == gw && existing->guest_height == gh &&
            existing->vk_format == vk_format && existing->is_depth == is_depth) {
            if (!is_depth) {
                last_resolved_key_ = existing->key;
            }
            return existing;
        }
        const uint64_t old_key = existing->key;
        if (last_resolved_key_ == old_key) {
            last_resolved_key_ = 0;
        }
        retire_texture(std::move(*existing));
        textures_.erase(old_key);
        resolved_by_phys_.erase(aligned_phys);
    }

    const uint32_t slot = alloc_descriptor_slot(1U, 16384U);
    if (slot == 0U) {
        return nullptr;
    }

    const uint64_t key = (0x8000000000000000ULL | aligned_phys) ^
                         (static_cast<uint64_t>(width) << 32) ^
                         (static_cast<uint64_t>(height) << 48);
    if (auto old_it = textures_.find(key); old_it != textures_.end()) {
        retire_texture(std::move(old_it->second));
        textures_.erase(old_it);
    }

    CachedTexture tex{};
    tex.key = key;
    tex.base_phys = aligned_phys;
    tex.width = width;
    tex.height = height;
    tex.guest_width = gw;
    tex.guest_height = gh;
    tex.depth = 1;
    tex.dimension = 1;
    tex.vk_format = vk_format;
    tex.guest_byte_size = align_up(gw, 32U) * align_up(gh, 32U) * 4U;
    tex.is_resolved_rt = true;
    tex.is_depth = is_depth;
    tex.descriptor_index = slot;

    const VkImageUsageFlags usage = is_depth
        ? (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
        : (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
           VK_IMAGE_USAGE_SAMPLED_BIT);

    if (!vk_->create_image(width, height, 1, 1, VK_IMAGE_TYPE_2D, vk_format, usage,
                           0, tex.image, tex.memory)) {
        free_slots_[1].push_back(slot);
        return nullptr;
    }

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = tex.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = vk_format;
    if (is_depth) {
        vci.components.r = VK_COMPONENT_SWIZZLE_R;
        vci.components.g = VK_COMPONENT_SWIZZLE_R;
        vci.components.b = VK_COMPONENT_SWIZZLE_R;
        vci.components.a = VK_COMPONENT_SWIZZLE_ONE;
        vci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    } else {
        vci.components.r = map_xenos_swizzle((swizzle >> 0U) & 0x7U, 0);
        vci.components.g = map_xenos_swizzle((swizzle >> 3U) & 0x7U, 1);
        vci.components.b = map_xenos_swizzle((swizzle >> 6U) & 0x7U, 2);
        vci.components.a = map_xenos_swizzle((swizzle >> 9U) & 0x7U, 3);
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    if (vkCreateImageView(vk_->device(), &vci, nullptr, &tex.view) != VK_SUCCESS) {
        free_slots_[1].push_back(slot);
        destroy_texture(tex);
        return nullptr;
    }

    if (cmd != VK_NULL_HANDLE) {
        if (is_depth) {
            const VkImageAspectFlags ds_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            vk_->transition_image(cmd, tex.image, tex.layout,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ds_aspect);
            VkClearDepthStencilValue dv{1.0f, 0};
            VkImageSubresourceRange rng{ds_aspect, 0, 1, 0, 1};
            vkCmdClearDepthStencilImage(cmd, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rng);
            vk_->transition_image(cmd, tex.image, tex.layout,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, ds_aspect);
        } else {
            vk_->transition_image(cmd, tex.image, tex.layout,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            VkClearColorValue cv{};
            VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rng);
            vk_->transition_image(cmd, tex.image, tex.layout,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        }
    }

    vk_->update_sampled_image_descriptor(1, tex.descriptor_index, tex.view);
    auto [it, inserted] = textures_.emplace(key, std::move(tex));
    resolved_by_phys_[aligned_phys] = key;
    if (!is_depth) {
        last_resolved_key_ = key;
    }
    return &it->second;
}

}  // namespace wakfu
