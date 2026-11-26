#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace wakfu {

// Checks whether game_dir contains either ready-to-run extracted files (default.pe + Media/),
// default.xex, or a raw Xbox 360 STFS container (LIVE / PIRS / CON ) up to depth 4.
bool has_usable_game_input(const std::filesystem::path& game_dir);

// Decrypts and decompresses a retail Xbox 360 XEX2 image into a PE binary using Win32 CNG AES-128.
bool decrypt_xex2_to_pe_bytes(const std::vector<uint8_t>& xex,
                              std::vector<uint8_t>& out_pe,
                              std::string* out_error = nullptr);

// Extracts an Xbox 360 STFS container (LIVE / PIRS / CON ) into output_dir.
bool extract_stfs_container(const std::filesystem::path& container_path,
                            const std::filesystem::path& output_dir,
                            std::string* out_error = nullptr);

// Prepares game_dir so default.pe, default.xex, and Media/ exist:
//  1. If default.pe and Media/ already exist -> fast-path true.
//  2. If default.xex is missing -> scans game_dir for an STFS container and extracts it.
//  3. If default.pe is missing -> decrypts default.xex into default.pe.
//  4. Verifies default.pe + Media/ exist.
bool prepare_game_data_directory(const std::filesystem::path& game_dir,
                                 std::string* out_error = nullptr);

}  // namespace wakfu
