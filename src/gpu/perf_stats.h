#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace wakfu {

struct PerfStats {
    static inline bool enabled() noexcept {
        static const bool val = []() {
            const char* env = std::getenv("WAKFU_PROFILE_PERF");
            return env != nullptr && env[0] != '\0' && env[0] != '0';
        }();
        return val;
    }

    static inline PerfStats& instance() noexcept {
        static PerfStats inst;
        return inst;
    }

    void reset_window() noexcept {
        window_frames = 0;
        window_wall_ns = 0;
        pm4_ring_ns = 0;
        pm4_idx_ns = 0;
        pm4_vtx_ns = 0;
        pm4_const_ns = 0;
        vk_draw_ns = 0;
        vk_begin_ns = 0;
        vk_resolve_ns = 0;
        vk_present_ns = 0;
        tex_resolve_ns = 0;
        tex_hash_ns = 0;
        tex_upload_ns = 0;
        draws = 0;
        resolves = 0;
        clears = 0;
        tex_calls = 0;
        tex_epoch_skips = 0;
        tex_hash_hits = 0;
        tex_uploads = 0;
        tex_hashed_bytes = 0;
        indices_processed = 0;
        verts_unpacked = 0;
        idx_cache_hits = 0;
        vtx_cache_hits = 0;
        raw_cache_hits = 0;
        vs_const_skips = 0;
        ps_const_skips = 0;
        cpu_swap_wait_ns.store(0, std::memory_order_relaxed);
    }

    uint64_t window_frames = 0;
    uint64_t window_wall_ns = 0;
    uint64_t pm4_ring_ns = 0;
    uint64_t pm4_idx_ns = 0;
    uint64_t pm4_vtx_ns = 0;
    uint64_t pm4_const_ns = 0;
    uint64_t vk_draw_ns = 0;
    uint64_t vk_begin_ns = 0;
    uint64_t vk_resolve_ns = 0;
    uint64_t vk_present_ns = 0;
    uint64_t tex_resolve_ns = 0;
    uint64_t tex_hash_ns = 0;
    uint64_t tex_upload_ns = 0;

    uint64_t draws = 0;
    uint64_t resolves = 0;
    uint64_t clears = 0;
    uint64_t tex_calls = 0;
    uint64_t tex_epoch_skips = 0;
    uint64_t tex_hash_hits = 0;
    uint64_t tex_uploads = 0;
    uint64_t tex_hashed_bytes = 0;
    uint64_t indices_processed = 0;
    uint64_t verts_unpacked = 0;
    uint64_t idx_cache_hits = 0;
    uint64_t vtx_cache_hits = 0;
    uint64_t raw_cache_hits = 0;
    uint64_t vs_const_skips = 0;
    uint64_t ps_const_skips = 0;

    std::atomic<uint64_t> cpu_swap_wait_ns{0};
    std::chrono::steady_clock::time_point last_swap_tp{};
    bool has_swap_tp = false;
};

struct ScopedPerfNs {
    using clock = std::chrono::steady_clock;
    uint64_t& target;
    bool active = false;
    clock::time_point t0{};

    explicit ScopedPerfNs(uint64_t& dst) noexcept
        : target(dst), active(PerfStats::enabled()) {
        if (active) {
            t0 = clock::now();
        }
    }
    ~ScopedPerfNs() {
        if (active) {
            target += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - t0).count());
        }
    }
};

}  // namespace wakfu
