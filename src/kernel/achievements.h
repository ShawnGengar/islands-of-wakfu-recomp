#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace wakfu {

struct AchievementDefinition {
    uint32_t id = 0;
    uint32_t image_id = 0;
    uint32_t gamerscore = 0;
    uint32_t flags = 0;
    std::string title;
    std::string description;
    std::string unachieved_description;
};

// Parse Xbox 360 XDBF (SPA) resource containing XACH + XSTR tables.
// Returns true if a valid XDBF header and XACH table were parsed.
bool parse_xdbf_achievements(const uint8_t* data,
                             size_t size,
                             std::vector<AchievementDefinition>& out);

class AchievementManager {
public:
    AchievementManager() = default;
    ~AchievementManager();

    AchievementManager(const AchievementManager&) = delete;
    AchievementManager& operator=(const AchievementManager&) = delete;

    // Initialize achievement definitions from XDBF bytes, load persisted unlocks from
    // unlock_store_path (e.g. saves/achievements.json), and optionally connect to
    // RecompLauncher via the Recomp Achievements SDK.
    bool initialize(const uint8_t* xdbf_data,
                    size_t xdbf_size,
                    const std::filesystem::path& unlock_store_path,
                    bool init_sdk = true);

    void shutdown();

    // Unlock a native Xbox 360 achievement by ID.
    // Returns true if newly unlocked, false if already unlocked.
    bool unlock(uint32_t achievement_id);

    // Notify SDK that a savegame was opened/loaded.
    void notify_save_loaded();

    // Per-frame SDK pump (reads launcher messages; no-op when disconnected).
    void on_frame();

    const std::vector<AchievementDefinition>& definitions() const noexcept { return definitions_; }
    const AchievementDefinition* find_definition(uint32_t achievement_id) const noexcept;
    bool is_unlocked(uint32_t achievement_id) const;
    size_t unlocked_count() const;
    bool sdk_connected() const noexcept { return sdk_connected_; }

private:
    void load_persisted_unlocks();
    bool save_persisted_unlocks() const;

    mutable std::mutex mutex_;
    std::vector<AchievementDefinition> definitions_;
    std::unordered_set<uint32_t> unlocked_ids_;
    std::filesystem::path unlock_store_path_;
    bool sdk_initialized_ = false;
    bool sdk_connected_ = false;
};

}  // namespace wakfu
