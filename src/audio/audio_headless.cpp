#include "audio/audio_headless.h"

#include "kernel/import_stubs.h"
#include "kernel/memory_manager.h"
#include "kernel/threading.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <windows.h>
#include <timeapi.h>

namespace wakfu {

namespace {

AudioHeadless& audio_inst() {
    return Runtime::instance()->audio();
}

inline float load_be_f32(const uint8_t* p) noexcept {
    uint32_t raw = 0;
    std::memcpy(&raw, p, sizeof(raw));
    raw = __builtin_bswap32(raw);
    float f = 0.0f;
    std::memcpy(&f, &raw, sizeof(f));
    return std::isfinite(f) ? f : 0.0f;
}

void downmix_planar_6ch_impl(const uint8_t* frame_bytes,
                             float* out_stereo_lr,
                             size_t samples,
                             bool clamp_out) noexcept {
    if (!frame_bytes || !out_stereo_lr) {
        return;
    }
    constexpr float kCenterSurroundWeight = 0.70710678f;
    const size_t plane_stride = samples * sizeof(float);
    const uint8_t* fl = frame_bytes + 0U * plane_stride;
    const uint8_t* fr = frame_bytes + 1U * plane_stride;
    const uint8_t* fc = frame_bytes + 2U * plane_stride;
    const uint8_t* bl = frame_bytes + 4U * plane_stride;
    const uint8_t* br = frame_bytes + 5U * plane_stride;

    for (size_t i = 0; i < samples; ++i) {
        const size_t off = i * sizeof(float);
        const float c = load_be_f32(fc + off);
        const float l = load_be_f32(fl + off) + kCenterSurroundWeight * (c + load_be_f32(bl + off));
        const float r = load_be_f32(fr + off) + kCenterSurroundWeight * (c + load_be_f32(br + off));
        out_stereo_lr[i * 2U + 0U] = clamp_out ? std::clamp(l, -1.0f, 1.0f) : l;
        out_stereo_lr[i * 2U + 1U] = clamp_out ? std::clamp(r, -1.0f, 1.0f) : r;
    }
}

// xboxkrnl!XAudioGetSpeakerConfig (ord 511)
void hook_XAudioGetSpeakerConfig(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = audio_inst().memory();
    if (ctx.r3.u32 != 0) {
        mem.write_u32_be(ctx.r3.u32, 0x00010002U);  // Stereo digital
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!XAudioRegisterRenderDriverClient (ord 499)
// r3 = { uint32_t pfnCallback; uint32_t pContext; }, r4 = phClient*
void hook_XAudioRegisterRenderDriverClient(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& aud = audio_inst();
    auto& mem = aud.memory();
    const uint32_t desc_va = ctx.r3.u32;
    const uint32_t out_handle_va = ctx.r4.u32;

    uint32_t cb_va = 0;
    uint32_t user_ctx = 0;
    if (desc_va != 0 && mem.is_committed(desc_va, 8)) {
        cb_va = mem.read_u32_be(desc_va + 0x00);
        user_ctx = mem.read_u32_be(desc_va + 0x04);
    }

    const uint32_t handle = aud.register_client(cb_va, user_ctx);
    if (out_handle_va != 0 && mem.is_committed(out_handle_va, 4)) {
        mem.write_u32_be(out_handle_va, handle);
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!XAudioUnregisterRenderDriverClient (ord 500)
void hook_XAudioUnregisterRenderDriverClient(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    audio_inst().unregister_client(ctx.r3.u32);
    ctx.r3.u64 = 0;
}

// xboxkrnl!XAudioSubmitRenderDriverFrame (ord 501)
void hook_XAudioSubmitRenderDriverFrame(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    audio_inst().submit_render_frame(ctx.r4.u32, ctx.r3.u32);
    ctx.r3.u64 = 0;
}

// xboxkrnl!XAudioGetVoiceCategoryVolume (ord 504)
void hook_XAudioGetVoiceCategoryVolume(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = audio_inst().memory();
    if (ctx.r4.u32 != 0) {
        mem.write_u32_be(ctx.r4.u32, 0x3F800000U);  // 1.0f
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!XMACreateContext (ord 548)
void hook_XMACreateContext(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& aud = audio_inst();
    auto& mem = aud.memory();
    const uint32_t out_ctx_va = ctx.r3.u32;
    uint32_t ctx_va = 0U;
    bool ok = aud.xma_decoder().create_context(ctx_va);
    if (!ok && aud.memory_manager()) {
        ctx_va = aud.memory_manager()->alloc_virtual_bytes(4096U);
        ok = (ctx_va != 0U);
    }
    if (out_ctx_va != 0 && ok) {
        mem.write_u32_be(out_ctx_va, ctx_va);
        ctx.r3.u64 = 0;
    } else {
        ctx.r3.u64 = 0xC0000017ULL;
    }
}

// xboxkrnl!XMAReleaseContext (ord 550)
void hook_XMAReleaseContext(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    audio_inst().xma_decoder().release_context(ctx.r3.u32);
    ctx.r3.u64 = 0;
}

}  // namespace

AudioHeadless::AudioHeadless(GuestMemory& mem, MemoryManager* mm, FunctionTable* fn_table)
    : mem_(mem), mm_(mm), fn_table_(fn_table) {}

AudioHeadless::~AudioHeadless() {
    shutdown();
}

void AudioHeadless::downmix_planar_6ch_be_to_stereo(const uint8_t* frame_bytes,
                                                    float* out_stereo_lr,
                                                    size_t samples) noexcept {
    downmix_planar_6ch_impl(frame_bytes, out_stereo_lr, samples, true);
}

void AudioHeadless::begin_quantum_mix() {
    in_quantum_mix_ = true;
    quantum_submissions_ = 0;
    quantum_mix_lr_.fill(0.0f);
}

void AudioHeadless::end_quantum_mix() {
    in_quantum_mix_ = false;
    if (quantum_submissions_ == 0U) {
        return;
    }
    const float gain = effective_gain();
    bool non_silent = false;
    for (float& s : quantum_mix_lr_) {
        s = std::clamp(s, -1.0f, 1.0f) * gain;
        if (std::fabs(s) > 1e-6f) {
            non_silent = true;
        }
    }
    submitted_frames_.fetch_add(1, std::memory_order_relaxed);
    if (non_silent) {
        non_silent_frames_.fetch_add(1, std::memory_order_relaxed);
    }
    if (!diag_dir_.empty()) {
        constexpr size_t kMaxDumpFloats = StereoRingBuffer::kSampleRate * 10U * 2U;
        std::lock_guard<std::mutex> lock(diag_mu_);
        if (diag_mixed_lr_.size() < kMaxDumpFloats) {
            const size_t room = kMaxDumpFloats - diag_mixed_lr_.size();
            const size_t take = std::min(room, quantum_mix_lr_.size());
            diag_mixed_lr_.insert(diag_mixed_lr_.end(), quantum_mix_lr_.data(), quantum_mix_lr_.data() + take);
        }
    }
    ring_buffer_.push(quantum_mix_lr_.data(), kRenderFrameSamples);
}

void AudioHeadless::submit_render_frame(uint32_t frame_va, uint32_t client_handle) {
    constexpr size_t kFrameBytes = kRenderChannels * kRenderFrameSamples * sizeof(float);  // 6,144 B
    if (frame_va == 0U || !mem_.is_committed(frame_va, kFrameBytes)) {
        return;
    }
    const auto* raw = static_cast<const uint8_t*>(mem_.translate(frame_va));
    float stereo[kRenderFrameSamples * 2U];
    downmix_planar_6ch_impl(raw, stereo, kRenderFrameSamples, !in_quantum_mix_);

    if (!diag_dir_.empty()) {
        constexpr size_t kMaxDumpFloats = StereoRingBuffer::kSampleRate * 10U * 2U;
        constexpr size_t kPlaneBytes = kRenderFrameSamples * sizeof(float);
        std::lock_guard<std::mutex> lock(diag_mu_);
        auto& dst = diag_clients_raw_[client_handle];
        if (dst.size() < kMaxDumpFloats) {
            const size_t old_sz = dst.size();
            const size_t take_frames = std::min(kRenderFrameSamples, (kMaxDumpFloats - old_sz) / 2U);
            dst.resize(old_sz + take_frames * 2U);
            const uint8_t* fl = raw;
            const uint8_t* fr = raw + kPlaneBytes;
            for (size_t i = 0; i < take_frames; ++i) {
                dst[old_sz + i * 2U + 0U] = load_be_f32(fl + i * sizeof(float));
                dst[old_sz + i * 2U + 1U] = load_be_f32(fr + i * sizeof(float));
            }
        }
    }

    if (in_quantum_mix_) {
        for (size_t i = 0; i < kRenderFrameSamples * 2U; ++i) {
            quantum_mix_lr_[i] += stereo[i];
        }
        ++quantum_submissions_;
        return;
    }

    const float gain = effective_gain();
    submitted_frames_.fetch_add(1, std::memory_order_relaxed);
    for (float& s : stereo) {
        s *= gain;
    }
    for (float s : stereo) {
        if (std::fabs(s) > 1e-6f) {
            non_silent_frames_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    if (!diag_dir_.empty()) {
        constexpr size_t kMaxDumpFloats = StereoRingBuffer::kSampleRate * 10U * 2U;
        std::lock_guard<std::mutex> lock(diag_mu_);
        if (diag_mixed_lr_.size() < kMaxDumpFloats) {
            const size_t room = kMaxDumpFloats - diag_mixed_lr_.size();
            const size_t take = std::min(room, kRenderFrameSamples * 2U);
            diag_mixed_lr_.insert(diag_mixed_lr_.end(), stereo, stereo + take);
        }
    }
    ring_buffer_.push(stereo, kRenderFrameSamples);
}

bool AudioHeadless::initialize() {
    diag_dir_ = audio_diag::dump_dir();
    if (mm_) {
        if (worker_stack_top_ == 0U &&
            !mm_->allocate_thread_block(0x40000U, worker_stack_top_, worker_kpcr_va_, worker_kthread_va_)) {
            return false;
        }
        if (!xma_decoder_.initialize(mem_, *mm_)) {
            return false;
        }
    }
    return true;
}

void AudioHeadless::set_master_volume(float vol_0_to_1) noexcept {
    const float clamped = std::isfinite(vol_0_to_1) ? std::clamp(vol_0_to_1, 0.0f, 1.0f) : 1.0f;
    master_volume_.store(clamped, std::memory_order_release);
}

void AudioHeadless::set_wasapi_enabled(bool enable) {
    wasapi_enabled_.store(enable, std::memory_order_release);
    if (!enable) {
        wasapi_.stop();
    } else if (running_.load(std::memory_order_acquire) && !wasapi_.is_started()) {
        wasapi_.start(&ring_buffer_);
    }
}

void AudioHeadless::shutdown() {
    running_.store(false, std::memory_order_release);
    std::vector<RenderClient> snapshot;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        snapshot = clients_;
    }
    if (auto* rt = Runtime::instance()) {
        for (const auto& client : snapshot) {
            if (client.context_va != 0 && mem_.is_committed(client.context_va + 48U, 4)) {
                const uint32_t stop_ev = mem_.read_u32_be(client.context_va + 48U);
                if (stop_ev != 0 && mem_.is_committed(stop_ev, 16)) {
                    auto sync = rt->threads().get_or_create_dispatcher(stop_ev);
                    sync->set_event();
                    rt->threads().sync_dispatcher_header_to_guest(stop_ev, sync->signal_state());
                }
            }
        }
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    wasapi_.stop();
    flush_diag_wavs();
    xma_decoder_.shutdown();
    ring_buffer_.clear();
    std::lock_guard<std::mutex> lock(clients_mutex_);
    clients_.clear();
}

void AudioHeadless::flush_diag_wavs() {
    if (diag_dir_.empty()) {
        return;
    }
    std::unordered_map<uint32_t, std::vector<float>> raw_clients;
    std::vector<float> mixed;
    {
        std::lock_guard<std::mutex> lock(diag_mu_);
        raw_clients.swap(diag_clients_raw_);
        mixed.swap(diag_mixed_lr_);
    }
    if (raw_clients.empty() && mixed.empty()) {
        return;
    }
    const std::filesystem::path base_dir(diag_dir_);
    for (const auto& [handle, samples] : raw_clients) {
        char fname[64]{};
        std::snprintf(fname, sizeof(fname), "client_%08X_raw_fl_fr.wav", handle);
        audio_diag::write_pcm16_wav((base_dir / fname).string(),
                                    static_cast<uint32_t>(StereoRingBuffer::kSampleRate), samples);
    }
    if (!mixed.empty()) {
        audio_diag::write_pcm16_wav((base_dir / "post_downmix_mixed.wav").string(),
                                    static_cast<uint32_t>(StereoRingBuffer::kSampleRate), mixed);
    }
    log::info("[AUDIO-DIAG] dumped %zu client WAV(s) + post_downmix_mixed.wav (%zu frames @ 48 kHz), wasapi_underruns=%llu -> %s",
              raw_clients.size(), mixed.size() / 2U,
              static_cast<unsigned long long>(wasapi_.underrun_count()),
              diag_dir_.c_str());
}

uint32_t AudioHeadless::register_client(uint32_t callback_va, uint32_t context_va) {
    const uint32_t handle = 0xA0010000U + next_context_id();
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        clients_.push_back({handle, callback_va, context_va});
    }
    log::info("Audio: registered render client 0x%08X (cb=0x%08X, ctx=0x%08X, wasapi=%s)",
              handle, callback_va, context_va, wasapi_enabled_.load(std::memory_order_acquire) ? "on" : "headless");
    if (callback_va != 0 && mm_ != nullptr && fn_table_ != nullptr && worker_stack_top_ != 0) {
        ensure_worker_started();
    }
    return handle;
}

void AudioHeadless::unregister_client(uint32_t client_handle) {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    auto it = std::remove_if(clients_.begin(), clients_.end(),
                             [client_handle](const RenderClient& c) {
                                 return c.handle == client_handle;
                             });
    clients_.erase(it, clients_.end());
}

void AudioHeadless::ensure_worker_started() {
    if (wasapi_enabled_.load(std::memory_order_acquire) && !wasapi_.is_started()) {
        wasapi_.start(&ring_buffer_);
    }
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    mem_.write_u32_be(worker_kpcr_va_ + 0x000, worker_kpcr_va_);
    mem_.write_u32_be(worker_kpcr_va_ + 0x100, worker_kthread_va_);
    mem_.write_u8(worker_kpcr_va_ + 0x10C, 4);  // hardware thread 4
    mem_.write_u32_be(worker_kthread_va_ + 0x14C, 998U);

    worker_thread_ = std::thread([this]() { worker_loop(); });
}

void AudioHeadless::worker_loop() {
    timeBeginPeriod(1);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) {
        timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }

    ThreadRuntimeSlot slot{};
    slot.thread_id = 998U;
    slot.hw_thread = 4U;
    slot.kpcr_va = worker_kpcr_va_;
    slot.kthread_va = worker_kthread_va_;
    slot.is_main_thread = false;
    ThreadManager::set_current_slot(&slot);

    using clock = std::chrono::steady_clock;
    auto start_tp = clock::now();
    uint64_t tick_idx = 0;

    std::vector<RenderClient> snapshot;
    while (running_.load(std::memory_order_acquire)) {
        if (Runtime::instance() && Runtime::instance()->is_shutting_down()) {
            break;
        }

        // Smoothly lock guest mixer tempo to real-time WASAPI consumption without hitting high-water drops.
        const bool wasapi_open = wasapi_.is_device_open();
        if (wasapi_open && ring_buffer_.available() > 2560U) {
            Sleep(2);
            start_tp = clock::now();
            tick_idx = 0;
            continue;
        }

        xma_decoder_.step_all_contexts();

        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            snapshot = clients_;
        }
        begin_quantum_mix();
        for (const auto& client : snapshot) {
            if (!running_.load(std::memory_order_acquire) ||
                (Runtime::instance() && Runtime::instance()->is_shutting_down())) {
                break;
            }
            if (client.callback_va == 0) {
                continue;
            }
            PPCFunc* const fn = fn_table_ ? fn_table_->lookup(client.callback_va) : nullptr;
            if (!fn) {
                continue;
            }
            const uint32_t params_va = worker_stack_top_ - 32U;
            std::memset(mem_.translate(params_va), 0, 16);
            mem_.write_u32_be(params_va + 0U, client.context_va);

            PPCContext ctx{};
            ctx.fpscr.loadFromHost();
            ctx.r1.u64 = worker_stack_top_ - 64U;
            ctx.r13.u64 = worker_kpcr_va_;
            ctx.r3.u64 = params_va;
            try {
                fn(ctx, mem_.base());
            } catch (...) {
            }
        }
        end_quantum_mix();

        xma_decoder_.step_all_contexts();

        ++tick_idx;
        const auto next_tick = start_tp + std::chrono::nanoseconds((tick_idx * 16000000ULL) / 3ULL);
        const auto now = clock::now();
        if (next_tick + std::chrono::milliseconds(25) < now) {
            start_tp = now;
            tick_idx = 0;
            continue;
        }
        if (wasapi_open && ring_buffer_.available() < 768U) {
            // Catch up slightly whenever cushion dips below 16 ms to prevent WASAPI underruns.
            if (ring_buffer_.available() < 512U) {
                start_tp = now;
                tick_idx = 0;
                continue;
            }
            start_tp -= std::chrono::microseconds(1000);
        }
        if (next_tick > now) {
            const int64_t wait_100ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(next_tick - now).count() / 100LL;
            if (wait_100ns > 500LL) {
                if (timer) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -wait_100ns;
                    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(timer, 15);
                } else {
                    const DWORD ms = static_cast<DWORD>(wait_100ns / 10000LL);
                    if (ms > 0) {
                        Sleep(ms);
                    }
                }
            }
        }
    }

    if (timer) {
        CloseHandle(timer);
    }
    ThreadManager::set_current_slot(nullptr);
    timeEndPeriod(1);
}

void AudioHeadless::register_hooks() {
    ImportHooks::register_xboxkrnl(499, &hook_XAudioRegisterRenderDriverClient);
    ImportHooks::register_xboxkrnl(500, &hook_XAudioUnregisterRenderDriverClient);
    ImportHooks::register_xboxkrnl(501, &hook_XAudioSubmitRenderDriverFrame);
    ImportHooks::register_xboxkrnl(504, &hook_XAudioGetVoiceCategoryVolume);
    ImportHooks::register_xboxkrnl(511, &hook_XAudioGetSpeakerConfig);
    ImportHooks::register_xboxkrnl(548, &hook_XMACreateContext);
    ImportHooks::register_xboxkrnl(550, &hook_XMAReleaseContext);
}

}  // namespace wakfu
