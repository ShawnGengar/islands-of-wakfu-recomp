#pragma once

#include "gpu/frame_capture.h"
#include "gpu/shader_cache.h"
#include "gpu/vulkan_backend.h"
#include "gpu/xenos_regs.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <unordered_map>
#include <vector>

namespace wakfu {

class GuestMemory;
class MemoryManager;
class Win32Window;

struct Pm4ProcessorConfig {
    uint64_t max_frames = 0;       // 0 = unlimited until window close
    uint64_t capture_frame = 0;    // 0 = disabled
    std::filesystem::path capture_path;
    bool wait_non_empty = false;
    float internal_scale = 1.0f;   // 1.0f (720p), 1.5f (1080p), 2.0f (1440p), 3.0f (4K)
};

struct Pm4Stats {
    uint64_t draws = 0;
    uint64_t clears = 0;
    uint64_t resolves = 0;
    uint64_t swaps = 0;
    uint64_t vs_resolved = 0;
    uint64_t vs_missed = 0;
    uint64_t ps_resolved = 0;
    uint64_t ps_missed = 0;
};

class Pm4Processor {
public:
    static constexpr size_t kRegFileSize = 0x5000;
    static constexpr uint32_t kSharedConstantsBytes = 1376U;

    Pm4Processor() = default;
    ~Pm4Processor() = default;

    Pm4Processor(const Pm4Processor&) = delete;
    Pm4Processor& operator=(const Pm4Processor&) = delete;

    bool initialize(GuestMemory& mem,
                    MemoryManager& mm,
                    ShaderCache& shaders,
                    VulkanBackend& backend,
                    Win32Window* window,
                    const Pm4ProcessorConfig& cfg,
                    std::function<void(uint64_t completed_swaps, bool should_stop)> on_swap_done,
                    std::function<void(uint32_t)> on_cp_irq = {});
    void shutdown();

    void tick_idle();

    void process_ring_packet(uint32_t hdr,
                             const uint32_t* payload,
                             uint32_t payload_dwords,
                             bool& out_trigger_irq);
    void process_ib(uint32_t va, uint32_t dwords, int depth, bool& out_trigger_irq);
    void handle_swap(uint32_t front_phys);

    Pm4Stats stats() const noexcept { return stats_; }
    bool capture_succeeded() const noexcept { return capture_done_; }
    // Re-targets the frame capture to an absolute swap index (diagnostics / scripted capture).
    void retarget_capture_frame(uint64_t swap_idx) noexcept { cfg_.capture_frame = swap_idx; }
    bool capture_non_black() const noexcept { return capture_non_black_; }
    FrameImageStats last_capture_stats() const noexcept { return last_capture_stats_; }

private:
    enum class BuiltinVsKind : uint8_t {
        None = 0,
        DummyInit,
        ResolveCopy,
        FastClear,
    };

    struct DecodedVfetch {
        uint32_t address = 0;
        uint32_t const_slot = 0;
        uint32_t format = 0;
        uint32_t format_comp_all = 0;
        uint32_t num_format_all = 0;
        uint32_t signed_rf_mode = 0;
        int32_t exp_adjust = 0;
        uint32_t stride_dwords = 0;
        int32_t offset_dwords = 0;
        uint32_t dst_swizzle = 0;
        bool is_mini_fetch = false;
    };

    void clear_frame_caches() noexcept;
    void write_register(uint32_t reg, uint32_t val);
    bool predicate_passes() const noexcept {
        return ((bin_mask_lo_ & bin_select_lo_) | (bin_mask_hi_ & bin_select_hi_)) != 0U;
    }
    void load_shader_bytes(uint32_t shader_type, const uint8_t* ucode_be, size_t size_bytes);
    void extract_live_vfetches();

    void handle_draw(uint32_t draw_initiator,
                     uint32_t num_indices_hint,
                     uint32_t index_base_phys,
                     const uint32_t* imm_indices,
                     uint32_t imm_dwords);
    void execute_clear_or_resolve(uint32_t prim_type,
                                  uint32_t num_indices,
                                  uint32_t src_sel,
                                  uint32_t index_base_phys);
    void execute_draw(uint32_t prim_type,
                      uint32_t num_indices,
                      uint32_t src_sel,
                      bool index_32,
                      uint32_t index_base_phys,
                      const uint32_t* imm_indices,
                      uint32_t imm_dwords);
    void execute_builtin_fast_clear(uint32_t num_indices);

    void window_offset(int32_t& out_x, int32_t& out_y) const noexcept;
    void derive_render_target_dims(uint32_t& out_w, uint32_t& out_h) const noexcept;
    void compute_viewport_and_scissor(uint32_t rt_w,
                                      uint32_t rt_h,
                                      VkViewport& out_vp,
                                      VkRect2D& out_scissor) const noexcept;
    void build_shared_constants(VkCommandBuffer cmd,
                                const VkViewport& vp,
                                uint8_t* dst_shared,
                                uint32_t& out_spec_flags) const;
    bool unpack_vertex_attributes(uint32_t num_draw_verts,
                                  const uint32_t* draw_to_guest_idx,
                                  uint64_t ib_unique_id,
                                  uint32_t max_guest_idx,
                                  uint32_t rt_w,
                                  uint32_t rt_h,
                                  std::vector<RingAllocation>& out_vbuf_allocs,
                                  uint32_t out_rect_verts);
    void decode_vfetch_element(const uint8_t* elem_ptr,
                               const DecodedVfetch& vf,
                               uint32_t endianness,
                               bool apply_dst_swizzle,
                               float out_xyzw[4]) const noexcept;
    bool is_mesh_basic_cutout_pass() const noexcept;
    bool is_depth_color_write_pass() const noexcept;
    bool should_scale_scene_rt(uint32_t guest_rt_w, uint32_t guest_rt_h) const noexcept;
    uint32_t scale_coord(uint32_t v) const noexcept;
    uint32_t scale_dim(uint32_t v) const noexcept;
    PipelineKey build_pipeline_key(uint32_t spec_flags, uint8_t color_count, bool has_depth) const noexcept;

    GuestMemory* mem_ = nullptr;
    MemoryManager* mm_ = nullptr;
    ShaderCache* shaders_ = nullptr;
    VulkanBackend* backend_ = nullptr;
    Win32Window* window_ = nullptr;
    Pm4ProcessorConfig cfg_{};
    float internal_scale_ = 1.0f;
    std::function<void(uint64_t, bool)> on_swap_done_;
    std::function<void(uint32_t)> on_cp_irq_;

    std::vector<uint32_t> regs_;
    uint32_t bin_mask_lo_ = 0xFFFFFFFFU;
    uint32_t bin_mask_hi_ = 0xFFFFFFFFU;
    uint32_t bin_select_lo_ = 0xFFFFFFFFU;
    uint32_t bin_select_hi_ = 0xFFFFFFFFU;
    uint32_t last_resolved_phys_ = 0;
    uint64_t zpass_counter_ = 0;

    std::vector<uint8_t> live_vs_ucode_be_;
    std::vector<DecodedVfetch> live_vfetches_;
    const ShaderEntry* current_vs_ = nullptr;
    const ShaderEntry* current_ps_ = nullptr;
    BuiltinVsKind builtin_vs_ = BuiltinVsKind::None;
    bool builtin_clear_ps_ = false;

    std::vector<uint32_t> tmp_payload_;
    std::vector<uint8_t> tmp_imm_shader_;
    std::vector<uint32_t> tmp_raw_indices_;
    std::vector<uint32_t> tmp_dense_per_raw_;
    std::vector<uint32_t> tmp_dense_indices_;
    std::vector<uint32_t> tmp_unique_verts_;
    std::vector<RingAllocation> tmp_vbuf_allocs_;
    std::vector<uint8_t> tmp_stream_scratch_;

    // Persistent O(1) stamp table for dense guest->draw vertex remapping
    std::vector<uint32_t> remap_val_;
    std::vector<uint32_t> remap_stamp_;
    uint32_t remap_cur_stamp_ = 1U;

    // Constant buffer dirty tracking within a frame
    bool vs_consts_dirty_ = true;
    bool ps_consts_dirty_ = true;
    RingAllocation last_vs_cb_{};
    RingAllocation last_ps_cb_{};

    // Per-frame caches cleared at frame boundaries (handle_swap)
    struct CachedFrameIb {
        uint32_t ib_phys = 0;
        uint32_t num_indices = 0;
        uint32_t prim_type = 0;
        int32_t base_vtx_off = 0;
        bool index_32 = false;
        bool keep_sparse = false;
        bool need_unique_list = false;
        uint64_t raw_ib_hash = 0;
        uint64_t audit_full_hash = 0;
        RingAllocation idx_alloc{};
        uint32_t dense_index_count = 0;
        uint64_t unique_id = 0;
        uint32_t max_guest_idx = 0;
        std::vector<uint32_t> unique_verts;
    };
    struct CachedFrameRawVb {
        uint32_t vb_phys = 0;
        uint32_t bytes = 0;
        uint32_t endian = 0;
        uint64_t content_hash = 0;
        RingAllocation alloc{};
        uint64_t audit_full_hash = 0;
    };
    struct CachedFrameAttrVb {
        uint64_t key_hi = 0;
        uint64_t key_lo = 0;
        uint32_t vb_phys = 0;
        uint32_t stride_bytes = 0;
        uint64_t vb_hash = 0;
        RingAllocation alloc{};
        uint64_t audit_full_hash = 0;
    };
    std::unordered_map<uint64_t, CachedFrameIb> frame_ib_cache_;
    std::unordered_map<uint64_t, CachedFrameRawVb> frame_raw_vb_cache_;
    std::unordered_map<uint64_t, CachedFrameAttrVb> frame_attr_vb_cache_;
    uint64_t next_ib_unique_id_ = 1ULL;
    // WAKFU_VB_AUDIT=1: on every per-frame VB/IB cache hit, re-hash the full span and count stale hits
    // (content changed but sampled hash matched). Diagnostic only; off by default.
    bool vb_audit_ = false;
    uint64_t audit_hits_[3]{};   // ib, attr, raw
    uint64_t audit_stale_[3]{};
    uint32_t audit_logs_ = 0;
    // WAKFU_DRAW_DUMP=1: log every draw of the capture frame (shader names, vertex formats, first vertex, textures).
    bool draw_dump_env_ = false;
    uint32_t dump_lines_ = 0;
    bool dumping_draws() const noexcept {
        return draw_dump_env_ && cfg_.capture_frame != 0U && stats_.swaps + 1U == cfg_.capture_frame;
    }

    Pm4Stats stats_{};
    bool capture_done_ = false;
    bool capture_non_black_ = false;
    FrameImageStats last_capture_stats_{};
    uint32_t miss_log_count_ = 0;
    uint32_t vf_warn_count_ = 0;
    uint32_t draw_warn_count_ = 0;
    uint32_t trace_budget_ = 0;
    bool initialized_ = false;
};

}  // namespace wakfu
