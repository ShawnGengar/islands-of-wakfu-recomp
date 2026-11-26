#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace wakfu {

class GuestMemory;
class MemoryManager;

// Hardware XMA2 context manager backing xboxkrnl!XMACreateContext (ord 548),
// xboxkrnl!XMAReleaseContext (ord 550), and the MMIO XMA_CONTEXT_DATA array.
// Dynamically loads FFmpeg's libavcodec (xma2 decoder) when present on the host,
// and gracefully advances contexts with silence if no codec DLL is available.
class XmaDecoder {
public:
    static constexpr uint32_t kNumContexts = 320U;
    static constexpr uint32_t kContextSizeBytes = 64U;
    static constexpr uint32_t kMmioTablePtrAddr = 0x7FEA1800U;

    XmaDecoder() = default;
    ~XmaDecoder();

    XmaDecoder(const XmaDecoder&) = delete;
    XmaDecoder& operator=(const XmaDecoder&) = delete;

    bool initialize(GuestMemory& mem, MemoryManager& mm);
    void shutdown();

    bool create_context(uint32_t& out_ctx_va);
    void release_context(uint32_t ctx_va);

    // Step all active XMA contexts, decoding XMA2 input packets into each
    // context's output PCM ring buffer (Big-Endian int16 samples in guest RAM).
    void step_all_contexts();

    bool has_ffmpeg_decoder() const noexcept { return ffmpeg_ready_; }
    uint32_t table_va() const noexcept { return table_va_; }
    uint32_t table_phys() const noexcept { return table_phys_; }
    uint64_t packets_decoded() const noexcept { return packets_decoded_.load(std::memory_order_relaxed); }
    uint64_t frames_written() const noexcept { return frames_written_.load(std::memory_order_relaxed); }

private:
    struct FfmpegApi;
    struct ContextSlot {
        bool allocated = false;
        void* codec_ctx = nullptr;
        void* pkt = nullptr;
        void* frame = nullptr;
        uint32_t open_rate = 0;
        uint32_t open_channels = 0;
        uint64_t work_buf_seq = 0;
        uint32_t cur_buf = 0;
        bool stream_active = false;
        std::deque<int16_t> pcm_fifo;  // interleaved host int16 samples
    };

    bool load_ffmpeg_if_needed();
    bool ensure_slot_codec(ContextSlot& slot, uint32_t sample_rate, uint32_t channels);
    void close_slot_codec(ContextSlot& slot);
    bool decode_one_packet(ContextSlot& slot, const uint8_t* pkt_data, uint32_t pkt_len, uint32_t channels);
    void step_slot(uint32_t idx);

    GuestMemory* mem_ = nullptr;
    MemoryManager* mm_ = nullptr;
    uint32_t table_va_ = 0;
    uint32_t table_phys_ = 0;

    std::mutex mutex_;
    std::vector<ContextSlot> slots_;
    FfmpegApi* ff_ = nullptr;
    bool ffmpeg_probed_ = false;
    bool ffmpeg_ready_ = false;
    bool initialized_ = false;

    std::atomic<uint64_t> packets_decoded_{0};
    std::atomic<uint64_t> frames_written_{0};
};

}  // namespace wakfu
