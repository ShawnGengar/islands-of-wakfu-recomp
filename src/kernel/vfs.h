#pragma once

#include "kernel/threading.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace wakfu {

class GuestMemory;

struct FileObject : public KernelObject {
    FileObject() : KernelObject(KernelObject::Type::File) {}

    std::filesystem::path host_path;
    bool is_directory = false;
    bool readable = true;
    bool writable = false;
    uint64_t offset = 0;
    uint64_t file_size = 0;
    std::fstream stream;
    std::mutex io_mutex;

    // Directory enumeration state for NtQueryDirectoryFile
    std::vector<std::filesystem::directory_entry> dir_entries;
    size_t dir_index = 0;
    std::string dir_pattern;
    bool dir_enumerated = false;
};

class Vfs {
public:
    Vfs(GuestMemory& mem, ThreadManager& threads);

    bool initialize(const std::filesystem::path& game_root,
                    const std::filesystem::path& user_root,
                    const std::filesystem::path& saves_root = {});
    void register_hooks();

    void set_saves_root(const std::filesystem::path& saves_root);
    const std::filesystem::path& saves_root() const noexcept { return saves_root_; }

    bool mount_content_root(const std::string& root_name, const std::filesystem::path& host_dir);
    bool unmount_content_root(const std::string& root_name);
    bool is_content_root_mounted(const std::string& root_name) const;

    bool add_symlink(const std::string& link_name, const std::string& target);
    bool remove_symlink(const std::string& link_name);

    bool resolve_guest_path(const std::string& guest_path,
                            std::filesystem::path& out_host_path,
                            bool create_missing_parents = false) const;

    // Direct C++ helpers for unit tests & Nt* hooks
    uint32_t nt_open_or_create_file(uint32_t* out_handle,
                                    uint32_t desired_access,
                                    const std::string& guest_name,
                                    uint32_t root_dir_handle,
                                    uint32_t create_disposition,
                                    uint32_t create_options,
                                    uint32_t* out_io_info);

    int32_t nt_read_file(uint32_t handle,
                         uint32_t event_handle,
                         uint32_t buffer_va,
                         uint32_t length,
                         int64_t* byte_offset,
                         uint32_t* out_bytes_read);

    int32_t nt_write_file(uint32_t handle,
                          uint32_t event_handle,
                          uint32_t buffer_va,
                          uint32_t length,
                          int64_t* byte_offset,
                          uint32_t* out_bytes_written);

    int32_t nt_query_directory(uint32_t handle,
                               uint32_t buffer_va,
                               uint32_t length,
                               uint32_t info_class,
                               const std::string* file_name,
                               bool restart_scan,
                               bool return_single,
                               uint32_t* out_bytes_written);

    uint64_t files_opened() const noexcept { return files_opened_.load(std::memory_order_acquire); }
    uint64_t bytes_read() const noexcept { return bytes_read_.load(std::memory_order_acquire); }

    GuestMemory& memory() noexcept { return mem_; }
    ThreadManager& threads() noexcept { return threads_; }

private:
    static std::string normalize_key(const std::string& s);
    std::string expand_symlinks(const std::string& raw) const;
    static std::filesystem::path match_case_insensitive(const std::filesystem::path& root,
                                                        const std::vector<std::string>& components,
                                                        bool resolve_last_component);

    GuestMemory& mem_;
    ThreadManager& threads_;
    std::filesystem::path game_root_;
    std::filesystem::path user_root_;
    std::filesystem::path saves_root_;

    mutable std::mutex map_mutex_;
    std::unordered_map<std::string, std::string> symlinks_;
    std::unordered_map<std::string, std::filesystem::path> content_mounts_;

    std::atomic<uint64_t> files_opened_{0};
    std::atomic<uint64_t> bytes_read_{0};
};

}  // namespace wakfu
