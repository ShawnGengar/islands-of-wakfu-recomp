cmake_minimum_required(VERSION 3.25)
project(wakfu_recomp LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)

file(GLOB WAKFU_RECOMP_SHARDS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/generated/ppc_recomp.*.cpp"
)

add_library(wakfu_recomp_code STATIC
    ${WAKFU_RECOMP_SHARDS}
    src/recomp/generated/ppc_func_mapping.cpp
)

target_include_directories(wakfu_recomp_code PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/generated
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/XenonRecomp/thirdparty/simde
)

target_precompile_headers(wakfu_recomp_code PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/generated/ppc_recomp_shared.h"
)

if(MINGW)
    target_compile_options(wakfu_recomp_code PRIVATE
        -O2
        -msse4.1
        -mavx
        -fno-strict-aliasing
        -Wno-unused-variable
        -Wno-unused-label
        -Wno-unused-but-set-variable
        -Wno-parentheses-equality
        -Wno-null-arithmetic
        -Wno-unused-function
        -Wno-attributes
    )
endif()

add_library(wakfu_config STATIC
    src/config/wakfu_config.cpp
    src/loader/game_data_prep.cpp
)
target_include_directories(wakfu_config PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(wakfu_config PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
target_link_libraries(wakfu_config PUBLIC
    bcrypt
)
if(MINGW)
    target_compile_options(wakfu_config PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

set(RL_ACH_RETROACHIEVEMENTS OFF CACHE BOOL "" FORCE)
set(RL_ACH_TESTS OFF CACHE BOOL "" FORCE)
set(RL_ACH_SAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/RecompAchievements/sdk)

add_library(wakfu_core STATIC
    src/runtime/log.cpp
    src/runtime/runtime.cpp
    src/memory/guest_memory.cpp
    src/loader/pe_loader.cpp
    src/kernel/achievements.cpp
    src/kernel/kernel_globals.cpp
    src/kernel/import_stubs.cpp
    src/kernel/memory_manager.cpp
    src/kernel/threading.cpp
    src/kernel/vfs.cpp
    src/kernel/rtl_xex.cpp
    src/kernel/xam.cpp
    src/gpu/frame_capture.cpp
    src/gpu/pm4_processor.cpp
    src/gpu/shader_cache.cpp
    src/gpu/texture_cache.cpp
    src/gpu/vd_headless.cpp
    src/gpu/vulkan_backend.cpp
    src/gpu/win32_window.cpp
    src/input/input_manager.cpp
    src/audio/audio_headless.cpp
    src/audio/wasapi_output.cpp
    src/audio/xma_decoder.cpp
    src/recomp/function_table.cpp
)

add_executable(extract_runtime_shaders
    tools/extract_runtime_shaders.cpp
)
target_link_libraries(extract_runtime_shaders PRIVATE wakfu_core)

set(WAKFU_SHADER_CACHE_BIN "${CMAKE_BINARY_DIR}/shaders/shader_cache.bin")
set(WAKFU_SHADER_MANIFEST "${CMAKE_BINARY_DIR}/shaders/shader_manifest.json")
set(WAKFU_RUNTIME_SHADERS_DIR "${CMAKE_BINARY_DIR}/shaders/runtime")
set(WAKFU_TIMEOUT_RUNNER "${CMAKE_SOURCE_DIR}/tools/run_with_timeout.py")

add_custom_command(
    OUTPUT "${WAKFU_SHADER_CACHE_BIN}" "${WAKFU_SHADER_MANIFEST}"
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:extract_runtime_shaders>
            --pe "${CMAKE_SOURCE_DIR}/extracted/default.pe"
            --xex "${CMAKE_SOURCE_DIR}/extracted/default.xex"
            --out-dir "${WAKFU_RUNTIME_SHADERS_DIR}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/shader_pipeline.py"
            --shaders-dir "${CMAKE_SOURCE_DIR}/extracted/Media/Shaders"
            --pe "${CMAKE_SOURCE_DIR}/extracted/default.pe"
            --runtime-dir "${WAKFU_RUNTIME_SHADERS_DIR}"
            --xenos-recomp "${CMAKE_SOURCE_DIR}/third_party/XenosRecomp/build/XenosRecomp/XenosRecomp.exe"
            --common-hlsli "${CMAKE_SOURCE_DIR}/src/gpu/shaders/wakfu_shader_common.hlsli"
            --out-dir "${CMAKE_BINARY_DIR}/shaders"
    DEPENDS
        extract_runtime_shaders
        "${CMAKE_SOURCE_DIR}/tools/shader_pipeline.py"
        "${CMAKE_SOURCE_DIR}/src/gpu/shaders/wakfu_shader_common.hlsli"
        "${CMAKE_SOURCE_DIR}/third_party/XenosRecomp/build/XenosRecomp/XenosRecomp.exe"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Translating and validating Xenos shaders -> Vulkan 1.3 SPIR-V cache"
)

add_custom_target(wakfu_shaders ALL
    DEPENDS "${WAKFU_SHADER_CACHE_BIN}" "${WAKFU_SHADER_MANIFEST}"
)

if(DEFINED ENV{VULKAN_SDK} AND EXISTS "$ENV{VULKAN_SDK}/Include/vulkan/vulkan.h")
    set(WAKFU_VULKAN_SDK "$ENV{VULKAN_SDK}")
else()
    set(WAKFU_VULKAN_SDK "C:/VulkanSDK/1.4.363.0")
endif()

target_include_directories(wakfu_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    "${WAKFU_VULKAN_SDK}/Include"
)

target_compile_definitions(wakfu_core PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(wakfu_core PUBLIC
    wakfu_config
    wakfu_recomp_code
    rl_achievements
    "${WAKFU_VULKAN_SDK}/Lib/vulkan-1.lib"
    user32
    gdi32
    winmm
    ole32
)
target_link_libraries(wakfu_recomp_code PRIVATE wakfu_core)

if(MINGW)
    target_compile_options(wakfu_core PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Wno-missing-field-initializers
    )
    target_link_options(wakfu_core PUBLIC
        -static
        -Wl,--exclude-all-symbols
    )
endif()

add_executable(wakfu_recomp
    src/app/main.cpp
)
target_link_libraries(wakfu_recomp PRIVATE wakfu_core)
add_dependencies(wakfu_recomp wakfu_shaders)

add_executable(wakfu_launcher WIN32
    src/launcher/launcher_main.cpp
    src/launcher/launcher.rc
)
target_compile_definitions(wakfu_launcher PRIVATE
    UNICODE
    _UNICODE
)
target_link_libraries(wakfu_launcher PRIVATE
    wakfu_config
    comctl32
    uxtheme
    dwmapi
    gdiplus
    msimg32
    shell32
    gdi32
    user32
)
if(MINGW)
    target_compile_options(wakfu_launcher PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Wno-missing-field-initializers
    )
    target_link_options(wakfu_launcher PRIVATE
        -static
        -municode
        -mwindows
    )
endif()

add_executable(test_guest_memory
    tests/test_guest_memory.cpp
)
target_link_libraries(test_guest_memory PRIVATE wakfu_core)

add_executable(test_pe_and_kernel_globals
    tests/test_pe_and_kernel_globals.cpp
)
target_link_libraries(test_pe_and_kernel_globals PRIVATE wakfu_core)

add_executable(test_recomp_dispatch
    tests/test_recomp_dispatch.cpp
)
target_link_libraries(test_recomp_dispatch PRIVATE wakfu_core)

add_executable(test_vfs_and_kernel
    tests/test_vfs_and_kernel.cpp
)
target_link_libraries(test_vfs_and_kernel PRIVATE wakfu_core)

add_executable(test_shader_cache
    tests/test_shader_cache.cpp
)
target_link_libraries(test_shader_cache PRIVATE wakfu_core)
add_dependencies(test_shader_cache wakfu_shaders)

add_executable(test_input_and_saves
    tests/test_input_and_saves.cpp
)
target_link_libraries(test_input_and_saves PRIVATE wakfu_core)

add_executable(test_vd_swap_and_pm4
    tests/test_vd_swap_and_pm4.cpp
)
target_link_libraries(test_vd_swap_and_pm4 PRIVATE wakfu_core)
add_dependencies(test_vd_swap_and_pm4 wakfu_shaders)

add_executable(test_audio
    tests/test_audio.cpp
)
target_link_libraries(test_audio PRIVATE wakfu_core)

add_executable(test_texture_cache
    tests/test_texture_cache.cpp
)
target_link_libraries(test_texture_cache PRIVATE wakfu_core)

add_executable(test_config_and_launcher
    tests/test_config_and_launcher.cpp
)
target_link_libraries(test_config_and_launcher PRIVATE wakfu_core)

add_executable(test_achievements
    tests/test_achievements.cpp
)
target_link_libraries(test_achievements PRIVATE wakfu_core)

add_test(
    NAME timeout_runner_kill
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 2 --expect-timeout -- "${Python3_EXECUTABLE}" -c "import time; time.sleep(30)"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME timeout_runner_reject_over_25s
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 30 -- "${Python3_EXECUTABLE}" -c "pass"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)
set_tests_properties(timeout_runner_reject_over_25s PROPERTIES WILL_FAIL TRUE)

add_test(
    NAME unit_guest_memory
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_guest_memory>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_pe_and_kernel_globals
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_pe_and_kernel_globals>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_recomp_dispatch
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_recomp_dispatch>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_vfs_and_kernel
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_vfs_and_kernel>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME cli_check_loader
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:wakfu_recomp> --check-loader
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME boot_headless
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:wakfu_recomp> --headless --max-frames 5
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME validate_shaders_spirv
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/shader_pipeline.py" --verify-only "${CMAKE_BINARY_DIR}/shaders"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_shader_cache
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_shader_cache>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_input_and_saves
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_input_and_saves>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_vd_swap_and_pm4
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_vd_swap_and_pm4>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_audio
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_audio>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_texture_cache
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_texture_cache>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME render_first_frame
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/test_first_frame.py"
            --exe $<TARGET_FILE:wakfu_recomp>
            --out "${CMAKE_BINARY_DIR}/test_first_frame.png"
            --timeout-runner "${WAKFU_TIMEOUT_RUNNER}"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME render_post_xbla_menu
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/test_post_xbla_menu.py"
            --exe $<TARGET_FILE:wakfu_recomp>
            --out "${CMAKE_BINARY_DIR}/test_post_xbla_menu.png"
            --timeout-runner "${WAKFU_TIMEOUT_RUNNER}"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_config_and_launcher
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_config_and_launcher>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME unit_achievements
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:test_achievements>
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

add_test(
    NAME smoke_launcher_selftest
    COMMAND "${Python3_EXECUTABLE}" "${WAKFU_TIMEOUT_RUNNER}" --timeout 25 -- $<TARGET_FILE:wakfu_launcher> --self-test --config "${CMAKE_BINARY_DIR}/test_launcher_cfg.json"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

set_tests_properties(
    timeout_runner_kill
    timeout_runner_reject_over_25s
    unit_guest_memory
    unit_pe_and_kernel_globals
    unit_recomp_dispatch
    unit_vfs_and_kernel
    unit_shader_cache
    unit_input_and_saves
    unit_vd_swap_and_pm4
    unit_audio
    unit_texture_cache
    unit_config_and_launcher
    unit_achievements
    smoke_launcher_selftest
    validate_shaders_spirv
    cli_check_loader
    boot_headless
    render_first_frame
    render_post_xbla_menu
    PROPERTIES TIMEOUT 25
)
