#include "config/wakfu_config.h"
#include "gpu/vd_headless.h"
#include "kernel/kernel_globals.h"
#include "kernel/threading.h"
#include "kernel/vfs.h"
#include "loader/game_data_prep.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <windows.h>

namespace {
uint8_t* g_crash_guest_base = nullptr;

void log_symbol_for_rip(uintptr_t rip) {
    HMODULE hmod = nullptr;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(rip), &hmod);
    const uintptr_t rel = hmod ? (rip - reinterpret_cast<uintptr_t>(hmod)) : 0;

    if (HMODULE dbg = LoadLibraryA("dbghelp.dll")) {
        using FnSymInit = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
        using FnSymFromAddr = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, void*);
        auto pSymInit = reinterpret_cast<FnSymInit>(GetProcAddress(dbg, "SymInitialize"));
        auto pSymFromAddr = reinterpret_cast<FnSymFromAddr>(GetProcAddress(dbg, "SymFromAddr"));
        if (pSymInit && pSymFromAddr) {
            HANDLE proc = GetCurrentProcess();
            pSymInit(proc, nullptr, TRUE);
            alignas(8) unsigned char buf[sizeof(ULONG) * 2 + 80 + 256]{};
            // SYMBOL_INFO minimal header layout: SizeOfStruct=88 at +0, MaxNameLen=255 at +80, Name at +84
            *reinterpret_cast<uint32_t*>(buf + 0) = 88;
            *reinterpret_cast<uint32_t*>(buf + 80) = 255;
            DWORD64 disp = 0;
            if (pSymFromAddr(proc, static_cast<DWORD64>(rip), &disp, buf)) {
                const char* name = reinterpret_cast<const char*>(buf + 84);
                wakfu::log::error("  Crash symbol: %s + 0x%llX (mod+0x%llX)",
                                  name, static_cast<unsigned long long>(disp),
                                  static_cast<unsigned long long>(rel));
                return;
            }
        }
    }
    wakfu::log::error("  Crash module offset: mod+0x%llX", static_cast<unsigned long long>(rel));
}

void log_stack_backtrace() {
    void* frames[32]{};
    const USHORT captured = CaptureStackBackTrace(0, 28, frames, nullptr);
    HMODULE main_mod = GetModuleHandleA(nullptr);
    const uintptr_t main_base = reinterpret_cast<uintptr_t>(main_mod);
    for (USHORT i = 0; i < captured; ++i) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(frames[i]);
        HMODULE fmod = nullptr;
        GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr), &fmod);
        if (fmod == main_mod && addr >= main_base) {
            wakfu::log::error("  frame[%2u]: mod+0x%llX",
                              static_cast<unsigned>(i),
                              static_cast<unsigned long long>(addr - main_base));
        } else {
            wakfu::log::error("  frame[%2u]: ext=%p", static_cast<unsigned>(i), frames[i]);
        }
    }
}

void log_runtime_crash_stats() {
    if (auto* rt = wakfu::Runtime::instance()) {
        wakfu::log::error("  Crash stats: VdSwap=%llu, VBlanks=%llu, PM4_pkts=%llu, Threads=%u, VFS_opens=%llu (%llu B read)",
                          static_cast<unsigned long long>(rt->vd().swap_count()),
                          static_cast<unsigned long long>(rt->vd().vblank_count()),
                          static_cast<unsigned long long>(rt->vd().pm4_packets_processed()),
                          rt->threads().total_threads_created(),
                          static_cast<unsigned long long>(rt->vfs().files_opened()),
                          static_cast<unsigned long long>(rt->vfs().bytes_read()));
    }
}

LONG WINAPI wakfu_unhandled_exception_filter(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord) {
        const auto* rec = ep->ExceptionRecord;
        const uintptr_t rip = reinterpret_cast<uintptr_t>(rec->ExceptionAddress);
        if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2 &&
            g_crash_guest_base != nullptr) {
            const uintptr_t fault = static_cast<uintptr_t>(rec->ExceptionInformation[1]);
            const uintptr_t base = reinterpret_cast<uintptr_t>(g_crash_guest_base);
            if (fault >= base && fault < base + 0x100000000ULL) {
                wakfu::log::error("Guest access violation (%s) at guest_va=0x%08X (rip=%p)",
                                  rec->ExceptionInformation[0] ? "write" : "read",
                                  static_cast<uint32_t>(fault - base),
                                  reinterpret_cast<void*>(rip));
                log_symbol_for_rip(rip);
                log_runtime_crash_stats();
                log_stack_backtrace();
                wakfu::log::stub_tracker().dump_summary();
                return EXCEPTION_EXECUTE_HANDLER;
            }
        }
        wakfu::log::error("Unhandled exception code=0x%08lX at rip=%p",
                          rec->ExceptionCode, reinterpret_cast<void*>(rip));
        log_symbol_for_rip(rip);
        log_runtime_crash_stats();
        log_stack_backtrace();
        wakfu::log::stub_tracker().dump_summary();
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
}  // namespace

int main(int argc, char** argv) {
    std::filesystem::path pe_path;
    std::filesystem::path xex_path;
    std::filesystem::path explicit_game_input;
    bool explicit_pe = false;
    bool explicit_xex = false;
    bool explicit_shader_cache = false;
    bool check_loader = false;
    bool headless = false;
    bool gpu_mode = false;
    bool prepare_mode = false;
    bool max_frames_set = false;
    uint64_t max_frames = 5;
    wakfu::GpuRunOptions gpu_opts{};
    bool has_explicit_config = false;
    std::filesystem::path config_path;
    bool cli_hide_window = false;
    bool cli_vk_validation = false;
    bool cli_mute = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--pe" && i + 1 < argc) {
            pe_path = argv[++i];
            explicit_pe = true;
        } else if (arg == "--xex" && i + 1 < argc) {
            xex_path = argv[++i];
            explicit_xex = true;
        } else if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
            has_explicit_config = true;
        } else if (arg == "--data" && i + 1 < argc) {
            wakfu::set_data_dir_override(argv[++i]);
        } else if (arg.rfind("--data=", 0) == 0) {
            wakfu::set_data_dir_override(arg.substr(7));
        } else if (arg == "--game" && i + 1 < argc) {
            explicit_game_input = argv[++i];
        } else if (arg.rfind("--game=", 0) == 0) {
            explicit_game_input = arg.substr(7);
        } else if (arg == "--prepare") {
            prepare_mode = true;
        } else if (arg == "--check-loader") {
            check_loader = true;
            headless = false;
            gpu_mode = false;
        } else if (arg == "--headless") {
            headless = true;
            gpu_mode = false;
        } else if (arg == "--gpu") {
            gpu_mode = true;
            headless = false;
        } else if (arg == "--max-frames" && i + 1 < argc) {
            max_frames = static_cast<uint64_t>(std::strtoull(argv[++i], nullptr, 10));
            max_frames_set = true;
        } else if (arg == "--capture-frame" && i + 2 < argc) {
            gpu_opts.capture_frame = static_cast<uint64_t>(std::strtoull(argv[++i], nullptr, 10));
            if (gpu_opts.capture_frame == 0) {
                gpu_opts.capture_frame = 1;
            }
            gpu_opts.capture_path = argv[++i];
            if (!headless && !check_loader) {
                gpu_mode = true;
            }
        } else if (arg == "--wait-non-empty") {
            gpu_opts.wait_non_empty = true;
        } else if (arg == "--hide-window") {
            cli_hide_window = true;
        } else if (arg == "--vk-validation") {
            cli_vk_validation = true;
        } else if (arg == "--mute") {
            cli_mute = true;
        } else if (arg == "--shader-cache" && i + 1 < argc) {
            gpu_opts.shader_cache_path = argv[++i];
            explicit_shader_cache = true;
        }
    }

    if (!check_loader && !headless && !prepare_mode) {
        gpu_mode = true;
    }
    if (headless && max_frames == 0) {
        max_frames = 1;
    }
    gpu_opts.max_frames = max_frames_set ? max_frames : 0ULL;

    const std::filesystem::path project_root = wakfu::resolve_project_root();
    std::filesystem::path game_dir = wakfu::resolve_game_data_dir(project_root);
    if (!explicit_shader_cache) {
        gpu_opts.shader_cache_path = wakfu::resolve_shader_cache_path(project_root);
    }

    if (prepare_mode) {
        SetConsoleOutputCP(CP_UTF8);
        const auto res = wakfu::prepare_game_from_input(
            explicit_game_input,
            game_dir,
            [](float p, const std::string& msg) {
                std::fprintf(stdout, "progress %.2f %s\n", std::clamp(p, 0.0f, 1.0f), msg.c_str());
                std::fflush(stdout);
            });
        if (res.ok && res.already_built) {
            std::fprintf(stdout, "progress 1 Already built\n");
            std::fflush(stdout);
            return 0;
        }
        if (res.ok) {
            std::fprintf(stdout, "progress 1 Ready\n");
            std::fflush(stdout);
            return 0;
        }
        if (res.wrong_input) {
            std::string single_line = res.message;
            for (char& ch : single_line) {
                if (ch == '\r' || ch == '\n') ch = ' ';
            }
            std::fprintf(stdout, "wrong-input game %s\n", single_line.c_str());
            std::fflush(stdout);
            return 1;
        }
        std::fprintf(stderr, "%s\n", res.message.c_str());
        std::fflush(stderr);
        return 1;
    }

    const bool interactive_gpu =
        gpu_mode && !headless && !check_loader && gpu_opts.capture_path.empty() && !max_frames_set;
    const char* rl_env = std::getenv("RECOMPLAUNCHER");
    const bool under_recomplauncher = (rl_env != nullptr && rl_env[0] != '\0');
    const bool file_logging_active = interactive_gpu || !wakfu::resolve_data_dir().empty();
    if (file_logging_active) {
        wakfu::log::set_log_file(wakfu::resolve_logs_dir(project_root) / "wakfu_recomp.log");
    }

    if (!explicit_pe && !explicit_xex) {
        std::error_code ec;
        if (!explicit_game_input.empty()) {
            const bool input_is_dir = std::filesystem::is_directory(explicit_game_input, ec);
            if (input_is_dir &&
                std::filesystem::is_regular_file(explicit_game_input / "default.pe", ec) &&
                std::filesystem::is_directory(explicit_game_input / "Media", ec)) {
                game_dir = explicit_game_input;
            } else if (input_is_dir &&
                       wakfu::resolve_data_dir().empty() &&
                       std::filesystem::is_regular_file(explicit_game_input / "default.xex", ec) &&
                       std::filesystem::is_directory(explicit_game_input / "Media", ec)) {
                game_dir = explicit_game_input;
                std::string prep_err;
                if (!wakfu::prepare_game_data_directory(game_dir, &prep_err)) {
                    wakfu::log::error("%s", prep_err.c_str());
                    if (interactive_gpu && !cli_hide_window && !under_recomplauncher) {
                        MessageBoxA(nullptr, prep_err.c_str(), "Islands of Wakfu - File di gioco mancanti",
                                    MB_ICONERROR | MB_OK);
                    }
                    wakfu::log::close_log_file();
                    return 3;
                }
            } else {
                const auto prep = wakfu::prepare_game_from_input(explicit_game_input, game_dir);
                if (!prep.ok) {
                    wakfu::log::error("%s", prep.message.c_str());
                    if (interactive_gpu && !cli_hide_window && !under_recomplauncher) {
                        MessageBoxA(nullptr, prep.message.c_str(), "Islands of Wakfu - File di gioco non validi",
                                    MB_ICONERROR | MB_OK);
                    }
                    wakfu::log::close_log_file();
                    return 3;
                }
            }
        } else {
            std::string prep_err;
            if (!wakfu::prepare_game_data_directory(game_dir, &prep_err)) {
                wakfu::log::error("%s", prep_err.c_str());
                if (interactive_gpu && !cli_hide_window && !under_recomplauncher) {
                    MessageBoxA(nullptr, prep_err.c_str(), "Islands of Wakfu - File di gioco mancanti",
                                MB_ICONERROR | MB_OK);
                }
                wakfu::log::close_log_file();
                return 3;
            }
        }
        pe_path = game_dir / "default.pe";
        xex_path = game_dir / "default.xex";
    } else if (!explicit_pe) {
        pe_path = game_dir / "default.pe";
    } else if (!explicit_xex) {
        xex_path = game_dir / "default.xex";
    }
    if (has_explicit_config || interactive_gpu) {
        const std::filesystem::path resolved_cfg =
            has_explicit_config ? config_path : wakfu::resolve_default_config_path();
        wakfu::WakfuConfig cfg{};
        std::string cfg_err;
        if (!wakfu::load_config_file(resolved_cfg, cfg, &cfg_err)) {
            if (has_explicit_config) {
                wakfu::log::error("Failed to load config file '%s': %s",
                                  resolved_cfg.string().c_str(), cfg_err.c_str());
                wakfu::log::close_log_file();
                return 2;
            }
            wakfu::log::warn("Config file '%s' invalid (%s); falling back to defaults",
                             resolved_cfg.string().c_str(), cfg_err.c_str());
            cfg = wakfu::WakfuConfig{};
        }
        gpu_opts.display_mode = cfg.display_mode;
        gpu_opts.window_width = cfg.window_width;
        gpu_opts.window_height = cfg.window_height;
        gpu_opts.internal_scale = cfg.internal_scale;
        gpu_opts.antialiasing = cfg.antialiasing;
        gpu_opts.anisotropic_filtering = cfg.anisotropic_filtering;
        gpu_opts.vsync = cfg.vsync;
        gpu_opts.fps_cap = cfg.fps_cap;
        gpu_opts.fps_cap_explicit = true;
        gpu_opts.show_fps = cfg.show_fps;
        gpu_opts.master_volume = cfg.master_volume;
        gpu_opts.mute_in_background = cfg.mute_in_background;
        gpu_opts.skip_intro_logos = cfg.skip_intro_logos;
        wakfu::log::info("Config loaded from %s (mode=%s %ux%u scale=%.1fx aa=%s af=%ux vsync=%s fps=%u vol=%u%% bg_mute=%d skip_intro=%d)",
                         resolved_cfg.string().c_str(),
                         wakfu::display_mode_to_string(cfg.display_mode),
                         cfg.window_width, cfg.window_height,
                         cfg.internal_scale,
                         wakfu::antialiasing_to_string(cfg.antialiasing),
                         cfg.anisotropic_filtering,
                         cfg.vsync ? "on" : "off",
                         cfg.fps_cap,
                         cfg.master_volume,
                         cfg.mute_in_background ? 1 : 0,
                         cfg.skip_intro_logos ? 1 : 0);
    }

    if (const char* rl_mode = std::getenv("RECOMPLAUNCHER_MODE")) {
        if (std::strcmp(rl_mode, "bigpicture") == 0 &&
            gpu_opts.display_mode == wakfu::WindowDisplayMode::Windowed) {
            gpu_opts.display_mode = wakfu::WindowDisplayMode::Borderless;
        }
    }

    const std::filesystem::path runtime_game_dir =
        (!explicit_pe && !explicit_xex) ? game_dir : std::filesystem::path{};

    gpu_opts.hide_window = cli_hide_window;
    gpu_opts.vk_validation = cli_vk_validation;
    gpu_opts.mute_audio = cli_mute;

    wakfu::GuestMemory memory;
    if (!memory.initialize()) {
        return 1;
    }
    g_crash_guest_base = memory.base();
    SetUnhandledExceptionFilter(&wakfu_unhandled_exception_filter);

    wakfu::LoadedModuleInfo module_info;
    if (!wakfu::PeLoader::load(memory, pe_path, xex_path, module_info)) {
        return 1;
    }

    if (!wakfu::KernelGlobals::initialize(memory, module_info)) {
        return 1;
    }

    wakfu::FunctionTable fn_table;
    if (!fn_table.initialize(memory, module_info)) {
        return 1;
    }

    PPCFunc* const entry_fn = fn_table.lookup(module_info.entry_point);
    if (!entry_fn) {
        wakfu::log::error("Entry point 0x%08X not present in FunctionTable", module_info.entry_point);
        return 1;
    }

    wakfu::log::info("Guest 4 GB reserved at %p (TitleID=0x%08X, Entry=0x%08X)",
                     static_cast<const void*>(memory.base()),
                     module_info.title_id,
                     module_info.entry_point);
    wakfu::log::info("Loaded PE [0x%08X..0x%08X): %zu sections, %zu .pdata funcs, XDBF=0x%08X (%u B)",
                     module_info.image_base,
                     module_info.image_base + module_info.image_size,
                     module_info.sections.size(),
                     module_info.pdata.size(),
                     module_info.xdbf.va,
                     module_info.xdbf.size);
    wakfu::log::info("IAT imports=%zu (xam=%zu, xboxkrnl=%zu), 12 kernel globals initialized at 0x%08X",
                     module_info.iat_slots.size(),
                     module_info.xam_import_count(),
                     module_info.xboxkrnl_import_count(),
                     wakfu::KernelGlobals::kKernelGlobalsBase);
    wakfu::log::info("FunctionTable ready: %zu functions mapped at 0x%08X, %zu IAT thunks patched, entry 0x%08X -> %p",
                     fn_table.size(),
                     wakfu::FunctionTable::kLookupTableBase,
                     fn_table.patched_iat_count(),
                     module_info.entry_point,
                     reinterpret_cast<const void*>(entry_fn));

    if (check_loader) {
        wakfu::log::info("Loader & Recomp dispatch check OK (Milestone 2).");
        wakfu::log::close_log_file();
        return 0;
    }

    if (headless) {
        wakfu::log::stub_tracker().reset();
        wakfu::Runtime runtime;
        if (!runtime.initialize(memory, module_info, fn_table, runtime_game_dir)) {
            wakfu::log::error("Failed to initialize runtime subsystems");
            wakfu::log::close_log_file();
            return 1;
        }
        runtime.register_all_hooks();

        uint32_t exit_code = 0;
        const bool ok = runtime.run_headless(max_frames, &exit_code);
        wakfu::log::stub_tracker().dump_summary();
        runtime.shutdown();

        if (!ok) {
            wakfu::log::error("Headless boot failed to reach target frames (%llu).",
                              static_cast<unsigned long long>(max_frames));
            wakfu::log::close_log_file();
            return 1;
        }
        wakfu::log::info("Headless CPU boot OK (exit_code=%u).", exit_code);
        wakfu::log::close_log_file();
        return 0;
    }

    if (gpu_mode) {
        wakfu::log::stub_tracker().reset();
        wakfu::Runtime runtime;
        if (!runtime.initialize(memory, module_info, fn_table, runtime_game_dir)) {
            wakfu::log::error("Failed to initialize runtime subsystems");
            wakfu::log::close_log_file();
            return 1;
        }
        runtime.register_all_hooks();

        uint32_t exit_code = 0;
        const bool ok = runtime.run_gpu(gpu_opts, &exit_code);
        wakfu::log::stub_tracker().dump_summary();
        runtime.shutdown();

        if (!ok) {
            wakfu::log::error("GPU run failed (exit_code=%u).", exit_code);
            wakfu::log::close_log_file();
            return interactive_gpu ? 4 : 1;
        }
        wakfu::log::info("GPU Vulkan render run OK (exit_code=%u).", exit_code);
        wakfu::log::close_log_file();
        return 0;
    }

    wakfu::log::close_log_file();
    return 0;
}
