#include "input/input_manager.h"

#include "input/control_bindings.h"
#include "runtime/log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <windows.h>

namespace wakfu {

namespace {

#pragma pack(push, 1)
struct WinXInputGamepad {
    uint16_t wButtons;
    uint8_t bLeftTrigger;
    uint8_t bRightTrigger;
    int16_t sThumbLX;
    int16_t sThumbLY;
    int16_t sThumbRX;
    int16_t sThumbRY;
};

struct WinXInputState {
    uint32_t dwPacketNumber;
    WinXInputGamepad Gamepad;
};

struct WinXInputVibration {
    uint16_t wLeftMotorSpeed;
    uint16_t wRightMotorSpeed;
};

struct WinXInputCapabilities {
    uint8_t Type;
    uint8_t SubType;
    uint16_t Flags;
    WinXInputGamepad Gamepad;
    WinXInputVibration Vibration;
};
#pragma pack(pop)

using FnXInputGetState = DWORD(WINAPI*)(DWORD, WinXInputState*);
using FnXInputSetState = DWORD(WINAPI*)(DWORD, WinXInputVibration*);
using FnXInputGetCaps = DWORD(WINAPI*)(DWORD, DWORD, WinXInputCapabilities*);

constexpr auto kDisconnectedProbeInterval = std::chrono::milliseconds(500);
constexpr auto kRepeatInitialDelay = std::chrono::milliseconds(400);
constexpr auto kRepeatPeriod = std::chrono::milliseconds(100);
constexpr size_t kMaxQueuedKeystrokes = 64;

constexpr int16_t kStickDigitalThreshold = 16384;
constexpr uint8_t kTriggerDigitalThreshold = 30;

constexpr uint16_t kControlToXvk[] = {
    xvk::kPadA,
    xvk::kPadB,
    xvk::kPadX,
    xvk::kPadY,
    xvk::kPadRShoulder,
    xvk::kPadLShoulder,
    xvk::kPadLTrigger,
    xvk::kPadRTrigger,
    xvk::kPadDpadUp,
    xvk::kPadDpadDown,
    xvk::kPadDpadLeft,
    xvk::kPadDpadRight,
    xvk::kPadStart,
    xvk::kPadBack,
    xvk::kPadLThumbPress,
    xvk::kPadRThumbPress,
    xvk::kPadLThumbUp,
    xvk::kPadLThumbDown,
    xvk::kPadLThumbRight,
    xvk::kPadLThumbLeft,
};

bool gamepad_equal(const GuestGamepad& a, const GuestGamepad& b) noexcept {
    return a.buttons == b.buttons &&
           a.left_trigger == b.left_trigger &&
           a.right_trigger == b.right_trigger &&
           a.thumb_lx == b.thumb_lx &&
           a.thumb_ly == b.thumb_ly &&
           a.thumb_rx == b.thumb_rx &&
           a.thumb_ry == b.thumb_ry;
}

int16_t merge_axis(int16_t a, int16_t b) noexcept {
    const int32_t mag_a = std::abs(static_cast<int32_t>(a));
    const int32_t mag_b = std::abs(static_cast<int32_t>(b));
    return (mag_b > mag_a) ? b : a;
}

bool eval_digital_control(const GuestGamepad& g, size_t idx) noexcept {
    switch (idx) {
    case 0: return (g.buttons & xbtn::kA) != 0;
    case 1: return (g.buttons & xbtn::kB) != 0;
    case 2: return (g.buttons & xbtn::kX) != 0;
    case 3: return (g.buttons & xbtn::kY) != 0;
    case 4: return (g.buttons & xbtn::kRightShoulder) != 0;
    case 5: return (g.buttons & xbtn::kLeftShoulder) != 0;
    case 6: return g.left_trigger >= kTriggerDigitalThreshold;
    case 7: return g.right_trigger >= kTriggerDigitalThreshold;
    case 8: return (g.buttons & xbtn::kDpadUp) != 0;
    case 9: return (g.buttons & xbtn::kDpadDown) != 0;
    case 10: return (g.buttons & xbtn::kDpadLeft) != 0;
    case 11: return (g.buttons & xbtn::kDpadRight) != 0;
    case 12: return (g.buttons & xbtn::kStart) != 0;
    case 13: return (g.buttons & xbtn::kBack) != 0;
    case 14: return (g.buttons & xbtn::kLeftThumb) != 0;
    case 15: return (g.buttons & xbtn::kRightThumb) != 0;
    case 16: return g.thumb_ly >= kStickDigitalThreshold;
    case 17: return g.thumb_ly <= -kStickDigitalThreshold;
    case 18: return g.thumb_lx >= kStickDigitalThreshold;
    case 19: return g.thumb_lx <= -kStickDigitalThreshold;
    default: return false;
    }
}

void push_keystroke_bounded(std::deque<GuestKeystroke>& q, const GuestKeystroke& ks) {
    if (q.size() >= kMaxQueuedKeystrokes) {
        q.pop_front();
    }
    q.push_back(ks);
}

}  // namespace

InputManager::InputManager() = default;

InputManager::~InputManager() {
    shutdown();
}

bool InputManager::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    keys_.fill(false);
    keystroke_queue_.clear();
    for (auto& p : ports_) {
        p = PortState{};
    }
    ports_[0].merged_connected = true;

    if (xinput_dll_ == nullptr && xinput_enabled_) {
        const wchar_t* const kDllCandidates[] = {
            L"xinput1_4.dll",
            L"xinput1_3.dll",
            L"xinput9_1_0.dll",
        };
        for (const wchar_t* name : kDllCandidates) {
            HMODULE mod = LoadLibraryW(name);
            if (mod != nullptr) {
                auto p_get = reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetState"));
                auto p_set = reinterpret_cast<void*>(GetProcAddress(mod, "XInputSetState"));
                auto p_caps = reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetCapabilities"));
                if (p_get != nullptr) {
                    xinput_dll_ = mod;
                    fn_get_state_ = p_get;
                    fn_set_state_ = p_set;
                    fn_get_caps_ = p_caps;
                    break;
                }
                FreeLibrary(mod);
            }
        }
    }
    return true;
}

void InputManager::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fn_set_state_ != nullptr) {
        auto fn = reinterpret_cast<FnXInputSetState>(fn_set_state_);
        for (uint32_t i = 0; i < kMaxUsers; ++i) {
            if (ports_[i].hw_connected) {
                WinXInputVibration zero{0, 0};
                fn(i, &zero);
            }
        }
    }
    if (xinput_dll_ != nullptr) {
        FreeLibrary(static_cast<HMODULE>(xinput_dll_));
        xinput_dll_ = nullptr;
    }
    fn_get_state_ = nullptr;
    fn_set_state_ = nullptr;
    fn_get_caps_ = nullptr;
    keys_.fill(false);
    keystroke_queue_.clear();
}

void InputManager::on_key_event(uint32_t vk, bool down) {
    if (vk >= keys_.size()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (keys_[vk] == down) {
        return;
    }
    keys_[vk] = down;
    refresh_port_locked(0, std::chrono::steady_clock::now());
}

void InputManager::clear_keyboard() {
    std::lock_guard<std::mutex> lock(mutex_);
    keys_.fill(false);
    refresh_port_locked(0, std::chrono::steady_clock::now());
}

void InputManager::set_synthetic_pad(uint32_t user_idx, bool connected, const GuestGamepad& pad) {
    if (user_idx >= kMaxUsers) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ports_[user_idx].synthetic_override = true;
    ports_[user_idx].synthetic_connected = connected;
    ports_[user_idx].synthetic_pad = pad;
    refresh_port_locked(user_idx, std::chrono::steady_clock::now());
}

void InputManager::clear_synthetic_pad(uint32_t user_idx) {
    if (user_idx >= kMaxUsers) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ports_[user_idx].synthetic_override = false;
    ports_[user_idx].synthetic_connected = false;
    ports_[user_idx].synthetic_pad = GuestGamepad{};
    refresh_port_locked(user_idx, std::chrono::steady_clock::now());
}

void InputManager::set_xinput_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    xinput_enabled_ = enabled;
}

GuestGamepad InputManager::build_keyboard_gamepad_locked() const noexcept {
    GuestGamepad g{};

    // WASD -> Left Analog Stick
    const bool w = keys_[keybind::kMoveUp];
    const bool s = keys_[keybind::kMoveDown];
    const bool a = keys_[keybind::kMoveLeft];
    const bool d = keys_[keybind::kMoveRight];
    if (w && !s) {
        g.thumb_ly = 32767;
    } else if (s && !w) {
        g.thumb_ly = -32768;
    }
    if (d && !a) {
        g.thumb_lx = 32767;
    } else if (a && !d) {
        g.thumb_lx = -32768;
    }

    // Arrows -> D-pad
    if (keys_[keybind::kDpadUp]) g.buttons |= xbtn::kDpadUp;
    if (keys_[keybind::kDpadDown]) g.buttons |= xbtn::kDpadDown;
    if (keys_[keybind::kDpadLeft]) g.buttons |= xbtn::kDpadLeft;
    if (keys_[keybind::kDpadRight]) g.buttons |= xbtn::kDpadRight;

    // Face & Shoulder & Triggers & System buttons
    if (keys_[keybind::kBtnAPrimary] || keys_[keybind::kBtnAAlt]) g.buttons |= xbtn::kA;
    if (keys_[keybind::kBtnBPrimary] || keys_[keybind::kBtnBAlt]) g.buttons |= xbtn::kB;
    if (keys_[keybind::kBtnX]) g.buttons |= xbtn::kX;
    if (keys_[keybind::kBtnY]) g.buttons |= xbtn::kY;
    if (keys_[keybind::kShoulderL]) g.buttons |= xbtn::kLeftShoulder;
    if (keys_[keybind::kShoulderR]) g.buttons |= xbtn::kRightShoulder;
    if (keys_[keybind::kTriggerLPrimary] || keys_[keybind::kTriggerLAlt] || keys_[keybind::kTriggerLShift]) {
        g.left_trigger = 255U;
    }
    if (keys_[keybind::kTriggerR]) {
        g.right_trigger = 255U;
    }
    if (keys_[keybind::kStartPrimary] || keys_[keybind::kStartAlt]) g.buttons |= xbtn::kStart;
    if (keys_[keybind::kBack]) g.buttons |= xbtn::kBack;

    return g;
}

void InputManager::enqueue_digital_transitions(
    uint32_t user_idx,
    PortState& port,
    const GuestGamepad& pad,
    std::chrono::steady_clock::time_point now,
    std::deque<GuestKeystroke>& queue) {
    constexpr size_t kCnt = static_cast<size_t>(DigitalControl::Count);
    for (size_t i = 0; i < kCnt; ++i) {
        const bool cur = eval_digital_control(pad, i);
        const bool prev = port.prev_digital[i];
        const uint16_t vk = kControlToXvk[i];
        if (cur && !prev) {
            push_keystroke_bounded(queue, {vk, 0, xvk::kKeyDown, static_cast<uint8_t>(user_idx), 0});
            port.hold_next_repeat[i] = now + kRepeatInitialDelay;
        } else if (!cur && prev) {
            push_keystroke_bounded(queue, {vk, 0, xvk::kKeyUp, static_cast<uint8_t>(user_idx), 0});
        } else if (cur && prev && port.hold_next_repeat[i].time_since_epoch().count() != 0 &&
                   now >= port.hold_next_repeat[i]) {
            push_keystroke_bounded(
                queue,
                {vk, 0, static_cast<uint16_t>(xvk::kKeyDown | xvk::kRepeat), static_cast<uint8_t>(user_idx), 0});
            port.hold_next_repeat[i] = now + kRepeatPeriod;
        }
        port.prev_digital[i] = cur;
    }
}

void InputManager::refresh_port_locked(uint32_t user_idx, std::chrono::steady_clock::time_point now) {
    PortState& port = ports_[user_idx];
    GuestGamepad merged{};
    bool connected = (user_idx == 0);

    if (port.synthetic_override) {
        connected = port.synthetic_connected || (user_idx == 0);
        if (port.synthetic_connected) {
            merged = port.synthetic_pad;
        }
    } else if (xinput_enabled_ && fn_get_state_ != nullptr) {
        const bool should_probe =
            port.hw_connected ||
            port.last_probe_time.time_since_epoch().count() == 0 ||
            (now - port.last_probe_time) >= kDisconnectedProbeInterval;
        if (should_probe) {
            port.last_probe_time = now;
            WinXInputState xs{};
            auto fn = reinterpret_cast<FnXInputGetState>(fn_get_state_);
            const DWORD rc = fn(user_idx, &xs);
            if (rc == ERROR_SUCCESS) {
                port.hw_connected = true;
                connected = true;
                merged.buttons = xs.Gamepad.wButtons;
                merged.left_trigger = xs.Gamepad.bLeftTrigger;
                merged.right_trigger = xs.Gamepad.bRightTrigger;
                merged.thumb_lx = xs.Gamepad.sThumbLX;
                merged.thumb_ly = xs.Gamepad.sThumbLY;
                merged.thumb_rx = xs.Gamepad.sThumbRX;
                merged.thumb_ry = xs.Gamepad.sThumbRY;
            } else {
                port.hw_connected = false;
            }
        }
        connected = (user_idx == 0) || port.hw_connected;
    }

    if (user_idx == 0) {
        const GuestGamepad kb = build_keyboard_gamepad_locked();
        merged.buttons |= kb.buttons;
        merged.left_trigger = std::max(merged.left_trigger, kb.left_trigger);
        merged.right_trigger = std::max(merged.right_trigger, kb.right_trigger);
        merged.thumb_lx = merge_axis(merged.thumb_lx, kb.thumb_lx);
        merged.thumb_ly = merge_axis(merged.thumb_ly, kb.thumb_ly);
        merged.thumb_rx = merge_axis(merged.thumb_rx, kb.thumb_rx);
        merged.thumb_ry = merge_axis(merged.thumb_ry, kb.thumb_ry);
    }

    if (!connected) {
        merged = GuestGamepad{};
    }

    port.merged_connected = connected;
    if (!port.has_prev || !gamepad_equal(merged, port.prev_pad)) {
        if (port.has_prev) {
            ++port.packet_number;
        }
        port.prev_pad = merged;
        port.has_prev = true;
    }

    if (connected) {
        enqueue_digital_transitions(user_idx, port, merged, now, keystroke_queue_);
    } else {
        enqueue_digital_transitions(user_idx, port, GuestGamepad{}, now, keystroke_queue_);
    }
}

bool InputManager::get_state(uint32_t user_idx, GuestInputState& out_state) {
    out_state = GuestInputState{};
    if (user_idx >= kMaxUsers) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_port_locked(user_idx, std::chrono::steady_clock::now());
    const PortState& port = ports_[user_idx];
    if (!port.merged_connected) {
        return false;
    }
    out_state.connected = true;
    out_state.packet_number = port.packet_number;
    out_state.gamepad = port.prev_pad;
    return true;
}

bool InputManager::get_capabilities(uint32_t user_idx, GuestInputCapabilities& out_caps) {
    out_caps = GuestInputCapabilities{};
    if (user_idx >= kMaxUsers) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_port_locked(user_idx, std::chrono::steady_clock::now());
    const PortState& port = ports_[user_idx];
    if (!port.merged_connected) {
        return false;
    }

    if (!port.synthetic_override && port.hw_connected && fn_get_caps_ != nullptr) {
        WinXInputCapabilities xc{};
        auto fn = reinterpret_cast<FnXInputGetCaps>(fn_get_caps_);
        if (fn(user_idx, 1 /* XINPUT_FLAG_GAMEPAD */, &xc) == ERROR_SUCCESS) {
            out_caps.connected = true;
            out_caps.type = xc.Type;
            out_caps.sub_type = xc.SubType;
            out_caps.flags = xc.Flags;
            out_caps.gamepad_mask.buttons = xc.Gamepad.wButtons;
            out_caps.gamepad_mask.left_trigger = xc.Gamepad.bLeftTrigger;
            out_caps.gamepad_mask.right_trigger = xc.Gamepad.bRightTrigger;
            out_caps.gamepad_mask.thumb_lx = xc.Gamepad.sThumbLX;
            out_caps.gamepad_mask.thumb_ly = xc.Gamepad.sThumbLY;
            out_caps.gamepad_mask.thumb_rx = xc.Gamepad.sThumbRX;
            out_caps.gamepad_mask.thumb_ry = xc.Gamepad.sThumbRY;
            out_caps.left_motor_speed = xc.Vibration.wLeftMotorSpeed;
            out_caps.right_motor_speed = xc.Vibration.wRightMotorSpeed;
            return true;
        }
    }

    out_caps.connected = true;
    out_caps.type = 1;
    out_caps.sub_type = 1;
    out_caps.flags = 0x0000U;
    out_caps.gamepad_mask.buttons = 0xF3FFU;
    out_caps.gamepad_mask.left_trigger = 0xFFU;
    out_caps.gamepad_mask.right_trigger = 0xFFU;
    out_caps.gamepad_mask.thumb_lx = static_cast<int16_t>(0xFFC0);
    out_caps.gamepad_mask.thumb_ly = static_cast<int16_t>(0xFFC0);
    out_caps.gamepad_mask.thumb_rx = static_cast<int16_t>(0xFFC0);
    out_caps.gamepad_mask.thumb_ry = static_cast<int16_t>(0xFFC0);
    out_caps.left_motor_speed = 0xFFFFU;
    out_caps.right_motor_speed = 0xFFFFU;
    return true;
}

bool InputManager::set_vibration(uint32_t user_idx, uint16_t left_motor, uint16_t right_motor) {
    if (user_idx >= kMaxUsers) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_port_locked(user_idx, std::chrono::steady_clock::now());
    PortState& port = ports_[user_idx];
    if (!port.merged_connected) {
        return false;
    }
    port.vib_left = left_motor;
    port.vib_right = right_motor;

    if (!port.synthetic_override && port.hw_connected && fn_set_state_ != nullptr) {
        WinXInputVibration xv{left_motor, right_motor};
        auto fn = reinterpret_cast<FnXInputSetState>(fn_set_state_);
        fn(user_idx, &xv);
    }
    return true;
}

bool InputManager::pop_keystroke(uint32_t req_user_idx, bool any_user, GuestKeystroke& out_keystroke) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (any_user || req_user_idx == 255U) {
        for (uint32_t i = 0; i < kMaxUsers; ++i) {
            refresh_port_locked(i, now);
        }
        if (keystroke_queue_.empty()) {
            return false;
        }
        out_keystroke = keystroke_queue_.front();
        keystroke_queue_.pop_front();
        return true;
    }

    if (req_user_idx < kMaxUsers) {
        refresh_port_locked(req_user_idx, now);
    }
    for (auto it = keystroke_queue_.begin(); it != keystroke_queue_.end(); ++it) {
        if (it->user_index == req_user_idx) {
            out_keystroke = *it;
            keystroke_queue_.erase(it);
            return true;
        }
    }
    return false;
}

bool InputManager::last_vibration(uint32_t user_idx, uint16_t& out_left, uint16_t& out_right) const {
    if (user_idx >= kMaxUsers) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    out_left = ports_[user_idx].vib_left;
    out_right = ports_[user_idx].vib_right;
    return ports_[user_idx].merged_connected;
}

}  // namespace wakfu
