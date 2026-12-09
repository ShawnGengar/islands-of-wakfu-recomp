#include "config/wakfu_config.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <windows.h>

namespace wakfu {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

float snap_internal_scale(float s) noexcept {
    if (!std::isfinite(s)) {
        return 1.0f;
    }
    constexpr float kScales[] = {1.0f, 1.5f, 2.0f, 3.0f};
    float best = 1.0f;
    float best_diff = std::fabs(s - best);
    for (float cand : kScales) {
        const float d = std::fabs(s - cand);
        if (d < best_diff) {
            best_diff = d;
            best = cand;
        }
    }
    return best;
}

uint32_t snap_anisotropy(uint32_t v) noexcept {
    if (v <= 1U) return 0U;
    if (v <= 6U) return 4U;
    if (v <= 12U) return 8U;
    return 16U;
}

uint32_t snap_fps_cap(uint32_t v) noexcept {
    if (v == 0U) return 0U;
    constexpr uint32_t kCaps[] = {60U, 120U, 144U, 165U, 240U};
    uint32_t best = 60U;
    uint32_t best_diff = (v > best) ? (v - best) : (best - v);
    for (uint32_t cand : kCaps) {
        const uint32_t diff = (v > cand) ? (v - cand) : (cand - v);
        if (diff < best_diff) {
            best_diff = diff;
            best = cand;
        }
    }
    return best;
}

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool bool_val = false;
    double num_val = 0.0;
    std::string str_val;
};

class JsonParser {
public:
    explicit JsonParser(std::string_view src) : s_(src) {}

    bool parse_root_object(WakfuConfig& cfg, std::string& err) {
        skip_ws();
        // Skip UTF-8 BOM if present
        if (pos_ + 3U <= s_.size() &&
            static_cast<unsigned char>(s_[pos_]) == 0xEF &&
            static_cast<unsigned char>(s_[pos_ + 1U]) == 0xBB &&
            static_cast<unsigned char>(s_[pos_ + 2U]) == 0xBF) {
            pos_ += 3U;
            skip_ws();
        }
        if (!consume('{')) {
            err = "Expected root JSON object '{'";
            return false;
        }
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            skip_ws();
            if (pos_ != s_.size()) {
                err = "Trailing data after JSON object";
                return false;
            }
            return true;
        }

        while (true) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) {
                err = "Expected string property name in JSON object";
                return false;
            }
            skip_ws();
            if (!consume(':')) {
                err = "Expected ':' after property name '" + key + "'";
                return false;
            }
            skip_ws();
            JsonValue val{};
            if (!parse_value_skip_nested(val, err)) {
                return false;
            }
            apply_key(cfg, key, val);
            skip_ws();
            if (consume(',')) {
                continue;
            }
            if (consume('}')) {
                break;
            }
            err = "Expected ',' or '}' in JSON object";
            return false;
        }

        skip_ws();
        if (pos_ != s_.size()) {
            err = "Unexpected trailing characters after root JSON object";
            return false;
        }
        return true;
    }

private:
    void skip_ws() noexcept {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    char peek() const noexcept {
        return (pos_ < s_.size()) ? s_[pos_] : '\0';
    }

    bool consume(char expected) noexcept {
        if (pos_ < s_.size() && s_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        if (!consume('"')) {
            return false;
        }
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20U) {
                return false;
            }
            if (c == '\\') {
                if (pos_ >= s_.size()) {
                    return false;
                }
                const char esc = s_[pos_++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (pos_ + 4U > s_.size()) return false;
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = s_[pos_++];
                        cp <<= 4U;
                        if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
                        else return false;
                    }
                    if (cp < 0x80U) {
                        out.push_back(static_cast<char>(cp));
                    } else if (cp < 0x800U) {
                        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
                        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                    } else {
                        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
                        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
                        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                    }
                    break;
                }
                default:
                    return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_number(double& out) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= s_.size()) {
            return false;
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
        }
        std::string tmp(s_.substr(start, pos_ - start));
        char* end_p = nullptr;
        out = std::strtod(tmp.c_str(), &end_p);
        return end_p == tmp.c_str() + tmp.size() && std::isfinite(out);
    }

    bool parse_value_skip_nested(JsonValue& out, std::string& err, int depth = 0) {
        if (depth > 32) {
            err = "JSON nesting depth exceeded";
            return false;
        }
        skip_ws();
        const char c = peek();
        if (c == '"') {
            out.type = JsonValue::Type::String;
            if (!parse_string(out.str_val)) {
                err = "Malformed string literal in JSON";
                return false;
            }
            return true;
        }
        if (c == 't' && s_.substr(pos_, 4) == "true") {
            pos_ += 4U;
            out.type = JsonValue::Type::Bool;
            out.bool_val = true;
            return true;
        }
        if (c == 'f' && s_.substr(pos_, 5) == "false") {
            pos_ += 5U;
            out.type = JsonValue::Type::Bool;
            out.bool_val = false;
            return true;
        }
        if (c == 'n' && s_.substr(pos_, 4) == "null") {
            pos_ += 4U;
            out.type = JsonValue::Type::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            out.type = JsonValue::Type::Number;
            if (!parse_number(out.num_val)) {
                err = "Malformed number literal in JSON";
                return false;
            }
            return true;
        }
        if (c == '[') {
            ++pos_;
            out.type = JsonValue::Type::Array;
            skip_ws();
            if (consume(']')) return true;
            while (true) {
                JsonValue elem{};
                if (!parse_value_skip_nested(elem, err, depth + 1)) return false;
                skip_ws();
                if (consume(',')) continue;
                if (consume(']')) return true;
                err = "Expected ',' or ']' in JSON array";
                return false;
            }
        }
        if (c == '{') {
            ++pos_;
            out.type = JsonValue::Type::Object;
            skip_ws();
            if (consume('}')) return true;
            while (true) {
                skip_ws();
                std::string dummy_k;
                if (!parse_string(dummy_k)) {
                    err = "Expected key in nested JSON object";
                    return false;
                }
                skip_ws();
                if (!consume(':')) {
                    err = "Expected ':' in nested JSON object";
                    return false;
                }
                JsonValue nested_v{};
                if (!parse_value_skip_nested(nested_v, err, depth + 1)) return false;
                skip_ws();
                if (consume(',')) continue;
                if (consume('}')) return true;
                err = "Expected ',' or '}' in nested JSON object";
                return false;
            }
        }
        err = "Unexpected token in JSON value";
        return false;
    }

    static void apply_key(WakfuConfig& cfg, const std::string& key, const JsonValue& v) noexcept {
        if (key == "display_mode") {
            if (v.type == JsonValue::Type::String) {
                cfg.display_mode = parse_display_mode(v.str_val);
            } else if (v.type == JsonValue::Type::Number) {
                const int m = static_cast<int>(std::lround(v.num_val));
                if (m >= 0 && m <= 2) cfg.display_mode = static_cast<WindowDisplayMode>(m);
            }
        } else if (key == "window_width" && v.type == JsonValue::Type::Number) {
            cfg.window_width = static_cast<uint32_t>(std::clamp(v.num_val, 640.0, 7680.0));
        } else if (key == "window_height" && v.type == JsonValue::Type::Number) {
            cfg.window_height = static_cast<uint32_t>(std::clamp(v.num_val, 360.0, 4320.0));
        } else if (key == "internal_scale") {
            if (v.type == JsonValue::Type::Number) {
                cfg.internal_scale = static_cast<float>(v.num_val);
            } else if (v.type == JsonValue::Type::String) {
                const std::string low = to_lower_ascii(v.str_val);
                if (low.find("1.5") != std::string::npos || low.find("1080") != std::string::npos) {
                    cfg.internal_scale = 1.5f;
                } else if (low.find("2") != std::string::npos && low.find("720") == std::string::npos) {
                    cfg.internal_scale = 2.0f;
                } else if (low.find("3") != std::string::npos || low.find("4k") != std::string::npos) {
                    cfg.internal_scale = 3.0f;
                } else {
                    cfg.internal_scale = 1.0f;
                }
            }
        } else if (key == "antialiasing") {
            if (v.type == JsonValue::Type::String) {
                cfg.antialiasing = parse_antialiasing(v.str_val);
            } else if (v.type == JsonValue::Type::Bool) {
                cfg.antialiasing = v.bool_val ? AntialiasingMode::Fxaa : AntialiasingMode::Off;
            }
        } else if (key == "anisotropic_filtering") {
            if (v.type == JsonValue::Type::Number) {
                cfg.anisotropic_filtering = static_cast<uint32_t>(std::clamp(v.num_val, 0.0, 16.0));
            } else if (v.type == JsonValue::Type::String) {
                const std::string low = to_lower_ascii(v.str_val);
                if (low.find("16") != std::string::npos) cfg.anisotropic_filtering = 16U;
                else if (low.find("8") != std::string::npos) cfg.anisotropic_filtering = 8U;
                else if (low.find("4") != std::string::npos) cfg.anisotropic_filtering = 4U;
                else cfg.anisotropic_filtering = 0U;
            }
        } else if (key == "vsync") {
            if (v.type == JsonValue::Type::Bool) cfg.vsync = v.bool_val;
            else if (v.type == JsonValue::Type::Number) cfg.vsync = (v.num_val != 0.0);
        } else if (key == "fps_cap") {
            if (v.type == JsonValue::Type::Number) {
                cfg.fps_cap = static_cast<uint32_t>(std::clamp(v.num_val, 0.0, 1000.0));
            } else if (v.type == JsonValue::Type::String) {
                const std::string low = to_lower_ascii(v.str_val);
                if (low == "uncapped" || low == "sbloccato" || low == "unlimited" || low == "off") {
                    cfg.fps_cap = 0U;
                } else if (low.find("240") != std::string::npos) {
                    cfg.fps_cap = 240U;
                } else if (low.find("165") != std::string::npos) {
                    cfg.fps_cap = 165U;
                } else if (low.find("144") != std::string::npos) {
                    cfg.fps_cap = 144U;
                } else if (low.find("120") != std::string::npos) {
                    cfg.fps_cap = 120U;
                } else {
                    cfg.fps_cap = 60U;
                }
            }
        } else if (key == "show_fps") {
            if (v.type == JsonValue::Type::Bool) cfg.show_fps = v.bool_val;
            else if (v.type == JsonValue::Type::Number) cfg.show_fps = (v.num_val != 0.0);
        } else if (key == "master_volume" && v.type == JsonValue::Type::Number) {
            cfg.master_volume = static_cast<uint32_t>(std::clamp(std::lround(v.num_val), 0L, 100L));
        } else if (key == "mute_in_background" && v.type == JsonValue::Type::Bool) {
            cfg.mute_in_background = v.bool_val;
        } else if (key == "skip_intro_logos" && v.type == JsonValue::Type::Bool) {
            cfg.skip_intro_logos = v.bool_val;
        }
    }

    std::string_view s_;
    size_t pos_ = 0;
};

std::mutex g_data_dir_mutex;
std::filesystem::path g_data_dir_override;

std::filesystem::path executable_dir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buf).parent_path();
}

}  // namespace

void sanitize_config(WakfuConfig& cfg) noexcept {
    if (static_cast<uint8_t>(cfg.display_mode) > static_cast<uint8_t>(WindowDisplayMode::Fullscreen)) {
        cfg.display_mode = WindowDisplayMode::Windowed;
    }
    cfg.window_width = std::clamp(cfg.window_width, 640U, 7680U);
    cfg.window_height = std::clamp(cfg.window_height, 360U, 4320U);
    cfg.internal_scale = snap_internal_scale(cfg.internal_scale);
    if (static_cast<uint8_t>(cfg.antialiasing) > static_cast<uint8_t>(AntialiasingMode::Fxaa)) {
        cfg.antialiasing = AntialiasingMode::Off;
    }
    cfg.anisotropic_filtering = snap_anisotropy(cfg.anisotropic_filtering);
    cfg.fps_cap = snap_fps_cap(cfg.fps_cap);
    cfg.master_volume = std::min(cfg.master_volume, 100U);
}

const char* display_mode_to_string(WindowDisplayMode mode) noexcept {
    switch (mode) {
    case WindowDisplayMode::Borderless: return "borderless";
    case WindowDisplayMode::Fullscreen: return "fullscreen";
    case WindowDisplayMode::Windowed:
    default: return "windowed";
    }
}

WindowDisplayMode parse_display_mode(std::string_view s) noexcept {
    const std::string low = to_lower_ascii(s);
    if (low == "borderless" || low == "windowed_borderless") return WindowDisplayMode::Borderless;
    if (low == "fullscreen" || low == "exclusive") return WindowDisplayMode::Fullscreen;
    return WindowDisplayMode::Windowed;
}

const char* antialiasing_to_string(AntialiasingMode mode) noexcept {
    switch (mode) {
    case AntialiasingMode::Fxaa: return "fxaa";
    case AntialiasingMode::Off:
    default: return "off";
    }
}

AntialiasingMode parse_antialiasing(std::string_view s) noexcept {
    const std::string low = to_lower_ascii(s);
    if (low == "fxaa" || low == "on" || low == "true") return AntialiasingMode::Fxaa;
    return AntialiasingMode::Off;
}

std::string serialize_config_json(const WakfuConfig& raw_cfg) {
    WakfuConfig cfg = raw_cfg;
    sanitize_config(cfg);

    char scale_buf[32]{};
    if (std::fabs(cfg.internal_scale - 1.5f) < 0.01f) {
        std::snprintf(scale_buf, sizeof(scale_buf), "1.5");
    } else {
        std::snprintf(scale_buf, sizeof(scale_buf), "%.1f", cfg.internal_scale);
    }

    std::ostringstream oss;
    oss << "{\n"
        << "  \"display_mode\": \"" << display_mode_to_string(cfg.display_mode) << "\",\n"
        << "  \"window_width\": " << cfg.window_width << ",\n"
        << "  \"window_height\": " << cfg.window_height << ",\n"
        << "  \"internal_scale\": " << scale_buf << ",\n"
        << "  \"antialiasing\": \"" << antialiasing_to_string(cfg.antialiasing) << "\",\n"
        << "  \"anisotropic_filtering\": " << cfg.anisotropic_filtering << ",\n"
        << "  \"vsync\": " << (cfg.vsync ? "true" : "false") << ",\n"
        << "  \"fps_cap\": " << cfg.fps_cap << ",\n"
        << "  \"show_fps\": " << (cfg.show_fps ? "true" : "false") << ",\n"
        << "  \"master_volume\": " << cfg.master_volume << ",\n"
        << "  \"mute_in_background\": " << (cfg.mute_in_background ? "true" : "false") << ",\n"
        << "  \"skip_intro_logos\": " << (cfg.skip_intro_logos ? "true" : "false") << "\n"
        << "}\n";
    return oss.str();
}

bool parse_config_json(std::string_view json_text, WakfuConfig& out_cfg, std::string* out_error) {
    out_cfg = WakfuConfig{};
    std::string err;
    JsonParser parser(json_text);
    WakfuConfig parsed{};
    if (!parser.parse_root_object(parsed, err)) {
        if (out_error) *out_error = err;
        return false;
    }
    sanitize_config(parsed);
    out_cfg = parsed;
    if (out_error) out_error->clear();
    return true;
}

bool load_config_file(const std::filesystem::path& path, WakfuConfig& out_cfg, std::string* out_error) {
    out_cfg = WakfuConfig{};
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (out_error) out_error->clear();
        return true;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        if (out_error) *out_error = "Unable to open config file";
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return parse_config_json(ss.str(), out_cfg, out_error);
}

bool save_config_file(const std::filesystem::path& path, const WakfuConfig& cfg, std::string* out_error) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    const std::string text = serialize_config_json(cfg);
    std::filesystem::path tmp_path = path;
    tmp_path += L".tmp";

    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            if (out_error) *out_error = "Unable to create temporary config file";
            return false;
        }
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.flush();
        if (!ofs.good()) {
            if (out_error) *out_error = "Failed writing config file";
            return false;
        }
    }

    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            if (out_error) *out_error = "Unable to write config file";
            return false;
        }
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.flush();
        if (!ofs.good()) {
            if (out_error) *out_error = "Failed writing config file directly";
            return false;
        }
    }
    if (out_error) out_error->clear();
    return true;
}

std::filesystem::path resolve_project_root() {
    std::error_code ec;
    auto is_project_root = [&ec](const std::filesystem::path& dir) {
        if (dir.empty()) {
            return false;
        }
        return std::filesystem::is_directory(dir / "extracted", ec) ||
               std::filesystem::is_directory(dir / "game", ec) ||
               std::filesystem::is_regular_file(dir / "runtime" / "wakfu_recomp.exe", ec) ||
               std::filesystem::is_regular_file(dir / "CMakeLists.txt", ec);
    };

    const std::filesystem::path exe_dir = executable_dir();
    if (is_project_root(exe_dir)) {
        return exe_dir;
    }
    const std::filesystem::path exe_parent = exe_dir.parent_path();
    if (is_project_root(exe_parent)) {
        return exe_parent;
    }
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (is_project_root(cwd)) {
        return cwd;
    }
    if (std::filesystem::is_regular_file(exe_dir / "wakfu_config.json", ec)) {
        return exe_dir;
    }
    return cwd.empty() ? exe_dir : cwd;
}

void set_data_dir_override(const std::filesystem::path& dir) {
    std::lock_guard<std::mutex> lock(g_data_dir_mutex);
    g_data_dir_override = dir;
}

std::filesystem::path resolve_data_dir() {
    {
        std::lock_guard<std::mutex> lock(g_data_dir_mutex);
        if (!g_data_dir_override.empty()) {
            return g_data_dir_override;
        }
    }
    if (const wchar_t* env_val = _wgetenv(L"RECOMPLAUNCHER_DATA")) {
        if (env_val[0] != L'\0') {
            return std::filesystem::path(env_val);
        }
    }
    return {};
}

std::filesystem::path resolve_default_config_path() {
    const auto data_dir = resolve_data_dir();
    if (!data_dir.empty()) {
        return data_dir / "wakfu_config.json";
    }
    return resolve_project_root() / "wakfu_config.json";
}

std::filesystem::path resolve_saves_dir() {
    const auto data_dir = resolve_data_dir();
    if (!data_dir.empty()) {
        return data_dir / "saves";
    }
    return resolve_project_root() / "saves";
}

std::filesystem::path resolve_game_data_dir(const std::filesystem::path& root) {
    const auto data_dir = resolve_data_dir();
    if (!data_dir.empty()) {
        return data_dir / "game";
    }
    std::error_code ec;
    const std::filesystem::path extracted_dir = root / "extracted";
    if (std::filesystem::is_regular_file(extracted_dir / "default.pe", ec) ||
        std::filesystem::is_regular_file(extracted_dir / "default.xex", ec) ||
        std::filesystem::is_directory(extracted_dir / "Media", ec)) {
        return extracted_dir;
    }
    const std::filesystem::path game_dir = root / "game";
    if (std::filesystem::is_directory(game_dir, ec) ||
        std::filesystem::is_regular_file(root / "runtime" / "wakfu_recomp.exe", ec)) {
        return game_dir;
    }
    return extracted_dir;
}

std::filesystem::path resolve_shader_cache_path(const std::filesystem::path& root) {
    std::error_code ec;
    const std::filesystem::path exe_dir = executable_dir();
    const std::filesystem::path candidates[] = {
        exe_dir / "shaders" / "shader_cache.bin",
        exe_dir / "shader_cache.bin",
        root / "runtime" / "shaders" / "shader_cache.bin",
        root / "shaders" / "shader_cache.bin",
        root / "build" / "shaders" / "shader_cache.bin",
    };
    for (const auto& cand : candidates) {
        if (std::filesystem::is_regular_file(cand, ec)) {
            return cand;
        }
    }
    return root / "build" / "shaders" / "shader_cache.bin";
}

std::filesystem::path resolve_userdata_dir(const std::filesystem::path& root) {
    const auto data_dir = resolve_data_dir();
    if (!data_dir.empty()) {
        return data_dir / "userdata";
    }
    std::error_code ec;
    if (std::filesystem::is_directory(root / "build", ec)) {
        return root / "build" / "userdata";
    }
    return root / "userdata";
}

std::filesystem::path resolve_logs_dir(const std::filesystem::path& root) {
    const auto data_dir = resolve_data_dir();
    if (!data_dir.empty()) {
        return data_dir / "logs";
    }
    return root / "logs";
}

}  // namespace wakfu
