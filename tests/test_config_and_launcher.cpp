#include "audio/audio_headless.h"
#include "config/wakfu_config.h"
#include "gpu/vulkan_backend.h"
#include "gpu/win32_window.h"
#include "input/control_bindings.h"
#include "input/input_manager.h"
#include "loader/game_data_prep.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#define ASSERT_TRUE(cond)                                                             \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::fprintf(stderr, "ASSERT_TRUE failed (%s:%d): %s\n",                  \
                         __FILE__, __LINE__, #cond);                                  \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

#define ASSERT_EQ(a, b)                                                               \
    do {                                                                              \
        const auto _va = (a);                                                         \
        const auto _vb = (b);                                                         \
        if (_va != _vb) {                                                             \
            std::fprintf(stderr, "ASSERT_EQ failed (%s:%d): %s != %s (%lld vs %lld)\n", \
                         __FILE__, __LINE__, #a, #b,                                  \
                         static_cast<long long>(_va), static_cast<long long>(_vb));   \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

namespace {

uint32_t f32_to_be_u32(float v) noexcept {
    uint32_t raw = 0;
    std::memcpy(&raw, &v, sizeof(raw));
    return raw;
}

int test_config_roundtrip_and_sanitization() {
    // 1. Default values
    wakfu::WakfuConfig def{};
    ASSERT_TRUE(def.display_mode == wakfu::WindowDisplayMode::Windowed);
    ASSERT_EQ(def.window_width, 1280U);
    ASSERT_EQ(def.window_height, 720U);
    ASSERT_TRUE(std::fabs(def.internal_scale - 1.0f) < 0.001f);
    ASSERT_TRUE(def.antialiasing == wakfu::AntialiasingMode::Off);
    ASSERT_EQ(def.anisotropic_filtering, 0U);
    ASSERT_TRUE(def.vsync);
    ASSERT_EQ(def.fps_cap, 60U);
    ASSERT_TRUE(!def.show_fps);
    ASSERT_EQ(def.master_volume, 100U);
    ASSERT_TRUE(!def.mute_in_background);
    ASSERT_TRUE(!def.skip_intro_logos);

    // 2. Round-trip non-default config via temp file
    const auto tag = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / ("wakfu_cfg_test_" + tag);
    const std::filesystem::path cfg_path = tmp_dir / "wakfu_config.json";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);

    wakfu::WakfuConfig custom{};
    custom.display_mode = wakfu::WindowDisplayMode::Fullscreen;
    custom.window_width = 2560U;
    custom.window_height = 1440U;
    custom.internal_scale = 3.0f;
    custom.antialiasing = wakfu::AntialiasingMode::Fxaa;
    custom.anisotropic_filtering = 16U;
    custom.vsync = false;
    custom.fps_cap = 240U;
    custom.show_fps = true;
    custom.master_volume = 42U;
    custom.mute_in_background = true;
    custom.skip_intro_logos = true;

    std::string err;
    ASSERT_TRUE(wakfu::save_config_file(cfg_path, custom, &err));
    ASSERT_TRUE(std::filesystem::is_regular_file(cfg_path, ec));

    wakfu::WakfuConfig reloaded{};
    ASSERT_TRUE(wakfu::load_config_file(cfg_path, reloaded, &err));
    ASSERT_TRUE(reloaded == custom);

    // 3. String alias + out-of-range clamping
    const char* raw_json = R"json({
        "display_mode": "borderless",
        "window_width": 100,
        "window_height": 99999,
        "internal_scale": 2.1,
        "antialiasing": "FXAA",
        "anisotropic_filtering": 99,
        "vsync": false,
        "fps_cap": "240 fps",
        "show_fps": true,
        "master_volume": 500,
        "mute_in_background": true,
        "skip_intro_logos": true,
        "unknown_future_key": [1, 2, {"nested": "ok"}]
    })json";
    wakfu::WakfuConfig clamped{};
    ASSERT_TRUE(wakfu::parse_config_json(raw_json, clamped, &err));
    ASSERT_TRUE(clamped.display_mode == wakfu::WindowDisplayMode::Borderless);
    ASSERT_EQ(clamped.window_width, 640U);
    ASSERT_EQ(clamped.window_height, 4320U);
    ASSERT_TRUE(std::fabs(clamped.internal_scale - 2.0f) < 0.001f);
    ASSERT_TRUE(clamped.antialiasing == wakfu::AntialiasingMode::Fxaa);
    ASSERT_EQ(clamped.anisotropic_filtering, 16U);
    ASSERT_TRUE(!clamped.vsync);
    ASSERT_EQ(clamped.fps_cap, 240U);
    ASSERT_TRUE(clamped.show_fps);
    ASSERT_EQ(clamped.master_volume, 100U);

    // 3b. High-FPS preset snapping (144 / 165 / 240 / uncapped)
    for (uint32_t fps : {60U, 120U, 144U, 165U, 240U, 0U}) {
        wakfu::WakfuConfig fcfg{};
        fcfg.fps_cap = fps;
        wakfu::sanitize_config(fcfg);
        ASSERT_EQ(fcfg.fps_cap, fps);
    }
    wakfu::WakfuConfig over{};
    over.fps_cap = 500U;
    wakfu::sanitize_config(over);
    ASSERT_EQ(over.fps_cap, 240U);
    ASSERT_TRUE(clamped.mute_in_background);
    ASSERT_TRUE(clamped.skip_intro_logos);

    // 4. Missing file -> clean defaults + returns true
    wakfu::WakfuConfig missing = custom;
    ASSERT_TRUE(wakfu::load_config_file(tmp_dir / "does_not_exist.json", missing, &err));
    ASSERT_TRUE(missing == def);

    // 5. Malformed JSON -> resets to defaults + returns false
    {
        std::ofstream bad_ofs(tmp_dir / "corrupt.json", std::ios::binary);
        bad_ofs << "{ broken json : [ ";
    }
    wakfu::WakfuConfig corrupt = custom;
    ASSERT_TRUE(!wakfu::load_config_file(tmp_dir / "corrupt.json", corrupt, &err));
    ASSERT_TRUE(corrupt == def);

    std::filesystem::remove_all(tmp_dir, ec);
    return 0;
}

int test_controls_and_audio_qol() {
    ASSERT_TRUE(wakfu::kControlBindingCount >= 12U);
    for (size_t i = 0; i < wakfu::kControlBindingCount; ++i) {
        ASSERT_TRUE(wakfu::kControlBindings[i].action_label != nullptr &&
                    wakfu::kControlBindings[i].action_label[0] != L'\0');
        ASSERT_TRUE(wakfu::kControlBindings[i].keyboard_label != nullptr &&
                    wakfu::kControlBindings[i].keyboard_label[0] != L'\0');
        ASSERT_TRUE(wakfu::kControlBindings[i].gamepad_label != nullptr &&
                    wakfu::kControlBindings[i].gamepad_label[0] != L'\0');
    }

    wakfu::InputManager inp;
    ASSERT_TRUE(inp.initialize());
    inp.set_xinput_enabled(false);
    inp.on_key_event(wakfu::keybind::kTriggerLPrimary, true);
    inp.on_key_event(wakfu::keybind::kTriggerR, true);
    wakfu::GuestInputState gst{};
    ASSERT_TRUE(inp.get_state(0, gst));
    ASSERT_EQ(gst.gamepad.left_trigger, 255U);
    ASSERT_EQ(gst.gamepad.right_trigger, 255U);
    inp.shutdown();

    wakfu::GuestMemory mem;
    ASSERT_TRUE(mem.initialize());
    wakfu::AudioHeadless audio(mem, nullptr, nullptr);
    ASSERT_TRUE(audio.initialize());

    // Write a 6-channel planar BE frame at test VA 0x82000000
    constexpr uint32_t kFrameVa = 0x82000000U;
    ASSERT_TRUE(mem.commit(kFrameVa, 6U * 256U * 4U));
    const float kSampleL = 0.6f;
    const float kSampleR = -0.4f;
    for (size_t i = 0; i < 256U; ++i) {
        mem.write_u32_be(kFrameVa + 0U * 1024U + static_cast<uint32_t>(i * 4U), f32_to_be_u32(kSampleL));
        mem.write_u32_be(kFrameVa + 1U * 1024U + static_cast<uint32_t>(i * 4U), f32_to_be_u32(kSampleR));
    }

    audio.set_master_volume(0.5f);
    audio.set_background_muted(false);
    audio.submit_render_frame(kFrameVa, 1U);

    float out[512]{};
    ASSERT_EQ(audio.ring_buffer().pop(out, 256U), 256U);
    ASSERT_TRUE(std::fabs(out[0] - 0.3f) < 1e-4f);
    ASSERT_TRUE(std::fabs(out[1] - (-0.2f)) < 1e-4f);

    audio.set_background_muted(true);
    audio.submit_render_frame(kFrameVa, 1U);
    ASSERT_EQ(audio.ring_buffer().pop(out, 256U), 256U);
    ASSERT_TRUE(std::fabs(out[0]) < 1e-6f);
    ASSERT_TRUE(std::fabs(out[1]) < 1e-6f);
    audio.shutdown();
    return 0;
}

int test_vulkan_options_and_scaled_rt_validation() {
    wakfu::GuestMemory mem;
    ASSERT_TRUE(mem.initialize());

    // Hidden 16:10 window exercises 16:9 letterbox clear + blit path alongside FXAA + 16x AF + V-Sync Off
    wakfu::Win32Window win;
    ASSERT_TRUE(win.initialize(1280U, 800U, false, true,
                               L"WakfuTestWindow", wakfu::WindowDisplayMode::Windowed));

    wakfu::VulkanOptions vopts{};
    vopts.vsync = false;
    vopts.fxaa = true;
    vopts.anisotropic_filtering = 16U;
    vopts.maintain_aspect_16_9 = true;
    vopts.show_fps = true;

    wakfu::VulkanBackend vk;
    ASSERT_TRUE(vk.initialize(win.hwnd(), win.hinstance(), win.width(), win.height(),
                              &mem, true, vopts));

    ASSERT_TRUE(vk.begin_frame());

    // Scaled 2x (2560x1440) scene color + depth resolve must still resolve as 1280x720 guest dims without .apb crop
    auto* color_att = vk.ensure_color_target(0U, 2560U, 1440U);
    auto* depth_att = vk.ensure_depth_target(128U, 2560U, 1440U);
    ASSERT_TRUE(color_att != nullptr);
    ASSERT_TRUE(depth_att != nullptr);
    const float clear_col[4] = {0.2f, 0.6f, 0.8f, 1.0f};
    vk.clear_targets(color_att, depth_att, true, clear_col, true, 1.0f, 0U,
                     VkRect2D{{0, 0}, {2560U, 1440U}});
    vk.resolve_edram_to_texture(color_att, 0x08838000U, 2560U, 1440U, 2560U, 1440U, 0U, 0U,
                                6U, 0x00000688U, 1280U, 720U);
    vk.resolve_edram_depth_to_texture(depth_att, 0x084A0000U, 2560U, 1440U, 2560U, 1440U, 0U, 0U,
                                      0U, 1280U, 720U);

    wakfu::xenos::DecodedTextureFetch fetch_scene{};
    fetch_scene.type = 2U;
    fetch_scene.dimension = 1U;
    fetch_scene.base_phys = 0x08838000U;
    fetch_scene.width = 1280U;
    fetch_scene.height = 720U;
    const uint32_t scene_slot = vk.texture_cache().resolve_texture(fetch_scene, vk.current_cmd());
    const auto* scene_rt = vk.texture_cache().find_resolved_rt_at(0x08838000U);
    ASSERT_TRUE(scene_rt != nullptr);
    ASSERT_EQ(scene_rt->width, 2560U);
    ASSERT_EQ(scene_rt->height, 1440U);
    ASSERT_EQ(scene_slot, scene_rt->descriptor_index);

    wakfu::xenos::DecodedTextureFetch fetch_depth{};
    fetch_depth.type = 2U;
    fetch_depth.dimension = 1U;
    fetch_depth.base_phys = 0x084A0000U;
    fetch_depth.width = 1280U;
    fetch_depth.height = 720U;
    const uint32_t depth_slot = vk.texture_cache().resolve_texture(fetch_depth, vk.current_cmd());
    const auto* depth_rt = vk.texture_cache().find_resolved_rt_at(0x084A0000U);
    ASSERT_TRUE(depth_rt != nullptr);
    ASSERT_EQ(depth_slot, depth_rt->descriptor_index);

    // Scaled offscreen Mina .apm (512x512 guest) at 2x (1024x1024) and 3x (1536x1536)
    auto* mina_att_2x = vk.ensure_color_target(512U, 512U, 512U, 2.0f);
    ASSERT_TRUE(mina_att_2x != nullptr);
    ASSERT_EQ(mina_att_2x->width, 1120U);   // align80(512) = 560 * 2 = 1120
    ASSERT_EQ(mina_att_2x->height, 1024U);  // align32(512) = 512 * 2 = 1024
    const float mina_col[4] = {0.1f, 0.7f, 0.9f, 1.0f};
    vk.clear_targets(mina_att_2x, nullptr, true, mina_col, false, 1.0f, 0U,
                     VkRect2D{{0, 0}, {1024U, 1024U}});
    vk.resolve_edram_to_texture(mina_att_2x, 0x096AC000U, 1024U, 1024U, 1024U, 1024U, 0U, 0U,
                                6U, 0x00000688U, 512U, 512U);
    wakfu::xenos::DecodedTextureFetch fetch_mina{};
    fetch_mina.type = 2U;
    fetch_mina.dimension = 1U;
    fetch_mina.base_phys = 0x096AC000U;
    fetch_mina.width = 512U;
    fetch_mina.height = 512U;
    const uint32_t mina_slot_2x = vk.texture_cache().resolve_texture(fetch_mina, vk.current_cmd());
    const auto* mina_rt_2x = vk.texture_cache().find_resolved_rt_at(0x096AC000U);
    ASSERT_TRUE(mina_rt_2x != nullptr);
    ASSERT_EQ(mina_rt_2x->width, 1024U);
    ASSERT_EQ(mina_rt_2x->height, 1024U);
    ASSERT_EQ(mina_slot_2x, mina_rt_2x->descriptor_index);

    auto* mina_att_3x = vk.ensure_color_target(512U, 512U, 512U, 3.0f);
    ASSERT_TRUE(mina_att_3x != nullptr);
    ASSERT_EQ(mina_att_3x->width, 1680U);
    ASSERT_EQ(mina_att_3x->height, 1536U);
    vk.clear_targets(mina_att_3x, nullptr, true, mina_col, false, 1.0f, 0U,
                     VkRect2D{{0, 0}, {1536U, 1536U}});
    vk.resolve_edram_to_texture(mina_att_3x, 0x096AC000U, 1536U, 1536U, 1536U, 1536U, 0U, 0U,
                                6U, 0x00000688U, 512U, 512U);
    const uint32_t mina_slot_3x = vk.texture_cache().resolve_texture(fetch_mina, vk.current_cmd());
    const auto* mina_rt_3x = vk.texture_cache().find_resolved_rt_at(0x096AC000U);
    ASSERT_TRUE(mina_rt_3x != nullptr);
    ASSERT_EQ(mina_rt_3x->width, 1536U);
    ASSERT_EQ(mina_rt_3x->height, 1536U);
    ASSERT_EQ(mina_slot_3x, mina_rt_3x->descriptor_index);

    // Offscreen .apb prop (250x200 draw vs 256x224 resolve) must share the exact same backing
    // eDRAM attachment at 1.5x / 2x / 3x and crop proportionally GPU-side without validation errors.
    for (float s : {1.5f, 2.0f, 3.0f}) {
        auto* draw_att = vk.ensure_color_target(256U, 250U, 200U, s);
        auto* res_att = vk.ensure_color_target(256U, 256U, 224U, s);
        ASSERT_TRUE(draw_att != nullptr);
        ASSERT_TRUE(draw_att == res_att);
    }

    auto scale_val = [](uint32_t v, float s) -> uint32_t {
        return static_cast<uint32_t>(std::lround(static_cast<double>(v) * static_cast<double>(s)));
    };
    wakfu::xenos::DecodedTextureFetch fetch_apb{};
    fetch_apb.type = 2U;
    fetch_apb.dimension = 1U;
    fetch_apb.base_phys = 0x08B00000U;
    fetch_apb.width = 250U;
    fetch_apb.height = 200U;
    for (float s : {1.0f, 1.5f, 2.0f, 3.0f}) {
        auto* apb_att = vk.ensure_color_target(256U, 250U, 200U, s);
        ASSERT_TRUE(apb_att != nullptr);
        const uint32_t gw = scale_val(256U, s);
        const uint32_t gh = scale_val(224U, s);
        const uint32_t cw = scale_val(250U, s);
        const uint32_t ch = scale_val(200U, s);
        const float apb_col[4] = {0.8f, 0.4f, 0.2f, 1.0f};
        vk.clear_targets(apb_att, nullptr, true, apb_col, false, 1.0f, 0U,
                         VkRect2D{{0, 0}, {cw, ch}});
        vk.resolve_edram_to_texture(apb_att, 0x08B00000U, gw, gh, cw, ch, 0U, 0U,
                                    6U, 0x00000688U, 256U, 224U);
        const uint32_t apb_crop_slot = vk.texture_cache().resolve_texture(fetch_apb, vk.current_cmd());
        const auto* apb_rt = vk.texture_cache().find_resolved_rt_at(0x08B00000U);
        const auto* apb_cropped = vk.texture_cache().find_cached_texture(fetch_apb);
        ASSERT_TRUE(apb_rt != nullptr);
        ASSERT_TRUE(apb_cropped != nullptr);
        ASSERT_TRUE(apb_crop_slot != 0U && apb_crop_slot != apb_rt->descriptor_index);
        ASSERT_EQ(apb_cropped->descriptor_index, apb_crop_slot);
        ASSERT_EQ(apb_cropped->width, cw);
        ASSERT_EQ(apb_cropped->height, ch);
        ASSERT_EQ(apb_cropped->guest_width, 250U);
        ASSERT_EQ(apb_cropped->guest_height, 200U);
    }

    // Present through FXAA + 16:9 letterbox + capture 2560x1440 PNG
    const auto tag = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path cap_png =
        std::filesystem::temp_directory_path() / ("wakfu_vk_opts_" + tag + ".png");
    bool non_black = false;
    wakfu::FrameImageStats fstats{};
    ASSERT_TRUE(vk.present_and_capture(0x08838000U, true, cap_png, &non_black, &fstats));
    ASSERT_TRUE(non_black);
    ASSERT_EQ(fstats.total_pixels, 2560ULL * 1440ULL);
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::is_regular_file(cap_png, ec));
    {
        std::ifstream pfs(cap_png, std::ios::binary);
        uint8_t hdr[24]{};
        pfs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        ASSERT_EQ(pfs.gcount(), static_cast<std::streamsize>(sizeof(hdr)));
        const uint32_t png_w = (static_cast<uint32_t>(hdr[16]) << 24U) | (static_cast<uint32_t>(hdr[17]) << 16U) |
                               (static_cast<uint32_t>(hdr[18]) << 8U) | static_cast<uint32_t>(hdr[19]);
        const uint32_t png_h = (static_cast<uint32_t>(hdr[20]) << 24U) | (static_cast<uint32_t>(hdr[21]) << 16U) |
                               (static_cast<uint32_t>(hdr[22]) << 8U) | static_cast<uint32_t>(hdr[23]);
        ASSERT_EQ(png_w, 2560U);
        ASSERT_EQ(png_h, 1440U);
    }
    std::filesystem::remove(cap_png, ec);

    ASSERT_EQ(vk.validation_errors(), 0ULL);
    ASSERT_EQ(vk.validation_warnings(), 0ULL);
    vk.shutdown();
    win.shutdown();
    return 0;
}

int test_game_data_prep() {
    const auto tag = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / ("wakfu_prep_test_" + tag);
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    // 1. Empty game directory (even with a readme txt) must not be treated as usable game input.
    {
        std::ofstream readme(tmp_dir / "METTI_QUI_I_FILE_DI_GIOCO.txt", std::ios::binary);
        readme << "empty";
    }
    ASSERT_TRUE(!wakfu::has_usable_game_input(tmp_dir));

    // 2. Folder containing a >= 0xB000 byte LIVE container must be detected.
    {
        const std::filesystem::path stfs_path = tmp_dir / "584109AA" / "000D0000" / "container.bin";
        std::filesystem::create_directories(stfs_path.parent_path(), ec);
        std::vector<char> dummy(0xB000U, 0);
        std::memcpy(dummy.data(), "LIVE", 4);
        std::ofstream ofs(stfs_path, std::ios::binary);
        ofs.write(dummy.data(), static_cast<std::streamsize>(dummy.size()));
    }
    ASSERT_TRUE(wakfu::has_usable_game_input(tmp_dir));

    std::filesystem::remove_all(tmp_dir / "584109AA", ec);
    ASSERT_TRUE(!wakfu::has_usable_game_input(tmp_dir));

    // 3. Extracted default.xex + Media/ must also be detected.
    {
        std::filesystem::create_directories(tmp_dir / "Media", ec);
        std::ofstream xex_ofs(tmp_dir / "default.xex", std::ios::binary);
        xex_ofs << "XEX2";
    }
    ASSERT_TRUE(wakfu::has_usable_game_input(tmp_dir));
    std::filesystem::remove_all(tmp_dir, ec);

    // 4. C++ CNG AES-128 decryption of extracted/default.xex must match extracted/default.pe byte-for-byte.
    const std::filesystem::path xex_path = "extracted/default.xex";
    const std::filesystem::path pe_path = "extracted/default.pe";
    if (std::filesystem::is_regular_file(xex_path, ec) &&
        std::filesystem::is_regular_file(pe_path, ec)) {
        auto read_bytes = [](const std::filesystem::path& p) {
            std::ifstream ifs(p, std::ios::binary | std::ios::ate);
            const auto sz = ifs.tellg();
            std::vector<uint8_t> out(static_cast<size_t>(sz));
            ifs.seekg(0, std::ios::beg);
            ifs.read(reinterpret_cast<char*>(out.data()), sz);
            return out;
        };
        const auto xex_bytes = read_bytes(xex_path);
        const auto expected_pe = read_bytes(pe_path);
        std::vector<uint8_t> decrypted_pe;
        std::string err;
        ASSERT_TRUE(wakfu::decrypt_xex2_to_pe_bytes(xex_bytes, decrypted_pe, &err));
        ASSERT_EQ(decrypted_pe.size(), expected_pe.size());
        ASSERT_TRUE(std::memcmp(decrypted_pe.data(), expected_pe.data(), expected_pe.size()) == 0);
    }

    return 0;
}

int test_recomp_launcher_support() {
    const auto tag = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / ("wakfu_rl_test_" + tag);
    const std::filesystem::path data_dir = tmp_dir / "data";
    const std::filesystem::path src_dir = tmp_dir / "src_game";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(src_dir / "Media", ec);

    // 1. Opt-in data dir override redirects config, saves, game, userdata, logs, and restores cleanly.
    const auto default_root = wakfu::resolve_project_root();
    wakfu::set_data_dir_override(data_dir);
    ASSERT_TRUE(wakfu::resolve_data_dir() == data_dir);
    ASSERT_TRUE(wakfu::resolve_default_config_path() == (data_dir / "wakfu_config.json"));
    ASSERT_TRUE(wakfu::resolve_saves_dir() == (data_dir / "saves"));
    ASSERT_TRUE(wakfu::resolve_game_data_dir(default_root) == (data_dir / "game"));
    ASSERT_TRUE(wakfu::resolve_userdata_dir(default_root) == (data_dir / "userdata"));
    ASSERT_TRUE(wakfu::resolve_logs_dir(default_root) == (data_dir / "logs"));
    wakfu::set_data_dir_override({});
    ASSERT_TRUE(wakfu::resolve_data_dir().empty());
    ASSERT_TRUE(wakfu::resolve_default_config_path() == (default_root / "wakfu_config.json"));
    ASSERT_TRUE(wakfu::resolve_saves_dir() == (default_root / "saves"));

    // 2. Opt-in log file creation and rotation.
    const std::filesystem::path log_path = data_dir / "logs" / "wakfu_recomp.log";
    ASSERT_TRUE(wakfu::log::set_log_file(log_path));
    wakfu::log::info("RecompLauncher unit test log entry");
    wakfu::log::close_log_file();
    ASSERT_TRUE(std::filesystem::is_regular_file(log_path, ec));
    {
        std::ifstream lfs(log_path, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(lfs)), std::istreambuf_iterator<char>());
        ASSERT_TRUE(content.find("RecompLauncher unit test log entry") != std::string::npos);
    }

    // 3. Invalid inputs must return wrong_input = true.
    {
        const std::filesystem::path bad_file = tmp_dir / "not_stfs.iso";
        std::ofstream ofs(bad_file, std::ios::binary);
        ofs << "NOT_AN_STFS_PACKAGE";
        ofs.close();
        const auto res = wakfu::prepare_game_from_input(bad_file, data_dir / "game");
        ASSERT_TRUE(!res.ok);
        ASSERT_TRUE(res.wrong_input);
    }
    {
        const std::filesystem::path empty_dir = tmp_dir / "empty_folder";
        std::filesystem::create_directories(empty_dir, ec);
        const auto res = wakfu::prepare_game_from_input(empty_dir, data_dir / "game");
        ASSERT_TRUE(!res.ok);
        ASSERT_TRUE(res.wrong_input);
    }

    // 4. Valid extracted input prepares cleanly, verifies Title ID 584109AA, cleans stale .tmp,
    //    reports already_built on re-run and keeps_copy empty-input re-run.
    const std::filesystem::path real_xex = "extracted/default.xex";
    if (std::filesystem::is_regular_file(real_xex, ec)) {
        uint32_t tid = 0U;
        std::string err;
        ASSERT_TRUE(wakfu::read_xex2_title_id(real_xex, tid, &err));
        ASSERT_EQ(tid, wakfu::kWakfuTitleId);

        std::filesystem::copy_file(real_xex, src_dir / "default.xex",
                                   std::filesystem::copy_options::overwrite_existing, ec);
        {
            std::ofstream mfs(src_dir / "Media" / "marker.txt", std::ios::binary);
            mfs << "ok";
        }
        const std::filesystem::path out_game = data_dir / "game";
        std::filesystem::create_directories(out_game, ec);
        {
            std::ofstream stale_tmp(out_game / "stale_leftover.tmp", std::ios::binary);
            stale_tmp << "partial";
        }

        const auto res1 = wakfu::prepare_game_from_input(src_dir, out_game);
        ASSERT_TRUE(res1.ok);
        ASSERT_TRUE(!res1.already_built);
        ASSERT_TRUE(std::filesystem::is_regular_file(out_game / "default.pe", ec));
        ASSERT_TRUE(std::filesystem::is_regular_file(out_game / "default.xex", ec));
        ASSERT_TRUE(std::filesystem::is_regular_file(out_game / ".wakfu_prepared_v1", ec));
        ASSERT_TRUE(!std::filesystem::exists(out_game / "stale_leftover.tmp", ec));

        const auto res2 = wakfu::prepare_game_from_input(src_dir, out_game);
        ASSERT_TRUE(res2.ok);
        ASSERT_TRUE(res2.already_built);

        const auto res_kept = wakfu::prepare_game_from_input({}, out_game);
        ASSERT_TRUE(res_kept.ok);
        ASSERT_TRUE(res_kept.already_built);
    }

    std::filesystem::remove_all(tmp_dir, ec);
    return 0;
}

}  // namespace

int main() {
    if (test_config_roundtrip_and_sanitization() != 0) return 1;
    if (test_controls_and_audio_qol() != 0) return 1;
    if (test_vulkan_options_and_scaled_rt_validation() != 0) return 1;
    if (test_game_data_prep() != 0) return 1;
    if (test_recomp_launcher_support() != 0) return 1;
    std::printf("[PASS] unit_config_and_launcher: config JSON, controls sync, audio volume/mute, FXAA+AF16+2x RT Vulkan validation, STFS/XEX2 prep, RecompLauncher OK\n");
    return 0;
}
