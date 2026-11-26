#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>

namespace wakfu {

struct GuestGamepad {
    uint16_t buttons = 0;
    uint8_t left_trigger = 0;
    uint8_t right_trigger = 0;
    int16_t thumb_lx = 0;
    int16_t thumb_ly = 0;
    int16_t thumb_rx = 0;
    int16_t thumb_ry = 0;
};

struct GuestInputState {
    bool connected = false;
    uint32_t packet_number = 0;
    GuestGamepad gamepad{};
};

struct GuestInputCapabilities {
    bool connected = false;
    uint8_t type = 1;       // XINPUT_DEVTYPE_GAMEPAD
    uint8_t sub_type = 1;   // XINPUT_DEVSUBTYPE_GAMEPAD
    uint16_t flags = 0;
    GuestGamepad gamepad_mask{};
    uint16_t left_motor_speed = 0xFFFFU;
    uint16_t right_motor_speed = 0xFFFFU;
};

struct GuestKeystroke {
    uint16_t virtual_key = 0;
    uint16_t unicode = 0;
    uint16_t flags = 0;
    uint8_t user_index = 0;
    uint8_t hid_code = 0;
};

// Xbox 360 XINPUT_GAMEPAD button masks (host values before big-endian serialization)
namespace xbtn {
constexpr uint16_t kDpadUp = 0x0001U;
constexpr uint16_t kDpadDown = 0x0002U;
constexpr uint16_t kDpadLeft = 0x0004U;
constexpr uint16_t kDpadRight = 0x0008U;
constexpr uint16_t kStart = 0x0010U;
constexpr uint16_t kBack = 0x0020U;
constexpr uint16_t kLeftThumb = 0x0040U;
constexpr uint16_t kRightThumb = 0x0080U;
constexpr uint16_t kLeftShoulder = 0x0100U;
constexpr uint16_t kRightShoulder = 0x0200U;
constexpr uint16_t kA = 0x1000U;
constexpr uint16_t kB = 0x2000U;
constexpr uint16_t kX = 0x4000U;
constexpr uint16_t kY = 0x8000U;
}  // namespace xbtn

// Xbox 360 XINPUT_KEYSTROKE VirtualKey and Flags values
namespace xvk {
constexpr uint16_t kPadA = 0x5800U;
constexpr uint16_t kPadB = 0x5801U;
constexpr uint16_t kPadX = 0x5802U;
constexpr uint16_t kPadY = 0x5803U;
constexpr uint16_t kPadRShoulder = 0x5804U;
constexpr uint16_t kPadLShoulder = 0x5805U;
constexpr uint16_t kPadLTrigger = 0x5806U;
constexpr uint16_t kPadRTrigger = 0x5807U;
constexpr uint16_t kPadDpadUp = 0x5810U;
constexpr uint16_t kPadDpadDown = 0x5811U;
constexpr uint16_t kPadDpadLeft = 0x5812U;
constexpr uint16_t kPadDpadRight = 0x5813U;
constexpr uint16_t kPadStart = 0x5814U;
constexpr uint16_t kPadBack = 0x5815U;
constexpr uint16_t kPadLThumbPress = 0x5816U;
constexpr uint16_t kPadRThumbPress = 0x5817U;
constexpr uint16_t kPadLThumbUp = 0x5820U;
constexpr uint16_t kPadLThumbDown = 0x5821U;
constexpr uint16_t kPadLThumbRight = 0x5822U;
constexpr uint16_t kPadLThumbLeft = 0x5823U;

constexpr uint16_t kKeyDown = 0x0001U;
constexpr uint16_t kKeyUp = 0x0002U;
constexpr uint16_t kRepeat = 0x0004U;
}  // namespace xvk

class InputManager {
public:
    static constexpr uint32_t kMaxUsers = 4;

    InputManager();
    ~InputManager();

    InputManager(const InputManager&) = delete;
    InputManager& operator=(const InputManager&) = delete;

    bool initialize();
    void shutdown();

    // Called from Win32 window proc or unit tests with Win32 VK_* codes
    void on_key_event(uint32_t vk, bool down);
    void clear_keyboard();

    // Unit-test / automation injection helpers
    void set_synthetic_pad(uint32_t user_idx, bool connected, const GuestGamepad& pad);
    void clear_synthetic_pad(uint32_t user_idx);
    void set_xinput_enabled(bool enabled);

    // Guest XamInput APIs
    bool get_state(uint32_t user_idx, GuestInputState& out_state);
    bool get_capabilities(uint32_t user_idx, GuestInputCapabilities& out_caps);
    bool set_vibration(uint32_t user_idx, uint16_t left_motor, uint16_t right_motor);
    bool pop_keystroke(uint32_t req_user_idx, bool any_user, GuestKeystroke& out_keystroke);

    // Inspection helper for unit tests
    bool last_vibration(uint32_t user_idx, uint16_t& out_left, uint16_t& out_right) const;

private:
    enum class DigitalControl : size_t {
        A = 0,
        B,
        X,
        Y,
        RShoulder,
        LShoulder,
        LTrigger,
        RTrigger,
        DpadUp,
        DpadDown,
        DpadLeft,
        DpadRight,
        Start,
        Back,
        LThumbPress,
        RThumbPress,
        LThumbUp,
        LThumbDown,
        LThumbRight,
        LThumbLeft,
        Count
    };

    struct PortState {
        bool hw_connected = false;
        std::chrono::steady_clock::time_point last_probe_time{};
        bool synthetic_override = false;
        bool synthetic_connected = false;
        GuestGamepad synthetic_pad{};

        bool merged_connected = false;
        uint32_t packet_number = 1;
        GuestGamepad prev_pad{};
        bool has_prev = false;

        std::array<bool, static_cast<size_t>(DigitalControl::Count)> prev_digital{};
        std::array<std::chrono::steady_clock::time_point, static_cast<size_t>(DigitalControl::Count)>
            hold_next_repeat{};

        uint16_t vib_left = 0;
        uint16_t vib_right = 0;
    };

    GuestGamepad build_keyboard_gamepad_locked() const noexcept;
    void refresh_port_locked(uint32_t user_idx, std::chrono::steady_clock::time_point now);
    static void enqueue_digital_transitions(
        uint32_t user_idx,
        PortState& port,
        const GuestGamepad& pad,
        std::chrono::steady_clock::time_point now,
        std::deque<GuestKeystroke>& queue);

    mutable std::mutex mutex_;
    std::array<bool, 256> keys_{};
    std::array<PortState, kMaxUsers> ports_{};
    std::deque<GuestKeystroke> keystroke_queue_;
    bool xinput_enabled_ = true;

    void* xinput_dll_ = nullptr;
    void* fn_get_state_ = nullptr;
    void* fn_set_state_ = nullptr;
    void* fn_get_caps_ = nullptr;
};

}  // namespace wakfu
