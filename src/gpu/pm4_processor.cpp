#include "gpu/pm4_processor.h"

#include "gpu/perf_stats.h"
#include "gpu/win32_window.h"
#include "kernel/memory_manager.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_map>

namespace wakfu {

namespace {

inline uint32_t load_u32_be(GuestMemory& mem, uint32_t va) noexcept {
    std::atomic_thread_fence(std::memory_order_acquire);
    return mem.read_u32_be(va);
}

inline void store_u32_be(GuestMemory& mem, uint32_t va, uint32_t val) noexcept {
    if (va == 0U) {
        return;
    }
    if (mem.is_committed(va, 4)) {
        mem.write_u32_be(va, val);
    }
    if (!mem.has_aliased_views()) {
        if (va >= 0xA4000000U && va < 0xC0000000U) {
            const uint32_t wc = va + 0x20000000U;
            if (mem.is_committed(wc, 4)) {
                mem.write_u32_be(wc, val);
            }
        } else if (va >= 0xC0000000U && va < 0xE0000000U) {
            const uint32_t cached = va - 0x20000000U;
            if (mem.is_committed(cached, 4)) {
                mem.write_u32_be(cached, val);
            }
        }
    }
    std::atomic_thread_fence(std::memory_order_release);
}

inline float bits_to_float(uint32_t u) noexcept {
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

inline int32_t sign_extend(uint32_t val, int bits) noexcept {
    const uint32_t shift = static_cast<uint32_t>(32 - bits);
    return static_cast<int32_t>(val << shift) >> shift;
}

inline bool is_cf_exec(uint32_t op) noexcept {
    return (op >= 1U && op <= 6U) || op == 13U || op == 14U;
}

inline bool is_bin_control_opcode(uint32_t opcode) noexcept {
    return opcode == xenos::PM4_SET_BIN_MASK ||
           opcode == xenos::PM4_SET_BIN_SELECT ||
           opcode == xenos::PM4_SET_BIN_MASK_LO ||
           opcode == xenos::PM4_SET_BIN_MASK_HI ||
           opcode == xenos::PM4_SET_BIN_SELECT_LO ||
           opcode == xenos::PM4_SET_BIN_SELECT_HI;
}

inline float half_to_float(uint16_t h) noexcept {
    const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000U) << 16U;
    uint32_t exp = (h >> 10U) & 0x1FU;
    uint32_t mant = h & 0x3FFU;
    uint32_t out = 0;
    if (exp == 0U) {
        if (mant == 0U) {
            out = sign;
        } else {
            exp = 127U - 14U;
            while ((mant & 0x400U) == 0U) {
                mant <<= 1U;
                --exp;
            }
            mant &= 0x3FFU;
            out = sign | (exp << 23U) | (mant << 13U);
        }
    } else if (exp == 31U) {
        out = sign | 0x7F800000U | (mant << 13U);
    } else {
        out = sign | ((exp + 127U - 15U) << 23U) | (mant << 13U);
    }
    return bits_to_float(out);
}

VkCompareOp map_compare_op(uint32_t xenos_func) noexcept {
    switch (xenos_func & 0x7U) {
    case 0: return VK_COMPARE_OP_NEVER;
    case 1: return VK_COMPARE_OP_LESS;
    case 2: return VK_COMPARE_OP_EQUAL;
    case 3: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 4: return VK_COMPARE_OP_GREATER;
    case 5: return VK_COMPARE_OP_NOT_EQUAL;
    case 6: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case 7: return VK_COMPARE_OP_ALWAYS;
    default: return VK_COMPARE_OP_LESS_OR_EQUAL;
    }
}

VkBlendFactor map_blend_factor(uint32_t f) noexcept {
    switch (f & 0x1FU) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 4: return VK_BLEND_FACTOR_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 8: return VK_BLEND_FACTOR_DST_COLOR;
    case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_DST_ALPHA;
    case 11: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 12: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 13: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 14: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    case 16: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp map_blend_op(uint32_t op) noexcept {
    switch (op & 0x7U) {
    case 0: return VK_BLEND_OP_ADD;
    case 1: return VK_BLEND_OP_SUBTRACT;
    case 2: return VK_BLEND_OP_MIN;
    case 3: return VK_BLEND_OP_MAX;
    case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
    }
}

uint32_t d3d_blend_factor_from_regs(uint32_t val) noexcept {
    return val;
}

uint32_t resolve_format_log2_bpp(uint32_t xenos_fmt) noexcept {
    switch (xenos_fmt) {
    case xenos::FMT_8:
    case xenos::FMT_8_A:
    case xenos::FMT_8_B:
        return 0U;
    case xenos::FMT_5_6_5:
    case xenos::FMT_1_5_5_5:
    case xenos::FMT_4_4_4_4:
    case xenos::FMT_16:
    case xenos::FMT_16_FLOAT:
    case xenos::FMT_8_8:
        return 1U;
    case xenos::FMT_16_16_16_16:
    case xenos::FMT_16_16_16_16_FLOAT:
    case xenos::FMT_16_16_16_16_EDRAM:
    case xenos::FMT_32_32:
    case xenos::FMT_32_32_FLOAT:
        return 3U;
    default:
        return 2U;
    }
}

}  // namespace

bool Pm4Processor::initialize(GuestMemory& mem,
                              MemoryManager& mm,
                              ShaderCache& shaders,
                              VulkanBackend& backend,
                              Win32Window* window,
                              const Pm4ProcessorConfig& cfg,
                              std::function<void(uint64_t, bool)> on_swap_done,
                              std::function<void(uint32_t)> on_cp_irq) {
    mem_ = &mem;
    mm_ = &mm;
    shaders_ = &shaders;
    backend_ = &backend;
    window_ = window;
    cfg_ = cfg;
    if (std::fabs(cfg.internal_scale - 3.0f) < 0.25f) internal_scale_ = 3.0f;
    else if (std::fabs(cfg.internal_scale - 2.0f) < 0.25f) internal_scale_ = 2.0f;
    else if (std::fabs(cfg.internal_scale - 1.5f) < 0.25f) internal_scale_ = 1.5f;
    else internal_scale_ = 1.0f;
    on_swap_done_ = std::move(on_swap_done);
    on_cp_irq_ = std::move(on_cp_irq);

    regs_.assign(kRegFileSize, 0U);
    regs_[xenos::REG_RB_COLOR_MASK] = 0xFU;
    regs_[xenos::REG_RB_MODECONTROL] = 4U;  // EDRAM_STANDARD default
    regs_[xenos::REG_RB_SURFACE_INFO] = 1280U;
    regs_[xenos::REG_PA_CL_CLIP_CNTL] = 0x80000U;
    regs_[xenos::REG_PA_CL_VTE_CNTL] = 0x43FU;
    regs_[xenos::REG_PA_SU_VTX_CNTL] = 0U;
    regs_[xenos::REG_RB_BLENDCONTROL0] = 0x00010001U;  // ONE + ZERO * dest
    regs_[xenos::REG_RB_DEPTH_CLEAR] = 0xFFFFFF00U;
    regs_[xenos::REG_RB_ALPHA_REF] = 0U;

    // Initialize identity viewport [0..1280 x 0..720]
    auto write_f = [&](uint32_t r, float v) {
        uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        regs_[r] = u;
    };
    write_f(xenos::REG_PA_CL_VPORT_XSCALE, 640.0f);
    write_f(xenos::REG_PA_CL_VPORT_XOFFSET, 640.0f);
    write_f(xenos::REG_PA_CL_VPORT_YSCALE, -360.0f);
    write_f(xenos::REG_PA_CL_VPORT_YOFFSET, 360.0f);
    write_f(xenos::REG_PA_CL_VPORT_ZSCALE, 1.0f);
    write_f(xenos::REG_PA_CL_VPORT_ZOFFSET, 0.0f);
    regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_BR] = (720U << 16U) | 1280U;
    regs_[xenos::REG_PA_SC_SCREEN_SCISSOR_BR] = (720U << 16U) | 1280U;

    bin_mask_lo_ = 0xFFFFFFFFU;
    bin_mask_hi_ = 0xFFFFFFFFU;
    bin_select_lo_ = 0xFFFFFFFFU;
    bin_select_hi_ = 0xFFFFFFFFU;
    last_resolved_phys_ = 0;
    zpass_counter_ = 0;

    live_vs_ucode_be_.clear();
    live_vfetches_.clear();
    current_vs_ = nullptr;
    current_ps_ = nullptr;
    stats_ = {};
    capture_done_ = false;
    capture_non_black_ = false;
    last_capture_stats_ = {};
    miss_log_count_ = 0;
    vf_warn_count_ = 0;
    draw_warn_count_ = 0;
    const char* trace_env = std::getenv("WAKFU_GPU_TRACE");
    trace_budget_ = (trace_env && trace_env[0] != '\0' && trace_env[0] != '0') ? 16U : 0U;
    const char* audit_env = std::getenv("WAKFU_VB_AUDIT");
    vb_audit_ = (audit_env && audit_env[0] != '\0' && audit_env[0] != '0');
    const char* dump_env = std::getenv("WAKFU_DRAW_DUMP");
    draw_dump_env_ = (dump_env && dump_env[0] != '\0' && dump_env[0] != '0');

    remap_val_.assign(65536U, 0U);
    remap_stamp_.assign(65536U, 0U);
    remap_cur_stamp_ = 1U;
    clear_frame_caches();
    initialized_ = true;
    return true;
}

void Pm4Processor::clear_frame_caches() noexcept {
    if (vb_audit_ && (audit_stale_[0] | audit_stale_[1] | audit_stale_[2]) != 0ULL && audit_logs_ < 12U) {
        ++audit_logs_;
        log::warn("[VB-AUDIT] swap=%llu stale hits ib=%llu/%llu attr=%llu/%llu raw=%llu/%llu",
                  static_cast<unsigned long long>(stats_.swaps),
                  static_cast<unsigned long long>(audit_stale_[0]), static_cast<unsigned long long>(audit_hits_[0]),
                  static_cast<unsigned long long>(audit_stale_[1]), static_cast<unsigned long long>(audit_hits_[1]),
                  static_cast<unsigned long long>(audit_stale_[2]), static_cast<unsigned long long>(audit_hits_[2]));
    }
    for (int i = 0; i < 3; ++i) {
        audit_hits_[i] = 0;
        audit_stale_[i] = 0;
    }
    vs_consts_dirty_ = true;
    ps_consts_dirty_ = true;
    last_vs_cb_ = {};
    last_ps_cb_ = {};
    frame_ib_cache_.clear();
    frame_raw_vb_cache_.clear();
    frame_attr_vb_cache_.clear();
}

void Pm4Processor::shutdown() {
    if (!initialized_) {
        return;
    }
    clear_frame_caches();
    if (PerfStats::enabled()) {
        auto& ps = PerfStats::instance();
        if (ps.window_frames > 0U) {
            const double f = static_cast<double>(ps.window_frames);
            log::info("[PERF tail n=%llu] wall=%.2f ms/f draws=%.1f/f | pm4_ring=%.2f (idx=%.2f vtx=%.2f const=%.2f vk_draw=%.2f) | tex_hash=%.2f tex_up=%.2f (%.0f KB/f) | vk_beg=%.2f vk_res=%.2f vk_pres=%.2f",
                      static_cast<unsigned long long>(ps.window_frames),
                      (ps.window_wall_ns / 1e6) / f,
                      ps.draws / f,
                      (ps.pm4_ring_ns / 1e6) / f,
                      (ps.pm4_idx_ns / 1e6) / f,
                      (ps.pm4_vtx_ns / 1e6) / f,
                      (ps.pm4_const_ns / 1e6) / f,
                      (ps.vk_draw_ns / 1e6) / f,
                      (ps.tex_hash_ns / 1e6) / f,
                      (ps.tex_upload_ns / 1e6) / f,
                      (ps.tex_hashed_bytes / 1024.0) / f,
                      (ps.vk_begin_ns / 1e6) / f,
                      (ps.vk_resolve_ns / 1e6) / f,
                      (ps.vk_present_ns / 1e6) / f);
        }
        ps.reset_window();
        ps.has_swap_tp = false;
    }
    initialized_ = false;
}

void Pm4Processor::tick_idle() {
    if (!initialized_ || !window_) {
        return;
    }
    backend_->set_minimized(window_->is_minimized());
    uint32_t new_w = 0;
    uint32_t new_h = 0;
    if (window_->consume_resize(new_w, new_h)) {
        backend_->handle_resize(new_w, new_h);
    }
}

void Pm4Processor::write_register(uint32_t reg, uint32_t val) {
    if (reg < regs_.size()) {
        regs_[reg] = val;
        if (reg >= xenos::REG_VS_CONST_BASE && reg < xenos::REG_PS_CONST_BASE) {
            vs_consts_dirty_ = true;
        } else if (reg >= xenos::REG_PS_CONST_BASE && reg < xenos::REG_FETCH_CONST_BASE) {
            ps_consts_dirty_ = true;
        } else if (reg >= 0x0578U && reg <= 0x057FU && mem_ != nullptr) {
            const uint32_t umsk = regs_[0x01DCU] & 0xFFU;
            const uint32_t scratch_phys = regs_[0x01DDU] & 0x1FFFFFFCU;
            const uint32_t bit = 1U << (reg - 0x0578U);
            if (scratch_phys != 0U && (umsk == 0U || (umsk & bit) != 0U)) {
                const uint32_t dst_va =
                    MemoryManager::physical_to_va(scratch_phys + (reg - 0x0578U) * 4U);
                // Guard against D3D9's SCRATCH_REG4 poison sentinel (0x0BADF00D) being read
                // as a callback pointer on a subsequent plain fence CP interrupt.
                const uint32_t out_val = (reg == 0x057CU && val == 0x0BADF00DU) ? 0U : val;
                store_u32_be(*mem_, dst_va, out_val);
            }
        }
    }
}

void Pm4Processor::extract_live_vfetches() {
    live_vfetches_.clear();
    if (live_vs_ucode_be_.size() < 12U) {
        return;
    }
    const size_t size_bytes = live_vs_ucode_be_.size();
    auto read_be = [&](size_t off) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, live_vs_ucode_be_.data() + off, 4);
        return __builtin_bswap32(v);
    };

    size_t cf_limit = size_bytes - (size_bytes % 12U);
    for (size_t off = 0; off + 12U <= cf_limit; off += 12U) {
        const uint32_t w0 = read_be(off + 0U);
        const uint32_t w1 = read_be(off + 4U);
        const uint32_t w2 = read_be(off + 8U);
        const uint32_t cf_lo[2] = {w0, (w1 >> 16U) | ((w2 & 0xFFFFU) << 16U)};
        const uint32_t cf_hi[2] = {w1 & 0xFFFFU, w2 >> 16U};
        for (int s = 0; s < 2; ++s) {
            const uint32_t op = (cf_hi[s] >> 12U) & 0xFU;
            if (is_cf_exec(op)) {
                const uint32_t addr = cf_lo[s] & 0xFFFU;
                if (addr != 0U) {
                    cf_limit = std::min<size_t>(cf_limit, static_cast<size_t>(addr) * 12U);
                }
            }
        }
    }

    uint32_t cur_const_slot = 0U;
    uint32_t cur_stride = 0U;

    for (size_t off = 0; off + 12U <= cf_limit; off += 12U) {
        const uint32_t w0 = read_be(off + 0U);
        const uint32_t w1 = read_be(off + 4U);
        const uint32_t w2 = read_be(off + 8U);
        const uint32_t cf_lo[2] = {w0, (w1 >> 16U) | ((w2 & 0xFFFFU) << 16U)};
        const uint32_t cf_hi[2] = {w1 & 0xFFFFU, w2 >> 16U};
        for (int s = 0; s < 2; ++s) {
            const uint32_t op = (cf_hi[s] >> 12U) & 0xFU;
            if (!is_cf_exec(op)) {
                continue;
            }
            const uint32_t addr = cf_lo[s] & 0xFFFU;
            const uint32_t cnt = (cf_lo[s] >> 12U) & 0x7U;
            const uint32_t seq = (cf_lo[s] >> 16U) & 0xFFFU;
            for (uint32_t i = 0; i < cnt; ++i) {
                if (((seq >> (2U * i)) & 0x1U) == 0U) {
                    continue;
                }
                const size_t f_off = static_cast<size_t>(addr + i) * 12U;
                if (f_off + 12U > size_bytes) {
                    continue;
                }
                const uint32_t fw0 = read_be(f_off + 0U);
                if ((fw0 & 0x1FU) != 0U) {
                    continue;
                }
                const uint32_t fw1 = read_be(f_off + 4U);
                const uint32_t fw2 = read_be(f_off + 8U);

                DecodedVfetch vf{};
                vf.address = addr + i;
                vf.is_mini_fetch = ((fw1 >> 30U) & 0x1U) != 0U;
                const uint32_t c_idx = (fw0 >> 20U) & 0x1FU;
                const uint32_t c_sel = (fw0 >> 25U) & 0x3U;
                if (!vf.is_mini_fetch) {
                    cur_const_slot = c_idx * 3U + c_sel;
                    cur_stride = fw2 & 0xFFU;
                }
                vf.const_slot = cur_const_slot;
                vf.stride_dwords = cur_stride;
                vf.offset_dwords = sign_extend((fw2 >> 8U) & 0x7FFFFFU, 23);
                vf.dst_swizzle = fw1 & 0xFFFU;
                vf.format_comp_all = (fw1 >> 12U) & 0x1U;
                vf.num_format_all = (fw1 >> 13U) & 0x1U;
                vf.signed_rf_mode = (fw1 >> 14U) & 0x1U;
                vf.format = (fw1 >> 16U) & 0x3FU;
                vf.exp_adjust = sign_extend((fw1 >> 24U) & 0x3FU, 6);
                live_vfetches_.push_back(vf);
            }
        }
    }
}

void Pm4Processor::load_shader_bytes(uint32_t shader_type, const uint8_t* ucode_be, size_t size_bytes) {
    if (!ucode_be || size_bytes == 0) {
        return;
    }
    const ShaderStage stage = (shader_type == 1U) ? ShaderStage::Pixel : ShaderStage::Vertex;
    const ShaderEntry* entry = shaders_->find_by_microcode(ucode_be, size_bytes, stage);

    if (stage == ShaderStage::Vertex) {
        live_vs_ucode_be_.assign(ucode_be, ucode_be + size_bytes);
        extract_live_vfetches();
        current_vs_ = entry;
        builtin_vs_ = BuiltinVsKind::None;
        if (entry) {
            ++stats_.vs_resolved;
            if (!entry->literals.empty()) {
                vs_consts_dirty_ = true;
            }
            for (const auto& lit : entry->literals) {
                if (lit.register_index < 256U) {
                    const uint32_t base = xenos::REG_VS_CONST_BASE + lit.register_index * 4U;
                    for (uint32_t k = 0; k < 4U; ++k) {
                        regs_[base + k] = lit.words[k];
                    }
                }
            }
        } else {
            const uint64_t h = ShaderCache::hash_microcode(ucode_be, size_bytes);
            const uint64_t nh = ShaderCache::hash_normalized_vs_microcode(ucode_be, size_bytes);
            if (h == 0xD8A48B9033749C8DULL) {
                builtin_vs_ = BuiltinVsKind::DummyInit;
                ++stats_.vs_resolved;
            } else if (h == 0x8122198A1D3BB56AULL || nh == 0x6AE06B739C9C3503ULL) {
                builtin_vs_ = BuiltinVsKind::ResolveCopy;
                ++stats_.vs_resolved;
            } else if (h == 0x0F42411907796AEEULL || nh == 0xDC3007D9B63E0C9BULL) {
                builtin_vs_ = BuiltinVsKind::FastClear;
                ++stats_.vs_resolved;
            } else {
                ++stats_.vs_missed;
                if (miss_log_count_ < 8U) {
                    ++miss_log_count_;
                    log::warn("Shader miss VS: size=%zu ucode=0x%016llX norm=0x%016llX",
                              size_bytes,
                              static_cast<unsigned long long>(h),
                              static_cast<unsigned long long>(nh));
                    const char* dump_env = std::getenv("WAKFU_DUMP_MISSED_SHADERS");
                    if (dump_env && dump_env[0] != '\0' && dump_env[0] != '0') {
                        char name_buf[128]{};
                        std::snprintf(name_buf, sizeof(name_buf), "build/shaders/missed_vs_%016llx.bin",
                                      static_cast<unsigned long long>(h));
                        std::ofstream ofs(name_buf, std::ios::binary | std::ios::trunc);
                        ofs.write(reinterpret_cast<const char*>(ucode_be), static_cast<std::streamsize>(size_bytes));
                    }
                }
            }
        }
    } else {
        const uint64_t h = ShaderCache::hash_microcode(ucode_be, size_bytes);
        current_ps_ = entry;
        builtin_clear_ps_ = (h == 0x52910627A8EDB5CEULL);
        if (entry) {
            ++stats_.ps_resolved;
            if (!entry->literals.empty()) {
                ps_consts_dirty_ = true;
            }
            for (const auto& lit : entry->literals) {
                if (lit.register_index < 224U) {
                    const uint32_t base = xenos::REG_PS_CONST_BASE + lit.register_index * 4U;
                    for (uint32_t k = 0; k < 4U; ++k) {
                        regs_[base + k] = lit.words[k];
                    }
                }
            }
        } else if (builtin_clear_ps_) {
            ++stats_.ps_resolved;
        } else {
            ++stats_.ps_missed;
            if (miss_log_count_ < 8U) {
                ++miss_log_count_;
                log::warn("Shader miss PS: size=%zu ucode=0x%016llX",
                          size_bytes,
                          static_cast<unsigned long long>(h));
                const char* dump_env = std::getenv("WAKFU_DUMP_MISSED_SHADERS");
                if (dump_env && dump_env[0] != '\0' && dump_env[0] != '0') {
                    char name_buf[128]{};
                    std::snprintf(name_buf, sizeof(name_buf), "build/shaders/missed_ps_%016llx.bin",
                                  static_cast<unsigned long long>(h));
                    std::ofstream ofs(name_buf, std::ios::binary | std::ios::trunc);
                    ofs.write(reinterpret_cast<const char*>(ucode_be), static_cast<std::streamsize>(size_bytes));
                }
            }
        }
    }
}

void Pm4Processor::process_ring_packet(uint32_t hdr,
                                       const uint32_t* payload,
                                       uint32_t payload_dwords,
                                       bool& out_trigger_irq) {
    if (!initialized_) {
        return;
    }
    const uint32_t type = hdr >> 30U;
    if (type == 2U || type == 1U) {
        return;
    }
    if (type == 0U) {
        const uint32_t base_reg = hdr & 0x7FFFU;
        const bool one_reg = ((hdr >> 15U) & 0x1U) != 0U;
        for (uint32_t i = 0; i < payload_dwords; ++i) {
            write_register(base_reg + (one_reg ? 0U : i), payload[i]);
        }
        return;
    }

    // Type-3
    const uint32_t opcode = (hdr >> 8U) & 0x7FU;
    const bool predicated = (hdr & 1U) != 0U;
    if (predicated && !is_bin_control_opcode(opcode) && !predicate_passes()) {
        return;
    }

    switch (opcode) {
    case xenos::PM4_NOP:
    case xenos::PM4_WAIT_FOR_IDLE:
    case xenos::PM4_INVALIDATE_STATE:
    case xenos::PM4_ME_INIT:
        break;

    case xenos::PM4_INTERRUPT:
    case 0x54U: {
        const uint32_t cpu_mask = (payload_dwords >= 1U) ? (payload[0] & 0x3FU) : 0U;
        if (on_cp_irq_) {
            on_cp_irq_(cpu_mask);
        } else {
            out_trigger_irq = true;
        }
        break;
    }

    case xenos::PM4_SET_BIN_MASK:
        if (payload_dwords >= 2U) {
            bin_mask_lo_ = payload[0];
            bin_mask_hi_ = payload[1];
        }
        break;
    case xenos::PM4_SET_BIN_SELECT:
        if (payload_dwords >= 2U) {
            bin_select_lo_ = payload[0];
            bin_select_hi_ = payload[1];
        }
        break;
    case xenos::PM4_SET_BIN_MASK_LO:
        if (payload_dwords >= 1U) bin_mask_lo_ = payload[0];
        break;
    case xenos::PM4_SET_BIN_MASK_HI:
        if (payload_dwords >= 1U) bin_mask_hi_ = payload[0];
        break;
    case xenos::PM4_SET_BIN_SELECT_LO:
        if (payload_dwords >= 1U) bin_select_lo_ = payload[0];
        break;
    case xenos::PM4_SET_BIN_SELECT_HI:
        if (payload_dwords >= 1U) bin_select_hi_ = payload[0];
        break;

    case xenos::PM4_REG_RMW:
        if (payload_dwords >= 3U) {
            const uint32_t r = payload[0] & 0x7FFFU;
            if (r < regs_.size()) {
                write_register(r, (regs_[r] & payload[1]) | payload[2]);
            }
        }
        break;

    case xenos::PM4_SET_CONSTANT:
        if (payload_dwords >= 2U) {
            const uint32_t info = payload[0];
            const uint32_t const_type = (info >> 16U) & 0xFFU;
            const uint32_t idx = info & 0xFFFFU;
            uint32_t base = 0U;
            bool valid = true;
            switch (const_type) {
            case 0: base = xenos::REG_ALU_CONST_BASE + (idx & 0x7FFU); break;
            case 1: base = xenos::REG_FETCH_CONST_BASE + (idx & 0x1FFU); break;
            case 2: base = xenos::REG_BOOL_CONST_BASE + (idx & 0x7U); break;
            case 3: base = xenos::REG_LOOP_CONST_BASE + (idx & 0x1FU); break;
            case 4: base = 0x2000U + (idx & 0x1FFFU); break;
            default: valid = false; break;
            }
            if (valid) {
                for (uint32_t i = 1U; i < payload_dwords; ++i) {
                    write_register(base + (i - 1U), payload[i]);
                }
            }
        }
        break;

    case xenos::PM4_SET_CONSTANT2:
        if (payload_dwords >= 2U) {
            const uint32_t base = payload[0] & 0xFFFFU;
            for (uint32_t i = 1U; i < payload_dwords; ++i) {
                write_register(base + (i - 1U), payload[i]);
            }
        }
        break;

    case xenos::PM4_LOAD_ALU_CONSTANT:
        if (payload_dwords >= 3U) {
            const uint32_t phys = payload[0] & 0x1FFFFFFCU;
            const uint32_t dst_dw_off = payload[1] & 0x7FFU;
            const uint32_t dw_count = payload[2] & 0xFFFU;
            const uint32_t va = MemoryManager::physical_to_va(phys);
            if (va != 0U && mem_->is_committed(va, dw_count * 4U)) {
                for (uint32_t i = 0; i < dw_count; ++i) {
                    write_register(xenos::REG_ALU_CONST_BASE + dst_dw_off + i,
                                   load_u32_be(*mem_, va + i * 4U));
                }
            }
        }
        break;

    case xenos::PM4_IM_LOAD:
        if (payload_dwords >= 2U) {
            const uint32_t shader_type = payload[0] & 0x3U;
            const uint32_t phys = payload[0] & 0x1FFFFFFCU;
            const uint32_t size_dwords = payload[1] & 0xFFFFU;
            const uint32_t va = MemoryManager::physical_to_va(phys);
            if (va != 0U && size_dwords > 0U && mem_->is_committed(va, size_dwords * 4U)) {
                std::atomic_thread_fence(std::memory_order_acquire);
                const auto* raw = static_cast<const uint8_t*>(mem_->translate(va));
                load_shader_bytes(shader_type, raw, static_cast<size_t>(size_dwords) * 4U);
            }
        }
        break;

    case xenos::PM4_IM_LOAD_IMMEDIATE:
        if (payload_dwords >= 3U) {
            const uint32_t shader_type = payload[0] & 0x3U;
            const uint32_t size_dwords = std::min(payload[1] & 0x3FFFU, payload_dwords - 2U);
            if (size_dwords > 0U) {
                tmp_imm_shader_.resize(static_cast<size_t>(size_dwords) * 4U);
                for (uint32_t i = 0; i < size_dwords; ++i) {
                    const uint32_t be = __builtin_bswap32(payload[2U + i]);
                    std::memcpy(tmp_imm_shader_.data() + static_cast<size_t>(i) * 4U, &be, 4U);
                }
                load_shader_bytes(shader_type, tmp_imm_shader_.data(), tmp_imm_shader_.size());
            }
        }
        break;

    case xenos::PM4_INDIRECT_BUFFER_PFD:
    case xenos::PM4_INDIRECT_BUFFER:
    case 0x33U:
        if (payload_dwords >= 2U) {
            const uint32_t ib_phys = payload[0] & 0x1FFFFFFCU;
            const uint32_t ib_dw = payload[1] & 0xFFFFFU;
            process_ib(MemoryManager::physical_to_va(ib_phys), ib_dw, 1, out_trigger_irq);
        }
        break;

    case xenos::PM4_MEM_WRITE:
        if (payload_dwords >= 2U) {
            const uint32_t dst_va = MemoryManager::gpu_write_addr_to_va(payload[0]);
            if (dst_va != 0U && mem_->is_committed(dst_va, 4U)) {
                store_u32_be(*mem_, dst_va, payload[1]);
            }
        }
        break;

    case xenos::PM4_EVENT_WRITE_SHD:
        if (payload_dwords >= 3U) {
            const uint32_t addr_dw = payload[1];
            const uint32_t data = payload[2];
            const bool is_l2_addr = (addr_dw & 0xFF000000U) == 0xC0000000U;
            const uint32_t dst_va = MemoryManager::gpu_write_addr_to_va(addr_dw);
            if (dst_va != 0U && mem_->is_committed(dst_va, 4U)) {
                store_u32_be(*mem_, dst_va, data);
            }
            if (!is_l2_addr && (addr_dw & 0x80000000U) != 0U) {
                if (on_cp_irq_) {
                    on_cp_irq_(0U);
                } else {
                    out_trigger_irq = true;
                }
            }
        }
        break;

    case xenos::PM4_EVENT_WRITE_EXT:
        if (payload_dwords >= 2U) {
            const uint32_t dst_va = MemoryManager::gpu_write_addr_to_va(payload[1]);
            if (dst_va != 0U && mem_->is_committed(dst_va, 8U)) {
                // Conservative screen-extent bounds in 8px units: X=[0..319] (2560px), Y=[0..179] (1440px).
                // Per-tile VkScissor clips geometry to each active tile while avoiding false tile culling.
                store_u32_be(*mem_, dst_va + 0U, 319U);
                store_u32_be(*mem_, dst_va + 4U, 179U);
            }
        }
        break;

    case xenos::PM4_EVENT_WRITE_ZPD:
        if (payload_dwords >= 1U) {
            const uint32_t dst_va = MemoryManager::gpu_write_addr_to_va(payload[0]);
            if (dst_va != 0U && mem_->is_committed(dst_va, 32U)) {
                const uint64_t samples = (++zpass_counter_) * 64ULL;
                const uint32_t lo_le = __builtin_bswap32(static_cast<uint32_t>(samples));
                const uint32_t hi_le = __builtin_bswap32(static_cast<uint32_t>(samples >> 32U));
                store_u32_be(*mem_, dst_va + 0U, lo_le);
                store_u32_be(*mem_, dst_va + 4U, hi_le);
                store_u32_be(*mem_, dst_va + 16U, lo_le);
                store_u32_be(*mem_, dst_va + 20U, hi_le);
            }
        }
        break;

    case xenos::PM4_COND_WRITE:
        if (payload_dwords >= 6U) {
            if (payload[0] & 0x100U) {
                const uint32_t dst_va = MemoryManager::gpu_write_addr_to_va(payload[4]);
                if (dst_va != 0U && mem_->is_committed(dst_va, 4U)) {
                    store_u32_be(*mem_, dst_va, payload[5]);
                }
            }
        }
        break;

    case xenos::PM4_DRAW_INDX:
        if (payload_dwords >= 2U) {
            const uint32_t init = payload[1];
            const uint32_t src_sel = (init >> 6U) & 0x3U;
            const uint32_t count_hint = (payload_dwords >= 4U) ? (payload[3] & 0xFFFFFFU) : 0U;
            const uint32_t index_base = (src_sel == 0U && payload_dwords >= 3U) ? (payload[2] & 0x1FFFFFFFU) : 0U;
            const uint32_t* imm = (src_sel == 3U && payload_dwords >= 4U) ? (payload + 3U) : nullptr;
            const uint32_t imm_dw = (src_sel == 3U && payload_dwords >= 4U) ? (payload_dwords - 3U) : 0U;
            handle_draw(init, count_hint, index_base, imm, imm_dw);
        }
        break;

    case xenos::PM4_DRAW_INDX_2:
        if (payload_dwords >= 1U) {
            const uint32_t init = payload[0];
            const uint32_t src_sel = (init >> 6U) & 0x3U;
            const uint32_t* imm = (src_sel == 3U && payload_dwords >= 2U) ? (payload + 1U) : nullptr;
            const uint32_t imm_dw = (src_sel == 3U && payload_dwords >= 2U) ? (payload_dwords - 1U) : 0U;
            handle_draw(init, 0U, 0U, imm, imm_dw);
        }
        break;

    case xenos::PM4_XE_SWAP:
        handle_swap((payload_dwords >= 1U) ? (payload[0] & 0x1FFFFFFFU) : 0U);
        break;

    default:
        if (dumping_draws() && dump_lines_ < 1500U) {
            ++dump_lines_;
            log::info("[PM4] #%u unhandled type3 opcode=0x%02X count=%u p0=%08X p1=%08X p2=%08X", dump_lines_, opcode,
                      payload_dwords, payload_dwords > 0U ? payload[0] : 0U, payload_dwords > 1U ? payload[1] : 0U,
                      payload_dwords > 2U ? payload[2] : 0U);
        }
        break;
    }
}

void Pm4Processor::process_ib(uint32_t va, uint32_t dwords, int depth, bool& out_trigger_irq) {
    if (depth > 3 || va == 0U || dwords == 0U || !mem_->is_committed(va, dwords * 4U)) {
        return;
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t cur = 0U;
    while (cur < dwords) {
        const uint32_t hdr = mem_->read_u32_be(va + cur * 4U);
        const uint32_t type = hdr >> 30U;
        if (type == 2U || type == 1U) {
            ++cur;
            continue;
        }
        const uint32_t count = ((hdr >> 16U) & 0x3FFFU) + 1U;
        if (cur + 1U + count > dwords) {
            if (draw_warn_count_ < 3U) {
                ++draw_warn_count_;
                log::warn("PM4 IB overflow: va=0x%08X cur=%u dwords=%u hdr=0x%08X count=%u",
                          va, cur, dwords, hdr, count);
            }
            break;
        }
        const uint32_t opcode = (type == 3U) ? ((hdr >> 8U) & 0x7FU) : 0U;
        const bool predicated = (type == 3U) && ((hdr & 1U) != 0U);
        if (predicated && !is_bin_control_opcode(opcode) && !predicate_passes()) {
            if (dumping_draws() && dump_lines_ < 1500U) {
                ++dump_lines_;
                log::info("[PM4] #%u predicated-skip opcode=0x%02X mask=%08X%08X sel=%08X%08X", dump_lines_, opcode,
                          bin_mask_hi_, bin_mask_lo_, bin_select_hi_, bin_select_lo_);
            }
            cur += 1U + count;
            continue;
        }
        if (type == 3U && (opcode == xenos::PM4_INDIRECT_BUFFER ||
                           opcode == xenos::PM4_INDIRECT_BUFFER_PFD ||
                           opcode == 0x33U) && count >= 2U) {
            const uint32_t sub_phys = mem_->read_u32_be(va + (cur + 1U) * 4U) & 0x1FFFFFFCU;
            const uint32_t sub_dw = mem_->read_u32_be(va + (cur + 2U) * 4U) & 0xFFFFFU;
            process_ib(MemoryManager::physical_to_va(sub_phys), sub_dw, depth + 1, out_trigger_irq);
            std::atomic_thread_fence(std::memory_order_acquire);
        } else {
            tmp_payload_.resize(count);
            for (uint32_t i = 0; i < count; ++i) {
                tmp_payload_[i] = mem_->read_u32_be(va + (cur + 1U + i) * 4U);
            }
            process_ring_packet(hdr, tmp_payload_.data(), count, out_trigger_irq);
        }
        cur += 1U + count;
    }
}

void Pm4Processor::handle_draw(uint32_t draw_initiator,
                               uint32_t num_indices_hint,
                               uint32_t index_base_phys,
                               const uint32_t* imm_indices,
                               uint32_t imm_dwords) {
    const uint32_t prim_type = draw_initiator & 0x3FU;
    const uint32_t src_sel = (draw_initiator >> 6U) & 0x3U;
    const bool index_32 = ((draw_initiator >> 11U) & 0x1U) != 0U;
    uint32_t num_indices = (draw_initiator >> 16U) & 0xFFFFU;
    if (num_indices == 0U) {
        num_indices = num_indices_hint;
    }
    if (num_indices == 0U) {
        return;
    }

    const uint32_t edram_mode = regs_[xenos::REG_RB_MODECONTROL] & 0x7U;
    if (edram_mode == 6U) {
        execute_clear_or_resolve(prim_type, num_indices, src_sel, index_base_phys);
    } else {
        execute_draw(prim_type, num_indices, src_sel, index_32, index_base_phys, imm_indices, imm_dwords);
    }
}

void Pm4Processor::window_offset(int32_t& out_x, int32_t& out_y) const noexcept {
    const uint32_t woff = regs_[xenos::REG_PA_SC_WINDOW_OFFSET];
    out_x = sign_extend(woff & 0x7FFFU, 15);
    out_y = sign_extend((woff >> 16U) & 0x7FFFU, 15);
}

void Pm4Processor::derive_render_target_dims(uint32_t& out_w, uint32_t& out_h) const noexcept {
    const uint32_t surf_pitch = regs_[xenos::REG_RB_SURFACE_INFO] & 0x3FFFU;
    const uint32_t win_tl = regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_TL];
    const uint32_t win_br = regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_BR];
    const bool woff_dis = (win_tl & 0x80000000U) != 0U;
    int32_t win_off_x = 0;
    int32_t win_off_y = 0;
    window_offset(win_off_x, win_off_y);

    const uint32_t w1 = win_br & 0x7FFFU;
    const uint32_t h1 = (win_br >> 16U) & 0x7FFFU;

    uint32_t w = surf_pitch;
    if (w1 > 0U && w1 <= 2560U) {
        const int32_t lw = static_cast<int32_t>(w1) + (woff_dis ? 0 : win_off_x);
        if (lw > 0 && lw <= 2560) {
            w = static_cast<uint32_t>(lw);
        }
    }
    uint32_t h = 720U;
    if (h1 > 0U && h1 <= 1440U) {
        const int32_t lh = static_cast<int32_t>(h1) + (woff_dis ? 0 : win_off_y);
        if (lh > 0 && lh <= 1440) {
            h = static_cast<uint32_t>(lh);
        }
    }
    if (w == 0U || w > 2560U) w = 1280U;
    if (h == 0U || h > 1440U) h = 720U;
    out_w = w;
    out_h = h;
}

void Pm4Processor::execute_clear_or_resolve(uint32_t /*prim_type*/,
                                            uint32_t /*num_indices*/,
                                            uint32_t /*src_sel*/,
                                            uint32_t /*index_base_phys*/) {
    if (!backend_->frame_active() && !backend_->begin_frame()) {
        return;
    }

    int32_t win_off_x = 0;
    int32_t win_off_y = 0;
    window_offset(win_off_x, win_off_y);

    uint32_t rt_w = 1280U;
    uint32_t rt_h = 720U;
    derive_render_target_dims(rt_w, rt_h);
    const bool scale_scene = should_scale_scene_rt(rt_w, rt_h);
    const uint32_t gpu_rt_w = scale_scene ? scale_dim(rt_w) : rt_w;
    const uint32_t gpu_rt_h = scale_scene ? scale_dim(rt_h) : rt_h;

    const uint32_t color_tiles = regs_[xenos::REG_RB_COLOR_INFO] & 0xFFFU;
    const uint32_t depth_tiles = regs_[xenos::REG_RB_DEPTH_INFO] & 0xFFFU;
    const float rt_scale = scale_scene ? internal_scale_ : 1.0f;
    EdramAttachment* color = backend_->ensure_color_target(color_tiles, rt_w, rt_h, rt_scale);
    EdramAttachment* depth = backend_->ensure_depth_target(depth_tiles, rt_w, rt_h, rt_scale);

    const uint32_t copy_ctrl = regs_[xenos::REG_RB_COPY_CONTROL];
    const uint32_t copy_src_sel = copy_ctrl & 0x7U;
    const uint32_t copy_cmd = (copy_ctrl >> 20U) & 0x3U;
    const bool clear_color = ((copy_ctrl >> 8U) & 0x1U) != 0U;
    const bool clear_depth = ((copy_ctrl >> 9U) & 0x1U) != 0U;
    const uint32_t dst_phys = regs_[xenos::REG_RB_COPY_DEST_BASE] & 0x1FFFFFFFU;

    if ((copy_cmd == 0U || copy_cmd == 1U) && (copy_src_sel < 4U || copy_src_sel == 4U) && dst_phys != 0U) {
        const bool is_depth_resolve = (copy_src_sel == 4U);
        if ((!is_depth_resolve && color) || (is_depth_resolve && depth)) {
            const uint32_t copy_pitch_reg = regs_[xenos::REG_RB_COPY_DEST_PITCH];
            const uint32_t dst_pitch = copy_pitch_reg & 0x3FFFU;
            const uint32_t dst_height = (copy_pitch_reg >> 16U) & 0x3FFFU;
            const uint32_t dst_info = regs_[xenos::REG_RB_COPY_DEST_INFO];
            const uint32_t dst_fmt = (dst_info >> 7U) & 0x3FU;
            const uint32_t dst_x = (win_off_x < 0) ? static_cast<uint32_t>(-win_off_x) : 0U;
            const uint32_t dst_y = (win_off_y < 0) ? static_cast<uint32_t>(-win_off_y) : 0U;
            const uint32_t full_w = (dst_pitch > 0U && dst_pitch <= 2560U)
                                        ? std::max(dst_pitch, dst_x + rt_w)
                                        : std::max(rt_w, dst_x + rt_w);
            const uint32_t full_h = (dst_height > 0U && dst_height <= 1440U)
                                        ? std::max(dst_height, dst_y + rt_h)
                                        : std::max(rt_h, dst_y + rt_h);

            uint32_t base_phys = dst_phys;
            if (dst_x > 0U || dst_y > 0U) {
                const uint32_t log2_bpp = is_depth_resolve ? 2U : resolve_format_log2_bpp(dst_fmt);
                const uint32_t pitch_elems = (dst_pitch > 0U) ? dst_pitch : full_w;
                const uint32_t tile_bytes =
                    xenos::xg_address_2d_tiled_offset(dst_x, dst_y, pitch_elems, log2_bpp) << log2_bpp;
                if (dst_phys >= tile_bytes) {
                    base_phys = dst_phys - tile_bytes;
                }
            }

            const uint32_t gpu_full_w = scale_scene ? scale_dim(full_w) : full_w;
            const uint32_t gpu_full_h = scale_scene ? scale_dim(full_h) : full_h;
            const uint32_t gpu_dst_x = scale_scene ? scale_coord(dst_x) : dst_x;
            const uint32_t gpu_dst_y = scale_scene ? scale_coord(dst_y) : dst_y;

            if (dumping_draws() && dump_lines_ < 1500U) {
                ++dump_lines_;
                log::info("[RESOLVE] #%u src=%u ctrl=%08X surf=%08X cinfo=%08X dinfo=%08X dst=%08X base=%08X fmt=%u "
                          "pitch=%u h=%u full=%ux%u rt=%ux%u off=(%u,%u) win=%08X/%08X woff=%08X",
                          dump_lines_, copy_src_sel, copy_ctrl, regs_[xenos::REG_RB_SURFACE_INFO],
                          regs_[xenos::REG_RB_COLOR_INFO], regs_[xenos::REG_RB_DEPTH_INFO], dst_phys, base_phys,
                          dst_fmt, dst_pitch, dst_height, full_w, full_h, rt_w, rt_h, dst_x, dst_y,
                          regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_TL], regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_BR],
                          regs_[xenos::REG_PA_SC_WINDOW_OFFSET]);
            }
            if (trace_budget_ > 0) {
                --trace_budget_;
                log::info("[TRACE Resolve] cmd=%u src=%u copy_ctrl=0x%08X base=0x%08X (dst=0x%08X) fmt=%u full=%ux%u tile=%ux%u@(%u,%u)",
                          copy_cmd, copy_src_sel, copy_ctrl, base_phys, dst_phys, dst_fmt,
                          gpu_full_w, gpu_full_h, gpu_rt_w, gpu_rt_h, gpu_dst_x, gpu_dst_y);
            }
            if (is_depth_resolve) {
                backend_->resolve_edram_depth_to_texture(
                    depth, base_phys, gpu_full_w, gpu_full_h, gpu_rt_w, gpu_rt_h,
                    gpu_dst_x, gpu_dst_y, dst_fmt, full_w, full_h);
            } else {
                backend_->resolve_edram_to_texture(
                    color, base_phys, gpu_full_w, gpu_full_h, gpu_rt_w, gpu_rt_h,
                    gpu_dst_x, gpu_dst_y, dst_fmt, 0x00000688U, full_w, full_h);
                last_resolved_phys_ = base_phys;
            }
            ++stats_.resolves;
        }
    }

    if (clear_color || clear_depth || copy_cmd == 2U) {
        // Compute scissor rect clamped to RT dimensions
        const uint32_t tl = regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_TL];
        const uint32_t br = regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_BR];
        const bool woff_dis = (tl & 0x80000000U) != 0U;
        const int32_t ox = woff_dis ? 0 : win_off_x;
        const int32_t oy = woff_dis ? 0 : win_off_y;
        const int32_t max_w = static_cast<int32_t>(rt_w);
        const int32_t max_h = static_cast<int32_t>(rt_h);
        const uint32_t gx0 = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(tl & 0x7FFFU) + ox, 0, max_w));
        const uint32_t gy0 = static_cast<uint32_t>(std::clamp(static_cast<int32_t>((tl >> 16U) & 0x7FFFU) + oy, 0, max_h));
        const uint32_t gx1 = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(br & 0x7FFFU) + ox, static_cast<int32_t>(gx0), max_w));
        const uint32_t gy1 = static_cast<uint32_t>(std::clamp(static_cast<int32_t>((br >> 16U) & 0x7FFFU) + oy, static_cast<int32_t>(gy0), max_h));
        const uint32_t x0 = scale_scene ? std::min(scale_coord(gx0), gpu_rt_w) : gx0;
        const uint32_t y0 = scale_scene ? std::min(scale_coord(gy0), gpu_rt_h) : gy0;
        const uint32_t x1 = scale_scene ? std::clamp(scale_coord(gx1), x0, gpu_rt_w) : gx1;
        const uint32_t y1 = scale_scene ? std::clamp(scale_coord(gy1), y0, gpu_rt_h) : gy1;
        const VkRect2D rect{{static_cast<int32_t>(x0), static_cast<int32_t>(y0)},
                            {std::max(1U, x1 - x0), std::max(1U, y1 - y0)}};

        const uint32_t cc = regs_[xenos::REG_RB_COLOR_CLEAR];
        const float rgba[4] = {
            ((cc >> 16U) & 0xFFU) / 255.0f,
            ((cc >> 8U) & 0xFFU) / 255.0f,
            (cc & 0xFFU) / 255.0f,
            ((cc >> 24U) & 0xFFU) / 255.0f,
        };
        const uint32_t dc = regs_[xenos::REG_RB_DEPTH_CLEAR];
        const float depth_val = std::clamp(static_cast<float>(dc >> 8U) / 16777215.0f, 0.0f, 1.0f);
        const uint32_t stencil_val = dc & 0xFFU;

        const bool do_c = clear_color || (!clear_depth && copy_cmd == 2U);
        const bool do_d = clear_depth;
        backend_->clear_targets(color, depth, do_c, rgba, do_d, depth_val, stencil_val, rect);
        ++stats_.clears;
    }
}

void Pm4Processor::compute_viewport_and_scissor(uint32_t rt_w,
                                                uint32_t rt_h,
                                                VkViewport& out_vp,
                                                VkRect2D& out_scissor) const noexcept {
    int32_t win_off_x = 0;
    int32_t win_off_y = 0;
    window_offset(win_off_x, win_off_y);

    const uint32_t vte = regs_[xenos::REG_PA_CL_VTE_CNTL];
    if ((vte & 0x1U) != 0U) {
        const float xs = std::fabs(bits_to_float(regs_[xenos::REG_PA_CL_VPORT_XSCALE]));
        const float xo = bits_to_float(regs_[xenos::REG_PA_CL_VPORT_XOFFSET]);
        const float ys = std::fabs(bits_to_float(regs_[xenos::REG_PA_CL_VPORT_YSCALE]));
        const float yo = bits_to_float(regs_[xenos::REG_PA_CL_VPORT_YOFFSET]);
        const float zs = bits_to_float(regs_[xenos::REG_PA_CL_VPORT_ZSCALE]);
        const float zo = bits_to_float(regs_[xenos::REG_PA_CL_VPORT_ZOFFSET]);

        out_vp.x = (xo - xs) + static_cast<float>(win_off_x);
        out_vp.y = (yo - ys) + static_cast<float>(win_off_y);
        out_vp.width = std::max(1.0f, 2.0f * xs);
        out_vp.height = std::max(1.0f, 2.0f * ys);
        out_vp.minDepth = std::clamp(std::min(zo, zo + zs), 0.0f, 1.0f);
        out_vp.maxDepth = std::clamp(std::max(zo, zo + zs), 0.0f, 1.0f);
    } else {
        out_vp.x = 0.0f;
        out_vp.y = 0.0f;
        out_vp.width = static_cast<float>(rt_w);
        out_vp.height = static_cast<float>(rt_h);
        out_vp.minDepth = 0.0f;
        out_vp.maxDepth = 1.0f;
    }

    const uint32_t wtl = regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_TL];
    const uint32_t wbr = regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_BR];
    const bool woff_dis = (wtl & 0x80000000U) != 0U;
    const int32_t ox = woff_dis ? 0 : win_off_x;
    const int32_t oy = woff_dis ? 0 : win_off_y;

    const int32_t max_w = static_cast<int32_t>(rt_w);
    const int32_t max_h = static_cast<int32_t>(rt_h);
    int32_t sx0 = std::clamp(static_cast<int32_t>(wtl & 0x7FFFU) + ox, 0, std::max(0, max_w - 1));
    int32_t sy0 = std::clamp(static_cast<int32_t>((wtl >> 16U) & 0x7FFFU) + oy, 0, std::max(0, max_h - 1));
    int32_t sx1 = (wbr & 0x7FFFU) ? (static_cast<int32_t>(wbr & 0x7FFFU) + ox) : max_w;
    int32_t sy1 = ((wbr >> 16U) & 0x7FFFU) ? (static_cast<int32_t>((wbr >> 16U) & 0x7FFFU) + oy) : max_h;
    sx1 = std::clamp(sx1, sx0, max_w);
    sy1 = std::clamp(sy1, sy0, max_h);
    if (sx1 <= sx0) sx1 = std::min(sx0 + 1, max_w);
    if (sy1 <= sy0) sy1 = std::min(sy0 + 1, max_h);

    out_scissor.offset = {sx0, sy0};
    out_scissor.extent = {static_cast<uint32_t>(std::max(1, sx1 - sx0)),
                          static_cast<uint32_t>(std::max(1, sy1 - sy0))};
}

void Pm4Processor::build_shared_constants(VkCommandBuffer cmd,
                                          const VkViewport& vp,
                                          uint8_t* dst_shared,
                                          uint32_t& out_spec_flags) const {
    std::memset(dst_shared, 0, kSharedConstantsBytes);
    auto* u32 = reinterpret_cast<uint32_t*>(dst_shared);
    auto* f32 = reinterpret_cast<float*>(dst_shared);
    auto* i32 = reinterpret_cast<int32_t*>(dst_shared);

    const bool is_mesh_cutout = is_mesh_basic_cutout_pass();
    const bool is_depth_color_write = is_depth_color_write_pass();

    auto bind_samplers = [&](const ShaderEntry* sh) {
        if (!sh) return;
        for (const auto& s : sh->samplers) {
            const uint32_t tf_idx = s.register_index & 0x1FU;
            const uint32_t slot16 = tf_idx & 0xFU;
            const uint32_t* dw = &regs_[xenos::REG_FETCH_CONST_BASE + tf_idx * 6U];
            const auto fetch = xenos::decode_texture_fetch(dw);
            uint32_t desc_idx = 0U;
            uint32_t samp_idx = 0U;
            if (fetch.type == 2U && fetch.base_phys != 0U) {
                desc_idx = backend_->texture_cache().resolve_texture(fetch, cmd);
                samp_idx = backend_->sampler_index_for(fetch);
                if (is_depth_color_write ||
                    backend_->texture_cache().is_resolved_depth_at(fetch.base_phys)) {
                    samp_idx &= ~0x3U;
                }
            }
            const uint32_t dim_base = (fetch.dimension <= 3U) ? (fetch.dimension * 16U) : 16U;
            u32[dim_base + slot16] = desc_idx;
            u32[64U + slot16] = samp_idx;
        }
    };
    bind_samplers(current_vs_);
    bind_samplers(current_ps_);

    // [320..323] Booleans: combine VS bool word (0x4900, bits 0..15) and PS bool word (0x4904, bits 16..31)
    u32[80] = (regs_[xenos::REG_BOOL_CONST_BASE] & 0xFFFFU) |
              ((regs_[xenos::REG_BOOL_CONST_BASE + 4U] & 0xFFFFU) << 16U);

    // [324..327] SwappedTexcoords
    u32[81] = 0U;

    // [328..335] HalfPixelOffset (D3D9 pixel center = 0 in PA_SU_VTX_CNTL -> shift +0.5px right/down in Vulkan)
    const uint32_t vtx_cntl = regs_[xenos::REG_PA_SU_VTX_CNTL];
    if ((vtx_cntl & 0x1U) == 0U && vp.width > 0.0f && vp.height > 0.0f) {
        f32[82] = 1.0f / vp.width;
        f32[83] = -1.0f / vp.height;
    }

    // [336..339] AlphaThreshold + spec constants
    const uint32_t cc = regs_[xenos::REG_RB_COLORCONTROL];
    const uint32_t alpha_func = cc & 0x7U;
    bool alpha_test = ((cc >> 3U) & 0x1U) != 0U && alpha_func != 7U;
    float alpha_ref = bits_to_float(regs_[xenos::REG_RB_ALPHA_REF]);
    if (!std::isfinite(alpha_ref)) {
        alpha_ref = 0.0f;
    }
    alpha_ref = std::clamp(alpha_ref, 0.0f, 1.0f);
    if (alpha_func == 4U && alpha_ref < 1.0f) {
        alpha_ref = std::min(1.0f, alpha_ref + (1.0f / 512.0f));
    }
    if (is_mesh_cutout) {
        // Discard transparent/fringe alpha (< 0.55) before depth write on 3D MeshBasic cutouts
        // so front polygon UV borders never depth-occlude recessed geometry behind them.
        alpha_test = true;
        alpha_ref = 0.55f;
    } else if (is_depth_color_write && alpha_test && alpha_func == 4U && alpha_ref > 0.5f) {
        // DepthColorWrite composites the 3D layer over black with ALPHAREF=254;
        // accept UV-border stone pixels (>= 0.55) while clipping transparent background (alpha == 0).
        alpha_ref = 0.5f;
    }
    f32[84] = alpha_ref;

    out_spec_flags = 0U;
    if (current_vs_ && (current_vs_->spec_constants_mask & 1U)) {
        out_spec_flags |= 1U;
    }
    if (alpha_test) {
        out_spec_flags |= 2U;
    }

    // [352..863] LoopConstants (32 x int4)
    for (uint32_t i = 0; i < 32U; ++i) {
        const uint32_t lr = regs_[xenos::REG_LOOP_CONST_BASE + i];
        i32[88U + i * 4U + 0U] = static_cast<int32_t>(lr & 0xFFU);
        i32[88U + i * 4U + 1U] = static_cast<int32_t>((lr >> 8U) & 0xFFU);
        i32[88U + i * 4U + 2U] = sign_extend((lr >> 16U) & 0xFFU, 8);
        i32[88U + i * 4U + 3U] = 0;
    }
}

void Pm4Processor::decode_vfetch_element(const uint8_t* p,
                                         const DecodedVfetch& vf,
                                         uint32_t endian,
                                         bool apply_dst_swizzle,
                                         float out_xyzw[4]) const noexcept {
    auto rd32 = [&](size_t off) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, p + off, 4U);
        if (endian == 2U) return __builtin_bswap32(v);
        if (endian == 1U) {
            uint16_t lo = __builtin_bswap16(static_cast<uint16_t>(v));
            uint16_t hi = __builtin_bswap16(static_cast<uint16_t>(v >> 16U));
            return (static_cast<uint32_t>(hi) << 16U) | lo;
        }
        if (endian == 3U) return (v >> 16U) | (v << 16U);
        return v;
    };
    auto rd16 = [&](size_t off) -> uint16_t {
        const size_t src_off = (endian == 2U || endian == 3U) ? (off ^ 2U) : off;
        uint16_t v = 0;
        std::memcpy(&v, p + src_off, 2U);
        return (endian == 1U || endian == 2U) ? __builtin_bswap16(v) : v;
    };

    float raw[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const bool is_signed = vf.format_comp_all != 0U;
    const bool is_int = vf.num_format_all != 0U;

    auto norm8 = [&](uint8_t b) -> float {
        if (is_signed) {
            const int8_t sb = static_cast<int8_t>(b);
            return is_int ? static_cast<float>(sb) : std::max(-1.0f, static_cast<float>(sb) / 127.0f);
        }
        return is_int ? static_cast<float>(b) : (static_cast<float>(b) / 255.0f);
    };
    auto norm16 = [&](uint16_t w) -> float {
        if (is_signed) {
            const int16_t sw = static_cast<int16_t>(w);
            return is_int ? static_cast<float>(sw) : std::max(-1.0f, static_cast<float>(sw) / 32767.0f);
        }
        return is_int ? static_cast<float>(w) : (static_cast<float>(w) / 65535.0f);
    };

    switch (vf.format) {
    case xenos::FMT_32_32_32_32_FLOAT:
        raw[0] = bits_to_float(rd32(0));
        raw[1] = bits_to_float(rd32(4));
        raw[2] = bits_to_float(rd32(8));
        raw[3] = bits_to_float(rd32(12));
        break;
    case xenos::FMT_32_32_32_FLOAT:
        raw[0] = bits_to_float(rd32(0));
        raw[1] = bits_to_float(rd32(4));
        raw[2] = bits_to_float(rd32(8));
        raw[3] = 1.0f;
        break;
    case xenos::FMT_32_32_FLOAT:
        raw[0] = bits_to_float(rd32(0));
        raw[1] = bits_to_float(rd32(4));
        raw[2] = 0.0f;
        raw[3] = 1.0f;
        break;
    case xenos::FMT_32_FLOAT:
        raw[0] = bits_to_float(rd32(0));
        raw[1] = 0.0f;
        raw[2] = 0.0f;
        raw[3] = 1.0f;
        break;
    case xenos::FMT_8_8_8_8: {
        const uint32_t v = rd32(0);
        raw[0] = norm8(static_cast<uint8_t>(v & 0xFFU));
        raw[1] = norm8(static_cast<uint8_t>((v >> 8U) & 0xFFU));
        raw[2] = norm8(static_cast<uint8_t>((v >> 16U) & 0xFFU));
        raw[3] = norm8(static_cast<uint8_t>((v >> 24U) & 0xFFU));
        break;
    }
    case xenos::FMT_8_8_8_8_A: {
        const uint32_t v = rd32(0);
        raw[2] = norm8(static_cast<uint8_t>(v & 0xFFU));
        raw[1] = norm8(static_cast<uint8_t>((v >> 8U) & 0xFFU));
        raw[0] = norm8(static_cast<uint8_t>((v >> 16U) & 0xFFU));
        raw[3] = norm8(static_cast<uint8_t>((v >> 24U) & 0xFFU));
        break;
    }
    case xenos::FMT_16_16:
        raw[0] = norm16(rd16(0));
        raw[1] = norm16(rd16(2));
        raw[2] = 0.0f;
        raw[3] = 1.0f;
        break;
    case xenos::FMT_16_16_16_16:
        raw[0] = norm16(rd16(0));
        raw[1] = norm16(rd16(2));
        raw[2] = norm16(rd16(4));
        raw[3] = norm16(rd16(6));
        break;
    case xenos::FMT_16_16_FLOAT:
        raw[0] = half_to_float(rd16(0));
        raw[1] = half_to_float(rd16(2));
        raw[2] = 0.0f;
        raw[3] = 1.0f;
        break;
    case xenos::FMT_16_16_16_16_FLOAT:
        raw[0] = half_to_float(rd16(0));
        raw[1] = half_to_float(rd16(2));
        raw[2] = half_to_float(rd16(4));
        raw[3] = half_to_float(rd16(6));
        break;
    case xenos::FMT_2_10_10_10: {
        const uint32_t v = rd32(0);
        if (is_signed) {
            raw[0] = static_cast<float>(sign_extend(v & 0x3FFU, 10)) / 511.0f;
            raw[1] = static_cast<float>(sign_extend((v >> 10U) & 0x3FFU, 10)) / 511.0f;
            raw[2] = static_cast<float>(sign_extend((v >> 20U) & 0x3FFU, 10)) / 511.0f;
            raw[3] = static_cast<float>(sign_extend((v >> 30U) & 0x3U, 2));
        } else {
            raw[0] = static_cast<float>(v & 0x3FFU) / 1023.0f;
            raw[1] = static_cast<float>((v >> 10U) & 0x3FFU) / 1023.0f;
            raw[2] = static_cast<float>((v >> 20U) & 0x3FFU) / 1023.0f;
            raw[3] = static_cast<float>((v >> 30U) & 0x3U) / 3.0f;
        }
        break;
    }
    case xenos::FMT_10_11_11:
    case xenos::FMT_11_11_10: {
        const uint32_t v = rd32(0);
        std::memcpy(raw, &v, 4U);
        break;
    }
    default: {
        const uint32_t v = rd32(0);
        raw[0] = bits_to_float(v);
        break;
    }
    }

    if (vf.exp_adjust != 0) {
        const float scale = std::ldexp(1.0f, vf.exp_adjust);
        for (int c = 0; c < 4; ++c) {
            raw[c] *= scale;
        }
    }

    if (!apply_dst_swizzle) {
        for (int c = 0; c < 4; ++c) {
            out_xyzw[c] = raw[c];
        }
        return;
    }

    for (int c = 0; c < 4; ++c) {
        const uint32_t sw = (vf.dst_swizzle >> (c * 3)) & 0x7U;
        if (sw < 4U) {
            out_xyzw[c] = raw[sw];
        } else if (sw == 4U) {
            out_xyzw[c] = 0.0f;
        } else if (sw == 5U) {
            out_xyzw[c] = 1.0f;
        } else {
            out_xyzw[c] = raw[c];
        }
    }
}

bool Pm4Processor::unpack_vertex_attributes(uint32_t num_draw_verts,
                                            const uint32_t* draw_to_guest_idx,
                                            uint64_t ib_unique_id,
                                            uint32_t max_guest_idx,
                                            uint32_t rt_w,
                                            uint32_t rt_h,
                                            std::vector<RingAllocation>& out_vbuf_allocs,
                                            uint32_t out_rect_verts) {
    out_vbuf_allocs.clear();
    if (!current_vs_ || current_vs_->vertex_attrs.empty()) {
        return true;
    }

    const uint32_t total_verts = num_draw_verts + out_rect_verts;
    const size_t n_attrs = current_vs_->vertex_attrs.size();
    const bool pretransformed_pos = (regs_[xenos::REG_PA_CL_VTE_CNTL] & 0x1U) == 0U;
    out_vbuf_allocs.resize(n_attrs);

    const bool prof = PerfStats::enabled();
    auto& ps = PerfStats::instance();
    const uint32_t vte = regs_[xenos::REG_PA_CL_VTE_CNTL];
    const bool woff_dis = (regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_TL] & 0x80000000U) != 0U;
    int32_t win_off_x = 0;
    int32_t win_off_y = 0;
    if (pretransformed_pos && !woff_dis) {
        window_offset(win_off_x, win_off_y);
    }

    for (size_t a = 0; a < n_attrs; ++a) {
        const auto& attr = current_vs_->vertex_attrs[a];

        const DecodedVfetch* vf = nullptr;
        for (const auto& candidate : live_vfetches_) {
            if (candidate.address == attr.address) {
                vf = &candidate;
                break;
            }
        }
        if (!vf && a < live_vfetches_.size()) {
            vf = &live_vfetches_[a];
        }

        if (!vf) {
            if (!backend_->alloc_upload(static_cast<size_t>(total_verts) * 16U, 16U, out_vbuf_allocs[a])) {
                return false;
            }
            auto* dst = reinterpret_cast<float*>(out_vbuf_allocs[a].cpu_ptr);
            for (uint32_t i = 0; i < total_verts; ++i) {
                dst[i * 4U + 0U] = 0.0f;
                dst[i * 4U + 1U] = 0.0f;
                dst[i * 4U + 2U] = 0.0f;
                dst[i * 4U + 3U] = 1.0f;
            }
            continue;
        }

        const uint32_t fc_base = xenos::REG_FETCH_CONST_BASE + (vf->const_slot % 96U) * 2U;
        const uint32_t dw0 = regs_[fc_base + 0U];
        const uint32_t dw1 = regs_[fc_base + 1U];
        const uint32_t vb_phys = dw0 & 0x1FFFFFFCU;
        const uint32_t endian = dw1 & 0x3U;
        const uint32_t vb_va = MemoryManager::physical_to_va(vb_phys);
        const uint32_t stride_bytes = std::max(vf->stride_dwords, 1U) * 4U;

        if (vb_phys == 0U || vb_va == 0U) {
            if (!backend_->alloc_upload(static_cast<size_t>(total_verts) * 16U, 16U, out_vbuf_allocs[a])) {
                return false;
            }
            if (vf_warn_count_ < 3U) {
                ++vf_warn_count_;
                log::warn("Unbound vertex fetch slot=%u (dw0=0x%08X dw1=0x%08X)", vf->const_slot, dw0, dw1);
            }
            std::memset(out_vbuf_allocs[a].cpu_ptr, 0, static_cast<size_t>(total_verts) * 16U);
            continue;
        }

        uint32_t decl_lanes[4] = {0U, 1U, 2U, 3U};
        bool lane_set[4] = {false, false, false, false};
        for (int c = 0; c < 4; ++c) {
            const uint32_t sh_src = (attr.container_dst_swizzle >> (c * 3)) & 0x7U;
            const uint32_t live_src = (vf->dst_swizzle >> (c * 3)) & 0x7U;
            if (sh_src < 4U && !lane_set[sh_src]) {
                decl_lanes[sh_src] = (live_src <= 5U) ? live_src : sh_src;
                lane_set[sh_src] = true;
            }
        }
        DecodedVfetch vf_decl = *vf;
        vf_decl.dst_swizzle =
            (decl_lanes[0] & 0x7U) |
            ((decl_lanes[1] & 0x7U) << 3U) |
            ((decl_lanes[2] & 0x7U) << 6U) |
            ((decl_lanes[3] & 0x7U) << 9U);

        const uint32_t need_bytes = std::min<uint32_t>(stride_bytes, 16U);
        const int64_t off_base = static_cast<int64_t>(vf->offset_dwords) * 4;
        const bool check_span_ok =
            (num_draw_verts > 0U) &&
            (off_base >= 0) &&
            (max_guest_idx < 0x1000000U) &&
            (static_cast<uint64_t>(max_guest_idx) * stride_bytes + static_cast<uint64_t>(off_base) + need_bytes <= 0x10000000ULL) &&
            mem_->is_committed(vb_va, static_cast<size_t>(max_guest_idx) * stride_bytes + static_cast<size_t>(off_base) + need_bytes);

        std::atomic_thread_fence(std::memory_order_acquire);
        const auto* vb_base = static_cast<const uint8_t*>(mem_->translate(vb_va));

        const bool is_pos_attr =
            pretransformed_pos &&
            (attr.usage == ShaderDeclUsage::Position || attr.usage == ShaderDeclUsage::PositionT) &&
            rt_w > 0U && rt_h > 0U;
        const bool is_dcw_uv_attr =
            should_scale_scene_rt(rt_w, rt_h) &&
            is_depth_color_write_pass() &&
            attr.vk_location == 4U;

        const bool cacheable = (ib_unique_id != 0ULL) && (out_rect_verts == 0U) && check_span_ok &&
                               (num_draw_verts >= 16U) && !is_dcw_uv_attr;
        uint64_t attr_cache_key = 0ULL;
        uint64_t vb_hash = 0ULL;
        uint64_t key_hi = 0ULL;
        uint64_t key_lo = 0ULL;
        if (cacheable) {
            const size_t hash_span = static_cast<size_t>(max_guest_idx) * stride_bytes + static_cast<size_t>(off_base) + need_bytes;
            vb_hash = xenos::fast_sample_hash64(vb_base + off_base, hash_span - static_cast<size_t>(off_base));
            const uint64_t fmt_pack =
                static_cast<uint64_t>(vf_decl.format & 0x3FU) |
                (static_cast<uint64_t>(vf_decl.format_comp_all & 1U) << 6U) |
                (static_cast<uint64_t>(vf_decl.num_format_all & 1U) << 7U) |
                (static_cast<uint64_t>(endian & 3U) << 8U) |
                (static_cast<uint64_t>(static_cast<uint8_t>(vf_decl.exp_adjust)) << 10U) |
                (static_cast<uint64_t>(vf_decl.dst_swizzle & 0xFFFU) << 18U) |
                (static_cast<uint64_t>(is_pos_attr ? 1U : 0U) << 30U) |
                (static_cast<uint64_t>(vf->offset_dwords & 0xFFFFFFFFU) << 32U);
            key_hi = ib_unique_id ^ (fmt_pack * 0xBF58476D1CE4E5B9ULL);
            key_lo = fmt_pack ^ (is_pos_attr ? ((static_cast<uint64_t>(rt_w) << 16U) ^ rt_h ^ (static_cast<uint64_t>(win_off_x) << 32U)) : 0ULL);
            attr_cache_key = (static_cast<uint64_t>(vb_phys) * 0x9E3779B185EBCA87ULL) ^
                             (static_cast<uint64_t>(stride_bytes) * 0xC2B2AE3D27D4EB4FULL) ^
                             key_hi ^ (key_lo * 0x165667B19E3779F9ULL);
            auto it = frame_attr_vb_cache_.find(attr_cache_key);
            if (it != frame_attr_vb_cache_.end() &&
                it->second.key_hi == key_hi &&
                it->second.key_lo == key_lo &&
                it->second.vb_phys == vb_phys &&
                it->second.stride_bytes == stride_bytes &&
                it->second.vb_hash == vb_hash) {
                if (vb_audit_) {
                    ++audit_hits_[1];
                    if (xenos::fast_hash64(vb_base + off_base, hash_span - static_cast<size_t>(off_base)) !=
                        it->second.audit_full_hash) {
                        ++audit_stale_[1];
                    }
                }
                out_vbuf_allocs[a] = it->second.alloc;
                if (prof) {
                    ++ps.vtx_cache_hits;
                }
                continue;
            }
        }

        if (!backend_->alloc_upload(static_cast<size_t>(total_verts) * 16U, 16U, out_vbuf_allocs[a])) {
            return false;
        }
        auto* dst = reinterpret_cast<float*>(out_vbuf_allocs[a].cpu_ptr);

        if (check_span_ok) {
            const uint8_t* vb_off_ptr = vb_base + off_base;
            for (uint32_t v = 0; v < num_draw_verts; ++v) {
                const uint32_t g_idx = draw_to_guest_idx[v];
                decode_vfetch_element(vb_off_ptr + static_cast<size_t>(g_idx) * stride_bytes,
                                      vf_decl, endian, true, dst + v * 4U);
            }
        } else {
            for (uint32_t v = 0; v < num_draw_verts; ++v) {
                const uint32_t g_idx = draw_to_guest_idx[v];
                const int64_t byte_off =
                    static_cast<int64_t>(g_idx) * stride_bytes + off_base;
                if (byte_off >= 0 && mem_->is_committed(vb_va + static_cast<uint32_t>(byte_off), need_bytes)) {
                    decode_vfetch_element(vb_base + byte_off, vf_decl, endian, true, dst + v * 4U);
                } else {
                    dst[v * 4U + 0U] = 0.0f;
                    dst[v * 4U + 1U] = 0.0f;
                    dst[v * 4U + 2U] = 0.0f;
                    dst[v * 4U + 3U] = 1.0f;
                }
            }
        }

        // Synthesize 4th rectangle corner for RECTLIST draws (v3 = v1 + v2 - v0)
        if (out_rect_verts > 0U && num_draw_verts >= 3U * out_rect_verts) {
            const uint32_t n_rects = out_rect_verts;
            for (uint32_t r = 0; r < n_rects; ++r) {
                const uint32_t i0 = r * 3U + 0U;
                const uint32_t i1 = r * 3U + 1U;
                const uint32_t i2 = r * 3U + 2U;
                const uint32_t i3 = num_draw_verts + r;
                for (int c = 0; c < 4; ++c) {
                    dst[i3 * 4U + c] = dst[i1 * 4U + c] + dst[i2 * 4U + c] - dst[i0 * 4U + c];
                }
            }
        }

        // Convert pre-transformed window-space positions (PA_CL_VTE_CNTL VPORT_X_SCALE_ENA == 0)
        // from pixel space [0..rt_w] x [0..rt_h] to clip space expected by -fvk-invert-y shaders.
        if (is_pos_attr) {
            const bool vtx_xy_fmt = (vte & 0x100U) != 0U;
            const float inv_rt_w = 1.0f / static_cast<float>(rt_w);
            const float inv_rt_h = 1.0f / static_cast<float>(rt_h);
            for (uint32_t v = 0; v < total_verts; ++v) {
                const float px = dst[v * 4U + 0U] + static_cast<float>(win_off_x);
                const float py = dst[v * 4U + 1U] + static_cast<float>(win_off_y);
                dst[v * 4U + 0U] = (px * inv_rt_w) * 2.0f - 1.0f;
                dst[v * 4U + 1U] = 1.0f - (py * inv_rt_h) * 2.0f;
                if (vtx_xy_fmt) {
                    dst[v * 4U + 3U] = 1.0f;
                }
            }
        }
        if (is_dcw_uv_attr) {
            for (uint32_t v = 0; v < total_verts; ++v) {
                for (int c = 0; c < 2; ++c) {
                    const float u = dst[v * 4U + c];
                    const float r = std::round(u);
                    if (std::fabs(u - r) > 0.0f && std::fabs(u - r) < (1.0f / 320.0f)) {
                        dst[v * 4U + c] = r + (u - r) / internal_scale_;
                    }
                }
            }
        }

        if (cacheable) {
            CachedFrameAttrVb entry{};
            entry.key_hi = key_hi;
            entry.key_lo = key_lo;
            entry.vb_phys = vb_phys;
            entry.stride_bytes = stride_bytes;
            entry.vb_hash = vb_hash;
            entry.alloc = out_vbuf_allocs[a];
            if (vb_audit_) {
                const size_t span = static_cast<size_t>(max_guest_idx) * stride_bytes + need_bytes;
                entry.audit_full_hash = xenos::fast_hash64(vb_base + off_base, span);
            }
            frame_attr_vb_cache_[attr_cache_key] = entry;
        }
    }
    return true;
}

bool Pm4Processor::is_mesh_basic_cutout_pass() const noexcept {
    if (!current_ps_ || current_ps_->name != "MeshBasic") {
        return false;
    }
    const uint32_t dc = regs_[xenos::REG_RB_DEPTHCONTROL];
    if (((dc >> 2U) & 0x1U) == 0U) {
        return false;
    }
    const uint32_t cc = regs_[xenos::REG_RB_COLORCONTROL];
    const uint32_t alpha_func = cc & 0x7U;
    const bool explicit_alpha_test = ((cc >> 3U) & 0x1U) != 0U && alpha_func != 7U;
    if (explicit_alpha_test) {
        return false;
    }
    const float ambient_w = bits_to_float(regs_[xenos::REG_PS_CONST_BASE + 3U]);
    return std::isfinite(ambient_w) && ambient_w >= 0.99f;
}

bool Pm4Processor::is_depth_color_write_pass() const noexcept {
    return current_ps_ != nullptr && current_ps_->name == "DepthColorWrite";
}

bool Pm4Processor::should_scale_scene_rt(uint32_t guest_rt_w, uint32_t guest_rt_h) const noexcept {
    return internal_scale_ > 1.0f && guest_rt_w > 0U && guest_rt_h > 0U;
}

uint32_t Pm4Processor::scale_coord(uint32_t v) const noexcept {
    if (v == 0U || internal_scale_ <= 1.0f) {
        return v;
    }
    return static_cast<uint32_t>(std::lround(static_cast<double>(v) * static_cast<double>(internal_scale_)));
}

uint32_t Pm4Processor::scale_dim(uint32_t v) const noexcept {
    if (internal_scale_ <= 1.0f) {
        return std::max(1U, v);
    }
    return std::max(1U, static_cast<uint32_t>(std::lround(static_cast<double>(v) * static_cast<double>(internal_scale_))));
}

PipelineKey Pm4Processor::build_pipeline_key(uint32_t spec_flags,
                                             uint8_t color_count,
                                             bool has_depth) const noexcept {
    PipelineKey key{};
    key.vs = current_vs_;
    key.ps = current_ps_;
    key.spec_constants = spec_flags;
    key.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    const uint32_t sc_mode = regs_[xenos::REG_PA_SU_SC_MODE_CNTL];
    const bool cull_front = (sc_mode & 0x1U) != 0U;
    const bool cull_back = (sc_mode & 0x2U) != 0U;
    if (cull_front && cull_back) {
        key.cull_mode = VK_CULL_MODE_FRONT_AND_BACK;
    } else if (cull_front) {
        key.cull_mode = VK_CULL_MODE_FRONT_BIT;
    } else if (cull_back) {
        key.cull_mode = VK_CULL_MODE_BACK_BIT;
    } else {
        key.cull_mode = VK_CULL_MODE_NONE;
    }
    const uint32_t vte = regs_[xenos::REG_PA_CL_VTE_CNTL];
    bool flip_winding = false;
    if ((vte & 0x1U) != 0U) {
        const float xs_raw = bits_to_float(regs_[xenos::REG_PA_CL_VPORT_XSCALE]);
        const float ys_raw = bits_to_float(regs_[xenos::REG_PA_CL_VPORT_YSCALE]);
        // Standard Xenos viewport (xs > 0, ys < 0) produces the same screen-space winding
        // as Vulkan -fvk-invert-y with positive viewport height; only flip if signs differ.
        flip_winding = (xs_raw < 0.0f) ^ (ys_raw > 0.0f);
    }
    const bool cw_front = (((sc_mode >> 2U) & 0x1U) != 0U) ^ flip_winding;
    key.front_face = cw_front ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;

    const uint32_t dc = regs_[xenos::REG_RB_DEPTHCONTROL];
    key.depth_test = ((dc >> 1U) & 0x1U) != 0U;
    key.depth_write = ((dc >> 2U) & 0x1U) != 0U;
    key.depth_compare = map_compare_op((dc >> 4U) & 0x7U);

    const uint32_t bc = regs_[xenos::REG_RB_BLENDCONTROL0];
    const uint32_t cc = regs_[xenos::REG_RB_COLORCONTROL];
    const bool blend_disable = (cc & 0x20U) != 0U;
    key.src_color = map_blend_factor(d3d_blend_factor_from_regs(bc & 0x1FU));
    key.color_op = map_blend_op((bc >> 5U) & 0x7U);
    key.dst_color = map_blend_factor(d3d_blend_factor_from_regs((bc >> 8U) & 0x1FU));
    key.src_alpha = map_blend_factor(d3d_blend_factor_from_regs((bc >> 16U) & 0x1FU));
    key.alpha_op = map_blend_op((bc >> 21U) & 0x7U);
    key.dst_alpha = map_blend_factor(d3d_blend_factor_from_regs((bc >> 24U) & 0x1FU));

    if (is_mesh_basic_cutout_pass()) {
        // Surviving cutout pixels write un-darkened RGB over the (0,0,0,0)-cleared RT while
        // preserving the alpha channel equation.
        key.src_color = VK_BLEND_FACTOR_ONE;
        key.dst_color = VK_BLEND_FACTOR_ZERO;
        key.color_op = VK_BLEND_OP_ADD;
        key.blend_enable = !blend_disable &&
                           !(key.src_alpha == VK_BLEND_FACTOR_ONE &&
                             key.dst_alpha == VK_BLEND_FACTOR_ZERO &&
                             key.alpha_op == VK_BLEND_OP_ADD);
    } else if (is_depth_color_write_pass() && (((cc >> 3U) & 0x1U) != 0U)) {
        key.blend_enable = false;
        key.src_color = VK_BLEND_FACTOR_ONE;
        key.dst_color = VK_BLEND_FACTOR_ZERO;
        key.color_op = VK_BLEND_OP_ADD;
        key.src_alpha = VK_BLEND_FACTOR_ONE;
        key.dst_alpha = VK_BLEND_FACTOR_ZERO;
        key.alpha_op = VK_BLEND_OP_ADD;
    } else {
        key.blend_enable = !blend_disable &&
                           !(key.src_color == VK_BLEND_FACTOR_ONE &&
                             key.dst_color == VK_BLEND_FACTOR_ZERO &&
                             key.color_op == VK_BLEND_OP_ADD &&
                             key.src_alpha == VK_BLEND_FACTOR_ONE &&
                             key.dst_alpha == VK_BLEND_FACTOR_ZERO &&
                             key.alpha_op == VK_BLEND_OP_ADD);
    }

    key.color_write_mask = static_cast<uint8_t>(regs_[xenos::REG_RB_COLOR_MASK] & 0xFU);
    key.color_attachment_count = color_count;
    key.has_depth_attachment = has_depth;
    return key;
}

void Pm4Processor::execute_builtin_fast_clear(uint32_t num_indices) {
    if (live_vfetches_.size() < 2U || num_indices < 3U) {
        return;
    }
    if (!backend_->frame_active() && !backend_->begin_frame()) {
        return;
    }

    uint32_t rt_w = 1280U;
    uint32_t rt_h = 720U;
    derive_render_target_dims(rt_w, rt_h);

    const uint32_t wbr = regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_BR];
    const uint32_t wbr_w = wbr & 0x7FFFU;
    const uint32_t wbr_h = (wbr >> 16U) & 0x7FFFU;
    if (wbr == 0U || wbr_w > 2560U || wbr_h > 1440U) {
        const float xs = std::fabs(bits_to_float(regs_[xenos::REG_PA_CL_VPORT_XSCALE]));
        const float ys = std::fabs(bits_to_float(regs_[xenos::REG_PA_CL_VPORT_YSCALE]));
        if (std::isfinite(xs) && std::isfinite(ys)) {
            const long vp_w = std::lround(2.0f * xs);
            const long vp_h = std::lround(2.0f * ys);
            if (vp_w >= 1L && vp_w <= 2560L && vp_h >= 1L && vp_h <= 1440L) {
                rt_w = static_cast<uint32_t>(vp_w);
                rt_h = static_cast<uint32_t>(vp_h);
            }
        }
    }

    const uint32_t fc_base = xenos::REG_FETCH_CONST_BASE + (live_vfetches_[0].const_slot % 96U) * 2U;
    const uint32_t dw0 = regs_[fc_base + 0U];
    const uint32_t dw1 = regs_[fc_base + 1U];
    const uint32_t vb_phys = dw0 & 0x1FFFFFFCU;
    const uint32_t endian = dw1 & 0x3U;
    const uint32_t vb_va = MemoryManager::physical_to_va(vb_phys);
    const uint32_t stride_bytes = std::max(live_vfetches_[0].stride_dwords, 7U) * 4U;

    if (vb_phys == 0U || vb_va == 0U || !mem_->is_committed(vb_va, stride_bytes * 3U)) {
        return;
    }

    std::atomic_thread_fence(std::memory_order_acquire);
    const auto* vb_base = static_cast<const uint8_t*>(mem_->translate(vb_va));

    float min_x = static_cast<float>(rt_w);
    float min_y = static_cast<float>(rt_h);
    float max_x = 0.0f;
    float max_y = 0.0f;
    float clear_z = 1.0f;
    float rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    for (uint32_t v = 0; v < 3U; ++v) {
        float pos[4]{};
        const uint8_t* elem = vb_base + v * stride_bytes;
        decode_vfetch_element(elem, live_vfetches_[0], endian, true, pos);
        min_x = std::min(min_x, pos[0]);
        max_x = std::max(max_x, pos[0]);
        min_y = std::min(min_y, pos[1]);
        max_y = std::max(max_y, pos[1]);
        if (v == 0U) {
            clear_z = std::clamp(pos[2], 0.0f, 1.0f);
            decode_vfetch_element(elem + live_vfetches_[1].offset_dwords * 4U, live_vfetches_[1], endian, true, rgba);
        }
    }

    const uint32_t surf_info = regs_[xenos::REG_RB_SURFACE_INFO];
    const uint32_t surf_pitch = surf_info & 0x3FFFU;
    const uint32_t msaa = (surf_info >> 16U) & 0x3U;
    // Xenos FastClear with MSAA halves X (and Y for 4x MSAA) in [-0.5 .. W/2 - 0.5] pixel-center space.
    const bool scale_x = (msaa >= 1U && surf_pitch > 0U && surf_pitch * 2U <= rt_w + 64U &&
        max_x <= static_cast<float>(surf_pitch) + 1.5f);
    const bool scale_y = (scale_x && msaa == 2U && max_y <= static_cast<float>(rt_h) * 0.5f + 1.5f);
    const int32_t x_mul = scale_x ? 2 : 1;
    const int32_t y_mul = scale_y ? 2 : 1;

    int32_t win_off_x = 0;
    int32_t win_off_y = 0;
    if ((regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_TL] & 0x80000000U) == 0U) {
        window_offset(win_off_x, win_off_y);
    }

    // Map both D3D9 pixel-center coords (k - 0.5) and integer bounds (k) cleanly to integer edges.
    const auto round_edge = [](float v) noexcept -> int32_t {
        return static_cast<int32_t>(std::floor(v + 0.75f));
    };
    const int32_t ix0 = round_edge(min_x) * x_mul + win_off_x;
    const int32_t iy0 = round_edge(min_y) * y_mul + win_off_y;
    const int32_t ix1 = round_edge(max_x) * x_mul + win_off_x;
    const int32_t iy1 = round_edge(max_y) * y_mul + win_off_y;

    const uint32_t gx0 = static_cast<uint32_t>(std::clamp(ix0, 0, static_cast<int32_t>(rt_w)));
    const uint32_t gy0 = static_cast<uint32_t>(std::clamp(iy0, 0, static_cast<int32_t>(rt_h)));
    const uint32_t gx1 = static_cast<uint32_t>(std::clamp(ix1, static_cast<int32_t>(gx0), static_cast<int32_t>(rt_w)));
    const uint32_t gy1 = static_cast<uint32_t>(std::clamp(iy1, static_cast<int32_t>(gy0), static_cast<int32_t>(rt_h)));

    const bool scale_scene = should_scale_scene_rt(rt_w, rt_h);
    const uint32_t gpu_rt_w = scale_scene ? scale_dim(rt_w) : rt_w;
    const uint32_t gpu_rt_h = scale_scene ? scale_dim(rt_h) : rt_h;
    const uint32_t x0 = scale_scene ? std::min(scale_coord(gx0), gpu_rt_w) : gx0;
    const uint32_t y0 = scale_scene ? std::min(scale_coord(gy0), gpu_rt_h) : gy0;
    const uint32_t x1 = scale_scene ? std::clamp(scale_coord(gx1), x0, gpu_rt_w) : gx1;
    const uint32_t y1 = scale_scene ? std::clamp(scale_coord(gy1), y0, gpu_rt_h) : gy1;
    const VkRect2D rect{{static_cast<int32_t>(x0), static_cast<int32_t>(y0)},
                        {std::max(1U, x1 - x0), std::max(1U, y1 - y0)}};

    const uint32_t color_tiles = regs_[xenos::REG_RB_COLOR_INFO] & 0xFFFU;
    const uint32_t depth_tiles = regs_[xenos::REG_RB_DEPTH_INFO] & 0xFFFU;
    const float rt_scale = scale_scene ? internal_scale_ : 1.0f;
    EdramAttachment* color = backend_->ensure_color_target(color_tiles, rt_w, rt_h, rt_scale);
    const uint32_t dc = regs_[xenos::REG_RB_DEPTHCONTROL];
    const bool depth_alias_as_color = (color_tiles == depth_tiles);
    EdramAttachment* depth = depth_alias_as_color ? nullptr : backend_->ensure_depth_target(depth_tiles, rt_w, rt_h, rt_scale);

    const bool do_color = depth_alias_as_color || (regs_[xenos::REG_RB_COLOR_MASK] & 0xFU) != 0U;
    const bool do_depth = !depth_alias_as_color && (((dc >> 2U) & 0x1U) != 0U || (dc & 0x1U) != 0U);
    const uint32_t stencil_val = regs_[xenos::REG_RB_STENCILREFMASK] & 0xFFU;

    backend_->clear_targets(color, depth, do_color, rgba, do_depth, clear_z, stencil_val, rect);
    if (trace_budget_ > 0) {
        --trace_budget_;
        log::info("[TRACE FastClear] endian=%u dw0=0x%08X dw1=0x%08X doC=%d doD=%d min=(%.1f,%.1f) max=(%.1f,%.1f) rect=(%d,%d %ux%u) rgba=(%.2f,%.2f,%.2f,%.2f) z=%.3f",
                  endian, dw0, dw1, do_color ? 1 : 0, do_depth ? 1 : 0, min_x, min_y, max_x, max_y,
                  rect.offset.x, rect.offset.y, rect.extent.width, rect.extent.height,
                  rgba[0], rgba[1], rgba[2], rgba[3], clear_z);
    }
    ++stats_.clears;
}

void Pm4Processor::execute_draw(uint32_t prim_type,
                                uint32_t num_indices,
                                uint32_t src_sel,
                                bool index_32,
                                uint32_t index_base_phys,
                                const uint32_t* imm_indices,
                                uint32_t imm_dwords) {
    if (builtin_vs_ == BuiltinVsKind::FastClear && builtin_clear_ps_) {
        execute_builtin_fast_clear(num_indices);
        return;
    }
    if (builtin_vs_ != BuiltinVsKind::None || !current_vs_) {
        if (dumping_draws() && dump_lines_ < 1500U) {
            ++dump_lines_;
            log::info("[DRAW] #%u SKIPPED builtin=%d vs=%p ps=%s idx=%u", dump_lines_, static_cast<int>(builtin_vs_),
                      static_cast<const void*>(current_vs_), current_ps_ ? current_ps_->name.c_str() : "-", num_indices);
        }
        return;
    }
    if (!backend_->frame_active() && !backend_->begin_frame()) {
        return;
    }

    const bool prof = PerfStats::enabled();
    auto& ps = PerfStats::instance();
    const auto t_idx0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    const int32_t base_vtx_off = static_cast<int32_t>(regs_[xenos::REG_VGT_INDX_OFFSET]);
    const bool keep_sparse = current_vs_->uses_vfetch_raw;
    const bool need_unique_list = !current_vs_->vertex_attrs.empty();
    uint32_t rect_synth_count = 0;

    RingAllocation idx_alloc{};
    uint32_t dense_index_count = 0;
    uint64_t ib_unique_id = 0ULL;
    uint32_t max_guest_idx = 0U;
    const uint32_t* unique_verts_ptr = nullptr;
    uint32_t unique_verts_count = 0U;

    bool ib_cached_hit = false;
    uint64_t dma_ib_cache_key = 0ULL;
    uint64_t dma_ib_hash = 0ULL;

    if (src_sel == 0U && index_base_phys != 0U) {  // DMA
        const uint32_t ib_va = MemoryManager::physical_to_va(index_base_phys);
        const uint32_t elem_sz = index_32 ? 4U : 2U;
        const size_t ib_bytes = static_cast<size_t>(num_indices) * elem_sz;
        if (ib_va == 0U || !mem_->is_committed(ib_va, ib_bytes)) {
            if (dumping_draws() && dump_lines_ < 1500U) {
                ++dump_lines_;
                log::info("[DRAW] #%u DROPPED ib-uncommitted vs=%s ib_phys=%08X n=%u", dump_lines_,
                          current_vs_ ? current_vs_->name.c_str() : "-", index_base_phys, num_indices);
            }
            return;
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const auto* ib_ptr = static_cast<const uint8_t*>(mem_->translate(ib_va));
        dma_ib_hash = xenos::fast_sample_hash64(ib_ptr, ib_bytes);

        if (prim_type != xenos::PRIM_RECTLIST) {
            const uint64_t flags_pack =
                (static_cast<uint64_t>(prim_type & 0x3FU)) |
                (static_cast<uint64_t>(index_32 ? 1U : 0U) << 6U) |
                (static_cast<uint64_t>(keep_sparse ? 1U : 0U) << 7U) |
                (static_cast<uint64_t>(need_unique_list ? 1U : 0U) << 8U) |
                (static_cast<uint64_t>(num_indices) << 16U);
            dma_ib_cache_key = (static_cast<uint64_t>(index_base_phys) * 0x9E3779B185EBCA87ULL) ^
                               (flags_pack * 0xBF58476D1CE4E5B9ULL) ^
                               (static_cast<uint64_t>(static_cast<uint32_t>(base_vtx_off)) * 0x165667B19E3779F9ULL);
            auto it = frame_ib_cache_.find(dma_ib_cache_key);
            if (it != frame_ib_cache_.end() &&
                it->second.ib_phys == index_base_phys &&
                it->second.num_indices == num_indices &&
                it->second.prim_type == prim_type &&
                it->second.base_vtx_off == base_vtx_off &&
                it->second.index_32 == index_32 &&
                it->second.keep_sparse == keep_sparse &&
                it->second.need_unique_list == need_unique_list &&
                it->second.raw_ib_hash == dma_ib_hash) {
                if (vb_audit_) {
                    ++audit_hits_[0];
                    if (xenos::fast_hash64(ib_ptr, ib_bytes) != it->second.audit_full_hash) {
                        ++audit_stale_[0];
                    }
                }
                idx_alloc = it->second.idx_alloc;
                dense_index_count = it->second.dense_index_count;
                ib_unique_id = it->second.unique_id;
                max_guest_idx = it->second.max_guest_idx;
                unique_verts_ptr = it->second.unique_verts.data();
                unique_verts_count = static_cast<uint32_t>(it->second.unique_verts.size());
                ib_cached_hit = true;
                if (prof) {
                    ++ps.idx_cache_hits;
                }
            }
        }

        if (!ib_cached_hit) {
            tmp_raw_indices_.resize(num_indices);
            if (index_32) {
                for (uint32_t i = 0; i < num_indices; ++i) {
                    uint32_t raw = 0;
                    std::memcpy(&raw, ib_ptr + i * 4U, 4U);
                    tmp_raw_indices_[i] = static_cast<uint32_t>(static_cast<int32_t>(__builtin_bswap32(raw)) + base_vtx_off);
                }
            } else {
                for (uint32_t i = 0; i < num_indices; ++i) {
                    uint16_t raw = 0;
                    std::memcpy(&raw, ib_ptr + i * 2U, 2U);
                    tmp_raw_indices_[i] = static_cast<uint32_t>(static_cast<int32_t>(__builtin_bswap16(raw)) + base_vtx_off);
                }
            }
        }
    } else if (src_sel == 2U) {  // AUTO_INDEX
        tmp_raw_indices_.resize(num_indices);
        for (uint32_t i = 0; i < num_indices; ++i) {
            tmp_raw_indices_[i] = static_cast<uint32_t>(static_cast<int32_t>(i) + base_vtx_off);
        }
    } else if (src_sel == 3U && imm_indices != nullptr) {  // IMMEDIATE
        tmp_raw_indices_.resize(num_indices);
        for (uint32_t i = 0; i < num_indices; ++i) {
            uint32_t idx = 0;
            if (index_32) {
                idx = (i < imm_dwords) ? imm_indices[i] : 0U;
            } else if ((i / 2U) < imm_dwords) {
                const uint32_t w = imm_indices[i / 2U];
                idx = ((i & 1U) == 0U) ? (w >> 16U) : (w & 0xFFFFU);
            }
            tmp_raw_indices_[i] = static_cast<uint32_t>(static_cast<int32_t>(idx) + base_vtx_off);
        }
    } else {
        return;
    }

    if (!ib_cached_hit) {
        // 2. Remap unique guest vertices densely & expand topology to TRIANGLE_LIST
        tmp_unique_verts_.clear();
        tmp_dense_indices_.clear();

        if (prim_type == xenos::PRIM_RECTLIST) {
            const uint32_t n_rects = num_indices / 3U;
            rect_synth_count = n_rects;
            tmp_unique_verts_.reserve(n_rects * 3U);
            tmp_dense_indices_.reserve(n_rects * 6U);
            for (uint32_t r = 0; r < n_rects; ++r) {
                const uint32_t b = r * 3U;
                const uint32_t g0 = tmp_raw_indices_[b + 0U];
                const uint32_t g1 = tmp_raw_indices_[b + 1U];
                const uint32_t g2 = tmp_raw_indices_[b + 2U];
                max_guest_idx = std::max(max_guest_idx, std::max(g0, std::max(g1, g2)));
                tmp_unique_verts_.push_back(g0);
                tmp_unique_verts_.push_back(g1);
                tmp_unique_verts_.push_back(g2);
                const uint32_t i0 = b + 0U;
                const uint32_t i1 = b + 1U;
                const uint32_t i2 = b + 2U;
                const uint32_t i3 = n_rects * 3U + r;
                tmp_dense_indices_.push_back(i0);
                tmp_dense_indices_.push_back(i1);
                tmp_dense_indices_.push_back(i2);
                tmp_dense_indices_.push_back(i2);
                tmp_dense_indices_.push_back(i1);
                tmp_dense_indices_.push_back(i3);
            }
        } else {
            tmp_dense_per_raw_.resize(num_indices);
            if (keep_sparse) {
                if (need_unique_list) {
                    uint32_t max_i = 0;
                    for (uint32_t v : tmp_raw_indices_) max_i = std::max(max_i, v);
                    max_guest_idx = max_i;
                    tmp_unique_verts_.resize(std::min<uint32_t>(max_i + 1U, 65536U));
                    for (uint32_t i = 0; i < tmp_unique_verts_.size(); ++i) tmp_unique_verts_[i] = i;
                }
                tmp_dense_per_raw_.swap(tmp_raw_indices_);
            } else {
                const uint32_t stamp = ++remap_cur_stamp_;
                if (stamp == 0U) {
                    std::fill(remap_stamp_.begin(), remap_stamp_.end(), 0U);
                    remap_cur_stamp_ = 1U;
                }
                const uint32_t cur_stamp = remap_cur_stamp_;
                std::unordered_map<uint32_t, uint32_t> overflow_remap;
                for (uint32_t i = 0; i < num_indices; ++i) {
                    const uint32_t g = tmp_raw_indices_[i];
                    if (g < remap_stamp_.size()) {
                        if (remap_stamp_[g] != cur_stamp) {
                            remap_stamp_[g] = cur_stamp;
                            remap_val_[g] = static_cast<uint32_t>(tmp_unique_verts_.size());
                            tmp_unique_verts_.push_back(g);
                            if (g > max_guest_idx) max_guest_idx = g;
                        }
                        tmp_dense_per_raw_[i] = remap_val_[g];
                    } else {
                        auto [it, inserted] = overflow_remap.emplace(g, static_cast<uint32_t>(tmp_unique_verts_.size()));
                        if (inserted) {
                            tmp_unique_verts_.push_back(g);
                            if (g > max_guest_idx) max_guest_idx = g;
                        }
                        tmp_dense_per_raw_[i] = it->second;
                    }
                }
            }

            if (prim_type == xenos::PRIM_TRILIST) {
                const uint32_t n_tris = num_indices / 3U;
                tmp_dense_indices_.assign(tmp_dense_per_raw_.begin(), tmp_dense_per_raw_.begin() + n_tris * 3U);
            } else if (prim_type == xenos::PRIM_TRISTRIP) {
                tmp_dense_indices_.reserve((num_indices >= 2U) ? (num_indices - 2U) * 3U : 0U);
                for (uint32_t i = 2; i < num_indices; ++i) {
                    uint32_t a = tmp_dense_per_raw_[i - 2U];
                    uint32_t b = tmp_dense_per_raw_[i - 1U];
                    uint32_t c = tmp_dense_per_raw_[i];
                    if ((i & 1U) != 0U) {
                        std::swap(a, b);
                    }
                    if (a != b && b != c && a != c) {
                        tmp_dense_indices_.push_back(a);
                        tmp_dense_indices_.push_back(b);
                        tmp_dense_indices_.push_back(c);
                    }
                }
            } else if (prim_type == xenos::PRIM_TRIFAN) {
                tmp_dense_indices_.reserve((num_indices >= 2U) ? (num_indices - 2U) * 3U : 0U);
                for (uint32_t i = 2; i < num_indices; ++i) {
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[0]);
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[i - 1U]);
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[i]);
                }
            } else if (prim_type == xenos::PRIM_QUADLIST) {
                tmp_dense_indices_.reserve((num_indices / 4U) * 6U);
                for (uint32_t q = 0; q + 3U < num_indices; q += 4U) {
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[q + 0U]);
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[q + 1U]);
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[q + 2U]);
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[q + 0U]);
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[q + 2U]);
                    tmp_dense_indices_.push_back(tmp_dense_per_raw_[q + 3U]);
                }
            } else {
                if (draw_warn_count_ < 3U) {
                    ++draw_warn_count_;
                    log::warn("Unsupported primitive topology prim_type=%u skipped", prim_type);
                }
                return;
            }
        }

        if (tmp_dense_indices_.empty()) {
            if (dumping_draws() && dump_lines_ < 1500U) {
                ++dump_lines_;
                log::info("[DRAW] #%u DROPPED empty-indices vs=%s prim=%u n=%u src_sel=%u", dump_lines_,
                          current_vs_ ? current_vs_->name.c_str() : "-", prim_type, num_indices, src_sel);
            }
            return;
        }

        dense_index_count = static_cast<uint32_t>(tmp_dense_indices_.size());
        if (!backend_->alloc_upload(static_cast<size_t>(dense_index_count) * 4U, 4U, idx_alloc)) {
            return;
        }
        std::memcpy(idx_alloc.cpu_ptr, tmp_dense_indices_.data(), static_cast<size_t>(dense_index_count) * 4U);

        unique_verts_ptr = tmp_unique_verts_.data();
        unique_verts_count = static_cast<uint32_t>(tmp_unique_verts_.size());

        if (dma_ib_cache_key != 0ULL && prim_type != xenos::PRIM_RECTLIST) {
            ib_unique_id = next_ib_unique_id_++;
            CachedFrameIb entry{};
            entry.ib_phys = index_base_phys;
            entry.num_indices = num_indices;
            entry.prim_type = prim_type;
            entry.base_vtx_off = base_vtx_off;
            entry.index_32 = index_32;
            entry.keep_sparse = keep_sparse;
            entry.need_unique_list = need_unique_list;
            entry.raw_ib_hash = dma_ib_hash;
            if (vb_audit_) {
                const auto* aud_ib = static_cast<const uint8_t*>(
                    mem_->translate(MemoryManager::physical_to_va(index_base_phys)));
                entry.audit_full_hash =
                    xenos::fast_hash64(aud_ib, static_cast<size_t>(num_indices) * (index_32 ? 4U : 2U));
            }
            entry.idx_alloc = idx_alloc;
            entry.dense_index_count = dense_index_count;
            entry.unique_id = ib_unique_id;
            entry.max_guest_idx = max_guest_idx;
            entry.unique_verts = tmp_unique_verts_;
            auto [ins_it, _] = frame_ib_cache_.insert_or_assign(dma_ib_cache_key, std::move(entry));
            unique_verts_ptr = ins_it->second.unique_verts.data();
            unique_verts_count = static_cast<uint32_t>(ins_it->second.unique_verts.size());
        }
    }

    const auto t_vtx0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (prof) {
        ps.pm4_idx_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t_vtx0 - t_idx0).count());
        ps.indices_processed += dense_index_count;
        ps.verts_unpacked += unique_verts_count;
    }

    uint32_t rt_w = 1280U;
    uint32_t rt_h = 720U;
    derive_render_target_dims(rt_w, rt_h);

    if (!unpack_vertex_attributes(unique_verts_count,
                                  unique_verts_ptr,
                                  ib_unique_id,
                                  max_guest_idx,
                                  rt_w,
                                  rt_h,
                                  tmp_vbuf_allocs_,
                                  rect_synth_count)) {
        return;
    }

    if (dumping_draws() && dump_lines_ < 1500U) {
        ++dump_lines_;
        const ShaderEntry* vs = current_vs_;
        const ShaderEntry* psh = current_ps_;
        char attrs[512];
        size_t ap = 0;
        attrs[0] = '\0';
        for (size_t a = 0; vs && a < vs->vertex_attrs.size() && a < tmp_vbuf_allocs_.size() && ap < 400; ++a) {
            const auto& at = vs->vertex_attrs[a];
            const DecodedVfetch* vf = nullptr;
            for (const auto& c : live_vfetches_) {
                if (c.address == at.address) { vf = &c; break; }
            }
            const float* v0 = static_cast<const float*>(tmp_vbuf_allocs_[a].cpu_ptr);
            ap += static_cast<size_t>(std::snprintf(
                attrs + ap, sizeof(attrs) - ap, " a%zu[u%u f%u s%u i%u st%u](%.3g,%.3g,%.3g,%.3g)", a,
                static_cast<unsigned>(at.usage), vf ? vf->format : 99U, vf ? vf->format_comp_all : 0U,
                vf ? vf->num_format_all : 0U, vf ? vf->stride_dwords : 0U,
                v0 ? v0[0] : 0.0f, v0 ? v0[1] : 0.0f, v0 ? v0[2] : 0.0f, v0 ? v0[3] : 0.0f));
        }
        char texs[256];
        size_t tp = 0;
        texs[0] = '\0';
        for (const auto* sh : {vs, psh}) {
            if (!sh) continue;
            for (const auto& s : sh->samplers) {
                const auto f = xenos::decode_texture_fetch(&regs_[xenos::REG_FETCH_CONST_BASE + (s.register_index & 0x1FU) * 6U]);
                if (tp < 200) {
                    tp += static_cast<size_t>(std::snprintf(texs + tp, sizeof(texs) - tp, " t%u[ty%u f%u %ux%u ph%08X]",
                                                            s.register_index, f.type, f.format, f.width, f.height, f.base_phys));
                }
            }
        }
        float clip[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!tmp_vbuf_allocs_.empty() && tmp_vbuf_allocs_[0].cpu_ptr) {
            const float* p0 = static_cast<const float*>(tmp_vbuf_allocs_[0].cpu_ptr);
            const float* c = reinterpret_cast<const float*>(&regs_[xenos::REG_VS_CONST_BASE]);
            for (int k = 0; k < 4; ++k) {
                clip[k] = p0[0] * c[0 * 4 + k] + p0[1] * c[1 * 4 + k] + p0[2] * c[2 * 4 + k] + c[3 * 4 + k];
            }
        }
        log::info("[DRAW] #%u vs=%s ps=%s prim=%u idx=%u verts=%u vte=%03X blend=%08X cmask=%X depth=%08X mode=%08X "
                  "surf=%08X cinfo=%08X dinfo=%08X rt=%ux%u win=%08X/%08X woff=%08X vp=(%.4g,%.4g,%.4g,%.4g) clip0=(%.3g,%.3g,%.3g,%.3g)%s%s",
                  dump_lines_, vs ? vs->name.c_str() : "-", psh ? psh->name.c_str() : "-", prim_type, num_indices,
                  unique_verts_count, regs_[xenos::REG_PA_CL_VTE_CNTL] & 0xFFFU, regs_[xenos::REG_RB_BLENDCONTROL0],
                  regs_[xenos::REG_RB_COLOR_MASK] & 0xFU, regs_[xenos::REG_RB_DEPTHCONTROL],
                  regs_[xenos::REG_PA_SU_SC_MODE_CNTL], regs_[xenos::REG_RB_SURFACE_INFO],
                  regs_[xenos::REG_RB_COLOR_INFO], regs_[xenos::REG_RB_DEPTH_INFO], rt_w, rt_h,
                  regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_TL], regs_[xenos::REG_PA_SC_WINDOW_SCISSOR_BR],
                  regs_[xenos::REG_PA_SC_WINDOW_OFFSET],
                  bits_to_float(regs_[xenos::REG_PA_CL_VPORT_XSCALE]), bits_to_float(regs_[xenos::REG_PA_CL_VPORT_XOFFSET]),
                  bits_to_float(regs_[xenos::REG_PA_CL_VPORT_YSCALE]), bits_to_float(regs_[xenos::REG_PA_CL_VPORT_YOFFSET]),
                  clip[0], clip[1], clip[2], clip[3], attrs, texs);
    }

    const auto t_const0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (prof) {
        ps.pm4_vtx_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t_const0 - t_vtx0).count());
    }

    VkCommandBuffer cmd = backend_->current_cmd();

    const bool scale_scene = should_scale_scene_rt(rt_w, rt_h);
    const uint32_t gpu_rt_w = scale_scene ? scale_dim(rt_w) : rt_w;
    const uint32_t gpu_rt_h = scale_scene ? scale_dim(rt_h) : rt_h;

    VkViewport guest_vp{};
    VkRect2D guest_scissor{};
    compute_viewport_and_scissor(rt_w, rt_h, guest_vp, guest_scissor);
    VkViewport vp = guest_vp;
    VkRect2D scissor = guest_scissor;
    if (scale_scene) {
        const float s = internal_scale_;
        vp.x *= s;
        vp.y *= s;
        vp.width = std::max(1.0f, vp.width * s);
        vp.height = std::max(1.0f, vp.height * s);
        const int32_t sx0 = std::clamp(static_cast<int32_t>(std::lround(guest_scissor.offset.x * s)),
                                       0, static_cast<int32_t>(std::max(1U, gpu_rt_w) - 1U));
        const int32_t sy0 = std::clamp(static_cast<int32_t>(std::lround(guest_scissor.offset.y * s)),
                                       0, static_cast<int32_t>(std::max(1U, gpu_rt_h) - 1U));
        const int32_t sx1 = std::clamp(
            static_cast<int32_t>(std::lround((guest_scissor.offset.x + static_cast<int32_t>(guest_scissor.extent.width)) * s)),
            sx0 + 1, static_cast<int32_t>(gpu_rt_w));
        const int32_t sy1 = std::clamp(
            static_cast<int32_t>(std::lround((guest_scissor.offset.y + static_cast<int32_t>(guest_scissor.extent.height)) * s)),
            sy0 + 1, static_cast<int32_t>(gpu_rt_h));
        scissor.offset = {sx0, sy0};
        scissor.extent = {static_cast<uint32_t>(std::max(1, sx1 - sx0)),
                          static_cast<uint32_t>(std::max(1, sy1 - sy0))};
    }

    RingAllocation vs_cb = last_vs_cb_;
    RingAllocation ps_cb = last_ps_cb_;
    RingAllocation sh_cb{};
    if (vs_consts_dirty_ || vs_cb.device_address == 0U) {
        if (!backend_->alloc_upload(256U * 16U, 16U, vs_cb)) {
            return;
        }
        std::memcpy(vs_cb.cpu_ptr, &regs_[xenos::REG_VS_CONST_BASE], 256U * 16U);
        last_vs_cb_ = vs_cb;
        vs_consts_dirty_ = false;
    } else if (prof) {
        ++ps.vs_const_skips;
    }

    if (ps_consts_dirty_ || ps_cb.device_address == 0U) {
        if (!backend_->alloc_upload(224U * 16U, 16U, ps_cb)) {
            return;
        }
        std::memcpy(ps_cb.cpu_ptr, &regs_[xenos::REG_PS_CONST_BASE], 224U * 16U);
        last_ps_cb_ = ps_cb;
        ps_consts_dirty_ = false;
    } else if (prof) {
        ++ps.ps_const_skips;
    }

    if (!backend_->alloc_upload(kSharedConstantsBytes, 16U, sh_cb)) {
        return;
    }

    uint32_t spec_flags = 0U;
    build_shared_constants(cmd, guest_vp, static_cast<uint8_t*>(sh_cb.cpu_ptr), spec_flags);

    // Populate per-draw VertexStreamDescriptors [864..1375] via BDA if shader uses vfetchRaw
    if (keep_sparse && !live_vfetches_.empty()) {
        const auto t_raw0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        auto* sh_bytes = static_cast<uint8_t*>(sh_cb.cpu_ptr);
        uint32_t uploaded_mask = 0U;
        for (const auto& vf : live_vfetches_) {
            const uint32_t slot = vf.const_slot & 0x1FU;
            if ((uploaded_mask & (1U << slot)) != 0U) {
                continue;
            }
            uploaded_mask |= (1U << slot);
            const uint32_t fc_base = xenos::REG_FETCH_CONST_BASE + (vf.const_slot % 96U) * 2U;
            const uint32_t dw0 = regs_[fc_base + 0U];
            const uint32_t dw1 = regs_[fc_base + 1U];
            const uint32_t vb_phys = dw0 & 0x1FFFFFFCU;
            const uint32_t endian = dw1 & 0x3U;
            const uint32_t bytes = std::min(((dw1 >> 2U) & 0xFFFFFFU) * 4U, 1024U * 1024U);
            const uint32_t vb_va = MemoryManager::physical_to_va(vb_phys);
            if (vb_phys != 0U && vb_va != 0U && bytes >= 4U && mem_->is_committed(vb_va, bytes)) {
                std::atomic_thread_fence(std::memory_order_acquire);
                const void* src_vb = mem_->translate(vb_va);
                const uint64_t vb_hash = xenos::fast_sample_hash64(src_vb, bytes);
                const uint64_t rkey =
                    (static_cast<uint64_t>(vb_phys) * 0x9E3779B185EBCA87ULL) ^
                    (static_cast<uint64_t>(bytes) * 0xC2B2AE3D27D4EB4FULL) ^
                    (static_cast<uint64_t>(endian) * 0x165667B19E3779F9ULL);
                RingAllocation ssbo_alloc{};
                auto rit = frame_raw_vb_cache_.find(rkey);
                if (rit != frame_raw_vb_cache_.end() &&
                    rit->second.vb_phys == vb_phys &&
                    rit->second.bytes == bytes &&
                    rit->second.endian == endian &&
                    rit->second.content_hash == vb_hash) {
                    ssbo_alloc = rit->second.alloc;
                    if (vb_audit_) {
                        ++audit_hits_[2];
                        if (xenos::fast_hash64(src_vb, bytes) != rit->second.audit_full_hash) {
                            ++audit_stale_[2];
                        }
                    }
                    if (prof) {
                        ++ps.raw_cache_hits;
                    }
                } else if (backend_->alloc_upload(bytes, 16U, ssbo_alloc)) {
                    xenos::swap_endian_words(ssbo_alloc.cpu_ptr, src_vb, bytes, endian);
                    frame_raw_vb_cache_[rkey] = CachedFrameRawVb{vb_phys, bytes, endian, vb_hash, ssbo_alloc,
                                                                 vb_audit_ ? xenos::fast_hash64(src_vb, bytes) : 0ULL};
                }
                if (ssbo_alloc.device_address != 0U) {
                    const uint64_t bda = ssbo_alloc.device_address;
                    const uint32_t stream_off = 864U + slot * 16U;
                    std::memcpy(sh_bytes + stream_off, &bda, sizeof(bda));
                    std::memcpy(sh_bytes + stream_off + 8U, &bytes, sizeof(bytes));
                }
            }
        }
        if (prof) {
            ps.pm4_vtx_ns += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t_raw0).count());
        }
    }

    const auto t_vkdraw0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (prof) {
        ps.pm4_const_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t_vkdraw0 - t_const0).count());
    }

    uint8_t color_count = 0U;
    if (current_ps_) {
        color_count = ((current_ps_->ps_output_mask & 0x2U) != 0U) ? 2U : 1U;
    }
    const uint32_t color0_tiles = regs_[xenos::REG_RB_COLOR_INFO] & 0xFFFU;
    const uint32_t color1_tiles = regs_[xenos::REG_RB_COLOR1_INFO] & 0xFFFU;
    const uint32_t depth_tiles = regs_[xenos::REG_RB_DEPTH_INFO] & 0xFFFU;

    const float rt_scale = scale_scene ? internal_scale_ : 1.0f;
    EdramAttachment* color0 = (color_count >= 1U) ? backend_->ensure_color_target(color0_tiles, rt_w, rt_h, rt_scale) : nullptr;
    EdramAttachment* color1 = (color_count >= 2U) ? backend_->ensure_color_target(color1_tiles ? color1_tiles : (color0_tiles + 64U), rt_w, rt_h, rt_scale) : nullptr;
    EdramAttachment* depth = backend_->ensure_depth_target(depth_tiles, rt_w, rt_h, rt_scale);

    const PipelineKey pkey = build_pipeline_key(spec_flags, color0 ? color_count : 0U, depth != nullptr);
    VkPipeline pipe = backend_->get_or_create_pipeline(pkey);
    if (pipe == VK_NULL_HANDLE) {
        return;
    }

    backend_->begin_rendering_if_needed(color0, depth, gpu_rt_w, gpu_rt_h, pkey.color_attachment_count, color1);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    auto sanitize_bc = [](uint32_t bits) noexcept -> float {
        const float v = bits_to_float(bits);
        return std::isfinite(v) ? v : 0.0f;
    };
    const float blend_consts[4] = {
        sanitize_bc(regs_[xenos::REG_RB_BLEND_RED]),
        sanitize_bc(regs_[xenos::REG_RB_BLEND_GREEN]),
        sanitize_bc(regs_[xenos::REG_RB_BLEND_BLUE]),
        sanitize_bc(regs_[xenos::REG_RB_BLEND_ALPHA]),
    };
    vkCmdSetBlendConstants(cmd, blend_consts);

    const PushConstantsData pc{
        vs_cb.device_address,
        ps_cb.device_address,
        sh_cb.device_address,
    };
    backend_->bind_descriptor_sets_and_push(cmd, pc);

    if (!tmp_vbuf_allocs_.empty()) {
        const size_t nvbuf = std::min<size_t>(tmp_vbuf_allocs_.size(), 16U);
        std::array<VkBuffer, 16> bufs{};
        std::array<VkDeviceSize, 16> offs{};
        for (size_t i = 0; i < nvbuf; ++i) {
            bufs[i] = tmp_vbuf_allocs_[i].buffer;
            offs[i] = tmp_vbuf_allocs_[i].offset;
        }
        vkCmdBindVertexBuffers(cmd, 0, static_cast<uint32_t>(nvbuf), bufs.data(), offs.data());
    }

    vkCmdBindIndexBuffer(cmd, idx_alloc.buffer, idx_alloc.offset, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd, dense_index_count, 1, 0, 0, 0);
    if (prof) {
        ps.vk_draw_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t_vkdraw0).count());
        ++ps.draws;
    }
    if (trace_budget_ > 0) {
        --trace_budget_;
        const auto* v0 = tmp_vbuf_allocs_.empty() ? nullptr : reinterpret_cast<const float*>(tmp_vbuf_allocs_[0].cpu_ptr);
        const size_t nv = tmp_vbuf_allocs_.empty() ? 0 : (unique_verts_count + rect_synth_count);
        const auto* tf0 = &regs_[xenos::REG_FETCH_CONST_BASE];
        const auto df0 = xenos::decode_texture_fetch(tf0);
        uint32_t tex_va = df0.base_phys ? MemoryManager::physical_to_va(df0.base_phys) : 0U;
        uint32_t tex_sample0 = (tex_va && mem_->is_committed(tex_va, 16)) ? mem_->read_u32_be(tex_va) : 0U;
        uint32_t tex_nonzero = 0U;
        if (tex_va && mem_->is_committed(tex_va, 4096)) {
            const auto* tp = reinterpret_cast<const uint32_t*>(mem_->translate(tex_va));
            for (uint32_t k = 0; k < 1024U; ++k) if (tp[k] != 0U) { tex_nonzero = tp[k]; break; }
        }
        log::info("[TRACE Draw #%llu] vs=%s ps=%s nv=%zu v=(0:(%.2f,%.2f,%.2f) 1:(%.2f,%.2f,%.2f) 2:(%.2f,%.2f,%.2f)) "
                  "vf_cnt=%zu attr0=(addr=%u loc=%u) tf0=(phys=0x%08X fmt=%u %ux%u swz=0x%X)",
                  static_cast<unsigned long long>(stats_.draws + 1U),
                  current_vs_->id.c_str(),
                  current_ps_ ? current_ps_->id.c_str() : "null",
                  nv,
                  (v0 && nv > 0) ? v0[0] : 0.0f, (v0 && nv > 0) ? v0[1] : 0.0f, (v0 && nv > 0) ? v0[2] : 0.0f,
                  (v0 && nv > 1) ? v0[4] : 0.0f, (v0 && nv > 1) ? v0[5] : 0.0f, (v0 && nv > 1) ? v0[6] : 0.0f,
                  (v0 && nv > 2) ? v0[8] : 0.0f, (v0 && nv > 2) ? v0[9] : 0.0f, (v0 && nv > 2) ? v0[10] : 0.0f,
                  live_vfetches_.size(),
                  current_vs_->vertex_attrs.empty() ? 999U : current_vs_->vertex_attrs[0].address,
                  current_vs_->vertex_attrs.empty() ? 999U : current_vs_->vertex_attrs[0].vk_location,
                  df0.base_phys, df0.format, df0.width, df0.height, df0.swizzle);
        if (stats_.draws < 2U) {
            for (size_t vi = 0; vi < live_vfetches_.size(); ++vi) {
                const auto& vf = live_vfetches_[vi];
                const uint32_t fcb = xenos::REG_FETCH_CONST_BASE + (vf.const_slot % 96U) * 2U;
                log::info("  vf[%zu]: addr=%u slot=%u fmt=%u stride=%u off=%d swz=0x%03X fc=(0x%08X,0x%08X)",
                          vi, vf.address, vf.const_slot, vf.format, vf.stride_dwords, vf.offset_dwords, vf.dst_swizzle,
                          regs_[fcb], regs_[fcb + 1U]);
            }
            for (uint32_t s = 0; s < 96U; ++s) {
                const uint32_t d0 = regs_[xenos::REG_FETCH_CONST_BASE + s * 2U];
                const uint32_t d1 = regs_[xenos::REG_FETCH_CONST_BASE + s * 2U + 1U];
                if ((d0 & 3U) == 3U && d0 != 0U) {
                    const uint32_t va = MemoryManager::physical_to_va(d0 & 0x1FFFFFFCU);
                    uint32_t w0 = (va && mem_->is_committed(va, 16)) ? mem_->read_u32_be(va) : 0U;
                    uint32_t w1 = (va && mem_->is_committed(va, 16)) ? mem_->read_u32_be(va + 4U) : 0U;
                    log::info("  active_vf[%u]: d0=0x%08X d1=0x%08X raw=(0x%08X,0x%08X) float=(%.2f,%.2f)",
                              s, d0, d1, w0, w1, bits_to_float(w0), bits_to_float(w1));
                }
            }
        }
        (void)tex_sample0;
        (void)tex_nonzero;
    }
    ++stats_.draws;
}

void Pm4Processor::handle_swap(uint32_t front_phys) {
    if (!initialized_) {
        return;
    }
    tick_idle();
    ++stats_.swaps;

    uint32_t effective_front = (front_phys != 0U) ? front_phys : last_resolved_phys_;
    // WAKFU_PRESENT_PHYS=<hex>: diagnostic override presenting/capturing a specific resolved RT (e.g. an offscreen layer).
    static const uint32_t present_override = [] {
        const char* e = std::getenv("WAKFU_PRESENT_PHYS");
        return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0U;
    }();
    if (present_override != 0U) {
        effective_front = present_override;
    }
    const bool external_capture = (window_ && window_->consume_capture_request());
    const bool want_capture_now =
        !capture_done_ &&
        !cfg_.capture_path.empty() &&
        ((cfg_.capture_frame > 0 && stats_.swaps >= cfg_.capture_frame) || external_capture);

    bool cap_non_black = false;
    FrameImageStats frame_stats{};

    // Present frame cleanly
    const bool presented = backend_->present_and_capture(
        effective_front,
        want_capture_now,
        cfg_.capture_path,
        &cap_non_black,
        &frame_stats);

    if (want_capture_now && presented) {
        if (!cfg_.wait_non_empty || cap_non_black) {
            capture_done_ = true;
            capture_non_black_ = cap_non_black;
            last_capture_stats_ = frame_stats;
        }
    }
    clear_frame_caches();

    if (PerfStats::enabled()) {
        auto& ps = PerfStats::instance();
        const auto now = std::chrono::steady_clock::now();
        if (ps.has_swap_tp) {
            ps.window_wall_ns += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(now - ps.last_swap_tp).count());
            ++ps.window_frames;
        }
        ps.last_swap_tp = now;
        ps.has_swap_tp = true;
        if (ps.window_frames >= 30U) {
            const double f = static_cast<double>(ps.window_frames);
            const double wall_ms = (ps.window_wall_ns / 1e6) / f;
            const double fps = wall_ms > 0.001 ? (1000.0 / wall_ms) : 0.0;
            const double cpu_wait_ms = (ps.cpu_swap_wait_ns.load(std::memory_order_relaxed) / 1e6) / f;
            log::info("[PERF s=%llu..%llu] wall=%.2f ms/f (%.1f fps) cpu_wait=%.2f | pm4=%.2f (idx=%.2f vtx=%.2f const=%.2f vk_draw=%.2f) | tex=%.2f (hash=%.2f up=%.2f calls=%.0f/f %.0f KB/f) | vk=(beg=%.2f res=%.2f pres=%.2f) | draws=%.0f/f hits=(texE=%llu idx=%llu vtx=%llu raw=%llu vsC=%llu psC=%llu)",
                      static_cast<unsigned long long>(stats_.swaps - ps.window_frames + 1U),
                      static_cast<unsigned long long>(stats_.swaps),
                      wall_ms, fps, cpu_wait_ms,
                      (ps.pm4_ring_ns / 1e6) / f,
                      (ps.pm4_idx_ns / 1e6) / f,
                      (ps.pm4_vtx_ns / 1e6) / f,
                      (ps.pm4_const_ns / 1e6) / f,
                      (ps.vk_draw_ns / 1e6) / f,
                      (ps.tex_resolve_ns / 1e6) / f,
                      (ps.tex_hash_ns / 1e6) / f,
                      (ps.tex_upload_ns / 1e6) / f,
                      ps.tex_calls / f,
                      (ps.tex_hashed_bytes / 1024.0) / f,
                      (ps.vk_begin_ns / 1e6) / f,
                      (ps.vk_resolve_ns / 1e6) / f,
                      (ps.vk_present_ns / 1e6) / f,
                      ps.draws / f,
                      static_cast<unsigned long long>(ps.tex_epoch_skips / ps.window_frames),
                      static_cast<unsigned long long>(ps.idx_cache_hits / ps.window_frames),
                      static_cast<unsigned long long>(ps.vtx_cache_hits / ps.window_frames),
                      static_cast<unsigned long long>(ps.raw_cache_hits / ps.window_frames),
                      static_cast<unsigned long long>(ps.vs_const_skips / ps.window_frames),
                      static_cast<unsigned long long>(ps.ps_const_skips / ps.window_frames));
            ps.reset_window();
        }
    }

    bool should_stop = false;
    if (window_ && window_->is_closed()) {
        should_stop = true;
    }
    if (capture_done_) {
        should_stop = true;
    }
    if (cfg_.max_frames > 0 && stats_.swaps >= cfg_.max_frames) {
        should_stop = true;
    }

    if (on_swap_done_) {
        on_swap_done_(stats_.swaps, should_stop);
    }
}

}  // namespace wakfu
