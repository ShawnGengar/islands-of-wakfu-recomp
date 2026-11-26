#include "gpu/pm4_processor.h"
#include "gpu/shader_cache.h"
#include "gpu/vd_headless.h"
#include "gpu/vulkan_backend.h"
#include "gpu/xenos_regs.h"
#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <thread>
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

constexpr uint32_t kMmioCpRbWptr = 0x7FC80714U;

constexpr uint32_t pm4_type3(uint32_t opcode, uint32_t payload_dwords, bool predicated = false) {
    return (3U << 30U) | ((payload_dwords - 1U) << 16U) | ((opcode & 0x7FU) << 8U) | (predicated ? 1U : 0U);
}

constexpr uint32_t pm4_type0(uint32_t base_reg, uint32_t count) {
    return ((count - 1U) << 16U) | (base_reg & 0x7FFFU);
}

uint32_t f32_bits(float v) noexcept {
    uint32_t u = 0U;
    std::memcpy(&u, &v, sizeof(u));
    return u;
}

uint32_t rd_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24U) | (static_cast<uint32_t>(p[1]) << 16U) |
           (static_cast<uint32_t>(p[2]) << 8U) | static_cast<uint32_t>(p[3]);
}

void wr_be32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v >> 24U);
    p[1] = static_cast<uint8_t>(v >> 16U);
    p[2] = static_cast<uint8_t>(v >> 8U);
    p[3] = static_cast<uint8_t>(v);
}

bool load_container_ucode(const std::filesystem::path& path, std::vector<uint8_t>& out_ucode) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        return false;
    }
    const auto sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> raw(static_cast<size_t>(sz));
    if (!ifs.read(reinterpret_cast<char*>(raw.data()), sz) || raw.size() < 36U) {
        return false;
    }
    const uint32_t vsize = rd_be32(raw.data() + 4U);
    const uint32_t psize = rd_be32(raw.data() + 8U);
    const uint32_t sh_off = rd_be32(raw.data() + 24U);
    if (static_cast<size_t>(vsize) + psize > raw.size() || sh_off + 8U > vsize) {
        return false;
    }
    const uint32_t uoff = rd_be32(raw.data() + sh_off + 0U);
    const uint32_t usz = rd_be32(raw.data() + sh_off + 4U);
    if (static_cast<size_t>(uoff) + usz > psize) {
        return false;
    }
    out_ucode.assign(raw.begin() + vsize + uoff, raw.begin() + vsize + uoff + usz);
    return true;
}

bool readback_rgba8(wakfu::VulkanBackend& vk,
                    const wakfu::CachedTexture& tex,
                    std::vector<uint8_t>& out_bytes) {
    const VkDeviceSize byte_size = static_cast<VkDeviceSize>(tex.width) * tex.height * 4U;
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
    vk.transition_image(cmd, tex.image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {tex.width, tex.height, 1};
    vkCmdCopyImageToBuffer(cmd, tex.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stg_buf, 1, &copy);
    vk.transition_image(cmd, tex.image, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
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

}  // namespace

int main() {
    // 1. Verify Xenos register indices fixed during Level 1 bring-up
    ASSERT_EQ(wakfu::xenos::REG_RB_ALPHA_REF, 0x210EU);
    ASSERT_EQ(wakfu::xenos::REG_RB_DEPTH_CLEAR, 0x231DU);
    ASSERT_EQ(wakfu::xenos::REG_RB_COLOR_CLEAR, 0x231EU);
    ASSERT_EQ(wakfu::xenos::REG_RB_COLOR_CLEAR_HI, 0x231FU);
    ASSERT_EQ(wakfu::xenos::REG_VGT_MULTI_PRIM_IB_RESET_INDX_OLD, 0x2103U);

    // 2. Verify GPU write address translation (including 0xC0xxxxxx L2 cache-locked addresses)
    ASSERT_EQ(wakfu::MemoryManager::gpu_write_addr_to_va(0xC0000102U), 0x7F000100U);
    ASSERT_EQ(wakfu::MemoryManager::gpu_write_addr_to_va(0xC0001234U), 0x7F001234U);
    ASSERT_EQ(wakfu::MemoryManager::gpu_write_addr_to_va(0x01000000U), 0x81000000U);
    ASSERT_EQ(wakfu::MemoryManager::gpu_write_addr_to_va(0x05000000U), 0xA5000000U);

    // 3. Verify 4-tile 1280x720 Xenos 2D tiled address continuity without out-of-bounds aliasing
    {
        constexpr uint32_t kXs[] = {0U, 319U, 320U, 639U, 640U, 959U, 960U, 1279U};
        constexpr uint32_t kYs[] = {0U, 359U, 360U, 719U};
        std::set<uint32_t> seen;
        for (uint32_t y : kYs) {
            for (uint32_t x : kXs) {
                const uint32_t off = wakfu::xenos::xg_address_2d_tiled_offset(x, y, 1280U, 2U);
                ASSERT_TRUE(off < 1280U * 736U * 4U);
                ASSERT_TRUE(seen.insert(off).second);
            }
        }
        ASSERT_EQ(seen.size(), 32U);
    }

    // 4. Verify L2 region mapping + VdHeadless 64-DWORD swap slot, predication, and ring rptr guard
    wakfu::GuestMemory mem;
    ASSERT_TRUE(mem.initialize());
    ASSERT_TRUE(mem.commit(wakfu::KernelGlobals::kKernelGlobalsBase,
                           wakfu::KernelGlobals::kKernelGlobalsSize));

    wakfu::MemoryManager mm(mem);
    ASSERT_TRUE(mm.initialize());
    ASSERT_TRUE(mem.is_committed(wakfu::MemoryManager::kL2LockBase, wakfu::MemoryManager::kL2LockSize));
    mem.write_u32_be(wakfu::MemoryManager::kL2LockBase, 0xA5A5A5A5U);
    ASSERT_EQ(mem.read_u32_be(wakfu::MemoryManager::kL2LockBase), 0xA5A5A5A5U);
    mem.write_u32_be(wakfu::MemoryManager::kL2LockBase + wakfu::MemoryManager::kL2LockSize - 4U, 0x5A5A5A5AU);
    ASSERT_EQ(mem.read_u32_be(wakfu::MemoryManager::kL2LockBase + wakfu::MemoryManager::kL2LockSize - 4U), 0x5A5A5A5AU);

    wakfu::FunctionTable fn_table;
    wakfu::VdHeadless vd(mem, mm, fn_table);
    ASSERT_TRUE(vd.initialize());

    const uint32_t rb_va = mm.mm_allocate_physical(0U, 16384U, 0x04U, 0U, 0U, 16384U);
    ASSERT_TRUE(rb_va != 0U);
    const uint32_t rb_phys = wakfu::MemoryManager::va_to_physical(rb_va);

    const uint32_t wb_va = mm.mm_allocate_physical(0U, 4096U, 0x04U, 0U, 0U, 4096U);
    ASSERT_TRUE(wb_va != 0U);
    const uint32_t wb_phys = wakfu::MemoryManager::va_to_physical(wb_va);

    // 11 -> 2^11 qwords = 2048 qwords = 4096 dwords (16 KB)
    vd.set_ring_buffer(rb_phys, 11U);
    vd.set_rptr_writeback(wb_phys, 0U);

    // Verify 64-DWORD slot padding does not overwrite dword 64
    mem.write_u32_be(rb_va + 64U * 4U, 0xDEADBEEFU);
    ASSERT_EQ(vd.on_vd_swap(rb_va, 0U, 0U, 0U, 0U), 0U);
    ASSERT_EQ(mem.read_u32_be(rb_va + 0U * 4U), 0xC0016400U);
    ASSERT_EQ(mem.read_u32_be(rb_va + 2U * 4U), 1U);
    ASSERT_EQ(mem.read_u32_be(rb_va + 3U * 4U), 0x80000000U);
    ASSERT_EQ(mem.read_u32_be(rb_va + 63U * 4U), 0x80000000U);
    ASSERT_EQ(mem.read_u32_be(rb_va + 64U * 4U), 0xDEADBEEFU);

    // Reset L2 destinations before submitting PM4 packets starting at dword 64
    mem.write_u32_be(0x7F000100U, 0U);
    mem.write_u32_be(0x7F000104U, 0U);

    uint32_t cur = 64U;
    auto push_dw = [&](uint32_t val) {
        mem.write_u32_be(rb_va + cur * 4U, val);
        ++cur;
    };

    // Set non-matching bin mask/select -> predicate = FALSE
    push_dw(pm4_type3(0x60U, 1U));
    push_dw(0x00000001U);
    push_dw(pm4_type3(0x61U, 1U));
    push_dw(0x00000000U);
    push_dw(pm4_type3(0x62U, 1U));
    push_dw(0x00000002U);
    push_dw(pm4_type3(0x63U, 1U));
    push_dw(0x00000000U);

    // Predicated MEM_WRITE (must be skipped while predicate is FALSE)
    push_dw(pm4_type3(0x3DU, 2U, true));
    push_dw(0xC0000102U);
    push_dw(0x11111111U);

    // Matching bin select -> predicate = TRUE
    push_dw(pm4_type3(0x51U, 2U));
    push_dw(0x00000001U);
    push_dw(0x00000000U);

    // Predicated MEM_WRITE (must execute and write 0xCAFEBABE -> 0x7F000100)
    push_dw(pm4_type3(0x3DU, 2U, true));
    push_dw(0xC0000102U);
    push_dw(0xCAFEBABEU);

    // Unpredicated EVENT_WRITE_SHD (must write 0x12345678 -> 0x7F000104)
    push_dw(pm4_type3(0x58U, 3U, false));
    push_dw(0x00000000U);
    push_dw(0xC0000104U);
    push_dw(0x12345678U);

    // Incomplete Type-3 packet header claiming 5 payload dwords (6 total), with only 2 committed
    const uint32_t trunc_pos = cur;
    push_dw(pm4_type3(0x3DU, 5U, false));  // 0xC0043D00
    push_dw(0x00000000U);

    mem.write_u32_be(kMmioCpRbWptr, cur);
    vd.start();
    vd.on_fence_submit_hint();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
    while (std::chrono::steady_clock::now() < deadline) {
        if (vd.swap_count() >= 1ULL &&
            mem.read_u32_be(0x7F000104U) == 0x12345678U &&
            mem.read_u32_be(wb_va) == trunc_pos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    ASSERT_EQ(vd.swap_count(), 1ULL);
    ASSERT_EQ(mem.read_u32_be(0x7F000100U), 0xCAFEBABEU);
    ASSERT_EQ(mem.read_u32_be(0x7F000104U), 0x12345678U);
    ASSERT_EQ(mem.read_u32_be(wb_va), trunc_pos);

    vd.stop();

    // 5. End-to-end PM4 MeshBasic cutout -> DepthColorWrite (ALPHAREF=254) seam regression test:
    //    Front quad has alpha=0 + dark fringe (alpha=40) over its top half and UV-border alpha=235 at y=32..34,
    //    drawn at z=0.2 BEFORE back solid greenstone quad (z=0.8), resolved, and composited by DepthColorWrite.
    //    Verifies no 1px black depth-occlusion seam or ALPHAREF=254 cutout discard remains.
    {
        wakfu::VulkanBackend vk;
        if (!vk.initialize(nullptr, nullptr, 1280U, 720U, &mem, true)) {
            std::printf("[PASS] test_vd_swap_and_pm4: registers, L2 translation, 4-tile XG, predication, and rptr guard OK (Vulkan skipped)\n");
            return 0;
        }
        wakfu::ShaderCache shaders;
        ASSERT_TRUE(shaders.load("build/shaders"));

        wakfu::Pm4Processor pm4;
        wakfu::Pm4ProcessorConfig cfg{};
        ASSERT_TRUE(pm4.initialize(mem, mm, shaders, vk, nullptr, cfg, {}));

        std::vector<uint8_t> hud_vs_ucode, mb_ps_ucode, dcw_vs_ucode, dcw_ps_ucode;
        ASSERT_TRUE(load_container_ucode("extracted/Media/Shaders/HudGauge.xvu", hud_vs_ucode));
        ASSERT_TRUE(load_container_ucode("extracted/Media/Shaders/MeshBasic.xpu", mb_ps_ucode));
        ASSERT_TRUE(load_container_ucode("extracted/Media/Shaders/DepthColorWrite.xvu", dcw_vs_ucode));
        ASSERT_TRUE(load_container_ucode("extracted/Media/Shaders/DepthColorWrite.xpu", dcw_ps_ucode));

        // Patch vfetch instructions (off=60, 72) in both VS copies to slot=95, stride=5, f57 (POS) + f37 (UV)
        for (auto* vs_uc : {&hud_vs_ucode, &dcw_vs_ucode}) {
            ASSERT_TRUE(vs_uc->size() >= 84U);
            wr_be32(vs_uc->data() + 60U + 4U, (57U << 16U) | (1U << 13U) | (1U << 12U) | 0x0E88U);
            wr_be32(vs_uc->data() + 60U + 8U, 5U);
            wr_be32(vs_uc->data() + 72U + 4U, (37U << 16U) | (1U << 13U) | (1U << 12U) | 0x0FC8U);
            wr_be32(vs_uc->data() + 72U + 8U, (3U << 8U) | 5U);
        }

        auto alloc_copy = [&](const void* data, size_t bytes, uint32_t& out_phys) -> uint32_t {
            const uint32_t va = mm.mm_allocate_physical(0U, static_cast<uint32_t>(bytes), 0x04U, 0U, 0U, 4096U);
            if (va == 0U) return 0U;
            std::memcpy(mem.translate(va), data, bytes);
            out_phys = wakfu::MemoryManager::va_to_physical(va);
            return va;
        };

        uint32_t hud_vs_phys = 0U, mb_ps_phys = 0U, dcw_vs_phys = 0U, dcw_ps_phys = 0U;
        ASSERT_TRUE(alloc_copy(hud_vs_ucode.data(), hud_vs_ucode.size(), hud_vs_phys) != 0U);
        ASSERT_TRUE(alloc_copy(mb_ps_ucode.data(), mb_ps_ucode.size(), mb_ps_phys) != 0U);
        ASSERT_TRUE(alloc_copy(dcw_vs_ucode.data(), dcw_vs_ucode.size(), dcw_vs_phys) != 0U);
        ASSERT_TRUE(alloc_copy(dcw_ps_ucode.data(), dcw_ps_ucode.size(), dcw_ps_phys) != 0U);

        // 64x64 linear FMT_8_8_8_8 texture (swz=0x60A BGRA):
        // y=0..29 [0,0,0,0], y=30..31 [0,0,0,40] dark fringe, y=32..33 [70,110,90,235] border, y=34..63 [70,110,90,255]
        constexpr uint32_t kTexDim = 64U;
        const uint32_t tex_va = mm.mm_allocate_physical(0U, kTexDim * kTexDim * 4U, 0x04U, 0U, 0U, 4096U);
        ASSERT_TRUE(tex_va != 0U);
        const uint32_t tex_phys = wakfu::MemoryManager::va_to_physical(tex_va);
        auto* tex_p = static_cast<uint8_t*>(mem.translate(tex_va));
        std::memset(tex_p, 0, kTexDim * kTexDim * 4U);
        for (uint32_t y = 30U; y < kTexDim; ++y) {
            const bool is_fringe = (y < 32U);
            const uint8_t b = is_fringe ? 0U : 70U;
            const uint8_t g = is_fringe ? 0U : 110U;
            const uint8_t r = is_fringe ? 0U : 90U;
            const uint8_t a = is_fringe ? 40U : ((y < 34U) ? 235U : 255U);
            for (uint32_t x = 0U; x < kTexDim; ++x) {
                const size_t o = (static_cast<size_t>(y) * kTexDim + x) * 4U;
                tex_p[o + 0U] = b;
                tex_p[o + 1U] = g;
                tex_p[o + 2U] = r;
                tex_p[o + 3U] = a;
            }
        }

        // Vertices (stride = 5 dwords = x, y, z, u, v stored big-endian):
        // Quad 0 (front overlap, NDC x=[-0.5, 0.0], y=[-0.5, 0.5], z=0.2, uv=[0..1])
        // Quad 1 (back solid,   NDC x=[-0.5, 0.0], y=[-0.5, 0.5], z=0.8, uv=[0.7..0.9])
        // Quad 2 (front outer,  NDC x=[ 0.2, 0.7], y=[-0.5, 0.5], z=0.2, uv=[0..1])
        // Quad 3 (DCW screen,   x=[0..1], y=[0..1] in 1280x720)
        struct V5 { float x, y, z, u, v; };
        const std::vector<V5> verts = {
            // Front overlap (drawn first!) - screen Y top=180 (y=0.5) .. bottom=540 (y=-0.5)
            {-0.5f,  0.5f, 0.2f, 0.0f, 0.0f}, {0.0f,  0.5f, 0.2f, 1.0f, 0.0f},
            { 0.0f, -0.5f, 0.2f, 1.0f, 1.0f}, {-0.5f, -0.5f, 0.2f, 0.0f, 1.0f},
            // Back solid greenstone (drawn second!)
            {-0.5f,  0.5f, 0.8f, 0.7f, 0.7f}, {0.0f,  0.5f, 0.8f, 0.9f, 0.7f},
            { 0.0f, -0.5f, 0.8f, 0.9f, 0.9f}, {-0.5f, -0.5f, 0.8f, 0.7f, 0.9f},
            // Front silhouette over empty sky
            { 0.2f,  0.5f, 0.2f, 0.0f, 0.0f}, {0.7f,  0.5f, 0.2f, 1.0f, 0.0f},
            { 0.7f, -0.5f, 0.2f, 1.0f, 1.0f}, {0.2f, -0.5f, 0.2f, 0.0f, 1.0f},
            // Fullscreen DepthColorWrite quad [0..1]
            {0.0f, 1.0f, 0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f, 1.0f, 0.0f},
            {1.0f, 0.0f, 0.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 0.0f, 1.0f},
        };
        const uint32_t vb_bytes = static_cast<uint32_t>(verts.size() * sizeof(V5));
        const uint32_t vb_va = mm.mm_allocate_physical(0U, vb_bytes, 0x04U, 0U, 0U, 4096U);
        ASSERT_TRUE(vb_va != 0U);
        const uint32_t vb_phys = wakfu::MemoryManager::va_to_physical(vb_va);
        for (size_t i = 0; i < verts.size(); ++i) {
            const float* fv = &verts[i].x;
            for (int k = 0; k < 5; ++k) {
                mem.write_u32_be(vb_va + static_cast<uint32_t>((i * 5 + k) * 4), f32_bits(fv[k]));
            }
        }

        const uint16_t indices[] = {
            0, 1, 2, 0, 2, 3,
            4, 5, 6, 4, 6, 7,
            8, 9, 10, 8, 10, 11,
            12, 13, 14, 12, 14, 15,
        };
        const uint32_t ib_va = mm.mm_allocate_physical(0U, sizeof(indices), 0x04U, 0U, 0U, 4096U);
        ASSERT_TRUE(ib_va != 0U);
        const uint32_t ib_phys = wakfu::MemoryManager::va_to_physical(ib_va);
        for (size_t i = 0; i < std::size(indices); ++i) {
            mem.write_u16_be(ib_va + static_cast<uint32_t>(i * 2U), indices[i]);
        }

        bool irq = false;
        auto send_reg = [&](uint32_t reg, const std::vector<uint32_t>& vals) {
            pm4.process_ring_packet(pm4_type0(reg, static_cast<uint32_t>(vals.size())),
                                    vals.data(), static_cast<uint32_t>(vals.size()), irq);
        };
        auto send_type3 = [&](uint32_t op, const std::vector<uint32_t>& vals) {
            pm4.process_ring_packet(pm4_type3(op, static_cast<uint32_t>(vals.size())),
                                    vals.data(), static_cast<uint32_t>(vals.size()), irq);
        };
        auto encode_tf = [](uint32_t phys, uint32_t fmt, uint32_t w, uint32_t h,
                            uint32_t swz, uint32_t flt, std::vector<uint32_t>& out_dw) {
            const uint32_t dw0 = 2U | ((w >> 5U) << 22U);
            const uint32_t dw1 = (phys & 0x1FFFF000U) | (fmt & 0x3FU);
            const uint32_t dw2 = ((w - 1U) & 0x1FFFU) | (((h - 1U) & 0x1FFFU) << 13U);
            const uint32_t dw3 = ((swz & 0xFFFU) << 1U) | ((flt & 0x3U) << 19U) | ((flt & 0x3U) << 21U);
            const uint32_t dw4 = 0U;
            const uint32_t dw5 = (1U << 9U);
            out_dw = {dw0, dw1, dw2, dw3, dw4, dw5};
        };

        // Render Pass 1: 1280x720 cleared to (0,0,0,0), depth=1.0; MeshBasic Z-write, ALPHATESTENABLE=0
        send_reg(wakfu::xenos::REG_RB_SURFACE_INFO, {1280U, 0x00000000U, 0x000002D0U});
        send_reg(wakfu::xenos::REG_PA_SC_WINDOW_OFFSET, {0x00000000U, 0x00000000U, (720U << 16U) | 1280U});
        send_reg(wakfu::xenos::REG_PA_CL_VTE_CNTL, {0x0000043FU});
        send_reg(wakfu::xenos::REG_PA_SU_VTX_CNTL, {0x00000000U});
        send_reg(wakfu::xenos::REG_PA_SU_SC_MODE_CNTL, {0x00018000U});
        send_reg(wakfu::xenos::REG_PA_CL_VPORT_XSCALE, {
            f32_bits(640.0f), f32_bits(640.0f), f32_bits(-360.0f), f32_bits(360.0f), f32_bits(1.0f), f32_bits(0.0f)
        });
        send_reg(wakfu::xenos::REG_RB_COLOR_MASK, {0xFU});
        send_reg(wakfu::xenos::REG_RB_DEPTHCONTROL, {0x00700736U});
        send_reg(wakfu::xenos::REG_RB_BLENDCONTROL0, {0x0A010706U});
        send_reg(wakfu::xenos::REG_RB_COLORCONTROL, {0x00000007U});  // alpha_test=0, alpha_func=7 (ALWAYS)

        // Vertex fetch slot 95 -> vb_phys (big-endian float32 words -> endian=2)
        send_reg(wakfu::xenos::REG_FETCH_CONST_BASE + 95U * 2U, {
            (vb_phys & 0x1FFFFFFCU) | 3U,
            ((vb_bytes / 4U) << 2U) | 2U
        });

        // Clear color0 + depth to (0,0,0,0) & z=1.0
        send_reg(wakfu::xenos::REG_RB_DEPTH_CLEAR, {0xFFFFFF00U, 0x00000000U});
        send_reg(wakfu::xenos::REG_RB_MODECONTROL, {6U});
        send_reg(wakfu::xenos::REG_RB_COPY_CONTROL, {0x00200300U, 0U, 0U, 0U});
        send_type3(wakfu::xenos::PM4_DRAW_INDX, {0U, 0x00030008U});
        send_reg(wakfu::xenos::REG_RB_MODECONTROL, {4U});

        // Bind HudGauge VS + MeshBasic PS
        send_type3(wakfu::xenos::PM4_IM_LOAD, {hud_vs_phys | 0U, static_cast<uint32_t>(hud_vs_ucode.size() / 4U)});
        send_type3(wakfu::xenos::PM4_IM_LOAD, {mb_ps_phys | 1U, static_cast<uint32_t>(mb_ps_ucode.size() / 4U)});

        // Identity matVP (c0..c3) & matW (c16..c19) stored row/col per shader layout
        const std::vector<uint32_t> id4x4 = {
            f32_bits(1.0f), f32_bits(0.0f), f32_bits(0.0f), f32_bits(0.0f),
            f32_bits(0.0f), f32_bits(1.0f), f32_bits(0.0f), f32_bits(0.0f),
            f32_bits(0.0f), f32_bits(0.0f), f32_bits(1.0f), f32_bits(0.0f),
            f32_bits(0.0f), f32_bits(0.0f), f32_bits(0.0f), f32_bits(1.0f),
        };
        send_reg(wakfu::xenos::REG_VS_CONST_BASE + 0U, id4x4);
        send_reg(wakfu::xenos::REG_VS_CONST_BASE + 16U * 4U, id4x4);
        send_reg(wakfu::xenos::REG_PS_CONST_BASE + 0U, {f32_bits(1.0f), f32_bits(1.0f), f32_bits(1.0f), f32_bits(1.0f)});

        std::vector<uint32_t> tf_cutout;
        encode_tf(tex_phys, wakfu::xenos::FMT_8_8_8_8, kTexDim, kTexDim, 0x60AU, 1U, tf_cutout);
        send_reg(wakfu::xenos::REG_FETCH_CONST_BASE + 0U, tf_cutout);

        // Draw Quad 0 (front cutout), Quad 1 (back solid), Quad 2 (front outer silhouette)
        send_type3(wakfu::xenos::PM4_DRAW_INDX, {0U, (18U << 16U) | 4U, ib_phys, 18U});

        // Resolve color -> 0x08108000, depth -> 0x084A0000
        constexpr uint32_t kMbColorPhys = 0x08108000U;
        constexpr uint32_t kMbDepthPhys = 0x084A0000U;
        constexpr uint32_t kMainColorPhys = 0x079D8000U;
        send_reg(wakfu::xenos::REG_RB_MODECONTROL, {6U});
        send_reg(wakfu::xenos::REG_RB_COPY_CONTROL, {
            0x00000000U, kMbColorPhys, (720U << 16U) | 1280U, (wakfu::xenos::FMT_8_8_8_8 << 7U)
        });
        send_type3(wakfu::xenos::PM4_DRAW_INDX, {0U, 0x00030008U});
        send_reg(wakfu::xenos::REG_RB_COPY_CONTROL, {
            0x00000004U, kMbDepthPhys, (720U << 16U) | 1280U, (wakfu::xenos::FMT_24_8 << 7U)
        });
        send_type3(wakfu::xenos::PM4_DRAW_INDX, {0U, 0x00030008U});

        // Render Pass 2: DepthColorWrite onto black-cleared main RT (ALPHATESTENABLE=1, GREATER, ALPHAREF=254)
        send_reg(wakfu::xenos::REG_RB_COLOR_CLEAR, {0x00000000U});
        send_reg(wakfu::xenos::REG_RB_COPY_CONTROL, {0x00200300U, 0U, 0U, 0U});
        send_type3(wakfu::xenos::PM4_DRAW_INDX, {0U, 0x00030008U});
        send_reg(wakfu::xenos::REG_RB_MODECONTROL, {4U});

        send_type3(wakfu::xenos::PM4_IM_LOAD, {dcw_vs_phys | 0U, static_cast<uint32_t>(dcw_vs_ucode.size() / 4U)});
        send_type3(wakfu::xenos::PM4_IM_LOAD, {dcw_ps_phys | 1U, static_cast<uint32_t>(dcw_ps_ucode.size() / 4U)});

        const std::vector<uint32_t> dcw_vp = {
            f32_bits(2.0f), f32_bits(0.0f),  f32_bits(0.0f), f32_bits(0.0f),
            f32_bits(0.0f), f32_bits(2.0f),  f32_bits(0.0f), f32_bits(0.0f),
            f32_bits(0.0f), f32_bits(0.0f),  f32_bits(1.0f), f32_bits(0.0f),
            f32_bits(-1.0f), f32_bits(-1.0f), f32_bits(0.0f), f32_bits(1.0f),
        };
        send_reg(wakfu::xenos::REG_VS_CONST_BASE + 0U, dcw_vp);
        send_reg(wakfu::xenos::REG_VS_CONST_BASE + 16U * 4U, id4x4);
        send_reg(wakfu::xenos::REG_RB_COLORCONTROL, {(1U << 3U) | 4U});  // ALPHA_TEST_ENABLE + GREATER(4)
        send_reg(wakfu::xenos::REG_RB_ALPHA_REF, {f32_bits(254.0f / 255.0f)});
        send_reg(wakfu::xenos::REG_RB_BLENDCONTROL0, {0x0A010706U});

        std::vector<uint32_t> tf_mb_c, tf_mb_d;
        encode_tf(kMbColorPhys, wakfu::xenos::FMT_8_8_8_8, 1280U, 720U, 0x688U, 1U, tf_mb_c);
        encode_tf(kMbDepthPhys, wakfu::xenos::FMT_24_8, 1280U, 720U, 0x688U, 1U, tf_mb_d);
        send_reg(wakfu::xenos::REG_FETCH_CONST_BASE + 0U, tf_mb_c);
        send_reg(wakfu::xenos::REG_FETCH_CONST_BASE + 6U, tf_mb_d);

        send_type3(wakfu::xenos::PM4_DRAW_INDX, {0U, (6U << 16U) | 4U, ib_phys + 18U * 2U, 6U});

        // Resolve final main framebuffer -> kMainColorPhys
        send_reg(wakfu::xenos::REG_RB_MODECONTROL, {6U});
        send_reg(wakfu::xenos::REG_RB_COPY_CONTROL, {
            0x00000000U, kMainColorPhys, (720U << 16U) | 1280U, (wakfu::xenos::FMT_8_8_8_8 << 7U)
        });
        send_type3(wakfu::xenos::PM4_DRAW_INDX, {0U, 0x00030008U});
        send_reg(wakfu::xenos::REG_RB_MODECONTROL, {4U});

        ASSERT_TRUE(vk.present_and_capture(kMainColorPhys, false, {}, nullptr, nullptr));

        const wakfu::CachedTexture* main_rt = vk.texture_cache().find_resolved_rt_at(kMainColorPhys);
        ASSERT_TRUE(main_rt != nullptr);
        std::vector<uint8_t> fb_bytes;
        ASSERT_TRUE(readback_rgba8(vk, *main_rt, fb_bytes));

        // 1) Overlap column x=480 (NDC=-0.25): top-to-bottom across y=240..420 must have ZERO black seam pixels!
        for (uint32_t y = 240U; y <= 420U; ++y) {
            const size_t o = (static_cast<size_t>(y) * 1280U + 480U) * 4U;
            const uint8_t r = fb_bytes[o + 0U];
            const uint8_t g = fb_bytes[o + 1U];
            const uint8_t b = fb_bytes[o + 2U];
            if (!(r >= 45U && g >= 60U && b >= 35U)) {
                std::vector<uint8_t> mb_bytes;
                const auto* mb_rt = vk.texture_cache().find_resolved_rt_at(kMbColorPhys);
                if (mb_rt) readback_rgba8(vk, *mb_rt, mb_bytes);
                const auto st = pm4.stats();
                std::fprintf(stderr, "Fail at y=%u: fb=(%u,%u,%u,%u) mb=(%u,%u,%u,%u) stats=(draws=%llu clears=%llu res=%llu vs_ok=%llu vs_miss=%llu ps_ok=%llu ps_miss=%llu)\n",
                             y, r, g, b, fb_bytes[o + 3U],
                             mb_bytes.size() > o + 3 ? mb_bytes[o] : 0,
                             mb_bytes.size() > o + 3 ? mb_bytes[o + 1] : 0,
                             mb_bytes.size() > o + 3 ? mb_bytes[o + 2] : 0,
                             mb_bytes.size() > o + 3 ? mb_bytes[o + 3] : 0,
                             static_cast<unsigned long long>(st.draws),
                             static_cast<unsigned long long>(st.clears),
                             static_cast<unsigned long long>(st.resolves),
                             static_cast<unsigned long long>(st.vs_resolved),
                             static_cast<unsigned long long>(st.vs_missed),
                             static_cast<unsigned long long>(st.ps_resolved),
                             static_cast<unsigned long long>(st.ps_missed));
                ASSERT_TRUE(false);
            }
        }
        // 2) Outer cutout transparent top half at x=920 (NDC=0.4375), y=240: must stay pure black (0,0,0)
        {
            const size_t o = (240U * 1280U + 920U) * 4U;
            ASSERT_EQ(fb_bytes[o + 0U], 0U);
            ASSERT_EQ(fb_bytes[o + 1U], 0U);
            ASSERT_EQ(fb_bytes[o + 2U], 0U);
        }
        // 3) Outer cutout solid lower half at x=920, y=420: must be full greenstone
        {
            const size_t o = (420U * 1280U + 920U) * 4U;
            ASSERT_TRUE(fb_bytes[o + 0U] >= 70U && fb_bytes[o + 1U] >= 90U && fb_bytes[o + 2U] >= 55U);
        }

        const uint64_t val_errs = vk.validation_errors();
        const uint64_t val_warns = vk.validation_warnings();
        pm4.shutdown();
        vk.shutdown();
        ASSERT_EQ(val_errs, 0ULL);
        ASSERT_EQ(val_warns, 0ULL);
    }

    std::printf("[PASS] test_vd_swap_and_pm4: registers, L2 translation, 4-tile XG, predication, "
                "rptr guard, and MeshBasic/DepthColorWrite seam regression OK\n");
    return 0;
}
