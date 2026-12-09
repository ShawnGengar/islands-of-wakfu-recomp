#include "runtime/runtime.h"

#include "audio/audio_headless.h"
#include "gpu/pm4_processor.h"
#include "gpu/shader_cache.h"
#include "gpu/vd_headless.h"
#include "gpu/vulkan_backend.h"
#include "gpu/win32_window.h"
#include "input/input_manager.h"
#include "kernel/import_stubs.h"
#include "kernel/memory_manager.h"
#include "kernel/rtl_xex.h"
#include "kernel/threading.h"
#include "kernel/vfs.h"
#include "kernel/xam.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"
#include "runtime/log.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

namespace wakfu {

namespace {
struct AutoScriptStep {
    uint64_t start = 0;
    uint64_t end = 0;
    uint16_t buttons = 0;
    bool pulse_a = false;
    bool pulse_start = false;
    bool heavy_relative = false;  // "H<start>-<end>": relative to the first gameplay-heavy frame
    int16_t lx = 0;
    int16_t ly = 0;
};

std::vector<AutoScriptStep> parse_auto_script(const char* env_str) {
    std::vector<AutoScriptStep> out;
    if (!env_str || env_str[0] == '\0') {
        return out;
    }
    std::stringstream ss(env_str);
    std::string item;
    while (std::getline(ss, item, ';')) {
        const size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        const std::string range = item.substr(0, colon);
        const std::string acts = item.substr(colon + 1);
        AutoScriptStep st{};
        std::string r = range;
        if (!r.empty() && (r[0] == 'H' || r[0] == 'h')) {
            st.heavy_relative = true;
            r = r.substr(1);
        }
        const size_t dash = r.find('-');
        if (dash == std::string::npos) continue;
        st.start = std::strtoull(r.substr(0, dash).c_str(), nullptr, 10);
        st.end = std::strtoull(r.substr(dash + 1).c_str(), nullptr, 10);
        std::stringstream as(acts);
        std::string tok;
        while (std::getline(as, tok, '+')) {
            if (tok == "A") st.buttons |= xbtn::kA;
            else if (tok == "B") st.buttons |= xbtn::kB;
            else if (tok == "X") st.buttons |= xbtn::kX;
            else if (tok == "Y") st.buttons |= xbtn::kY;
            else if (tok == "START") st.buttons |= xbtn::kStart;
            else if (tok == "BACK") st.buttons |= xbtn::kBack;
            else if (tok == "UP") st.buttons |= xbtn::kDpadUp;
            else if (tok == "DOWN") st.buttons |= xbtn::kDpadDown;
            else if (tok == "LEFT") st.buttons |= xbtn::kDpadLeft;
            else if (tok == "RIGHT") st.buttons |= xbtn::kDpadRight;
            else if (tok == "PA") st.pulse_a = true;
            else if (tok == "PS") st.pulse_start = true;
            else if (tok.rfind("LX=", 0) == 0) st.lx = static_cast<int16_t>(std::atoi(tok.c_str() + 3));
            else if (tok.rfind("LY=", 0) == 0) st.ly = static_cast<int16_t>(std::atoi(tok.c_str() + 3));
        }
        out.push_back(st);
    }
    return out;
}
}  // namespace

Runtime::Runtime() = default;
Runtime::~Runtime() {
    shutdown();
}

bool Runtime::initialize(GuestMemory& memory,
                         const LoadedModuleInfo& module_info,
                         FunctionTable& function_table,
                         const std::filesystem::path& game_dir_override) {
    if (initialized_) {
        return true;
    }

    memory_ = &memory;
    module_info_ = &module_info;
    function_table_ = &function_table;
    instance_ = this;
    shutting_down_.store(false, std::memory_order_release);
    exit_code_.store(0, std::memory_order_release);

    memory_manager_ = std::make_unique<MemoryManager>(memory);
    if (!memory_manager_->initialize()) {
        return false;
    }

    thread_manager_ = std::make_unique<ThreadManager>(memory, *memory_manager_, function_table);
    if (!thread_manager_->initialize()) {
        return false;
    }

    vfs_ = std::make_unique<Vfs>(memory, *thread_manager_);
    const std::filesystem::path root_dir = resolve_project_root();
    const std::filesystem::path resolved_game_dir =
        game_dir_override.empty() ? resolve_game_data_dir(root_dir) : game_dir_override;
    if (!vfs_->initialize(resolved_game_dir,
                          resolve_userdata_dir(root_dir),
                          resolve_saves_dir())) {
        return false;
    }

    input_ = std::make_unique<InputManager>();
    if (!input_->initialize()) {
        return false;
    }

    vd_ = std::make_unique<VdHeadless>(memory, *memory_manager_, function_table);
    if (!vd_->initialize()) {
        return false;
    }

    xam_ = std::make_unique<XamState>(
        memory, *memory_manager_, *thread_manager_, module_info, vfs_.get(), input_.get());
    if (!xam_->initialize()) {
        return false;
    }

    audio_ = std::make_unique<AudioHeadless>(memory, memory_manager_.get(), &function_table);
    if (!audio_->initialize()) {
        return false;
    }

    initialized_ = true;
    return true;
}

void Runtime::shutdown() {
    if (!initialized_) {
        return;
    }
    request_shutdown(0);

    if (vd_) {
        vd_->stop();
    }
    if (audio_) {
        audio_->shutdown();
    }
    if (thread_manager_) {
        thread_manager_->join_all_workers();
    }
    if (input_) {
        input_->shutdown();
    }
    if (xam_) {
        xam_->shutdown();
    }

    audio_.reset();
    xam_.reset();
    vd_.reset();
    input_.reset();
    vfs_.reset();
    thread_manager_.reset();
    memory_manager_.reset();

    if (instance_ == this) {
        instance_ = nullptr;
    }
    initialized_ = false;
}

void Runtime::register_all_hooks() {
    ImportHooks::reset_hooks();
    memory_manager_->register_hooks();
    thread_manager_->register_hooks();
    vfs_->register_hooks();
    RtlXex::register_hooks();
    xam_->register_hooks();
    vd_->register_hooks();
    audio_->register_hooks();
}

void Runtime::request_shutdown(uint32_t exit_code) noexcept {
    exit_code_.store(exit_code, std::memory_order_release);
    shutting_down_.store(true, std::memory_order_release);
    if (thread_manager_) {
        thread_manager_->notify_all_waiters();
    }
    if (vd_) {
        vd_->notify_frame_waiters();
    }
}

bool Runtime::run_headless(uint64_t target_swap_frames, uint32_t* out_exit_code) {
    if (!initialized_) {
        return false;
    }

    vd_->set_pace_60hz(false);
    audio_->set_wasapi_enabled(false);
    vd_->set_headless_target_frames(target_swap_frames, [this]() {
        request_shutdown(0);
    });
    vd_->start();

    PPCFunc* const entry = function_table_->lookup(module_info_->entry_point);
    if (!entry) {
        log::error("Runtime: entry point 0x%08X not found", module_info_->entry_point);
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();
    uint32_t code = thread_manager_->run_main_thread(module_info_->entry_point, entry);
    const auto t1 = std::chrono::steady_clock::now();
    const double ms =
        std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count() / 1000.0;

    request_shutdown(code);
    vd_->stop();
    audio_->shutdown();
    thread_manager_->join_all_workers();

    if (out_exit_code) {
        *out_exit_code = code;
    }

    log::info("Boot M3 stats: elapsed=%.1f ms, VdSwap=%llu, VBlanks=%llu, PM4_pkts=%llu, "
              "Threads=%u, VFS_opens=%llu (%llu B read)",
              ms,
              static_cast<unsigned long long>(vd_->swap_count()),
              static_cast<unsigned long long>(vd_->vblank_count()),
              static_cast<unsigned long long>(vd_->pm4_packets_processed()),
              thread_manager_->total_threads_created(),
              static_cast<unsigned long long>(vfs_->files_opened()),
              static_cast<unsigned long long>(vfs_->bytes_read()));

    return vd_->swap_count() >= target_swap_frames || vd_->swap_count() >= 1;
}

bool Runtime::run_gpu(const GpuRunOptions& opts, uint32_t* out_exit_code) {
    if (!initialized_) {
        return false;
    }

    ShaderCache shaders;
    if (!shaders.load(opts.shader_cache_path)) {
        log::error("Runtime GPU: failed to load ShaderCache from %s",
                   opts.shader_cache_path.string().c_str());
        return false;
    }

    const char* env_val = std::getenv("WAKFU_VK_VALIDATION");
    const bool enable_validation =
        opts.vk_validation || (env_val != nullptr && env_val[0] != '\0' && env_val[0] != '0');

    Win32Window window;
    const bool visible = !opts.hide_window;
    const bool no_activate = (opts.capture_frame > 0) || opts.hide_window;
    window.set_input_manager(input_.get());
    if (!window.initialize(opts.window_width, opts.window_height, visible, no_activate,
                           L"Islands of Wakfu [wakfu-recomp]", opts.display_mode)) {
        log::error("Runtime GPU: failed to initialize Win32 window");
        return false;
    }
    window.set_on_close([this]() { request_shutdown(0); });

    VulkanOptions vk_opts{};
    vk_opts.vsync = opts.vsync;
    vk_opts.fxaa = (opts.antialiasing == AntialiasingMode::Fxaa);
    vk_opts.anisotropic_filtering = opts.anisotropic_filtering;
    vk_opts.maintain_aspect_16_9 = true;
    vk_opts.show_fps = opts.show_fps;

    VulkanBackend vulkan;
    if (!vulkan.initialize(opts.hide_window ? nullptr : window.hwnd(), window.hinstance(),
                           window.width(), window.height(),
                           memory_, enable_validation, vk_opts)) {
        log::error("Runtime GPU: failed to initialize Vulkan 1.3 backend");
        window.shutdown();
        return false;
    }
    memory_manager_->set_phys_free_callback([&vulkan](uint32_t phys_addr, uint32_t byte_size) {
        vulkan.texture_cache().notify_physical_free(phys_addr, byte_size);
    });

    // WAKFU_FORCE_PACE=1 keeps live 60 Hz pacing even for scripted captures (reproduces live-play timing).
    const char* force_pace_env = std::getenv("WAKFU_FORCE_PACE");
    const bool force_pace = force_pace_env != nullptr && force_pace_env[0] != '\0' && force_pace_env[0] != '0';
    uint32_t configured_fps = 0U;
    if (force_pace) {
        configured_fps = 60U;
    } else if (opts.max_frames == 0 && opts.capture_frame == 0) {
        configured_fps = opts.fps_cap_explicit ? opts.fps_cap : 60U;
    }
    vd_->set_fps_limit(configured_fps);

    const char* mute_env = std::getenv("WAKFU_AUDIO_MUTE");
    const char* cap_audio_env = std::getenv("WAKFU_CAPTURE_AUDIO");
    const bool capture_audio = cap_audio_env != nullptr && cap_audio_env[0] != '\0' && cap_audio_env[0] != '0';
    const bool mute = opts.mute_audio || (mute_env != nullptr && mute_env[0] != '\0' && mute_env[0] != '0') ||
                      (opts.capture_frame > 0 && !capture_audio);
    audio_->set_master_volume(static_cast<float>(std::min(opts.master_volume, 100U)) / 100.0f);
    audio_->set_background_muted(opts.mute_in_background && !window.is_focused());
    audio_->set_wasapi_enabled(!mute);

    Pm4Processor pm4;
    Pm4ProcessorConfig pm4_cfg{};
    pm4_cfg.max_frames = opts.max_frames;
    pm4_cfg.capture_frame = opts.capture_frame;
    pm4_cfg.capture_path = opts.capture_path;
    pm4_cfg.wait_non_empty = opts.wait_non_empty;
    pm4_cfg.internal_scale = opts.internal_scale;

    const auto auto_steps = parse_auto_script(std::getenv("WAKFU_AUTO_SCRIPT"));
    // WAKFU_AUTO_HEAVY_CAPTURE=<delay>: on the first gameplay-heavy frame (>=80 draws), release all scripted
    // inputs and retarget --capture-frame to (swap + delay). Makes in-level captures independent of the
    // (non-deterministic) loading time.
    const char* heavy_cap_env = std::getenv("WAKFU_AUTO_HEAVY_CAPTURE");
    const uint64_t heavy_capture_delay =
        (heavy_cap_env != nullptr) ? std::strtoull(heavy_cap_env, nullptr, 10) : 0ULL;
    bool heavy_latched = false;
    uint64_t heavy_latch_swap = 0;
    uint64_t prev_log_draws = 0;
    uint32_t low_draw_streak = 0;
    bool in_heavy_scene = false;
    auto apply_auto_script = [this, &auto_steps, &pm4, &prev_log_draws, &low_draw_streak, &in_heavy_scene,
                              heavy_capture_delay, &heavy_latched, &heavy_latch_swap](uint64_t swap_idx) {
        if (auto_steps.empty()) {
            return;
        }
        const uint64_t cur_draws = pm4.stats().draws;
        const uint64_t fdraws = cur_draws - prev_log_draws;
        prev_log_draws = cur_draws;
        const bool heavy = (fdraws >= 80U);
        if (heavy && heavy_capture_delay > 0ULL && !heavy_latched) {
            heavy_latched = true;
            heavy_latch_swap = swap_idx;
            pm4.retarget_capture_frame(swap_idx + heavy_capture_delay);
            log::info("[AUTO] first heavy frame at swap=%llu -> inputs released, capture at swap=%llu",
                      static_cast<unsigned long long>(swap_idx),
                      static_cast<unsigned long long>(swap_idx + heavy_capture_delay));
        }
        if (heavy != in_heavy_scene) {
            if (heavy || ++low_draw_streak >= 10U) {
                in_heavy_scene = heavy;
                low_draw_streak = 0;
                log::info("[AUTO] swap=%llu frame_draws=%llu total_draws=%llu",
                          static_cast<unsigned long long>(swap_idx),
                          static_cast<unsigned long long>(fdraws),
                          static_cast<unsigned long long>(cur_draws));
            }
        } else {
            low_draw_streak = 0;
        }
        if ((swap_idx % 4000ULL) == 0ULL && swap_idx > 0) {
            log::info("[AUTO-HB] swap=%llu frame_draws=%llu total_draws=%llu",
                      static_cast<unsigned long long>(swap_idx),
                      static_cast<unsigned long long>(fdraws),
                      static_cast<unsigned long long>(cur_draws));
        }
        GuestGamepad pad{};
        for (const auto& st : auto_steps) {
            // Absolute segments stop at the heavy latch; "H<start>-<end>" segments are relative to it.
            if (heavy_latched != st.heavy_relative) continue;
            const uint64_t t = st.heavy_relative ? (swap_idx - heavy_latch_swap) : swap_idx;
            if (t >= st.start && t < st.end) {
                pad.buttons |= st.buttons;
                if (st.pulse_a && (swap_idx % 8ULL) < 2ULL) {
                    pad.buttons |= xbtn::kA;
                }
                if (st.pulse_start && (swap_idx % 8ULL) < 2ULL) {
                    pad.buttons |= xbtn::kStart;
                }
                if (st.lx != 0) pad.thumb_lx = st.lx;
                if (st.ly != 0) pad.thumb_ly = st.ly;
            }
        }
        input_->set_synthetic_pad(0, true, pad);
    };
    if (!auto_steps.empty()) {
        log::info("[AUTO] Loaded %zu script segments", auto_steps.size());
        apply_auto_script(0);
    }

    bool intro_skip_active = opts.skip_intro_logos && auto_steps.empty();
    uint32_t intro_menu_streak = 0;
    uint64_t prev_skip_draws = 0;
    const auto intro_skip_start = std::chrono::steady_clock::now();
    if (intro_skip_active) {
        vd_->set_fps_limit(0U);
        audio_->set_skip_muted(true);
    }

    auto apply_intro_skip = [&](uint64_t swap_idx) {
        if (!intro_skip_active) {
            return;
        }
        const uint64_t cur_draws = pm4.stats().draws;
        const uint64_t frame_draws = cur_draws - prev_skip_draws;
        prev_skip_draws = cur_draws;

        if (swap_idx > 30ULL && frame_draws >= 15ULL) {
            ++intro_menu_streak;
        } else {
            intro_menu_streak = 0U;
        }

        const double elapsed_sec = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - intro_skip_start).count();
        if (intro_menu_streak >= 3U || elapsed_sec >= 10.0 || swap_idx >= 48000ULL) {
            intro_skip_active = false;
            input_->clear_synthetic_pad(0);
            vd_->set_fps_limit(configured_fps);
            audio_->set_skip_muted(false);
            log::info("[QOL] Intro logos skipped at swap=%llu (elapsed=%.2fs)",
                      static_cast<unsigned long long>(swap_idx), elapsed_sec);
            return;
        }

        GuestGamepad pad{};
        if (frame_draws < 12ULL && swap_idx >= 15ULL && (swap_idx % 16ULL) < 2ULL) {
            pad.buttons = xbtn::kStart | xbtn::kA;
        }
        input_->set_synthetic_pad(0, true, pad);
    };

    if (!pm4.initialize(*memory_, *memory_manager_, shaders, vulkan, &window, pm4_cfg,
                        [this, &opts, &window, &vulkan, &apply_auto_script, &apply_intro_skip](
                            uint64_t completed, bool should_stop) {
                            if (window.consume_fps_toggle()) {
                                vulkan.set_show_fps(!vulkan.show_fps());
                            }
                            audio_->set_background_muted(
                                opts.mute_in_background && !window.is_focused());
                            apply_auto_script(completed);
                            apply_intro_skip(completed);
                            if (xam_) {
                                xam_->achievements().on_frame();
                            }
                            vd_->notify_gpu_swap_completed(completed);
                            if (should_stop) {
                                request_shutdown(0);
                            }
                        },
                        [this](uint32_t cpu_mask) {
                            vd_->fire_cp_irq_from_worker(cpu_mask);
                        })) {
        log::error("Runtime GPU: failed to initialize PM4 processor");
        vulkan.shutdown();
        window.shutdown();
        return false;
    }

    vd_->attach_pm4_processor(&pm4);
    vd_->start();

    PPCFunc* const entry = function_table_->lookup(module_info_->entry_point);
    if (!entry) {
        log::error("Runtime GPU: entry point 0x%08X not found", module_info_->entry_point);
        request_shutdown(1);
        vd_->stop();
        vd_->attach_pm4_processor(nullptr);
        memory_manager_->set_phys_free_callback(nullptr);
        pm4.shutdown();
        vulkan.shutdown();
        window.shutdown();
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();
    uint32_t code = thread_manager_->run_main_thread(module_info_->entry_point, entry);
    const auto t1 = std::chrono::steady_clock::now();
    const double ms =
        std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count() / 1000.0;

    request_shutdown(code);
    vd_->stop();
    audio_->shutdown();
    thread_manager_->join_all_workers();
    vd_->attach_pm4_processor(nullptr);
    memory_manager_->set_phys_free_callback(nullptr);

    const Pm4Stats st = pm4.stats();
    const bool cap_done = pm4.capture_succeeded();
    const bool cap_non_black = pm4.capture_non_black();
    const FrameImageStats cap_stats = pm4.last_capture_stats();
    const size_t pipelines_built = vulkan.pipeline_count();
    const size_t textures_cached = vulkan.texture_cache().cached_count();
    const uint64_t val_errs = vulkan.validation_errors();
    const uint64_t val_warns = vulkan.validation_warnings();

    pm4.shutdown();
    vulkan.shutdown();
    window.set_input_manager(nullptr);
    window.shutdown();

    if (out_exit_code) {
        *out_exit_code = code;
    }

    log::info("GPU M5 stats: elapsed=%.1f ms, Swaps=%llu, Draws=%llu, Clears=%llu, Resolves=%llu, "
              "Pipelines=%zu, Textures=%zu, VS=%llu/%llu, PS=%llu/%llu",
              ms,
              static_cast<unsigned long long>(st.swaps),
              static_cast<unsigned long long>(st.draws),
              static_cast<unsigned long long>(st.clears),
              static_cast<unsigned long long>(st.resolves),
              pipelines_built,
              textures_cached,
              static_cast<unsigned long long>(st.vs_resolved),
              static_cast<unsigned long long>(st.vs_resolved + st.vs_missed),
              static_cast<unsigned long long>(st.ps_resolved),
              static_cast<unsigned long long>(st.ps_resolved + st.ps_missed));

    if (opts.capture_frame > 0) {
        log::info("Frame capture: done=%s, non_black=%llu/%llu, unique_colors=%zu, avg_luma=%.2f -> %s",
                  cap_done ? "yes" : "no",
                  static_cast<unsigned long long>(cap_stats.non_black_pixels),
                  static_cast<unsigned long long>(cap_stats.total_pixels),
                  cap_stats.unique_colors,
                  cap_stats.avg_luma,
                  opts.capture_path.string().c_str());
    }

    if (enable_validation && (val_errs > 0 || val_warns > 0)) {
        return false;
    }
    if (opts.capture_frame > 0) {
        if (!cap_done) {
            return false;
        }
        if (opts.wait_non_empty && !cap_non_black) {
            return false;
        }
        return true;
    }
    return st.swaps >= 1 || window.is_closed();
}

}  // namespace wakfu
