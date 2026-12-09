#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace wakfu {

enum class WindowDisplayMode : uint8_t {
    Windowed = 0,
    Borderless = 1,
    Fullscreen = 2,
};

enum class AntialiasingMode : uint8_t {
    Off = 0,
    Fxaa = 1,
};

struct WakfuConfig {
    WindowDisplayMode display_mode = WindowDisplayMode::Windowed;
    uint32_t window_width = 1280U;
    uint32_t window_height = 720U;
    float internal_scale = 1.0f;  // 1.0f (720p), 1.5f (1080p), 2.0f (1440p), 3.0f (4K)
    AntialiasingMode antialiasing = AntialiasingMode::Off;
    uint32_t anisotropic_filtering = 0U;  // 0 (Off), 4, 8, 16
    bool vsync = true;
    uint32_t fps_cap = 60U;  // 60, 120, 144, 165, 240, 0 = Uncapped
    bool show_fps = false;
    uint32_t master_volume = 100U;  // 0..100
    bool mute_in_background = false;
    bool skip_intro_logos = false;

    bool operator==(const WakfuConfig& o) const noexcept {
        return display_mode == o.display_mode &&
               window_width == o.window_width &&
               window_height == o.window_height &&
               internal_scale == o.internal_scale &&
               antialiasing == o.antialiasing &&
               anisotropic_filtering == o.anisotropic_filtering &&
               vsync == o.vsync &&
               fps_cap == o.fps_cap &&
               show_fps == o.show_fps &&
               master_volume == o.master_volume &&
               mute_in_background == o.mute_in_background &&
               skip_intro_logos == o.skip_intro_logos;
    }
    bool operator!=(const WakfuConfig& o) const noexcept { return !(*this == o); }
};

void sanitize_config(WakfuConfig& cfg) noexcept;

const char* display_mode_to_string(WindowDisplayMode mode) noexcept;
WindowDisplayMode parse_display_mode(std::string_view s) noexcept;

const char* antialiasing_to_string(AntialiasingMode mode) noexcept;
AntialiasingMode parse_antialiasing(std::string_view s) noexcept;

std::string serialize_config_json(const WakfuConfig& cfg);
bool parse_config_json(std::string_view json_text,
                       WakfuConfig& out_cfg,
                       std::string* out_error = nullptr);

// If path does not exist, populates out_cfg with defaults and returns true.
// If path exists but is unreadable or invalid JSON, populates out_cfg with defaults and returns false.
bool load_config_file(const std::filesystem::path& path,
                      WakfuConfig& out_cfg,
                      std::string* out_error = nullptr);

bool save_config_file(const std::filesystem::path& path,
                      const WakfuConfig& cfg,
                      std::string* out_error = nullptr);

// Opt-in data root override (--data / RECOMPLAUNCHER_DATA). Empty disables override.
void set_data_dir_override(const std::filesystem::path& dir);
std::filesystem::path resolve_data_dir();

// Resolves project root containing extracted/, game/, runtime/, or CMakeLists.txt.
std::filesystem::path resolve_project_root();
std::filesystem::path resolve_default_config_path();
std::filesystem::path resolve_saves_dir();
std::filesystem::path resolve_game_data_dir(const std::filesystem::path& root);
std::filesystem::path resolve_shader_cache_path(const std::filesystem::path& root);
std::filesystem::path resolve_userdata_dir(const std::filesystem::path& root);
std::filesystem::path resolve_logs_dir(const std::filesystem::path& root);

}  // namespace wakfu
