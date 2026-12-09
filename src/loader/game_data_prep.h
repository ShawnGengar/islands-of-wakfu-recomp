#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace wakfu {

constexpr uint32_t kWakfuTitleId = 0x584109AAU;

using PrepProgressCallback = std::function<void(float progress, const std::string& message)>;

struct PrepareResult {
    bool ok = false;
    bool already_built = false;
    bool wrong_input = false;
    std::string message;
};

// Checks whether game_dir contains either ready-to-run extracted files (default.pe + Media/),
// default.xex, or a raw Xbox 360 STFS container (LIVE / PIRS / CON ) up to depth 4.
bool has_usable_game_input(const std::filesystem::path& game_dir);

// Reads the Xbox 360 Title ID from an STFS package header (LIVE / PIRS / CON ).
bool read_stfs_title_id(const std::filesystem::path& stfs_path,
                        uint32_t& out_title_id,
                        std::string* out_error = nullptr);

// Reads the Xbox 360 Title ID from an XEX2 ExecutionInfo optional header.
bool read_xex2_title_id(const std::filesystem::path& xex_path,
                        uint32_t& out_title_id,
                        std::string* out_error = nullptr);

// Decrypts and decompresses a retail Xbox 360 XEX2 image into a PE binary using Win32 CNG AES-128.
bool decrypt_xex2_to_pe_bytes(const std::vector<uint8_t>& xex,
                              std::vector<uint8_t>& out_pe,
                              std::string* out_error = nullptr);

// Extracts an Xbox 360 STFS container (LIVE / PIRS / CON ) into output_dir.
bool extract_stfs_container(const std::filesystem::path& container_path,
                            const std::filesystem::path& output_dir,
                            std::string* out_error = nullptr,
                            const PrepProgressCallback& progress = {});

// Prepares game_dir so default.pe, default.xex, and Media/ exist:
//  1. If default.pe and Media/ already exist -> fast-path true.
//  2. If default.xex is missing -> scans game_dir for an STFS container and extracts it.
//  3. If default.pe is missing -> decrypts default.xex into default.pe.
//  4. Verifies default.pe + Media/ exist.
bool prepare_game_data_directory(const std::filesystem::path& game_dir,
                                 std::string* out_error = nullptr);

// Prepares out_game_dir from an explicit player copy (STFS file or extracted/STFS folder),
// or verifies/rebuilds existing data when input_path is empty (keeps_copy).
PrepareResult prepare_game_from_input(const std::filesystem::path& input_path,
                                      const std::filesystem::path& out_game_dir,
                                      const PrepProgressCallback& progress = {});

}  // namespace wakfu
