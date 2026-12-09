#pragma once

#include "config/wakfu_config.h"

#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>

namespace wakfu {

class FunctionTable;
class GuestMemory;
class MemoryManager;
class ThreadManager;
class VdHeadless;
class Vfs;
class XamState;
class AudioHeadless;
class InputManager;
struct LoadedModuleInfo;

struct GpuRunOptions {
    uint64_t max_frames = 0;  // 0 = interactive until window closes
    uint64_t capture_frame = 0;
    std::filesystem::path capture_path;
    bool wait_non_empty = false;
    bool hide_window = false;
    bool vk_validation = false;
    bool mute_audio = false;
    std::filesystem::path shader_cache_path = "build/shaders/shader_cache.bin";

    WindowDisplayMode display_mode = WindowDisplayMode::Windowed;
    uint32_t window_width = 1280U;
    uint32_t window_height = 720U;
    float internal_scale = 1.0f;
    AntialiasingMode antialiasing = AntialiasingMode::Off;
    uint32_t anisotropic_filtering = 0U;
    bool vsync = true;
    uint32_t fps_cap = 60U;
    bool fps_cap_explicit = false;
    bool show_fps = false;
    uint32_t master_volume = 100U;
    bool mute_in_background = false;
    bool skip_intro_logos = false;
};

struct GuestThreadExit : public std::exception {
    uint32_t exit_code = 0;
    explicit GuestThreadExit(uint32_t code = 0) : exit_code(code) {}
    const char* what() const noexcept override { return "GuestThreadExit"; }
};

struct GuestProcessExit : public std::exception {
    uint32_t exit_code = 0;
    explicit GuestProcessExit(uint32_t code = 0) : exit_code(code) {}
    const char* what() const noexcept override { return "GuestProcessExit"; }
};

class Runtime {
public:
    Runtime();
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    static Runtime* instance() noexcept { return instance_; }

    bool initialize(GuestMemory& memory,
                    const LoadedModuleInfo& module_info,
                    FunctionTable& function_table,
                    const std::filesystem::path& game_dir_override = {});
    void shutdown();

    void register_all_hooks();

    // Execute from module_info.entry_point (_xstart) in headless mode until
    // target_swap_frames is reached (or guest exits).
    bool run_headless(uint64_t target_swap_frames, uint32_t* out_exit_code = nullptr);

    // Execute with desktop Win32 window + Vulkan 1.3 backend + PM4 processor.
    bool run_gpu(const GpuRunOptions& opts, uint32_t* out_exit_code = nullptr);

    void request_shutdown(uint32_t exit_code = 0) noexcept;
    bool is_shutting_down() const noexcept {
        return shutting_down_.load(std::memory_order_acquire);
    }
    uint32_t process_exit_code() const noexcept {
        return exit_code_.load(std::memory_order_acquire);
    }

    GuestMemory& memory() noexcept { return *memory_; }
    const GuestMemory& memory() const noexcept { return *memory_; }
    const LoadedModuleInfo& module_info() const noexcept { return *module_info_; }
    FunctionTable& function_table() noexcept { return *function_table_; }

    MemoryManager& memory_manager() noexcept { return *memory_manager_; }
    ThreadManager& threads() noexcept { return *thread_manager_; }
    Vfs& vfs() noexcept { return *vfs_; }
    VdHeadless& vd() noexcept { return *vd_; }
    XamState& xam() noexcept { return *xam_; }
    AudioHeadless& audio() noexcept { return *audio_; }
    InputManager& input() noexcept { return *input_; }

private:
    static inline Runtime* instance_ = nullptr;

    GuestMemory* memory_ = nullptr;
    const LoadedModuleInfo* module_info_ = nullptr;
    FunctionTable* function_table_ = nullptr;

    std::unique_ptr<MemoryManager> memory_manager_;
    std::unique_ptr<ThreadManager> thread_manager_;
    std::unique_ptr<Vfs> vfs_;
    std::unique_ptr<VdHeadless> vd_;
    std::unique_ptr<XamState> xam_;
    std::unique_ptr<AudioHeadless> audio_;
    std::unique_ptr<InputManager> input_;

    std::atomic<bool> shutting_down_{false};
    std::atomic<uint32_t> exit_code_{0};
    bool initialized_ = false;
};

}  // namespace wakfu
