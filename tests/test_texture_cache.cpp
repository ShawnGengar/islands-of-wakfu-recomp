#include "gpu/texture_cache.h"
#include "gpu/vulkan_backend.h"
#include "gpu/xenos_regs.h"
#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "memory/guest_memory.h"

#include <cstdio>
#include <cstring>
#include <vector>

#define ASSERT_TRUE(cond)                                                            \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "ASSERT_TRUE failed (%s:%d): %s\n",                 \
                         __FILE__, __LINE__, #cond);                                 \
            return 1;                                                                \
        }                                                                            \
    } while (0)

#define ASSERT_EQ(a, b)                                                              \
    do {                                                                             \
        const auto _va = (a);                                                        \
        const auto _vb = (b);                                                        \
        if (_va != _vb) {                                                            \
            std::fprintf(stderr, "ASSERT_EQ failed (%s:%d): %s != %s (%lld vs %lld)\n", \
                         __FILE__, __LINE__, #a, #b,                                 \
                         static_cast<long long>(_va), static_cast<long long>(_vb));  \
            return 1;                                                                \
        }                                                                            \
    } while (0)

namespace {

bool readback_image_bytes(wakfu::VulkanBackend& vk,
                          const wakfu::CachedTexture& tex,
                          uint32_t bpp,
                          std::vector<uint8_t>& out_bytes) {
    const VkDeviceSize byte_size = static_cast<VkDeviceSize>(tex.width) * tex.height * bpp;
    VkBuffer stg_buf = VK_NULL_HANDLE;
    VkDeviceMemory stg_mem = VK_NULL_HANDLE;
    if (!vk.create_buffer(byte_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          stg_buf, stg_mem)) {
        return false;
    }

    if (!vk.begin_frame()) {
        vkDestroyBuffer(vk.device(), stg_buf, nullptr);
        vkFreeMemory(vk.device(), stg_mem, nullptr);
        return false;
    }
    VkCommandBuffer cmd = vk.current_cmd();
    VkImageLayout layout = tex.layout;
    vk.transition_image(cmd, tex.image, layout,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {tex.width, tex.height, 1};
    vkCmdCopyImageToBuffer(cmd, tex.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           stg_buf, 1, &copy);
    vk.transition_image(cmd, tex.image, layout,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

    if (!vk.present_and_capture(0U, false, {}, nullptr, nullptr)) {
        vkDestroyBuffer(vk.device(), stg_buf, nullptr);
        vkFreeMemory(vk.device(), stg_mem, nullptr);
        return false;
    }
    vkDeviceWaitIdle(vk.device());

    void* mapped = nullptr;
    if (vkMapMemory(vk.device(), stg_mem, 0, byte_size, 0, &mapped) != VK_SUCCESS || !mapped) {
        vkDestroyBuffer(vk.device(), stg_buf, nullptr);
        vkFreeMemory(vk.device(), stg_mem, nullptr);
        return false;
    }
    out_bytes.resize(static_cast<size_t>(byte_size));
    std::memcpy(out_bytes.data(), mapped, static_cast<size_t>(byte_size));
    vkUnmapMemory(vk.device(), stg_mem);
    vkDestroyBuffer(vk.device(), stg_buf, nullptr);
    vkFreeMemory(vk.device(), stg_mem, nullptr);
    return true;
}

wakfu::xenos::DecodedTextureFetch make_2d_fetch(uint32_t phys,
                                                uint32_t width,
                                                uint32_t height,
                                                uint32_t format,
                                                bool tiled,
                                                uint32_t endian = 0U) {
    wakfu::xenos::DecodedTextureFetch f{};
    f.type = 2U;
    f.tiled = tiled;
    f.pitch_texels = width;
    f.format = format;
    f.endianness = endian;
    f.base_phys = phys;
    f.dimension = 1U;
    f.width = width;
    f.height = height;
    f.depth = 1U;
    f.swizzle = 0x688U;
    return f;
}

}  // namespace

int main() {
    wakfu::GuestMemory mem;
    ASSERT_TRUE(mem.initialize());
    ASSERT_TRUE(mem.commit(wakfu::KernelGlobals::kKernelGlobalsBase,
                           wakfu::KernelGlobals::kKernelGlobalsSize));
    wakfu::MemoryManager mm(mem);
    ASSERT_TRUE(mm.initialize());

    wakfu::VulkanBackend vk;
    if (!vk.initialize(nullptr, nullptr, 1280U, 720U, &mem, true)) {
        std::printf("[SKIP] test_texture_cache: no Vulkan 1.3 device available\n");
        return 0;
    }

    auto& tc = vk.texture_cache();

    // 1. 512x512 FMT_8 linear font atlas (256 KB) partial glyph update (both cross-frame and intra-frame)
    {
        constexpr uint32_t kW = 512U;
        constexpr uint32_t kH = 512U;
        const uint32_t atlas_va = mm.mm_allocate_physical(0U, kW * kH, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        ASSERT_TRUE(atlas_va != 0U);
        const uint32_t atlas_phys = wakfu::MemoryManager::va_to_physical(atlas_va);
        auto* atlas_ptr = static_cast<uint8_t*>(mem.translate(atlas_va));
        std::memset(atlas_ptr, 0, kW * kH);

        // Initial glyph 'A' in top rows (0..7)
        for (uint32_t y = 0; y < 8U; ++y) {
            for (uint32_t x = 0; x < 8U; ++x) {
                atlas_ptr[y * kW + x] = static_cast<uint8_t>(0x80U + x + y);
            }
        }
        const uint64_t sample_before = wakfu::xenos::fast_sample_hash64(atlas_ptr, kW * kH);

        const auto fetch = make_2d_fetch(atlas_phys, kW, kH, wakfu::xenos::FMT_8, false);
        ASSERT_TRUE(vk.begin_frame());
        const uint32_t slot1 = tc.resolve_texture(fetch, vk.current_cmd());
        ASSERT_TRUE(slot1 != 0U);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));

        const wakfu::CachedTexture* cached = tc.find_cached_texture(fetch);
        ASSERT_TRUE(cached != nullptr);
        ASSERT_EQ(cached->upload_count, 1U);

        // Write glyph 'B' (12x16) at interior coordinates (200, 200), outside fast_sample_hash64 windows
        for (uint32_t gy = 0; gy < 16U; ++gy) {
            for (uint32_t gx = 0; gx < 12U; ++gx) {
                atlas_ptr[(200U + gy) * kW + (200U + gx)] = static_cast<uint8_t>(0xC0U + ((gx + gy) & 0x3FU));
            }
        }
        const uint64_t sample_after = wakfu::xenos::fast_sample_hash64(atlas_ptr, kW * kH);
        // Confirm fast_sample_hash64 alone was blind to this interior font update
        ASSERT_EQ(sample_before, sample_after);

        // Resolve in a new frame -> must detect the partial update and re-upload
        ASSERT_TRUE(vk.begin_frame());
        const uint32_t slot2 = tc.resolve_texture(fetch, vk.current_cmd());
        ASSERT_EQ(slot2, slot1);
        ASSERT_EQ(cached->upload_count, 2U);
        ASSERT_TRUE(cached->is_dynamic);

        // Intra-frame update: write glyph 'C' at (300, 120) and resolve again in the SAME frame
        for (uint32_t gy = 0; gy < 12U; ++gy) {
            for (uint32_t gx = 0; gx < 10U; ++gx) {
                atlas_ptr[(120U + gy) * kW + (300U + gx)] = 0xEEU;
            }
        }
        const uint32_t slot3 = tc.resolve_texture(fetch, vk.current_cmd());
        ASSERT_EQ(slot3, slot1);
        ASSERT_EQ(cached->upload_count, 3U);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));

        // Verify actual GPU image texels via staging readback
        std::vector<uint8_t> gpu_bytes;
        ASSERT_TRUE(readback_image_bytes(vk, *cached, 1U, gpu_bytes));
        ASSERT_EQ(gpu_bytes[0 * kW + 0], 0x80U);
        ASSERT_EQ(gpu_bytes[7 * kW + 7], 0x8EU);
        ASSERT_EQ(gpu_bytes[200 * kW + 200], 0xC0U);
        ASSERT_EQ(gpu_bytes[215 * kW + 211], static_cast<uint8_t>(0xC0U + ((11U + 15U) & 0x3FU)));
        ASSERT_EQ(gpu_bytes[120 * kW + 300], 0xEEU);
        ASSERT_EQ(gpu_bytes[131 * kW + 309], 0xEEU);
    }

    // 2. 512x512 FMT_8_8_8_8 (1 MB) tiled font atlas partial interior update
    {
        constexpr uint32_t kW = 512U;
        constexpr uint32_t kH = 512U;
        const uint32_t rgba_va = mm.mm_allocate_physical(0U, kW * kH * 4U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        ASSERT_TRUE(rgba_va != 0U);
        const uint32_t rgba_phys = wakfu::MemoryManager::va_to_physical(rgba_va);
        auto* rgba_ptr = static_cast<uint8_t*>(mem.translate(rgba_va));
        std::memset(rgba_ptr, 0, kW * kH * 4U);

        const auto fetch = make_2d_fetch(rgba_phys, kW, kH, wakfu::xenos::FMT_8_8_8_8, true);
        ASSERT_TRUE(vk.begin_frame());
        const uint32_t slot1 = tc.resolve_texture(fetch, vk.current_cmd());
        ASSERT_TRUE(slot1 != 0U);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));

        const wakfu::CachedTexture* cached = tc.find_cached_texture(fetch);
        ASSERT_TRUE(cached != nullptr);
        ASSERT_EQ(cached->upload_count, 1U);

        // Write a tiled glyph pixel at (180, 180) inside the middle of the 1 MB atlas
        const uint32_t tiled_idx = wakfu::xenos::xg_address_2d_tiled_offset(180U, 180U, kW, 2U);
        const uint64_t s_before = wakfu::xenos::fast_sample_hash64(rgba_ptr, kW * kH * 4U);
        rgba_ptr[tiled_idx * 4U + 0U] = 0x11U;
        rgba_ptr[tiled_idx * 4U + 1U] = 0x22U;
        rgba_ptr[tiled_idx * 4U + 2U] = 0x33U;
        rgba_ptr[tiled_idx * 4U + 3U] = 0xFFU;
        const uint64_t s_after = wakfu::xenos::fast_sample_hash64(rgba_ptr, kW * kH * 4U);
        ASSERT_EQ(s_before, s_after);

        ASSERT_TRUE(vk.begin_frame());
        const uint32_t slot2 = tc.resolve_texture(fetch, vk.current_cmd());
        ASSERT_EQ(slot2, slot1);
        ASSERT_EQ(cached->upload_count, 2U);
        ASSERT_TRUE(cached->is_dynamic);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));

        std::vector<uint8_t> gpu_bytes;
        ASSERT_TRUE(readback_image_bytes(vk, *cached, 4U, gpu_bytes));
        const size_t px_off = (180U * kW + 180U) * 4U;
        ASSERT_EQ(gpu_bytes[px_off + 0U], 0x11U);
        ASSERT_EQ(gpu_bytes[px_off + 1U], 0x22U);
        ASSERT_EQ(gpu_bytes[px_off + 2U], 0x33U);
        ASSERT_EQ(gpu_bytes[px_off + 3U], 0xFFU);
    }

    // 3. Sub-word texels with GPU endian swap: FMT_8 A8 atlas stored as 8-in-32 (endian=2) and 8-in-16 (endian=1).
    //    Regression: per-texel swap_endian_words(byte_count=1) wrote nothing -> glyph atlases uploaded as all-zero.
    for (uint32_t endian : {1U, 2U}) {
        constexpr uint32_t kW = 64U;
        constexpr uint32_t kH = 16U;
        const uint32_t va = mm.mm_allocate_physical(0U, kW * kH, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        ASSERT_TRUE(va != 0U);
        const uint32_t phys = wakfu::MemoryManager::va_to_physical(va);
        auto* p = static_cast<uint8_t*>(mem.translate(va));
        const size_t unit = (endian == 2U) ? 4U : 2U;
        // Logical texel i lives at guest byte (i ^ (unit-1)) inside each big-endian word.
        for (uint32_t i = 0; i < kW * kH; ++i) {
            p[i ^ static_cast<uint32_t>(unit - 1U)] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
        }
        const auto fetch = make_2d_fetch(phys, kW, kH, wakfu::xenos::FMT_8, false, endian);
        ASSERT_TRUE(vk.begin_frame());
        ASSERT_TRUE(tc.resolve_texture(fetch, vk.current_cmd()) != 0U);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));
        const wakfu::CachedTexture* cached = tc.find_cached_texture(fetch);
        ASSERT_TRUE(cached != nullptr);
        std::vector<uint8_t> gpu_bytes;
        ASSERT_TRUE(readback_image_bytes(vk, *cached, 1U, gpu_bytes));
        for (uint32_t i = 0; i < kW * kH; ++i) {
            ASSERT_EQ(gpu_bytes[i], static_cast<uint8_t>((i * 7U + 3U) & 0xFFU));
        }
    }

    // 4. Pure helper: 2-byte texel (4_4_4_4 / 5_6_5) inside 8-in-32 words.
    {
        const uint8_t guest[4] = {0x11U, 0x22U, 0x33U, 0x44U};  // BE word 0x11223344 -> LE 16-bit texels 0x3344, 0x1122
        uint8_t out[2]{};
        wakfu::xenos::read_swapped_element(out, guest, 0U, 2U, 2U, 4U);
        ASSERT_EQ(out[0] | (out[1] << 8), 0x3344);
        wakfu::xenos::read_swapped_element(out, guest, 2U, 2U, 2U, 4U);
        ASSERT_EQ(out[0] | (out[1] << 8), 0x1122);
    }

    // 5. Non-32/80-aligned offscreen RT (e.g. 250x200 APB drum, 373x410 statue):
    //    - ensure_color_target(0, 250, 200) must return the same backing eDRAM image as
    //      ensure_color_target(0, 256, 224) and ensure_color_target(0, 320, 200).
    //    - resolve_edram_to_texture at tile-aligned 256x224 followed by TextureCache::resolve_texture
    //      at logical 250x200 must return a GPU-cropped 250x200 texture containing the rendered pixels
    //      (not zeroed CPU RAM), and refresh when the RT is re-resolved.
    {
        constexpr uint32_t kLogW = 250U;
        constexpr uint32_t kLogH = 200U;
        constexpr uint32_t kResW = 256U;
        constexpr uint32_t kResH = 224U;
        const uint32_t rt_va = mm.mm_allocate_physical(0U, kResW * kResH * 4U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        ASSERT_TRUE(rt_va != 0U);
        const uint32_t rt_phys = wakfu::MemoryManager::va_to_physical(rt_va);
        std::memset(mem.translate(rt_va), 0, kResW * kResH * 4U);

        ASSERT_TRUE(vk.begin_frame());
        wakfu::EdramAttachment* c_draw = vk.ensure_color_target(0U, kLogW, kLogH);
        wakfu::EdramAttachment* c_res1 = vk.ensure_color_target(0U, kResW, kResH);
        wakfu::EdramAttachment* c_res2 = vk.ensure_color_target(0U, 320U, kLogH);
        ASSERT_TRUE(c_draw != nullptr);
        ASSERT_TRUE(c_draw == c_res1);
        ASSERT_TRUE(c_draw == c_res2);

        const float magenta[4] = {1.0f, 0.25f, 0.75f, 1.0f};
        const VkRect2D rect{{0, 0}, {kLogW, kLogH}};
        vk.clear_targets(c_draw, nullptr, true, magenta, false, 1.0f, 0U, rect);
        vk.resolve_edram_to_texture(c_res1, rt_phys, kResW, kResH, kResW, kResH, 0U, 0U,
                                    wakfu::xenos::FMT_8_8_8_8, 0x00000688U);

        const auto fetch_apb = make_2d_fetch(rt_phys, kLogW, kLogH, wakfu::xenos::FMT_8_8_8_8, true);
        const uint32_t slot = tc.resolve_texture(fetch_apb, vk.current_cmd());
        ASSERT_TRUE(slot != 0U);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));

        const wakfu::CachedTexture* cropped = tc.find_cached_texture(fetch_apb);
        ASSERT_TRUE(cropped != nullptr);
        ASSERT_TRUE(cropped->is_resolved_rt);
        ASSERT_EQ(cropped->width, kLogW);
        ASSERT_EQ(cropped->height, kLogH);

        // Read back a pixel from the cropped 250x200 texture and verify it has the rendered magenta color
        // (not 0x00 from zeroed guest RAM).
        std::vector<uint8_t> gpu_bytes;
        ASSERT_TRUE(readback_image_bytes(vk, *cropped, 4U, gpu_bytes));
        const size_t mid = (100U * kLogW + 125U) * 4U;
        ASSERT_EQ(gpu_bytes[mid + 0U], 255U);
        ASSERT_TRUE(gpu_bytes[mid + 1U] >= 63U && gpu_bytes[mid + 1U] <= 65U);
        ASSERT_TRUE(gpu_bytes[mid + 2U] >= 190U && gpu_bytes[mid + 2U] <= 192U);
        ASSERT_EQ(gpu_bytes[mid + 3U], 255U);

        // Re-resolve with a different color (green) and verify cropped view refreshes via resolve_generation.
        ASSERT_TRUE(vk.begin_frame());
        const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
        vk.clear_targets(c_draw, nullptr, true, green, false, 1.0f, 0U, rect);
        vk.resolve_edram_to_texture(c_res1, rt_phys, kResW, kResH, kResW, kResH, 0U, 0U,
                                    wakfu::xenos::FMT_8_8_8_8, 0x00000688U);
        const uint32_t slot2 = tc.resolve_texture(fetch_apb, vk.current_cmd());
        ASSERT_EQ(slot2, slot);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));

        ASSERT_TRUE(readback_image_bytes(vk, *cropped, 4U, gpu_bytes));
        ASSERT_EQ(gpu_bytes[mid + 0U], 0U);
        ASSERT_EQ(gpu_bytes[mid + 1U], 255U);
        ASSERT_EQ(gpu_bytes[mid + 2U], 0U);
        ASSERT_EQ(gpu_bytes[mid + 3U], 255U);
    }

    // 6. Intra-frame epoch skipping for static DXT5/RGBA8 sheets vs intra-frame detection on FMT_8 glyph atlas:
    //    - Repeat binds within the same frame for static 256x256 DXT5 (64 KB) and 256x256 tiled RGBA8 (256 KB)
    //      must hit the epoch skip fast path without re-hashing.
    //    - A 256x256 linear FMT_8 font atlas modified mid-frame on its very first frame must still be re-uploaded.
    {
        constexpr uint32_t kW = 256U;
        constexpr uint32_t kH = 256U;

        const uint32_t dxt_va = mm.mm_allocate_physical(0U, 65536U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        const uint32_t rgba_va = mm.mm_allocate_physical(0U, kW * kH * 4U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        const uint32_t font_va = mm.mm_allocate_physical(0U, kW * kH, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        ASSERT_TRUE(dxt_va != 0U && rgba_va != 0U && font_va != 0U);

        const uint32_t dxt_phys = wakfu::MemoryManager::va_to_physical(dxt_va);
        const uint32_t rgba_phys = wakfu::MemoryManager::va_to_physical(rgba_va);
        const uint32_t font_phys = wakfu::MemoryManager::va_to_physical(font_va);

        std::memset(mem.translate(dxt_va), 0x3AU, 65536U);
        std::memset(mem.translate(rgba_va), 0x5BU, kW * kH * 4U);
        auto* font_ptr = static_cast<uint8_t*>(mem.translate(font_va));
        std::memset(font_ptr, 0, kW * kH);

        const auto fetch_dxt = make_2d_fetch(dxt_phys, kW, kH, wakfu::xenos::FMT_DXT4_5, true);
        const auto fetch_rgba = make_2d_fetch(rgba_phys, kW, kH, wakfu::xenos::FMT_8_8_8_8, true);
        const auto fetch_font = make_2d_fetch(font_phys, kW, kH, wakfu::xenos::FMT_8, false);

        ASSERT_TRUE(vk.begin_frame());
        const uint32_t slot_dxt = tc.resolve_texture(fetch_dxt, vk.current_cmd());
        const uint32_t slot_rgba = tc.resolve_texture(fetch_rgba, vk.current_cmd());
        const uint32_t slot_font = tc.resolve_texture(fetch_font, vk.current_cmd());
        ASSERT_TRUE(slot_dxt != 0U && slot_rgba != 0U && slot_font != 0U);

        const wakfu::CachedTexture* c_dxt = tc.find_cached_texture(fetch_dxt);
        const wakfu::CachedTexture* c_rgba = tc.find_cached_texture(fetch_rgba);
        const wakfu::CachedTexture* c_font = tc.find_cached_texture(fetch_font);
        ASSERT_TRUE(c_dxt != nullptr && c_rgba != nullptr && c_font != nullptr);
        ASSERT_EQ(c_dxt->upload_count, 1U);
        ASSERT_EQ(c_rgba->upload_count, 1U);
        ASSERT_EQ(c_font->upload_count, 1U);
        ASSERT_TRUE(!c_font->is_dynamic);

        const uint64_t skips_before = tc.epoch_skips();
        for (int i = 0; i < 4; ++i) {
            ASSERT_EQ(tc.resolve_texture(fetch_dxt, vk.current_cmd()), slot_dxt);
            ASSERT_EQ(tc.resolve_texture(fetch_rgba, vk.current_cmd()), slot_rgba);
        }
        ASSERT_EQ(tc.epoch_skips(), skips_before + 8ULL);
        ASSERT_EQ(c_dxt->upload_count, 1U);
        ASSERT_EQ(c_rgba->upload_count, 1U);

        // Interior glyph patch inside FMT_8 font atlas in the same initial frame (outside fast_sample_hash64 windows)
        const uint64_t s_before = wakfu::xenos::fast_sample_hash64(font_ptr, kW * kH);
        for (uint32_t gy = 0; gy < 8U; ++gy) {
            for (uint32_t gx = 0; gx < 8U; ++gx) {
                font_ptr[(140U + gy) * kW + (140U + gx)] = 0xF1U;
            }
        }
        const uint64_t s_after = wakfu::xenos::fast_sample_hash64(font_ptr, kW * kH);
        ASSERT_EQ(s_before, s_after);

        ASSERT_EQ(tc.resolve_texture(fetch_font, vk.current_cmd()), slot_font);
        ASSERT_EQ(c_font->upload_count, 2U);
        ASSERT_TRUE(c_font->is_dynamic);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));
    }

    // 7. Straight-alpha border RGB dilation for RGBA8 cutout textures:
    //    - alpha==0 texels within 2 pixels of alpha>=128 receive dilated RGB while keeping alpha==0.
    //    - alpha>0 texels (including low-alpha anti-aliased outlines like alpha=40) remain unmodified.
    {
        constexpr uint32_t kW = 8U;
        constexpr uint32_t kH = 8U;
        const uint32_t va = mm.mm_allocate_physical(0U, kW * kH * 4U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        ASSERT_TRUE(va != 0U);
        const uint32_t phys = wakfu::MemoryManager::va_to_physical(va);
        auto* p = static_cast<uint8_t*>(mem.translate(va));
        std::memset(p, 0, kW * kH * 4U);

        // Rows 0..3: solid greenstone [B=65, G=120, R=90, A=255]
        for (uint32_t y = 0U; y < 4U; ++y) {
            for (uint32_t x = 0U; x < kW; ++x) {
                const size_t off = (static_cast<size_t>(y) * kW + x) * 4U;
                p[off + 0U] = 65U;
                p[off + 1U] = 120U;
                p[off + 2U] = 90U;
                p[off + 3U] = 255U;
            }
        }
        // Isolated semi-transparent pixel at (7, 7) with alpha=40: must NOT be modified
        {
            const size_t off = (7U * kW + 7U) * 4U;
            p[off + 0U] = 10U;
            p[off + 1U] = 20U;
            p[off + 2U] = 30U;
            p[off + 3U] = 40U;
        }

        auto fetch = make_2d_fetch(phys, kW, kH, wakfu::xenos::FMT_8_8_8_8, false, 0U);
        fetch.swizzle = 0x60AU;  // B,G,R,A (alpha channel = 3)

        ASSERT_TRUE(vk.begin_frame());
        const uint32_t slot = tc.resolve_texture(fetch, vk.current_cmd());
        ASSERT_TRUE(slot != 0U);
        ASSERT_TRUE(vk.present_and_capture(0U, false, {}, nullptr, nullptr));

        const wakfu::CachedTexture* cached = tc.find_cached_texture(fetch);
        ASSERT_TRUE(cached != nullptr);
        std::vector<uint8_t> gpu_bytes;
        ASSERT_TRUE(readback_image_bytes(vk, *cached, 4U, gpu_bytes));

        // Rows y=4 and y=5 (1px and 2px outside opaque edge) must have dilated RGB and alpha==0
        for (uint32_t y : {4U, 5U}) {
            const size_t off = (static_cast<size_t>(y) * kW + 3U) * 4U;
            ASSERT_EQ(gpu_bytes[off + 0U], 65U);
            ASSERT_EQ(gpu_bytes[off + 1U], 120U);
            ASSERT_EQ(gpu_bytes[off + 2U], 90U);
            ASSERT_EQ(gpu_bytes[off + 3U], 0U);
        }
        // Row y=6 (distance 3) remains zero
        {
            const size_t off = (6U * kW + 3U) * 4U;
            ASSERT_EQ(gpu_bytes[off + 0U], 0U);
            ASSERT_EQ(gpu_bytes[off + 1U], 0U);
            ASSERT_EQ(gpu_bytes[off + 2U], 0U);
            ASSERT_EQ(gpu_bytes[off + 3U], 0U);
        }
        // Semi-transparent pixel at (7, 7) with alpha=40 remains untouched
        {
            const size_t off = (7U * kW + 7U) * 4U;
            ASSERT_EQ(gpu_bytes[off + 0U], 10U);
            ASSERT_EQ(gpu_bytes[off + 1U], 20U);
            ASSERT_EQ(gpu_bytes[off + 2U], 30U);
            ASSERT_EQ(gpu_bytes[off + 3U], 40U);
        }
    }

    const uint64_t val_errs = vk.validation_errors();
    const uint64_t val_warns = vk.validation_warnings();
    vk.shutdown();
    ASSERT_EQ(val_errs, 0ULL);
    ASSERT_EQ(val_warns, 0ULL);

    std::printf("[PASS] test_texture_cache: partial FMT_8 (cross/intra-frame), 1MB tiled FMT_8_8_8_8 glyph updates, "
                "sub-word endian (8in16/8in32), non-aligned offscreen RT crop OK\n");
    return 0;
}
