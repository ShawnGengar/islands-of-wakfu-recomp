#include "audio/xma_decoder.h"

#include "kernel/memory_manager.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

namespace wakfu {

namespace {

// Verified FFmpeg 6/7/8 ABI offsets (identical across avcodec-60/61/62 and avutil-58/59/60 on win64).
constexpr size_t kAvParamExtradataOff = 16U;      // uint8_t* extradata
constexpr size_t kAvParamExtradataSizeOff = 24U;  // int extradata_size
constexpr size_t kAvFrameData0Off = 0U;           // uint8_t* data[0]
constexpr size_t kAvFrameData1Off = 8U;           // uint8_t* data[1]
constexpr size_t kAvFrameNbSamplesOff = 112U;     // int nb_samples
constexpr size_t kAvFrameFormatOff = 116U;        // int format (AVSampleFormat)

constexpr int kAvSampleFmtS16 = 1;
constexpr int kAvSampleFmtFlt = 3;
constexpr int kAvSampleFmtS16P = 6;
constexpr int kAvSampleFmtFltP = 8;

struct AvChannelLayoutRaw {
    int order = 0;
    int nb_channels = 0;
    uint64_t u_mask = 0;
    void* opaque = nullptr;
};

#pragma pack(push, 1)
struct Xma2WaveFormatExtra {
    uint16_t num_streams = 1;
    uint32_t channel_mask = 3;
    uint32_t samples_encoded = 0;
    uint32_t bytes_per_block = 2048;
    uint32_t play_begin = 0;
    uint32_t play_length = 0;
    uint32_t loop_begin = 0;
    uint32_t loop_length = 0;
    uint8_t loop_count = 0;
    uint8_t encoder_version = 4;
    uint16_t block_count = 1;
};
#pragma pack(pop)
static_assert(sizeof(Xma2WaveFormatExtra) == 34U);

inline int16_t float_to_s16(float x) noexcept {
    if (!std::isfinite(x)) {
        return 0;
    }
    const float c = std::clamp(x, -1.0f, 1.0f);
    return static_cast<int16_t>(std::lrintf(c * 32767.0f));
}

inline uint32_t sample_rate_from_idx(uint32_t idx) noexcept {
    switch (idx & 0x3U) {
    case 0U: return 24000U;
    case 1U: return 32000U;
    case 2U: return 44100U;
    case 3U: return 48000U;
    default: return 44100U;
    }
}

}  // namespace

struct XmaDecoder::FfmpegApi {
    HMODULE avutil = nullptr;
    HMODULE avcodec = nullptr;
    void* xma2_codec = nullptr;

    void (*av_log_set_level)(int level) = nullptr;
    void* (*av_malloc)(size_t size) = nullptr;
    void (*av_free)(void* ptr) = nullptr;
    void* (*av_frame_alloc)() = nullptr;
    void (*av_frame_free)(void** frame) = nullptr;
    void (*av_frame_unref)(void* frame) = nullptr;
    int (*av_opt_set_int)(void* obj, const char* name, int64_t val, int search_flags) = nullptr;
    int (*av_opt_set_chlayout)(void* obj, const char* name, const void* layout, int search_flags) = nullptr;
    void (*av_channel_layout_default)(void* layout, int nb_channels) = nullptr;
    void (*av_channel_layout_uninit)(void* layout) = nullptr;

    void* (*avcodec_find_decoder_by_name)(const char* name) = nullptr;
    void* (*avcodec_alloc_context3)(const void* codec) = nullptr;
    void (*avcodec_free_context)(void** avctx) = nullptr;
    void* (*avcodec_parameters_alloc)() = nullptr;
    void (*avcodec_parameters_free)(void** par) = nullptr;
    int (*avcodec_parameters_from_context)(void* par, const void* codec) = nullptr;
    int (*avcodec_parameters_to_context)(void* codec, const void* par) = nullptr;
    int (*avcodec_open2)(void* avctx, const void* codec, void** options) = nullptr;
    int (*avcodec_send_packet)(void* avctx, const void* avpkt) = nullptr;
    int (*avcodec_receive_frame)(void* avctx, void* frame) = nullptr;
    void* (*av_packet_alloc)() = nullptr;
    void (*av_packet_free)(void** pkt) = nullptr;
    int (*av_packet_from_data)(void* pkt, uint8_t* data, int size) = nullptr;
    void (*av_packet_unref)(void* pkt) = nullptr;
};

XmaDecoder::~XmaDecoder() {
    shutdown();
}

bool XmaDecoder::initialize(GuestMemory& mem, MemoryManager& mm) {
    if (initialized_) {
        return true;
    }
    mem_ = &mem;
    mm_ = &mm;

    constexpr uint32_t kTableBytes = kNumContexts * kContextSizeBytes;  // 20,480 B
    table_va_ = mm.mm_allocate_physical(0U, kTableBytes, 0x04U, 0U, 0xFFFFFFFFU, 4096U);
    if (table_va_ == 0U) {
        log::error("XmaDecoder: failed to allocate 320-slot XMA context array");
        return false;
    }
    std::memset(mem.translate(table_va_), 0, kTableBytes);
    table_phys_ = MemoryManager::va_to_physical(table_va_);

    if (mem.is_committed(kMmioTablePtrAddr, 4U)) {
        // Xbox 360 kernel reads 0x7FEA1800 via lwbrx (Little-Endian physical address).
        const uint32_t le_phys = table_phys_;
        std::memcpy(mem.translate(kMmioTablePtrAddr), &le_phys, sizeof(le_phys));
    }

    slots_.resize(kNumContexts);
    load_ffmpeg_if_needed();
    initialized_ = true;
    return true;
}

void XmaDecoder::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_) {
        close_slot_codec(slot);
        slot.allocated = false;
        slot.pcm_fifo.clear();
    }
    slots_.clear();

    if (ff_) {
        if (ff_->avcodec) {
            FreeLibrary(ff_->avcodec);
        }
        if (ff_->avutil) {
            FreeLibrary(ff_->avutil);
        }
        delete ff_;
        ff_ = nullptr;
    }
    ffmpeg_ready_ = false;
    ffmpeg_probed_ = false;
    initialized_ = false;
}

bool XmaDecoder::load_ffmpeg_if_needed() {
    if (ffmpeg_probed_) {
        return ffmpeg_ready_;
    }
    ffmpeg_probed_ = true;

    struct DllPair {
        const wchar_t* avcodec_name;
        const wchar_t* avutil_name;
    };
    static constexpr DllPair kPairs[] = {
        {L"avcodec-62.dll", L"avutil-60.dll"},
        {L"avcodec-61.dll", L"avutil-59.dll"},
        {L"avcodec-60.dll", L"avutil-58.dll"},
    };

    std::vector<std::filesystem::path> search_dirs;
    wchar_t exe_buf[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0) {
        search_dirs.push_back(std::filesystem::path(exe_buf).parent_path());
    }
    if (const char* env_dir = std::getenv("WAKFU_FFMPEG_DIR"); env_dir && env_dir[0] != '\0') {
        search_dirs.emplace_back(env_dir);
    }
    search_dirs.emplace_back();  // System / PATH search
    search_dirs.emplace_back(L"C:\\Program Files\\Blender Foundation\\Blender 5.2\\blender.shared");
    search_dirs.emplace_back(L"C:\\Program Files\\Calibre2\\app\\bin");

    auto try_load_pair = [&](const std::filesystem::path& dir, const DllPair& pair) -> FfmpegApi* {
        HMODULE u = nullptr;
        HMODULE c = nullptr;
        if (dir.empty()) {
            u = LoadLibraryW(pair.avutil_name);
            c = u ? LoadLibraryW(pair.avcodec_name) : nullptr;
        } else {
            const auto upath = dir / pair.avutil_name;
            const auto cpath = dir / pair.avcodec_name;
            if (!std::filesystem::exists(upath) || !std::filesystem::exists(cpath)) {
                return nullptr;
            }
            DLL_DIRECTORY_COOKIE cookie = AddDllDirectory(dir.c_str());
            u = LoadLibraryExW(upath.c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!u) {
                u = LoadLibraryExW(upath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            }
            if (u) {
                c = LoadLibraryExW(cpath.c_str(), nullptr,
                                   LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
                if (!c) {
                    c = LoadLibraryExW(cpath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                }
            }
            if (cookie) {
                RemoveDllDirectory(cookie);
            }
        }
        if (!u || !c) {
            if (c) FreeLibrary(c);
            if (u) FreeLibrary(u);
            return nullptr;
        }

        auto* api = new FfmpegApi();
        api->avutil = u;
        api->avcodec = c;

#define LOAD_SYM(mod, field) \
    api->field = reinterpret_cast<decltype(api->field)>(GetProcAddress(mod, #field))
        LOAD_SYM(u, av_log_set_level);
        LOAD_SYM(u, av_malloc);
        LOAD_SYM(u, av_free);
        LOAD_SYM(u, av_frame_alloc);
        LOAD_SYM(u, av_frame_free);
        LOAD_SYM(u, av_frame_unref);
        LOAD_SYM(u, av_opt_set_int);
        LOAD_SYM(u, av_opt_set_chlayout);
        LOAD_SYM(u, av_channel_layout_default);
        LOAD_SYM(u, av_channel_layout_uninit);

        LOAD_SYM(c, avcodec_find_decoder_by_name);
        LOAD_SYM(c, avcodec_alloc_context3);
        LOAD_SYM(c, avcodec_free_context);
        LOAD_SYM(c, avcodec_parameters_alloc);
        LOAD_SYM(c, avcodec_parameters_free);
        LOAD_SYM(c, avcodec_parameters_from_context);
        LOAD_SYM(c, avcodec_parameters_to_context);
        LOAD_SYM(c, avcodec_open2);
        LOAD_SYM(c, avcodec_send_packet);
        LOAD_SYM(c, avcodec_receive_frame);
        LOAD_SYM(c, av_packet_alloc);
        LOAD_SYM(c, av_packet_free);
        LOAD_SYM(c, av_packet_from_data);
        LOAD_SYM(c, av_packet_unref);
#undef LOAD_SYM

        const bool syms_ok =
            api->av_log_set_level && api->av_malloc && api->av_frame_alloc && api->av_frame_free &&
            api->av_frame_unref && api->av_opt_set_int && api->av_opt_set_chlayout &&
            api->av_channel_layout_default && api->av_channel_layout_uninit &&
            api->avcodec_find_decoder_by_name && api->avcodec_alloc_context3 &&
            api->avcodec_free_context && api->avcodec_parameters_alloc &&
            api->avcodec_parameters_free && api->avcodec_parameters_from_context &&
            api->avcodec_parameters_to_context && api->avcodec_open2 &&
            api->avcodec_send_packet && api->avcodec_receive_frame &&
            api->av_packet_alloc && api->av_packet_free &&
            api->av_packet_from_data && api->av_packet_unref;

        if (!syms_ok) {
            FreeLibrary(c);
            FreeLibrary(u);
            delete api;
            return nullptr;
        }
        api->xma2_codec = api->avcodec_find_decoder_by_name("xma2");
        if (!api->xma2_codec) {
            FreeLibrary(c);
            FreeLibrary(u);
            delete api;
            return nullptr;
        }
        api->av_log_set_level(16);  // AV_LOG_ERROR
        return api;
    };

    for (const auto& dir : search_dirs) {
        for (const auto& pair : kPairs) {
            if (auto* loaded = try_load_pair(dir, pair)) {
                ff_ = loaded;
                ffmpeg_ready_ = true;
                log::info("Audio: XMA2 decoder initialized via FFmpeg (%ls)", pair.avcodec_name);
                return true;
            }
        }
    }

    log::warn("Audio: FFmpeg libavcodec (xma2) not found; XMA2 music streams will advance silently");
    return false;
}

bool XmaDecoder::create_context(uint32_t& out_ctx_va) {
    out_ctx_va = 0U;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !mem_) {
        return false;
    }
    for (uint32_t i = 0; i < slots_.size(); ++i) {
        if (!slots_[i].allocated) {
            slots_[i].allocated = true;
            slots_[i].pcm_fifo.clear();
            slots_[i].work_buf_seq = 0;
            slots_[i].cur_buf = 0;
            slots_[i].stream_active = false;
            const uint32_t va = table_va_ + i * kContextSizeBytes;
            std::memset(mem_->translate(va), 0, kContextSizeBytes);
            out_ctx_va = va;
            return true;
        }
    }
    return false;
}

void XmaDecoder::release_context(uint32_t ctx_va) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || table_va_ == 0U || ctx_va < table_va_) {
        return;
    }
    const uint32_t off = ctx_va - table_va_;
    const uint32_t idx = off / kContextSizeBytes;
    if (idx < slots_.size() && (off % kContextSizeBytes) == 0U) {
        close_slot_codec(slots_[idx]);
        slots_[idx].allocated = false;
        slots_[idx].pcm_fifo.clear();
        slots_[idx].work_buf_seq = 0;
        slots_[idx].cur_buf = 0;
        slots_[idx].stream_active = false;
        std::memset(mem_->translate(ctx_va), 0, kContextSizeBytes);
    }
}

bool XmaDecoder::ensure_slot_codec(ContextSlot& slot, uint32_t sample_rate, uint32_t channels) {
    if (!ffmpeg_ready_ || !ff_) {
        return false;
    }
    if (slot.codec_ctx && slot.open_rate == sample_rate && slot.open_channels == channels) {
        return true;
    }
    close_slot_codec(slot);

    slot.codec_ctx = ff_->avcodec_alloc_context3(ff_->xma2_codec);
    slot.pkt = ff_->av_packet_alloc();
    slot.frame = ff_->av_frame_alloc();
    if (!slot.codec_ctx || !slot.pkt || !slot.frame) {
        close_slot_codec(slot);
        return false;
    }

    AvChannelLayoutRaw ch{};
    ff_->av_channel_layout_default(&ch, static_cast<int>(channels));
    ff_->av_opt_set_int(slot.codec_ctx, "ar", static_cast<int64_t>(sample_rate), 0);
    ff_->av_opt_set_chlayout(slot.codec_ctx, "ch_layout", &ch, 0);
    ff_->av_channel_layout_uninit(&ch);

    void* par = ff_->avcodec_parameters_alloc();
    if (!par) {
        close_slot_codec(slot);
        return false;
    }
    ff_->avcodec_parameters_from_context(par, slot.codec_ctx);

    Xma2WaveFormatExtra extra{};
    extra.num_streams = 1U;
    extra.channel_mask = (channels == 2U) ? 3U : 4U;
    extra.bytes_per_block = 2048U;
    extra.encoder_version = 4U;
    extra.block_count = 1U;

    uint8_t* ebuf = static_cast<uint8_t*>(ff_->av_malloc(sizeof(extra) + 64U));
    if (!ebuf) {
        ff_->avcodec_parameters_free(&par);
        close_slot_codec(slot);
        return false;
    }
    std::memcpy(ebuf, &extra, sizeof(extra));
    std::memset(ebuf + sizeof(extra), 0, 64U);
    std::memcpy(static_cast<uint8_t*>(par) + kAvParamExtradataOff, &ebuf, sizeof(ebuf));
    const int esz = static_cast<int>(sizeof(extra));
    std::memcpy(static_cast<uint8_t*>(par) + kAvParamExtradataSizeOff, &esz, sizeof(esz));

    ff_->avcodec_parameters_to_context(slot.codec_ctx, par);
    ff_->avcodec_parameters_free(&par);

    if (ff_->avcodec_open2(slot.codec_ctx, ff_->xma2_codec, nullptr) < 0) {
        close_slot_codec(slot);
        return false;
    }

    slot.open_rate = sample_rate;
    slot.open_channels = channels;
    return true;
}

void XmaDecoder::close_slot_codec(ContextSlot& slot) {
    if (ff_) {
        if (slot.pkt) {
            ff_->av_packet_free(&slot.pkt);
        }
        if (slot.frame) {
            ff_->av_frame_free(&slot.frame);
        }
        if (slot.codec_ctx) {
            ff_->avcodec_free_context(&slot.codec_ctx);
        }
    }
    slot.pkt = nullptr;
    slot.frame = nullptr;
    slot.codec_ctx = nullptr;
    slot.open_rate = 0;
    slot.open_channels = 0;
}

bool XmaDecoder::decode_one_packet(ContextSlot& slot,
                                   const uint8_t* pkt_data,
                                   uint32_t pkt_len,
                                   uint32_t channels) {
    if (!ffmpeg_ready_ || !ff_ || !slot.codec_ctx || !pkt_data || pkt_len == 0U) {
        return false;
    }
    uint8_t* buf = static_cast<uint8_t*>(ff_->av_malloc(static_cast<size_t>(pkt_len) + 64U));
    if (!buf) {
        return false;
    }
    std::memcpy(buf, pkt_data, pkt_len);
    std::memset(buf + pkt_len, 0, 64U);
    if (ff_->av_packet_from_data(slot.pkt, buf, static_cast<int>(pkt_len)) < 0) {
        ff_->av_free(buf);
        return false;
    }

    const int sr = ff_->avcodec_send_packet(slot.codec_ctx, slot.pkt);
    ff_->av_packet_unref(slot.pkt);
    if (sr < 0) {
        return false;
    }

    while (ff_->avcodec_receive_frame(slot.codec_ctx, slot.frame) >= 0) {
        int nb_samples = 0;
        int fmt = -1;
        uint8_t* data0 = nullptr;
        uint8_t* data1 = nullptr;
        std::memcpy(&nb_samples, static_cast<const uint8_t*>(slot.frame) + kAvFrameNbSamplesOff, sizeof(int));
        std::memcpy(&fmt, static_cast<const uint8_t*>(slot.frame) + kAvFrameFormatOff, sizeof(int));
        std::memcpy(&data0, static_cast<const uint8_t*>(slot.frame) + kAvFrameData0Off, sizeof(void*));
        std::memcpy(&data1, static_cast<const uint8_t*>(slot.frame) + kAvFrameData1Off, sizeof(void*));

        if (nb_samples > 0 && data0 != nullptr) {
            if (fmt == kAvSampleFmtFltP) {
                const auto* ch0 = reinterpret_cast<const float*>(data0);
                const auto* ch1 = (channels == 2U && data1) ? reinterpret_cast<const float*>(data1) : ch0;
                for (int s = 0; s < nb_samples; ++s) {
                    slot.pcm_fifo.push_back(float_to_s16(ch0[s]));
                    if (channels == 2U) {
                        slot.pcm_fifo.push_back(float_to_s16(ch1[s]));
                    }
                }
            } else if (fmt == kAvSampleFmtFlt) {
                const auto* src = reinterpret_cast<const float*>(data0);
                const int total = nb_samples * static_cast<int>(channels);
                for (int s = 0; s < total; ++s) {
                    slot.pcm_fifo.push_back(float_to_s16(src[s]));
                }
            } else if (fmt == kAvSampleFmtS16P) {
                const auto* ch0 = reinterpret_cast<const int16_t*>(data0);
                const auto* ch1 = (channels == 2U && data1) ? reinterpret_cast<const int16_t*>(data1) : ch0;
                for (int s = 0; s < nb_samples; ++s) {
                    slot.pcm_fifo.push_back(ch0[s]);
                    if (channels == 2U) {
                        slot.pcm_fifo.push_back(ch1[s]);
                    }
                }
            } else if (fmt == kAvSampleFmtS16) {
                const auto* src = reinterpret_cast<const int16_t*>(data0);
                const int total = nb_samples * static_cast<int>(channels);
                for (int s = 0; s < total; ++s) {
                    slot.pcm_fifo.push_back(src[s]);
                }
            }
        }
        ff_->av_frame_unref(slot.frame);
    }
    return true;
}

void XmaDecoder::step_all_contexts() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !mem_) {
        return;
    }
    // Skip stepping while guest XAudio2 driver holds the hardware XMA lock (0x7FEA1804 == 0x02000000).
    if (mem_->is_committed(0x7FEA1804U, 4U) && mem_->read_u32_be(0x7FEA1804U) == 0x02000000U) {
        return;
    }
    for (uint32_t i = 0; i < static_cast<uint32_t>(slots_.size()); ++i) {
        if (slots_[i].allocated) {
            step_slot(i);
        }
    }
}

void XmaDecoder::step_slot(uint32_t idx) {
    auto& slot = slots_[idx];
    const uint32_t ctx_va = table_va_ + idx * kContextSizeBytes;

    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t w0 = mem_->read_u32_be(ctx_va + 0U);
    uint32_t w1 = mem_->read_u32_be(ctx_va + 4U);
    uint32_t w2 = mem_->read_u32_be(ctx_va + 8U);
    const uint32_t w3 = mem_->read_u32_be(ctx_va + 12U);
    uint32_t w4 = mem_->read_u32_be(ctx_va + 16U);
    const uint32_t buf0_phys = mem_->read_u32_be(ctx_va + 20U);
    const uint32_t buf1_phys = mem_->read_u32_be(ctx_va + 24U);
    const uint32_t out_phys = mem_->read_u32_be(ctx_va + 28U);
    const uint32_t work_phys = mem_->read_u32_be(ctx_va + 32U);
    const uint32_t w9 = mem_->read_u32_be(ctx_va + 36U);

    if ((w1 & 0x80000000U) == 0U || out_phys == 0U) {
        return;
    }

    const uint32_t block_count = (w0 >> 22U) & 0x1FU;
    if (block_count == 0U) {
        return;
    }
    const uint32_t out_va = MemoryManager::physical_to_va(out_phys);
    if (out_va == 0U || !mem_->is_committed(out_va, block_count * 256U)) {
        return;
    }

    if (work_phys != slot.work_buf_seq) {
        slot.work_buf_seq = work_phys;
        slot.cur_buf = 0;
        slot.stream_active = false;
        slot.pcm_fifo.clear();
        close_slot_codec(slot);
    }

    const uint32_t valid_mask = (w0 >> 20U) & 0x3U;
    if (!slot.stream_active) {
        slot.cur_buf = (w4 >> 31U) & 0x1U;
        if (valid_mask != 0U) {
            slot.stream_active = true;
        }
    }

    uint32_t write_off = (w0 >> 27U) & 0x1FU;
    const uint32_t read_off = w9 & 0x1FU;
    const uint32_t channels = ((w1 >> 29U) & 0x1U) ? 2U : 1U;
    const uint32_t sample_rate = sample_rate_from_idx((w1 >> 27U) & 0x3U);
    const uint32_t loop_start = w3 & 0x03FFFFFFU;
    const uint32_t loop_end = w4 & 0x03FFFFFFU;

    const uint32_t orig_w0 = w0;
    const uint32_t orig_w1 = w1;
    const uint32_t orig_w2 = w2;
    const uint32_t orig_w4 = w4;

    // 1 block = 256 bytes = 128 int16 samples (64 stereo frames or 128 mono frames)
    constexpr size_t kBlockSamples = 128U;

    uint32_t safety_iters = block_count + 16U;
    while ((w1 & 0x80000000U) != 0U && safety_iters-- > 0U) {
        while (slot.pcm_fifo.size() < kBlockSamples) {
            uint32_t cur_buf = slot.stream_active ? slot.cur_buf : ((w4 >> 31U) & 0x1U);
            const uint32_t cur_valid_bit = 1U << (20U + cur_buf);
            if ((w0 & cur_valid_bit) == 0U) {
                const uint32_t other_buf = cur_buf ^ 1U;
                const uint32_t other_valid_bit = 1U << (20U + other_buf);
                if ((w0 & other_valid_bit) != 0U) {
                    cur_buf = other_buf;
                    slot.cur_buf = cur_buf;
                    slot.stream_active = true;
                    w4 = (w4 & 0x7FFFFFFFU) | (cur_buf << 31U);
                    w2 = (w2 & 0xFC000000U) | 32U;
                } else {
                    slot.stream_active = false;
                    break;
                }
            }

            const uint32_t in_phys = (cur_buf == 0U) ? buf0_phys : buf1_phys;
            const uint32_t pkt_count = ((cur_buf == 0U) ? w0 : w1) & 0xFFFU;
            uint32_t bit_off = w2 & 0x03FFFFFFU;
            if (bit_off < 32U) {
                bit_off = 32U;
            }
            const uint32_t pkt_idx = bit_off >> 14U;
            const uint32_t in_va = (in_phys != 0U) ? MemoryManager::physical_to_va(in_phys) : 0U;

            auto advance_end_of_buffer = [&]() {
                uint32_t loop_cnt = (w0 >> 12U) & 0xFFU;
                if (loop_cnt > 0U && pkt_count > 0U && (loop_start >> 14U) < pkt_count) {
                    if (loop_cnt < 255U) {
                        --loop_cnt;
                        w0 = (w0 & ~(0xFFU << 12U)) | (loop_cnt << 12U);
                    }
                    const uint32_t restart_bit = std::max(32U, loop_start);
                    w2 = (w2 & 0xFC000000U) | (restart_bit & 0x03FFFFFFU);
                } else {
                    w0 &= ~(1U << (20U + cur_buf));
                    cur_buf ^= 1U;
                    slot.cur_buf = cur_buf;
                    w4 = (w4 & 0x7FFFFFFFU) | (cur_buf << 31U);
                    w2 = (w2 & 0xFC000000U) | 32U;
                    if ((w0 & 0x00300000U) == 0U) {
                        slot.stream_active = false;
                    }
                }
            };

            if (in_va == 0U || pkt_idx >= pkt_count ||
                !mem_->is_committed(in_va + pkt_idx * 2048U, 2048U)) {
                advance_end_of_buffer();
                if ((w0 & 0x00300000U) == 0U) {
                    break;
                }
                continue;
            }

            const auto* pkt_ptr = static_cast<const uint8_t*>(mem_->translate(in_va + pkt_idx * 2048U));
            if (ensure_slot_codec(slot, sample_rate, channels)) {
                decode_one_packet(slot, pkt_ptr, 2048U, channels);
            } else {
                // Silent fallback if no FFmpeg codec DLL is present on the system
                slot.pcm_fifo.insert(slot.pcm_fifo.end(), 512U * channels, int16_t{0});
            }
            packets_decoded_.fetch_add(1, std::memory_order_relaxed);

            const uint32_t pkt_skip = static_cast<uint8_t>(pkt_ptr[3]);
            const bool end_skip = (pkt_skip == 0xFFU);
            const uint32_t next_pkt = pkt_idx + 1U + pkt_skip;
            const uint32_t loop_cnt = (w0 >> 12U) & 0xFFU;
            const uint32_t next_bit = (next_pkt << 14U) + 32U;
            const bool hit_loop_end =
                (loop_cnt > 0U && loop_end > loop_start && next_bit >= loop_end);

            if (end_skip || next_pkt >= pkt_count || hit_loop_end) {
                advance_end_of_buffer();
            } else {
                w2 = (w2 & 0xFC000000U) | (next_bit & 0x03FFFFFFU);
            }
        }

        if (slot.pcm_fifo.size() < kBlockSamples) {
            break;
        }

        const uint32_t blk_va = out_va + write_off * 256U;
        for (size_t s = 0; s < kBlockSamples; ++s) {
            const int16_t sample = slot.pcm_fifo.front();
            slot.pcm_fifo.pop_front();
            mem_->write_u16_be(blk_va + static_cast<uint32_t>(s * 2U), static_cast<uint16_t>(sample));
        }
        frames_written_.fetch_add(kBlockSamples / channels, std::memory_order_relaxed);

        write_off = (write_off + 1U) % block_count;
        w0 = (w0 & ~(0x1FU << 27U)) | ((write_off & 0x1FU) << 27U);
        if (write_off == read_off) {
            w1 &= ~0x80000000U;
            break;
        }
    }

    if (slot.stream_active) {
        w4 = (w4 & 0x7FFFFFFFU) | (slot.cur_buf << 31U);
    }

    if (w0 != orig_w0) {
        mem_->write_u32_be(ctx_va + 0U, w0);
    }
    if (w1 != orig_w1) {
        // Re-check w1 bit 31 only if we cleared it (never stomp unrelated guest bits)
        mem_->write_u32_be(ctx_va + 4U, w1);
    }
    if (w2 != orig_w2) {
        mem_->write_u32_be(ctx_va + 8U, w2);
    }
    if (w4 != orig_w4) {
        mem_->write_u32_be(ctx_va + 16U, w4);
    }
    std::atomic_thread_fence(std::memory_order_release);
}

}  // namespace wakfu
