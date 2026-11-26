#include "audio/wasapi_output.h"

#include "runtime/log.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <objbase.h>
#include <propsys.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace wakfu {

namespace {

constexpr GUID kClsidMMDeviceEnumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
constexpr GUID kIidIMMDeviceEnumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
constexpr GUID kIidIMMNotificationClient = {0x7991eec9, 0x7e89, 0x4d85, {0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0}};
constexpr GUID kIidIUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIAudioClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
constexpr GUID kIidIAudioRenderClient = {0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
constexpr GUID kSubtypeIeeeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

template <class T>
struct ComPtr {
    T* p = nullptr;
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    void reset(T* np = nullptr) {
        if (p) {
            p->Release();
        }
        p = np;
    }
    T* get() const noexcept { return p; }
    T* operator->() const noexcept { return p; }
    explicit operator bool() const noexcept { return p != nullptr; }
};

std::string wide_to_utf8(LPCWSTR ws) {
    if (!ws || !*ws) {
        return {};
    }
    const int need = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), need, nullptr, nullptr);
    return out;
}

std::string query_device_id(IMMDevice* dev) {
    if (!dev) {
        return {};
    }
    LPWSTR raw = nullptr;
    if (FAILED(dev->GetId(&raw)) || !raw) {
        return {};
    }
    std::string id = wide_to_utf8(raw);
    CoTaskMemFree(raw);
    return id;
}

std::string query_device_friendly_name(IMMDevice* dev) {
    if (!dev) {
        return {};
    }
    ComPtr<IPropertyStore> store;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store.p)) && store) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &pv))) {
            std::string name;
            if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                name = wide_to_utf8(pv.pwszVal);
            }
            PropVariantClear(&pv);
            if (!name.empty()) {
                return name;
            }
        }
    }
    const std::string id = query_device_id(dev);
    return id.empty() ? "Unknown Audio Device" : id;
}

bool is_ext_float(const WAVEFORMATEX* wf) noexcept {
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return std::memcmp(&ext->SubFormat, &kSubtypeIeeeFloat, sizeof(GUID)) == 0 &&
               wf->wBitsPerSample == 32;
    }
    return false;
}

bool is_supported_pcm(const WAVEFORMATEX* wf) noexcept {
    if (is_ext_float(wf)) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_PCM && (wf->wBitsPerSample == 16 || wf->wBitsPerSample == 32)) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return std::memcmp(&ext->SubFormat, &kSubtypePcm, sizeof(GUID)) == 0 &&
               (wf->wBitsPerSample == 16 || wf->wBitsPerSample == 32);
    }
    return false;
}

}  // namespace

namespace audio_diag {

std::string dump_dir() {
    const char* env = std::getenv("WAKFU_AUDIO_DUMP_DIR");
    return (env != nullptr && env[0] != '\0') ? std::string(env) : std::string{};
}

bool write_pcm16_wav(const std::string& path,
                     uint32_t sample_rate,
                     const std::vector<float>& interleaved_lr) {
    if (path.empty() || sample_rate == 0U || interleaved_lr.empty()) {
        return false;
    }
    std::error_code ec;
    const std::filesystem::path fspath(path);
    if (fspath.has_parent_path()) {
        std::filesystem::create_directories(fspath.parent_path(), ec);
    }
    std::ofstream ofs(fspath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }

    const uint32_t num_samples = static_cast<uint32_t>(interleaved_lr.size());
    const uint32_t data_bytes = num_samples * sizeof(int16_t);
    const uint32_t riff_size = 36U + data_bytes;
    const uint16_t audio_fmt = 1U;
    const uint16_t channels = 2U;
    const uint32_t byte_rate = sample_rate * channels * sizeof(int16_t);
    const uint16_t block_align = channels * sizeof(int16_t);
    const uint16_t bits_per_sample = 16U;
    const uint32_t fmt_chunk_size = 16U;

    ofs.write("RIFF", 4);
    ofs.write(reinterpret_cast<const char*>(&riff_size), 4);
    ofs.write("WAVE", 4);
    ofs.write("fmt ", 4);
    ofs.write(reinterpret_cast<const char*>(&fmt_chunk_size), 4);
    ofs.write(reinterpret_cast<const char*>(&audio_fmt), 2);
    ofs.write(reinterpret_cast<const char*>(&channels), 2);
    ofs.write(reinterpret_cast<const char*>(&sample_rate), 4);
    ofs.write(reinterpret_cast<const char*>(&byte_rate), 4);
    ofs.write(reinterpret_cast<const char*>(&block_align), 2);
    ofs.write(reinterpret_cast<const char*>(&bits_per_sample), 2);
    ofs.write("data", 4);
    ofs.write(reinterpret_cast<const char*>(&data_bytes), 4);

    std::vector<int16_t> pcm(num_samples);
    for (size_t i = 0; i < num_samples; ++i) {
        const float v = std::isfinite(interleaved_lr[i]) ? std::clamp(interleaved_lr[i], -1.0f, 1.0f) : 0.0f;
        pcm[i] = static_cast<int16_t>(std::lrintf(v * 32767.0f));
    }
    ofs.write(reinterpret_cast<const char*>(pcm.data()), static_cast<std::streamsize>(data_bytes));
    return ofs.good();
}

}  // namespace audio_diag

StereoRingBuffer::StereoRingBuffer() : buf_(kCapacityFrames * 2U, 0.0f) {}

void StereoRingBuffer::push(const float* interleaved_lr, size_t frames) {
    if (!interleaved_lr || frames == 0) {
        return;
    }
    std::lock_guard<std::mutex> g(mu_);
    if (frames >= kCapacityFrames) {
        const float* tail = interleaved_lr + (frames - kTrimTargetFrames) * 2U;
        head_ = 0;
        tail_ = 0;
        count_ = 0;
        for (size_t i = 0; i < kTrimTargetFrames; ++i) {
            buf_[head_ * 2U] = tail[i * 2U];
            buf_[head_ * 2U + 1U] = tail[i * 2U + 1U];
            head_ = (head_ + 1U) % kCapacityFrames;
            ++count_;
        }
        return;
    }
    if (count_ + frames > kCapacityFrames) {
        const size_t drop = (count_ + frames) - kCapacityFrames;
        tail_ = (tail_ + drop) % kCapacityFrames;
        count_ -= drop;
    }
    for (size_t i = 0; i < frames; ++i) {
        buf_[head_ * 2U] = interleaved_lr[i * 2U];
        buf_[head_ * 2U + 1U] = interleaved_lr[i * 2U + 1U];
        head_ = (head_ + 1U) % kCapacityFrames;
    }
    count_ += frames;
    if (count_ > kHighWaterFrames) {
        const size_t drop = count_ - kTrimTargetFrames;
        tail_ = (tail_ + drop) % kCapacityFrames;
        count_ -= drop;
    }
}

size_t StereoRingBuffer::pop(float* out_lr, size_t max_frames) {
    if (!out_lr || max_frames == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> g(mu_);
    const size_t got = std::min(max_frames, count_);
    for (size_t i = 0; i < got; ++i) {
        out_lr[i * 2U] = buf_[tail_ * 2U];
        out_lr[i * 2U + 1U] = buf_[tail_ * 2U + 1U];
        tail_ = (tail_ + 1U) % kCapacityFrames;
    }
    count_ -= got;
    if (got > 0) {
        last_l_ = out_lr[(got - 1U) * 2U];
        last_r_ = out_lr[(got - 1U) * 2U + 1U];
    }
    if (got < max_frames) {
        size_t fill_at = got;
        if (last_l_ != 0.0f || last_r_ != 0.0f) {
            const size_t fade = std::min<size_t>(16U, max_frames - got);
            for (size_t k = 0; k < fade; ++k) {
                const float gain = static_cast<float>(fade - 1U - k) / static_cast<float>(fade);
                out_lr[(fill_at + k) * 2U] = last_l_ * gain;
                out_lr[(fill_at + k) * 2U + 1U] = last_r_ * gain;
            }
            fill_at += fade;
            last_l_ = 0.0f;
            last_r_ = 0.0f;
        }
        if (fill_at < max_frames) {
            std::memset(out_lr + fill_at * 2U, 0, (max_frames - fill_at) * 2U * sizeof(float));
        }
    }
    return got;
}

size_t StereoRingBuffer::available() const {
    std::lock_guard<std::mutex> g(mu_);
    return count_;
}

void StereoRingBuffer::clear() {
    std::lock_guard<std::mutex> g(mu_);
    head_ = 0;
    tail_ = 0;
    count_ = 0;
    last_l_ = 0.0f;
    last_r_ = 0.0f;
}

struct WasapiOutput::WorkerState {
    StereoRingBuffer* ring = nullptr;
    std::atomic<bool> stop{false};
    std::atomic<bool> device_changed{false};
    std::atomic<bool> device_open{false};
    std::atomic<uint32_t> out_rate{0};
    std::atomic<uint32_t> out_channels{0};
    std::atomic<uint64_t> underruns{0};
    HANDLE ev = nullptr;

    mutable std::mutex info_mu;
    std::string active_id;
    std::string active_name;

    std::mutex done_mu;
    std::condition_variable done_cv;
    bool done = false;

    ~WorkerState() {
        if (ev) {
            CloseHandle(ev);
        }
    }
};

class WasapiOutput::DeviceNotificationClient final : public IMMNotificationClient {
public:
    explicit DeviceNotificationClient(std::weak_ptr<WorkerState> st) : st_(std::move(st)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        if (std::memcmp(&riid, &kIidIUnknown, sizeof(GUID)) == 0 ||
            std::memcmp(&riid, &kIidIMMNotificationClient, sizeof(GUID)) == 0) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) {
            delete this;
        }
        return r;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDefaultDeviceId) override {
        if (flow != eRender || (role != eConsole && role != eMultimedia)) {
            return S_OK;
        }
        auto st = st_.lock();
        if (!st || st->stop.load(std::memory_order_acquire)) {
            return S_OK;
        }
        const std::string new_id = wide_to_utf8(pwstrDefaultDeviceId);
        bool trigger = false;
        {
            std::lock_guard<std::mutex> lk(st->info_mu);
            if (role == eConsole && new_id != st->active_id) {
                trigger = true;
            } else if (role == eMultimedia && st->active_id.empty()) {
                trigger = true;
            }
        }
        if (trigger) {
            st->device_changed.store(true, std::memory_order_release);
            if (st->ev) {
                SetEvent(st->ev);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) override {
        auto st = st_.lock();
        if (!st || st->stop.load(std::memory_order_acquire)) {
            return S_OK;
        }
        const std::string id = wide_to_utf8(pwstrDeviceId);
        bool trigger = false;
        {
            std::lock_guard<std::mutex> lk(st->info_mu);
            if (!id.empty() && id == st->active_id && dwNewState != DEVICE_STATE_ACTIVE) {
                trigger = true;
            } else if (st->active_id.empty() && dwNewState == DEVICE_STATE_ACTIVE) {
                trigger = true;
            }
        }
        if (trigger) {
            st->device_changed.store(true, std::memory_order_release);
            if (st->ev) {
                SetEvent(st->ev);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR /*pwstrDeviceId*/) override {
        auto st = st_.lock();
        if (!st || st->stop.load(std::memory_order_acquire)) {
            return S_OK;
        }
        bool empty = false;
        {
            std::lock_guard<std::mutex> lk(st->info_mu);
            empty = st->active_id.empty();
        }
        if (empty) {
            st->device_changed.store(true, std::memory_order_release);
            if (st->ev) {
                SetEvent(st->ev);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) override {
        auto st = st_.lock();
        if (!st || st->stop.load(std::memory_order_acquire)) {
            return S_OK;
        }
        const std::string id = wide_to_utf8(pwstrDeviceId);
        bool trigger = false;
        {
            std::lock_guard<std::mutex> lk(st->info_mu);
            if (!id.empty() && id == st->active_id) {
                trigger = true;
            }
        }
        if (trigger) {
            st->device_changed.store(true, std::memory_order_release);
            if (st->ev) {
                SetEvent(st->ev);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    std::weak_ptr<WorkerState> st_;
};

WasapiOutput::~WasapiOutput() {
    stop();
}

void WasapiOutput::start(StereoRingBuffer* ring) {
    if (!ring) {
        return;
    }
    std::lock_guard<std::mutex> g(ctl_mu_);
    if (started_.load(std::memory_order_acquire)) {
        return;
    }
    state_ = std::make_shared<WorkerState>();
    state_->ring = ring;
    state_->ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    started_.store(true, std::memory_order_release);
    worker_ = std::thread([st = state_]() { run_worker(st); });
}

void WasapiOutput::request_reopen() {
    std::lock_guard<std::mutex> g(ctl_mu_);
    if (!started_.load(std::memory_order_acquire) || !state_) {
        return;
    }
    state_->device_changed.store(true, std::memory_order_release);
    if (state_->ev) {
        SetEvent(state_->ev);
    }
}

void WasapiOutput::stop() {
    std::shared_ptr<WorkerState> st;
    std::thread thr;
    {
        std::lock_guard<std::mutex> g(ctl_mu_);
        if (!started_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        st = state_;
        thr = std::move(worker_);
    }
    if (st) {
        st->stop.store(true, std::memory_order_release);
        if (st->ev) {
            SetEvent(st->ev);
        }
        std::unique_lock<std::mutex> lk(st->done_mu);
        st->done_cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return st->done; });
    }
    if (thr.joinable()) {
        if (st && st->done) {
            thr.join();
        } else {
            thr.detach();
        }
    }
    if (st) {
        last_underruns_.store(st->underruns.load(std::memory_order_acquire), std::memory_order_release);
    }
    state_.reset();
}

uint64_t WasapiOutput::underrun_count() const noexcept {
    std::lock_guard<std::mutex> g(ctl_mu_);
    if (state_) {
        return state_->underruns.load(std::memory_order_acquire);
    }
    return last_underruns_.load(std::memory_order_acquire);
}

bool WasapiOutput::is_device_open() const noexcept {
    std::lock_guard<std::mutex> g(ctl_mu_);
    return state_ && state_->device_open.load(std::memory_order_acquire);
}

std::string WasapiOutput::active_device_id() const {
    std::shared_ptr<WorkerState> st;
    {
        std::lock_guard<std::mutex> g(ctl_mu_);
        st = state_;
    }
    if (!st) {
        return {};
    }
    std::lock_guard<std::mutex> lk(st->info_mu);
    return st->active_id;
}

std::string WasapiOutput::active_device_name() const {
    std::shared_ptr<WorkerState> st;
    {
        std::lock_guard<std::mutex> g(ctl_mu_);
        st = state_;
    }
    if (!st) {
        return {};
    }
    std::lock_guard<std::mutex> lk(st->info_mu);
    return st->active_name;
}

uint32_t WasapiOutput::active_sample_rate() const noexcept {
    std::lock_guard<std::mutex> g(ctl_mu_);
    return state_ ? state_->out_rate.load(std::memory_order_acquire) : 0U;
}

uint32_t WasapiOutput::active_channels() const noexcept {
    std::lock_guard<std::mutex> g(ctl_mu_);
    return state_ ? state_->out_channels.load(std::memory_order_acquire) : 0U;
}

void WasapiOutput::run_worker(std::shared_ptr<WorkerState> st) {
    struct DoneGuard {
        std::shared_ptr<WorkerState> s;
        bool co_init = false;
        ~DoneGuard() {
            s->device_open.store(false, std::memory_order_release);
            if (co_init) {
                CoUninitialize();
            }
            std::lock_guard<std::mutex> lk(s->done_mu);
            s->done = true;
            s->done_cv.notify_all();
        }
    } guard{st, false};

    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr_co)) {
        guard.co_init = true;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator.p));
    if (FAILED(hr) || !enumerator || !st->ev) {
        log::warn("Audio: WASAPI enumerator unavailable (hr=0x%08lX), running silent",
                  static_cast<unsigned long>(hr));
        return;
    }

    ComPtr<DeviceNotificationClient> notify;
    notify.p = new DeviceNotificationClient(st);
    const bool notify_registered = SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(notify.get()));
    struct NotifyGuard {
        IMMDeviceEnumerator* en = nullptr;
        IMMNotificationClient* cl = nullptr;
        bool reg = false;
        ~NotifyGuard() {
            if (reg && en && cl) {
                en->UnregisterEndpointNotificationCallback(cl);
            }
        }
    } notify_guard{enumerator.get(), notify.get(), notify_registered};

    HRESULT last_fail_hr = S_OK;
    while (!st->stop.load(std::memory_order_acquire)) {
        st->device_changed.store(false, std::memory_order_release);

        ComPtr<IMMDevice> device;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device.p);
        const char* role_name = "eConsole";
        if (FAILED(hr) || !device) {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device.p);
            role_name = "eMultimedia";
        }

        ComPtr<IAudioClient> client;
        if (device) {
            hr = device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(&client.p));
        }
        if (!device || FAILED(hr) || !client) {
            st->device_open.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(st->info_mu);
                st->active_id.clear();
                st->active_name.clear();
            }
            if (hr != last_fail_hr) {
                log::warn("Audio: no active Windows default render endpoint (hr=0x%08lX), waiting...",
                          static_cast<unsigned long>(hr));
                last_fail_hr = hr;
            }
            WaitForSingleObject(st->ev, 250);
            continue;
        }

        const std::string dev_id = query_device_id(device.get());
        const std::string dev_name = query_device_friendly_name(device.get());
        {
            std::lock_guard<std::mutex> lk(st->info_mu);
            st->active_id = dev_id;
            st->active_name = dev_name;
        }

        constexpr REFERENCE_TIME kDuration = 400000;  // 40 ms shared-mode buffer
        const DWORD conv_flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                 AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        WAVEFORMATEX want{};
        want.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        want.nChannels = 2;
        want.nSamplesPerSec = static_cast<DWORD>(StereoRingBuffer::kSampleRate);
        want.wBitsPerSample = 32;
        want.nBlockAlign = 8;
        want.nAvgBytesPerSec = static_cast<DWORD>(StereoRingBuffer::kSampleRate * 8U);

        uint32_t out_rate = static_cast<uint32_t>(StereoRingBuffer::kSampleRate);
        uint32_t out_ch = 2;
        uint32_t out_bits = 32;
        bool out_float = true;

        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, conv_flags, kDuration, 0, &want, nullptr);
        if (FAILED(hr)) {
            WAVEFORMATEXTENSIBLE ext{};
            ext.Format = want;
            ext.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            ext.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            ext.Samples.wValidBitsPerSample = 32;
            ext.dwChannelMask = 0x3;
            ext.SubFormat = kSubtypeIeeeFloat;
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, conv_flags, kDuration, 0, &ext.Format, nullptr);
        }
        if (FAILED(hr)) {
            WAVEFORMATEX* mix_fmt = nullptr;
            hr = client->GetMixFormat(&mix_fmt);
            if (SUCCEEDED(hr) && mix_fmt && is_supported_pcm(mix_fmt)) {
                out_rate = mix_fmt->nSamplesPerSec;
                out_ch = std::max<uint32_t>(1U, mix_fmt->nChannels);
                out_bits = mix_fmt->wBitsPerSample;
                out_float = is_ext_float(mix_fmt);
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                        kDuration, 0, mix_fmt, nullptr);
            } else {
                hr = FAILED(hr) ? hr : AUDCLNT_E_UNSUPPORTED_FORMAT;
            }
            if (mix_fmt) {
                CoTaskMemFree(mix_fmt);
            }
        }

        UINT32 buf_frames = 0;
        ComPtr<IAudioRenderClient> render;
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(st->ev);
        if (SUCCEEDED(hr)) hr = client->GetBufferSize(&buf_frames);
        if (SUCCEEDED(hr)) hr = client->GetService(kIidIAudioRenderClient, reinterpret_cast<void**>(&render.p));
        if (FAILED(hr) || !render || buf_frames == 0) {
            st->device_open.store(false, std::memory_order_release);
            if (hr != last_fail_hr) {
                log::warn("Audio: WASAPI setup failed on '%s' (hr=0x%08lX), retrying...",
                          dev_name.c_str(), static_cast<unsigned long>(hr));
                last_fail_hr = hr;
            }
            WaitForSingleObject(st->ev, 250);
            continue;
        }

        BYTE* init_dst = nullptr;
        if (SUCCEEDED(render->GetBuffer(buf_frames, &init_dst)) && init_dst) {
            std::memset(init_dst, 0, static_cast<size_t>(buf_frames) * out_ch * (out_bits / 8U));
            render->ReleaseBuffer(buf_frames, AUDCLNT_BUFFERFLAGS_SILENT);
        }
        hr = client->Start();
        if (FAILED(hr)) {
            st->device_open.store(false, std::memory_order_release);
            if (hr != last_fail_hr) {
                log::warn("Audio: WASAPI Start failed on '%s' (hr=0x%08lX), retrying...",
                          dev_name.c_str(), static_cast<unsigned long>(hr));
                last_fail_hr = hr;
            }
            WaitForSingleObject(st->ev, 250);
            continue;
        }

        last_fail_hr = S_OK;
        st->out_rate.store(out_rate, std::memory_order_release);
        st->out_channels.store(out_ch, std::memory_order_release);
        st->device_open.store(true, std::memory_order_release);
        log::info("Audio: WASAPI default (%s) '%s' — %u Hz, %u ch, %s%u, buffer %u frames",
                  role_name, dev_name.c_str(), out_rate, out_ch, out_float ? "f" : "s", out_bits, buf_frames);

        std::vector<float> tmp_lr(static_cast<size_t>(buf_frames) * 2U + 64U, 0.0f);
        std::vector<float> rs_fifo;
        std::vector<float> resamp_lr;
        if (out_rate != StereoRingBuffer::kSampleRate) {
            resamp_lr.resize(static_cast<size_t>(buf_frames) * 2U + 16U, 0.0f);
        }
        const std::string dump_dir = audio_diag::dump_dir();
        const size_t max_dump_floats = static_cast<size_t>(out_rate) * 10U * 2U;
        std::vector<float> dump_wasapi_lr;
        if (!dump_dir.empty()) {
            dump_wasapi_lr.reserve(std::min<size_t>(max_dump_floats, static_cast<size_t>(out_rate) * 4U * 2U));
        }

        double rs_phase = 0.0;
        float prev_l = 0.0f, prev_r = 0.0f, cur_l = 0.0f, cur_r = 0.0f;
        bool has_rs = false;
        bool primed = false;
        bool invalidated = false;

        while (!st->stop.load(std::memory_order_acquire)) {
            if (st->device_changed.load(std::memory_order_acquire)) {
                break;
            }
            WaitForSingleObject(st->ev, 20);
            if (st->stop.load(std::memory_order_acquire) ||
                st->device_changed.load(std::memory_order_acquire)) {
                break;
            }
            UINT32 pad = 0;
            hr = client->GetCurrentPadding(&pad);
            if (FAILED(hr)) {
                invalidated = true;
                break;
            }
            if (pad >= buf_frames) {
                continue;
            }
            const UINT32 avail = buf_frames - pad;

            if (!primed) {
                if (st->ring->available() >= 1024U) {
                    primed = true;
                } else {
                    if (pad < buf_frames / 2U) {
                        BYTE* sil_dst = nullptr;
                        if (SUCCEEDED(render->GetBuffer(avail, &sil_dst))) {
                            render->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
                        }
                    }
                    continue;
                }
            }

            BYTE* dst = nullptr;
            UINT32 write_frames = 0U;
            bool is_underrun_fade = false;
            const float* src_lr = nullptr;

            if (out_rate == StereoRingBuffer::kSampleRate) {
                const size_t ring_avail = st->ring->available();
                if (ring_avail == 0U) {
                    if (pad >= 256U) {
                        continue;
                    }
                    write_frames = avail;
                    hr = render->GetBuffer(write_frames, &dst);
                    if (FAILED(hr)) {
                        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                            invalidated = true;
                            break;
                        }
                        continue;
                    }
                    if (tmp_lr.size() < static_cast<size_t>(write_frames) * 2U) {
                        tmp_lr.resize(static_cast<size_t>(write_frames) * 2U);
                    }
                    st->ring->pop(tmp_lr.data(), write_frames);
                    src_lr = tmp_lr.data();
                    st->underruns.fetch_add(1, std::memory_order_relaxed);
                    primed = false;
                    is_underrun_fade = true;
                } else {
                    write_frames = std::min<UINT32>(avail, static_cast<UINT32>(ring_avail));
                    hr = render->GetBuffer(write_frames, &dst);
                    if (FAILED(hr)) {
                        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                            invalidated = true;
                            break;
                        }
                        continue;
                    }
                    if (tmp_lr.size() < static_cast<size_t>(write_frames) * 2U) {
                        tmp_lr.resize(static_cast<size_t>(write_frames) * 2U);
                    }
                    st->ring->pop(tmp_lr.data(), write_frames);
                    src_lr = tmp_lr.data();
                }
            } else {
                const double ratio =
                    static_cast<double>(StereoRingBuffer::kSampleRate) / static_cast<double>(out_rate);
                const size_t total_in = (rs_fifo.size() / 2U) + st->ring->available();
                const size_t init_need = has_rs ? 0U : 1U;
                const size_t avail_pulls = (total_in > init_need) ? (total_in - init_need) : 0U;
                UINT32 producible = 0U;
                if (avail_pulls > 0U && static_cast<double>(avail_pulls) > rs_phase) {
                    const double max_n = std::floor((static_cast<double>(avail_pulls) - rs_phase) / ratio);
                    if (max_n >= 1.0) {
                        producible = static_cast<UINT32>(std::min<double>(max_n, static_cast<double>(avail)));
                    }
                }
                if (producible == 0U) {
                    if (pad >= 256U) {
                        continue;
                    }
                    write_frames = avail;
                    hr = render->GetBuffer(write_frames, &dst);
                    if (FAILED(hr)) {
                        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                            invalidated = true;
                            break;
                        }
                        continue;
                    }
                    if (resamp_lr.size() < static_cast<size_t>(write_frames) * 2U) {
                        resamp_lr.resize(static_cast<size_t>(write_frames) * 2U);
                    }
                    std::memset(resamp_lr.data(), 0, static_cast<size_t>(write_frames) * 2U * sizeof(float));
                    prev_l = prev_r = cur_l = cur_r = 0.0f;
                    has_rs = false;
                    rs_phase = 0.0;
                    rs_fifo.clear();
                    src_lr = resamp_lr.data();
                    st->underruns.fetch_add(1, std::memory_order_relaxed);
                    primed = false;
                    is_underrun_fade = true;
                } else {
                    write_frames = producible;
                    hr = render->GetBuffer(write_frames, &dst);
                    if (FAILED(hr)) {
                        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                            invalidated = true;
                            break;
                        }
                        continue;
                    }
                    if (resamp_lr.size() < static_cast<size_t>(write_frames) * 2U) {
                        resamp_lr.resize(static_cast<size_t>(write_frames) * 2U);
                    }
                    const size_t need =
                        init_need + static_cast<size_t>(std::floor(rs_phase + ratio * write_frames)) + 1U;
                    const size_t have_frames = rs_fifo.size() / 2U;
                    if (have_frames < need) {
                        const size_t can_fetch = std::min(need - have_frames, st->ring->available());
                        if (can_fetch > 0U) {
                            if (tmp_lr.size() < can_fetch * 2U) {
                                tmp_lr.resize(can_fetch * 2U);
                            }
                            const size_t got = st->ring->pop(tmp_lr.data(), can_fetch);
                            rs_fifo.insert(rs_fifo.end(), tmp_lr.data(), tmp_lr.data() + got * 2U);
                        }
                    }
                    size_t consumed = 0;
                    const size_t fifo_frames = rs_fifo.size() / 2U;
                    auto pull = [&]() {
                        prev_l = cur_l;
                        prev_r = cur_r;
                        if (consumed < fifo_frames) {
                            cur_l = rs_fifo[consumed * 2U];
                            cur_r = rs_fifo[consumed * 2U + 1U];
                            ++consumed;
                        } else {
                            cur_l = 0.0f;
                            cur_r = 0.0f;
                        }
                        has_rs = true;
                    };
                    if (!has_rs) {
                        pull();
                    }
                    for (UINT32 i = 0; i < write_frames; ++i) {
                        while (rs_phase >= 1.0) {
                            pull();
                            rs_phase -= 1.0;
                        }
                        const float t = static_cast<float>(rs_phase);
                        resamp_lr[i * 2U] = prev_l + (cur_l - prev_l) * t;
                        resamp_lr[i * 2U + 1U] = prev_r + (cur_r - prev_r) * t;
                        rs_phase += ratio;
                    }
                    if (consumed > 0) {
                        rs_fifo.erase(rs_fifo.begin(),
                                      rs_fifo.begin() + static_cast<std::ptrdiff_t>(consumed * 2U));
                    }
                    src_lr = resamp_lr.data();
                }
            }

            if (!dump_dir.empty() && !is_underrun_fade && dump_wasapi_lr.size() < max_dump_floats) {
                const size_t room_floats = max_dump_floats - dump_wasapi_lr.size();
                const size_t take_floats = std::min(room_floats, static_cast<size_t>(write_frames) * 2U);
                dump_wasapi_lr.insert(dump_wasapi_lr.end(), src_lr, src_lr + take_floats);
            }

            if (out_float) {
                auto* out = reinterpret_cast<float*>(dst);
                for (UINT32 i = 0; i < write_frames; ++i) {
                    const float l = src_lr[i * 2U];
                    const float r = src_lr[i * 2U + 1U];
                    if (out_ch == 1U) {
                        out[i] = (l + r) * 0.5f;
                    } else {
                        out[i * out_ch + 0U] = l;
                        out[i * out_ch + 1U] = r;
                        for (uint32_t ch = 2U; ch < out_ch; ++ch) {
                            out[i * out_ch + ch] = 0.0f;
                        }
                    }
                }
            } else if (out_bits == 16U) {
                auto* out = reinterpret_cast<int16_t*>(dst);
                for (UINT32 i = 0; i < write_frames; ++i) {
                    const float l = std::clamp(src_lr[i * 2U], -1.0f, 1.0f);
                    const float r = std::clamp(src_lr[i * 2U + 1U], -1.0f, 1.0f);
                    const auto sl = static_cast<int16_t>(std::lrintf(l * 32767.0f));
                    const auto sr = static_cast<int16_t>(std::lrintf(r * 32767.0f));
                    if (out_ch == 1U) {
                        out[i] = static_cast<int16_t>((static_cast<int>(sl) + sr) / 2);
                    } else {
                        out[i * out_ch + 0U] = sl;
                        out[i * out_ch + 1U] = sr;
                        for (uint32_t ch = 2U; ch < out_ch; ++ch) {
                            out[i * out_ch + ch] = 0;
                        }
                    }
                }
            } else {
                auto* out = reinterpret_cast<int32_t*>(dst);
                for (UINT32 i = 0; i < write_frames; ++i) {
                    const double l = std::clamp<double>(src_lr[i * 2U], -1.0, 1.0);
                    const double r = std::clamp<double>(src_lr[i * 2U + 1U], -1.0, 1.0);
                    const auto sl = static_cast<int32_t>(l * 2147483647.0);
                    const auto sr = static_cast<int32_t>(r * 2147483647.0);
                    if (out_ch == 1U) {
                        out[i] = static_cast<int32_t>((static_cast<int64_t>(sl) + sr) / 2);
                    } else {
                        out[i * out_ch + 0U] = sl;
                        out[i * out_ch + 1U] = sr;
                        for (uint32_t ch = 2U; ch < out_ch; ++ch) {
                            out[i * out_ch + ch] = 0;
                        }
                    }
                }
            }

            render->ReleaseBuffer(write_frames, 0);
        }

        if (!dump_dir.empty() && !dump_wasapi_lr.empty()) {
            const std::filesystem::path out_wav = std::filesystem::path(dump_dir) / "pre_wasapi_out.wav";
            audio_diag::write_pcm16_wav(out_wav.string(), out_rate, dump_wasapi_lr);
            log::info("[AUDIO-DIAG] pre_wasapi_out.wav: %zu frames @ %u Hz, underruns=%llu",
                      dump_wasapi_lr.size() / 2U, out_rate,
                      static_cast<unsigned long long>(st->underruns.load(std::memory_order_acquire)));
        }

        client->Stop();
        st->device_open.store(false, std::memory_order_release);
        if (invalidated && !st->stop.load(std::memory_order_acquire)) {
            WaitForSingleObject(st->ev, 50);
        }
    }
}

}  // namespace wakfu
