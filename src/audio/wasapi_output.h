#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wakfu {

namespace audio_diag {
// Returns diagnostic dump directory from WAKFU_AUDIO_DUMP_DIR if set and non-empty.
std::string dump_dir();
// Writes interleaved stereo float32 samples [-1, 1] as a standard 16-bit PCM RIFF WAV.
bool write_pcm16_wav(const std::string& path,
                     uint32_t sample_rate,
                     const std::vector<float>& interleaved_lr);
}  // namespace audio_diag

// Thread-safe 48 kHz interleaved stereo float32 ring buffer shared between
// guest XAudioSubmitRenderDriverFrame (producer) and WASAPI worker (consumer).
class StereoRingBuffer {
public:
    static constexpr size_t kSampleRate = 48000U;
    static constexpr size_t kFrameSamples = 256U;
    static constexpr size_t kCapacityFrames = 8192U;
    static constexpr size_t kHighWaterFrames = 4096U;
    static constexpr size_t kTrimTargetFrames = 2048U;

    StereoRingBuffer();

    void push(const float* interleaved_lr, size_t frames);
    size_t pop(float* out_lr, size_t max_frames);
    size_t available() const;
    void clear();

private:
    mutable std::mutex mu_;
    std::vector<float> buf_;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    float last_l_ = 0.0f;
    float last_r_ = 0.0f;
};

// Event-driven Windows WASAPI shared-mode output opened on Windows' active
// default render endpoint (eRender / eConsole), automatically following
// runtime default-device switches via IMMNotificationClient.
class WasapiOutput {
public:
    WasapiOutput() = default;
    ~WasapiOutput();

    WasapiOutput(const WasapiOutput&) = delete;
    WasapiOutput& operator=(const WasapiOutput&) = delete;

    void start(StereoRingBuffer* ring);
    void stop();
    void request_reopen();

    bool is_started() const noexcept { return started_.load(std::memory_order_acquire); }
    bool is_device_open() const noexcept;
    std::string active_device_id() const;
    std::string active_device_name() const;
    uint32_t active_sample_rate() const noexcept;
    uint32_t active_channels() const noexcept;
    uint64_t underrun_count() const noexcept;

private:
    struct WorkerState;
    class DeviceNotificationClient;

    static void run_worker(std::shared_ptr<WorkerState> st);

    mutable std::mutex ctl_mu_;
    std::atomic<bool> started_{false};
    std::atomic<uint64_t> last_underruns_{0};
    std::shared_ptr<WorkerState> state_;
    std::thread worker_;
};

}  // namespace wakfu
