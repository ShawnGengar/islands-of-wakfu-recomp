#pragma once

#include "config/wakfu_config.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <windows.h>

namespace wakfu {

class InputManager;

class Win32Window {
public:
    Win32Window() = default;
    ~Win32Window();

    Win32Window(const Win32Window&) = delete;
    Win32Window& operator=(const Win32Window&) = delete;

    bool initialize(uint32_t client_width = 1280,
                    uint32_t client_height = 720,
                    bool visible = true,
                    bool no_activate = false,
                    const wchar_t* title = L"Islands of Wakfu [wakfu-recomp]",
                    WindowDisplayMode display_mode = WindowDisplayMode::Windowed);
    void shutdown();

    void set_on_close(std::function<void()> cb);
    void set_input_manager(InputManager* input) noexcept {
        input_.store(input, std::memory_order_release);
    }

    void request_display_mode(WindowDisplayMode mode);

    HWND hwnd() const noexcept { return hwnd_; }
    HINSTANCE hinstance() const noexcept { return hinstance_; }
    bool is_closed() const noexcept { return closed_.load(std::memory_order_acquire); }
    bool is_focused() const noexcept { return focused_.load(std::memory_order_acquire); }
    bool is_minimized() const noexcept { return minimized_.load(std::memory_order_acquire); }
    WindowDisplayMode display_mode() const noexcept {
        return display_mode_.load(std::memory_order_acquire);
    }
    uint32_t width() const noexcept { return width_.load(std::memory_order_acquire); }
    uint32_t height() const noexcept { return height_.load(std::memory_order_acquire); }

    static constexpr UINT kMsgCaptureNow = WM_APP + 2;
    static constexpr UINT kMsgSetDisplayMode = WM_APP + 3;

    bool consume_resize(uint32_t& out_width, uint32_t& out_height) noexcept {
        if (!resize_pending_.exchange(false, std::memory_order_acq_rel)) {
            return false;
        }
        out_width = width_.load(std::memory_order_acquire);
        out_height = height_.load(std::memory_order_acquire);
        return true;
    }

    bool consume_capture_request() noexcept {
        return capture_requested_.exchange(false, std::memory_order_acq_rel);
    }

    bool consume_fps_toggle() noexcept {
        return toggle_fps_requested_.exchange(false, std::memory_order_acq_rel);
    }

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    void thread_main(uint32_t req_w,
                     uint32_t req_h,
                     bool visible,
                     bool no_activate,
                     std::wstring title,
                     WindowDisplayMode init_mode);
    void apply_display_mode_on_ui_thread(WindowDisplayMode target_mode);

    std::thread ui_thread_;
    std::mutex init_mutex_;
    std::condition_variable init_cv_;
    bool init_done_ = false;
    bool init_ok_ = false;

    HWND hwnd_ = nullptr;
    HINSTANCE hinstance_ = nullptr;
    DWORD ui_thread_id_ = 0;

    bool visible_ = true;
    uint32_t configured_windowed_w_ = 1280;
    uint32_t configured_windowed_h_ = 720;
    WINDOWPLACEMENT saved_windowed_placement_{sizeof(WINDOWPLACEMENT)};
    bool has_saved_placement_ = false;

    std::atomic<uint32_t> width_{1280};
    std::atomic<uint32_t> height_{720};
    std::atomic<bool> resize_pending_{false};
    std::atomic<bool> capture_requested_{false};
    std::atomic<bool> toggle_fps_requested_{false};
    std::atomic<bool> closed_{false};
    std::atomic<bool> focused_{true};
    std::atomic<bool> minimized_{false};
    std::atomic<WindowDisplayMode> display_mode_{WindowDisplayMode::Windowed};

    std::mutex cb_mutex_;
    std::function<void()> on_close_;
    std::atomic<InputManager*> input_{nullptr};
};

}  // namespace wakfu
