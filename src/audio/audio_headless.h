#pragma once

#include "audio/wasapi_output.h"
#include "audio/xma_decoder.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace wakfu {

class FunctionTable;
class GuestMemory;
class MemoryManager;

class AudioHeadless {
public:
    static constexpr size_t kRenderFrameSamples = 256U;
    static constexpr size_t kRenderChannels = 6U;

    AudioHeadless(GuestMemory& mem, MemoryManager* mm = nullptr, FunctionTable* fn_table = nullptr);
    ~AudioHeadless();

    bool initialize();
    void shutdown();
    void register_hooks();

    // Enable native Windows WASAPI playback on the active default output endpoint.
    // Disabled by default (e.g. in --headless / unit tests).
    void set_wasapi_enabled(bool enable);
    bool wasapi_enabled() const noexcept { return wasapi_enabled_.load(std::memory_order_acquire); }

    void set_master_volume(float vol_0_to_1) noexcept;
    float master_volume() const noexcept { return master_volume_.load(std::memory_order_acquire); }
    void set_background_muted(bool muted) noexcept {
        background_muted_.store(muted, std::memory_order_release);
    }
    bool background_muted() const noexcept { return background_muted_.load(std::memory_order_acquire); }
    void set_skip_muted(bool muted) noexcept { skip_muted_.store(muted, std::memory_order_release); }
    float effective_gain() const noexcept {
        return (background_muted_.load(std::memory_order_acquire) ||
                skip_muted_.load(std::memory_order_acquire))
                   ? 0.0f
                   : master_volume_.load(std::memory_order_acquire);
    }

    uint32_t register_client(uint32_t callback_va, uint32_t context_va);
    void unregister_client(uint32_t client_handle);

    // Downmix 6-channel planar Big-Endian float32 XAudio frame (6 * 256 samples)
    // into 256 interleaved Little-Endian stereo float32 frames [-1, 1].
    static void downmix_planar_6ch_be_to_stereo(const uint8_t* frame_bytes,
                                                float* out_stereo_lr,
                                                size_t samples = kRenderFrameSamples) noexcept;

    // Begin/end a single 256-sample mixing quantum across all registered clients.
    void begin_quantum_mix();
    void end_quantum_mix();

    void submit_render_frame(uint32_t frame_va, uint32_t client_handle = 0);

    GuestMemory& memory() noexcept { return mem_; }
    MemoryManager* memory_manager() noexcept { return mm_; }
    StereoRingBuffer& ring_buffer() noexcept { return ring_buffer_; }
    WasapiOutput& wasapi() noexcept { return wasapi_; }
    XmaDecoder& xma_decoder() noexcept { return xma_decoder_; }

    uint32_t next_context_id() noexcept {
        return next_ctx_id_.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t submitted_frames() const noexcept { return submitted_frames_.load(std::memory_order_relaxed); }
    uint64_t non_silent_frames() const noexcept { return non_silent_frames_.load(std::memory_order_relaxed); }

private:
    struct RenderClient {
        uint32_t handle = 0;
        uint32_t callback_va = 0;
        uint32_t context_va = 0;
    };

    void ensure_worker_started();
    void worker_loop();
    void flush_diag_wavs();

    GuestMemory& mem_;
    MemoryManager* mm_ = nullptr;
    FunctionTable* fn_table_ = nullptr;

    std::atomic<uint32_t> next_ctx_id_{1};
    std::atomic<bool> running_{false};
    std::atomic<bool> wasapi_enabled_{false};
    std::atomic<float> master_volume_{1.0f};
    std::atomic<bool> background_muted_{false};
    std::atomic<bool> skip_muted_{false};

    std::mutex clients_mutex_;
    std::vector<RenderClient> clients_;

    StereoRingBuffer ring_buffer_;
    WasapiOutput wasapi_;
    XmaDecoder xma_decoder_;

    bool in_quantum_mix_ = false;
    uint32_t quantum_submissions_ = 0;
    std::array<float, kRenderFrameSamples * 2U> quantum_mix_lr_{};

    std::string diag_dir_;
    std::mutex diag_mu_;
    std::unordered_map<uint32_t, std::vector<float>> diag_clients_raw_;
    std::vector<float> diag_mixed_lr_;

    std::atomic<uint64_t> submitted_frames_{0};
    std::atomic<uint64_t> non_silent_frames_{0};

    uint32_t worker_stack_top_ = 0;
    uint32_t worker_kpcr_va_ = 0;
    uint32_t worker_kthread_va_ = 0;
    std::thread worker_thread_;
};

}  // namespace wakfu
