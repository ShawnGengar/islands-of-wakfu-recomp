#include "gpu/win32_window.h"

#include "input/input_manager.h"
#include "runtime/log.h"

#include <algorithm>
#include <string>

namespace wakfu {

namespace {
constexpr UINT kMsgShutdown = WM_APP + 1;
constexpr wchar_t kWndClassName[] = L"WakfuRecompWindowClass";

RECT centered_window_rect(uint32_t client_w, uint32_t client_h, DWORD style, const RECT& work_area) noexcept {
    RECT rc{0, 0, static_cast<LONG>(client_w), static_cast<LONG>(client_h)};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    const LONG total_w = rc.right - rc.left;
    const LONG total_h = rc.bottom - rc.top;
    const LONG work_w = work_area.right - work_area.left;
    const LONG work_h = work_area.bottom - work_area.top;
    const LONG x = work_area.left + std::max<LONG>(0, (work_w - total_w) / 2);
    const LONG y = work_area.top + std::max<LONG>(0, (work_h - total_h) / 2);
    return RECT{x, y, x + total_w, y + total_h};
}
}  // namespace

Win32Window::~Win32Window() {
    shutdown();
}

void Win32Window::set_on_close(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    on_close_ = std::move(cb);
}

void Win32Window::request_display_mode(WindowDisplayMode mode) {
    HWND target = hwnd_;
    if (target != nullptr) {
        PostMessageW(target, kMsgSetDisplayMode, static_cast<WPARAM>(mode), 0);
    }
}

bool Win32Window::initialize(uint32_t client_width,
                             uint32_t client_height,
                             bool visible,
                             bool no_activate,
                             const wchar_t* title,
                             WindowDisplayMode display_mode) {
    if (hwnd_ != nullptr) {
        return true;
    }

    closed_.store(false, std::memory_order_release);
    resize_pending_.store(false, std::memory_order_release);
    capture_requested_.store(false, std::memory_order_release);
    minimized_.store(false, std::memory_order_release);
    focused_.store(visible && !no_activate, std::memory_order_release);
    display_mode_.store(display_mode, std::memory_order_release);

    visible_ = visible;
    configured_windowed_w_ = client_width ? client_width : 1280U;
    configured_windowed_h_ = client_height ? client_height : 720U;
    has_saved_placement_ = false;
    width_.store(configured_windowed_w_, std::memory_order_release);
    height_.store(configured_windowed_h_, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(init_mutex_);
        init_done_ = false;
        init_ok_ = false;
    }

    std::wstring title_str = title ? title : L"Islands of Wakfu [wakfu-recomp]";
    ui_thread_ = std::thread([this, visible, no_activate, display_mode,
                              title_str = std::move(title_str)]() {
        thread_main(configured_windowed_w_, configured_windowed_h_, visible, no_activate, title_str, display_mode);
    });

    std::unique_lock<std::mutex> lock(init_mutex_);
    init_cv_.wait(lock, [this]() { return init_done_; });
    return init_ok_;
}

void Win32Window::shutdown() {
    HWND target = hwnd_;
    if (target != nullptr) {
        PostMessageW(target, kMsgShutdown, 0, 0);
    } else if (ui_thread_id_ != 0) {
        PostThreadMessageW(ui_thread_id_, WM_QUIT, 0, 0);
    }
    if (ui_thread_.joinable()) {
        ui_thread_.join();
    }
    hwnd_ = nullptr;
    ui_thread_id_ = 0;
}

void Win32Window::apply_display_mode_on_ui_thread(WindowDisplayMode target_mode) {
    if (!hwnd_) {
        return;
    }
    const WindowDisplayMode prev_mode = display_mode_.load(std::memory_order_acquire);
    if (prev_mode == WindowDisplayMode::Windowed && target_mode != WindowDisplayMode::Windowed) {
        saved_windowed_placement_.length = sizeof(WINDOWPLACEMENT);
        has_saved_placement_ = (GetWindowPlacement(hwnd_, &saved_windowed_placement_) != FALSE);
    }

    display_mode_.store(target_mode, std::memory_order_release);
    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }

    const UINT vis_flag = visible_ ? SWP_SHOWWINDOW : SWP_HIDEWINDOW;
    if (target_mode == WindowDisplayMode::Borderless || target_mode == WindowDisplayMode::Fullscreen) {
        const LONG_PTR cur_style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
        SetWindowLongPtrW(hwnd_, GWL_STYLE,
                          (cur_style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW)) | WS_POPUP);
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, WS_EX_APPWINDOW);
        SetWindowPos(hwnd_, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER | vis_flag);
    } else {
        const LONG_PTR cur_style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
        SetWindowLongPtrW(hwnd_, GWL_STYLE,
                          (cur_style & ~static_cast<LONG_PTR>(WS_POPUP)) | WS_OVERLAPPEDWINDOW);
        if (has_saved_placement_) {
            SetWindowPlacement(hwnd_, &saved_windowed_placement_);
            SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | vis_flag);
        } else {
            const RECT wr = centered_window_rect(configured_windowed_w_, configured_windowed_h_,
                                                 WS_OVERLAPPEDWINDOW, mi.rcWork);
            SetWindowPos(hwnd_, nullptr, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
                         SWP_NOZORDER | SWP_FRAMECHANGED | vis_flag);
        }
    }

    RECT client_rc{};
    if (GetClientRect(hwnd_, &client_rc)) {
        const uint32_t nw = static_cast<uint32_t>(std::max<LONG>(0, client_rc.right - client_rc.left));
        const uint32_t nh = static_cast<uint32_t>(std::max<LONG>(0, client_rc.bottom - client_rc.top));
        if (nw > 0 && nh > 0) {
            width_.store(nw, std::memory_order_release);
            height_.store(nh, std::memory_order_release);
            minimized_.store(false, std::memory_order_release);
            resize_pending_.store(true, std::memory_order_release);
        }
    }
}

void Win32Window::thread_main(uint32_t req_w,
                              uint32_t req_h,
                              bool visible,
                              bool no_activate,
                              std::wstring title,
                              WindowDisplayMode init_mode) {
    ui_thread_id_ = GetCurrentThreadId();
    hinstance_ = GetModuleHandleW(nullptr);

    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using SetDpiCtxFn = BOOL(WINAPI*)(HANDLE);
        if (auto fn = reinterpret_cast<SetDpiCtxFn>(
                reinterpret_cast<void*>(GetProcAddress(u32, "SetProcessDpiAwarenessContext")))) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = ((DPI_AWARENESS_CONTEXT)-4)
            fn(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));
        }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &Win32Window::wnd_proc;
    wc.hInstance = hinstance_;
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(32512)));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kWndClassName;
    RegisterClassExW(&wc);

    POINT pt{0, 0};
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }

    const bool start_popup =
        (init_mode == WindowDisplayMode::Borderless || init_mode == WindowDisplayMode::Fullscreen);
    const DWORD style = start_popup ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    const DWORD ex_style = start_popup ? WS_EX_APPWINDOW : 0U;
    const RECT wr = start_popup
                        ? mi.rcMonitor
                        : centered_window_rect(req_w, req_h, style, mi.rcWork);

    HWND wnd = CreateWindowExW(
        ex_style,
        kWndClassName,
        title.c_str(),
        style,
        wr.left,
        wr.top,
        wr.right - wr.left,
        wr.bottom - wr.top,
        nullptr,
        nullptr,
        hinstance_,
        this);

    if (wnd != nullptr) {
        RECT crc{};
        if (GetClientRect(wnd, &crc)) {
            const uint32_t cw = static_cast<uint32_t>(std::max<LONG>(1, crc.right - crc.left));
            const uint32_t ch = static_cast<uint32_t>(std::max<LONG>(1, crc.bottom - crc.top));
            width_.store(cw, std::memory_order_release);
            height_.store(ch, std::memory_order_release);
        }
    }

    {
        std::lock_guard<std::mutex> lock(init_mutex_);
        hwnd_ = wnd;
        init_ok_ = (wnd != nullptr);
        init_done_ = true;
    }
    init_cv_.notify_all();

    if (!wnd) {
        log::error("Win32Window: CreateWindowExW failed (err=%lu)", GetLastError());
        return;
    }

    if (visible) {
        ShowWindow(wnd, no_activate ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
        UpdateWindow(wnd);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    hwnd_ = nullptr;
}

LRESULT CALLBACK Win32Window::wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    auto* self = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) {
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        // Alt+Enter toggles Fullscreen <-> Windowed without forwarding Enter as a button press.
        if (msg == WM_SYSKEYDOWN && wparam == VK_RETURN && (lparam & (1LL << 29)) != 0) {
            if ((lparam & (1LL << 30)) == 0) {
                const WindowDisplayMode cur = self->display_mode_.load(std::memory_order_acquire);
                const WindowDisplayMode next =
                    (cur == WindowDisplayMode::Windowed) ? WindowDisplayMode::Fullscreen
                                                         : WindowDisplayMode::Windowed;
                self->apply_display_mode_on_ui_thread(next);
            }
            return 0;
        }
        // F3 toggles the in-game FPS counter overlay cleanly.
        if (msg == WM_KEYDOWN && wparam == VK_F3) {
            if ((lparam & (1LL << 30)) == 0) {
                self->toggle_fps_requested_.store(true, std::memory_order_release);
            }
            return 0;
        }
        if (auto* inp = self->input_.load(std::memory_order_acquire)) {
            inp->on_key_event(static_cast<uint32_t>(wparam & 0xFFU), true);
        }
        if (msg == WM_SYSKEYDOWN && wparam == VK_F4) {
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        return 0;
    }
    case WM_SYSCHAR:
        if (wparam == VK_RETURN) {
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        if (auto* inp = self->input_.load(std::memory_order_acquire)) {
            inp->on_key_event(static_cast<uint32_t>(wparam & 0xFFU), false);
        }
        return 0;
    }
    case WM_SETFOCUS:
        self->focused_.store(true, std::memory_order_release);
        return 0;
    case WM_KILLFOCUS: {
        self->focused_.store(false, std::memory_order_release);
        if (auto* inp = self->input_.load(std::memory_order_acquire)) {
            inp->clear_keyboard();
        }
        return 0;
    }
    case WM_ACTIVATEAPP:
        self->focused_.store(wparam != FALSE, std::memory_order_release);
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    case WM_SIZE: {
        const uint32_t nw = static_cast<uint32_t>(LOWORD(lparam));
        const uint32_t nh = static_cast<uint32_t>(HIWORD(lparam));
        const bool is_min = (wparam == SIZE_MINIMIZED || nw == 0 || nh == 0);
        self->minimized_.store(is_min, std::memory_order_release);
        if (!is_min) {
            self->width_.store(nw, std::memory_order_release);
            self->height_.store(nh, std::memory_order_release);
            self->resize_pending_.store(true, std::memory_order_release);
        }
        return 0;
    }
    case Win32Window::kMsgSetDisplayMode: {
        const uint32_t raw_m = static_cast<uint32_t>(wparam);
        if (raw_m <= static_cast<uint32_t>(WindowDisplayMode::Fullscreen)) {
            self->apply_display_mode_on_ui_thread(static_cast<WindowDisplayMode>(raw_m));
        }
        return 0;
    }
    case WM_CLOSE: {
        self->closed_.store(true, std::memory_order_release);
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(self->cb_mutex_);
            cb = self->on_close_;
        }
        if (cb) {
            cb();
        }
        DestroyWindow(hwnd);
        return 0;
    }
    case kMsgShutdown:
        DestroyWindow(hwnd);
        return 0;
    case Win32Window::kMsgCaptureNow:
        self->capture_requested_.store(true, std::memory_order_release);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

}  // namespace wakfu
