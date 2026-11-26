#include "audio/audio_headless.h"
#include "audio/wasapi_output.h"
#include "audio/xma_decoder.h"
#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "memory/guest_memory.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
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

inline void write_be_f32(uint8_t* dst, float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    const uint32_t be = __builtin_bswap32(u);
    std::memcpy(dst, &be, sizeof(be));
}

}  // namespace

int main() {
    // 1. StereoRingBuffer push/pop, wrap-around, and click-free fade on underrun
    {
        wakfu::StereoRingBuffer ring;
        std::vector<float> in(512 * 2);
        for (size_t i = 0; i < 512; ++i) {
            in[i * 2 + 0] = static_cast<float>(i) * 0.001f;
            in[i * 2 + 1] = -static_cast<float>(i) * 0.001f;
        }
        ring.push(in.data(), 512);
        ASSERT_EQ(ring.available(), 512U);

        std::vector<float> out(256 * 2);
        ASSERT_EQ(ring.pop(out.data(), 256), 256U);
        ASSERT_EQ(ring.available(), 256U);
        ASSERT_TRUE(std::fabs(out[0] - 0.0f) < 1e-6f);
        ASSERT_TRUE(std::fabs(out[255 * 2] - 0.255f) < 1e-5f);
        ASSERT_TRUE(std::fabs(out[255 * 2 + 1] + 0.255f) < 1e-5f);

        // Underrun fade test after draining constant non-zero audio
        ring.clear();
        std::vector<float> c(32 * 2, 0.5f);
        ring.push(c.data(), 32);
        std::vector<float> fade_out(64 * 2, -9.0f);
        ASSERT_EQ(ring.pop(fade_out.data(), 64), 32U);
        ASSERT_TRUE(std::fabs(fade_out[31 * 2] - 0.5f) < 1e-6f);
        ASSERT_TRUE(fade_out[32 * 2] < 0.5f && fade_out[32 * 2] > 0.4f);
        ASSERT_TRUE(std::fabs(fade_out[47 * 2]) < 1e-6f);
        ASSERT_TRUE(std::fabs(fade_out[63 * 2]) < 1e-6f);

        // High-water cap & wrap-around check
        std::vector<float> bulk(1024 * 2, 0.1f);
        for (int b = 0; b < 6; ++b) {
            ring.push(bulk.data(), 1024);
        }
        ASSERT_TRUE(ring.available() <= wakfu::StereoRingBuffer::kHighWaterFrames);
    }

    // 2. XAudioSubmitRenderDriverFrame 6-ch planar BE float32 -> interleaved stereo downmix & NaN guard
    wakfu::GuestMemory mem;
    ASSERT_TRUE(mem.initialize());
    ASSERT_TRUE(mem.commit(wakfu::KernelGlobals::kKernelGlobalsBase,
                           wakfu::KernelGlobals::kKernelGlobalsSize));
    wakfu::MemoryManager mm(mem);
    ASSERT_TRUE(mm.initialize());

    {
        wakfu::AudioHeadless aud(mem, &mm, nullptr);
        ASSERT_TRUE(aud.initialize());
        ASSERT_TRUE(!aud.wasapi_enabled());

        const uint32_t frame_va = mm.alloc_virtual_bytes(8192U);
        ASSERT_TRUE(frame_va != 0U);
        auto* raw = static_cast<uint8_t*>(mem.translate(frame_va));
        std::memset(raw, 0, 6144U);

        constexpr size_t kStride = 256U * 4U;
        // Sample 0: FL=0.25, FR=-0.25, FC=0.5, BL=0.25, BR=0.0
        write_be_f32(raw + 0U * kStride + 0U, 0.25f);
        write_be_f32(raw + 1U * kStride + 0U, -0.25f);
        write_be_f32(raw + 2U * kStride + 0U, 0.5f);
        write_be_f32(raw + 4U * kStride + 0U, 0.25f);
        // Sample 1: clamp test + NaN sanitization
        write_be_f32(raw + 0U * kStride + 4U, 2.0f);
        write_be_f32(raw + 1U * kStride + 4U, std::numeric_limits<float>::quiet_NaN());

        aud.submit_render_frame(frame_va);
        ASSERT_EQ(aud.submitted_frames(), 1ULL);
        ASSERT_EQ(aud.non_silent_frames(), 1ULL);
        ASSERT_EQ(aud.ring_buffer().available(), 256U);

        float st[256 * 2]{};
        ASSERT_EQ(aud.ring_buffer().pop(st, 256U), 256U);
        const float exp_l0 = 0.25f + 0.70710678f * (0.5f + 0.25f);
        const float exp_r0 = -0.25f + 0.70710678f * 0.5f;
        ASSERT_TRUE(std::fabs(st[0] - exp_l0) < 1e-4f);
        ASSERT_TRUE(std::fabs(st[1] - exp_r0) < 1e-4f);
        ASSERT_TRUE(std::fabs(st[2] - 1.0f) < 1e-6f);
        ASSERT_TRUE(std::isfinite(st[3]) && std::fabs(st[3]) < 1e-6f);

        aud.shutdown();
    }

    // 3. XmaDecoder context table, LE MMIO pointer, and WaveBank.xwb XMA2 decoding
    {
        wakfu::XmaDecoder xma;
        ASSERT_TRUE(xma.initialize(mem, mm));

        uint32_t mmio_le_phys = 0;
        std::memcpy(&mmio_le_phys, mem.translate(wakfu::XmaDecoder::kMmioTablePtrAddr), 4);
        ASSERT_EQ(mmio_le_phys, xma.table_phys());

        uint32_t ctx_va = 0;
        ASSERT_TRUE(xma.create_context(ctx_va));
        ASSERT_EQ(ctx_va, xma.table_va());
        const uint32_t ctx_id =
            (wakfu::MemoryManager::va_to_physical(ctx_va) - xma.table_phys()) >> 6U;
        ASSERT_EQ(ctx_id, 0U);

        const uint32_t in_va = mm.mm_allocate_physical(0U, 16U * 2048U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        const uint32_t out_va = mm.mm_allocate_physical(0U, 8U * 256U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
        ASSERT_TRUE(in_va != 0U && out_va != 0U);
        std::memset(mem.translate(out_va), 0, 8U * 256U);

        const std::filesystem::path xwb_path = "extracted/Media/Sounds/WaveBank.xwb";
        if (std::filesystem::exists(xwb_path)) {
            std::ifstream ifs(xwb_path, std::ios::binary);
            ifs.seekg(6144);
            ifs.read(reinterpret_cast<char*>(mem.translate(in_va)), 8 * 2048);

            // Configure 8 packets in buf0, 8 output blocks (2048 B), 44.1 kHz stereo
            const uint32_t in_phys = wakfu::MemoryManager::va_to_physical(in_va);
            const uint32_t out_phys = wakfu::MemoryManager::va_to_physical(out_va);
            mem.write_u32_be(ctx_va + 0U, (8U << 22U) | (1U << 20U) | 8U);
            mem.write_u32_be(ctx_va + 4U, 0x80000000U | (1U << 29U) | (2U << 27U));
            mem.write_u32_be(ctx_va + 8U, 32U);
            mem.write_u32_be(ctx_va + 16U, 0U);
            mem.write_u32_be(ctx_va + 20U, in_phys);
            mem.write_u32_be(ctx_va + 28U, out_phys);
            mem.write_u32_be(ctx_va + 36U, 0U);

            xma.step_all_contexts();
            ASSERT_TRUE(xma.packets_decoded() >= 1ULL);
            ASSERT_TRUE(xma.frames_written() > 0ULL);
            const uint32_t post_w1 = mem.read_u32_be(ctx_va + 4U);
            ASSERT_EQ(post_w1 & 0x80000000U, 0U);  // Filled all 8 output blocks

            if (xma.has_ffmpeg_decoder()) {
                int peak = 0;
                for (uint32_t s = 0; s < 1024U; ++s) {
                    const int16_t sample = static_cast<int16_t>(mem.read_u16_be(out_va + s * 2U));
                    const int a = std::abs(static_cast<int>(sample));
                    if (a > peak) peak = a;
                }
                std::fprintf(stderr, "[OK] XMA2 WaveBank[0] decoded peak_s16=%d (frames=%llu)\n",
                             peak, static_cast<unsigned long long>(xma.frames_written()));
                ASSERT_TRUE(peak > 100);
            }
        }

        xma.release_context(ctx_va);
        uint32_t ctx2 = 0;
        ASSERT_TRUE(xma.create_context(ctx2));
        ASSERT_EQ(ctx2, xma.table_va());  // Slot 0 recycled cleanly
        xma.shutdown();
    }

    // 4. WasapiOutput open + IMMNotificationClient/reopen trigger + clean stop
    {
        wakfu::StereoRingBuffer ring;
        wakfu::WasapiOutput wasapi;
        wasapi.start(&ring);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        wasapi.request_reopen();
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        const bool opened = wasapi.is_device_open();
        const std::string dev_name = wasapi.active_device_name();
        const uint32_t rate = wasapi.active_sample_rate();
        wasapi.stop();
        ASSERT_TRUE(!wasapi.is_started());
        if (opened) {
            ASSERT_TRUE(!dev_name.empty());
            ASSERT_TRUE(rate > 0U);
            std::fprintf(stderr, "[OK] WASAPI endpoint verified: '%s' @ %u Hz\n",
                         dev_name.c_str(), rate);
        } else {
            std::fprintf(stderr, "[OK] WASAPI headless/no-endpoint fallback verified cleanly\n");
        }
    }

    // 5. Multi-client quantum mixing: 3 concurrent clients (440 Hz + 880 Hz + silence) over 64 quanta
    {
        wakfu::AudioHeadless aud(mem, &mm, nullptr);
        ASSERT_TRUE(aud.initialize());

        uint32_t fva[3]{};
        for (int c = 0; c < 3; ++c) {
            fva[c] = mm.alloc_virtual_bytes(8192U);
            ASSERT_TRUE(fva[c] != 0U);
            std::memset(mem.translate(fva[c]), 0, 6144U);
        }

        constexpr double kTwoPi = 6.28318530717958647692;
        constexpr size_t kQuanta = 64U;
        constexpr size_t kQFrames = wakfu::AudioHeadless::kRenderFrameSamples;
        constexpr size_t kStride = kQFrames * 4U;

        std::vector<float> mixed_out;
        mixed_out.reserve(kQuanta * kQFrames * 2U);

        for (size_t q = 0; q < kQuanta; ++q) {
            auto* p0 = static_cast<uint8_t*>(mem.translate(fva[0]));
            auto* p1 = static_cast<uint8_t*>(mem.translate(fva[1]));
            for (size_t i = 0; i < kQFrames; ++i) {
                const double t = static_cast<double>(q * kQFrames + i) / 48000.0;
                const float s0 = static_cast<float>(0.4 * std::sin(kTwoPi * 440.0 * t));
                const float s1 = static_cast<float>(0.3 * std::sin(kTwoPi * 880.0 * t));
                write_be_f32(p0 + 0U * kStride + i * 4U, s0);
                write_be_f32(p0 + 1U * kStride + i * 4U, s0);
                write_be_f32(p1 + 0U * kStride + i * 4U, s1);
                write_be_f32(p1 + 1U * kStride + i * 4U, s1);
            }

            aud.begin_quantum_mix();
            aud.submit_render_frame(fva[0], 0xA0010001U);
            aud.submit_render_frame(fva[1], 0xA0010002U);
            aud.submit_render_frame(fva[2], 0xA0010003U);  // silent client
            aud.end_quantum_mix();

            float qbuf[kQFrames * 2U]{};
            ASSERT_EQ(aud.ring_buffer().pop(qbuf, kQFrames), kQFrames);
            mixed_out.insert(mixed_out.end(), qbuf, qbuf + kQFrames * 2U);
        }

        ASSERT_EQ(aud.submitted_frames(), static_cast<uint64_t>(kQuanta));
        ASSERT_EQ(mixed_out.size(), kQuanta * kQFrames * 2U);

        double sq_err = 0.0;
        double max_err = 0.0;
        for (size_t n = 0; n < kQuanta * kQFrames; ++n) {
            const double t = static_cast<double>(n) / 48000.0;
            const double ref = 0.4 * std::sin(kTwoPi * 440.0 * t) + 0.3 * std::sin(kTwoPi * 880.0 * t);
            const double e_l = std::fabs(static_cast<double>(mixed_out[n * 2U + 0U]) - ref);
            const double e_r = std::fabs(static_cast<double>(mixed_out[n * 2U + 1U]) - ref);
            sq_err += e_l * e_l + e_r * e_r;
            if (e_l > max_err) max_err = e_l;
            if (e_r > max_err) max_err = e_r;
        }
        const double err_rms = std::sqrt(sq_err / static_cast<double>(mixed_out.size()));
        ASSERT_TRUE(err_rms < 1e-5);
        ASSERT_TRUE(max_err < 1e-4);
        aud.shutdown();
    }

    // 6. Pre-buffer (1024 frames) + 5.333 ms producer vs 10 ms consumer continuity (zero underruns/drops)
    {
        wakfu::StereoRingBuffer ring;
        constexpr double kTwoPi = 6.28318530717958647692;
        size_t prod_idx = 0;
        auto push_quantum = [&]() {
            float buf[256U * 2U]{};
            for (size_t i = 0; i < 256U; ++i) {
                const float v = static_cast<float>(0.5 * std::sin(kTwoPi * 1000.0 * static_cast<double>(prod_idx++) / 48000.0));
                buf[i * 2U + 0U] = v;
                buf[i * 2U + 1U] = v;
            }
            ring.push(buf, 256U);
        };

        for (int p = 0; p < 4; ++p) {
            push_quantum();
        }
        ASSERT_EQ(ring.available(), 1024U);

        double prod_acc = 0.0;
        size_t cons_idx = 0;
        for (int cyc = 0; cyc < 200; ++cyc) {
            prod_acc += 480.0;
            while (prod_acc >= 256.0) {
                push_quantum();
                prod_acc -= 256.0;
            }
            float out[480U * 2U]{};
            const size_t got = ring.pop(out, 480U);
            ASSERT_EQ(got, 480U);
            ASSERT_TRUE(ring.available() >= 768U && ring.available() <= 1536U);
            for (size_t i = 0; i < 480U; ++i) {
                const float ref = static_cast<float>(0.5 * std::sin(kTwoPi * 1000.0 * static_cast<double>(cons_idx++) / 48000.0));
                ASSERT_TRUE(std::fabs(out[i * 2U + 0U] - ref) < 1e-5f);
                ASSERT_TRUE(std::fabs(out[i * 2U + 1U] - ref) < 1e-5f);
            }
        }
    }

    // 7. XmaDecoder streaming ping-pong w4 bit 31 overwrite resilience
    {
        const std::filesystem::path xwb_path = "extracted/Media/Sounds/WaveBank.xwb";
        if (std::filesystem::exists(xwb_path)) {
            wakfu::XmaDecoder xma;
            ASSERT_TRUE(xma.initialize(mem, mm));
            uint32_t ctx_va = 0;
            ASSERT_TRUE(xma.create_context(ctx_va));

            const uint32_t buf0_va = mm.mm_allocate_physical(0U, 8U * 2048U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
            const uint32_t buf1_va = mm.mm_allocate_physical(0U, 8U * 2048U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
            const uint32_t out_va = mm.mm_allocate_physical(0U, 4U * 256U, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
            ASSERT_TRUE(buf0_va != 0U && buf1_va != 0U && out_va != 0U);
            std::memset(mem.translate(out_va), 0, 4U * 256U);

            std::ifstream ifs(xwb_path, std::ios::binary);
            ifs.seekg(6144);
            ifs.read(reinterpret_cast<char*>(mem.translate(buf0_va)), 8 * 2048);
            ifs.read(reinterpret_cast<char*>(mem.translate(buf1_va)), 8 * 2048);

            const uint32_t buf0_phys = wakfu::MemoryManager::va_to_physical(buf0_va);
            const uint32_t buf1_phys = wakfu::MemoryManager::va_to_physical(buf1_va);
            const uint32_t out_phys = wakfu::MemoryManager::va_to_physical(out_va);

            // 4 output blocks, both buf0 and buf1 valid, 8 packets each, start on cur_buf=0
            mem.write_u32_be(ctx_va + 0U, (4U << 22U) | (3U << 20U) | 8U);
            mem.write_u32_be(ctx_va + 4U, 0x80000000U | (1U << 29U) | (2U << 27U) | 8U);
            mem.write_u32_be(ctx_va + 8U, 32U);
            mem.write_u32_be(ctx_va + 16U, 0U);
            mem.write_u32_be(ctx_va + 20U, buf0_phys);
            mem.write_u32_be(ctx_va + 24U, buf1_phys);
            mem.write_u32_be(ctx_va + 28U, out_phys);
            mem.write_u32_be(ctx_va + 32U, 0x12340000U);
            mem.write_u32_be(ctx_va + 36U, 0U);

            // Step & drain output blocks until buf0 completes and cur_buf switches to 1
            bool switched_to_buf1 = false;
            for (int iter = 0; iter < 512; ++iter) {
                xma.step_all_contexts();
                const uint32_t w0 = mem.read_u32_be(ctx_va + 0U);
                const uint32_t w4 = mem.read_u32_be(ctx_va + 16U);
                if ((w0 & (1U << 20U)) == 0U && (w4 & 0x80000000U) != 0U) {
                    switched_to_buf1 = true;
                    break;
                }
                const uint32_t wo = (w0 >> 27U) & 0x1FU;
                mem.write_u32_be(ctx_va + 36U, wo);
                mem.write_u32_be(ctx_va + 4U, mem.read_u32_be(ctx_va + 4U) | 0x80000000U);
            }
            ASSERT_TRUE(switched_to_buf1);

            // Simulate XAudio2 refilling buf0 and overwriting w4 bit 31 back to 0 while buf1 is still active
            uint32_t w0 = mem.read_u32_be(ctx_va + 0U);
            const uint32_t wo = (w0 >> 27U) & 0x1FU;
            mem.write_u32_be(ctx_va + 0U, w0 | (1U << 20U));
            mem.write_u32_be(ctx_va + 16U, 0U);  // Guest clobbered w4 bit 31 -> 0
            mem.write_u32_be(ctx_va + 36U, wo);
            mem.write_u32_be(ctx_va + 4U, mem.read_u32_be(ctx_va + 4U) | 0x80000000U);

            xma.step_all_contexts();
            // XmaDecoder must preserve internal cur_buf == 1 and restore w4 bit 31 while buf1 finishes
            ASSERT_EQ(mem.read_u32_be(ctx_va + 16U) & 0x80000000U, 0x80000000U);
            ASSERT_TRUE((mem.read_u32_be(ctx_va + 0U) & (1U << 20U)) != 0U);
            xma.shutdown();
        }
    }

    std::fprintf(stderr, "[OK] All audio tests passed.\n");
    return 0;
}
