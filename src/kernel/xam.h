#pragma once

#include "kernel/achievements.h"
#include "kernel/threading.h"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace wakfu {

class GuestMemory;
class InputManager;
class MemoryManager;
class Vfs;
struct LoadedModuleInfo;

struct StoredProfileSetting {
    uint8_t type = 0;            // XUSER_DATA_TYPE_*
    uint64_t raw_u64 = 0;        // scalar payload at +0x20
    std::vector<uint8_t> blob;   // binary/unicode payload (type 4 or 6)
};

struct ContentEntry {
    uint32_t device_id = 1;
    uint32_t content_type = 1;  // XCONTENTTYPE_SAVEDGAME
    std::string display_name;
    std::string file_name;
};

struct XamEnumeratorObject : public KernelObject {
    enum class Kind {
        StatsOrAchievements = 0,
        Content = 1,
    };

    XamEnumeratorObject() : KernelObject(KernelObject::Type::Enumerator) {}

    Kind kind = Kind::StatsOrAchievements;
    std::vector<ContentEntry> items;
    size_t cursor = 0;
};

class XamState {
public:
    static constexpr uint32_t kExecutionIdAddr = 0x8E002000U;
    static constexpr uint64_t kDefaultXuid = 0xE0000000DEADBEEFULL;

    XamState(GuestMemory& mem,
             MemoryManager& mm,
             ThreadManager& threads,
             const LoadedModuleInfo& module_info,
             Vfs* vfs = nullptr,
             InputManager* input = nullptr);

    bool initialize();
    void shutdown();
    void register_hooks();

    void set_vfs(Vfs* vfs) noexcept { vfs_ = vfs; }
    void set_input(InputManager* input) noexcept { input_ = input; }

    // Create a content enumerator handle over saves_root()
    uint32_t create_content_enumerator(uint32_t user_idx, uint32_t content_type);

    void set_profile_setting(uint32_t user_idx, uint32_t setting_id, StoredProfileSetting val);
    bool get_profile_setting(uint32_t user_idx, uint32_t setting_id, StoredProfileSetting& out) const;

    GuestMemory& memory() noexcept { return mem_; }
    MemoryManager& memory_manager() noexcept { return mm_; }
    ThreadManager& threads() noexcept { return threads_; }
    const LoadedModuleInfo& module_info() const noexcept { return module_info_; }
    Vfs* vfs() const noexcept { return vfs_; }
    InputManager* input() const noexcept { return input_; }
    AchievementManager& achievements() noexcept { return achievements_; }
    const AchievementManager& achievements() const noexcept { return achievements_; }

private:
    GuestMemory& mem_;
    MemoryManager& mm_;
    ThreadManager& threads_;
    const LoadedModuleInfo& module_info_;
    Vfs* vfs_ = nullptr;
    InputManager* input_ = nullptr;
    AchievementManager achievements_;
    mutable std::mutex profile_mutex_;
    std::unordered_map<uint64_t, StoredProfileSetting> profile_settings_;
};

}  // namespace wakfu
