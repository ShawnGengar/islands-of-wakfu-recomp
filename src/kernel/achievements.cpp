#include "kernel/achievements.h"

#include "runtime/log.h"

#include <rl_achievements.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace wakfu {

namespace {

constexpr uint32_t kXdbfMagic = 0x58444246U;      // "XDBF"
constexpr uint32_t kXachMagic = 0x58414348U;      // "XACH"
constexpr uint32_t kXstrMagic = 0x58535452U;      // "XSTR"
constexpr uint16_t kXdbfNsMetadata = 1U;
constexpr uint16_t kXdbfNsStrings = 3U;
constexpr uint64_t kXdbfIdXach = 0x58414348ULL;
constexpr uint64_t kXdbfLangEnglish = 1ULL;
constexpr size_t kXdbfHeaderSize = 24U;
constexpr size_t kXdbfEntrySize = 18U;
constexpr size_t kXdbfFreeEntrySize = 8U;
constexpr size_t kXachEntrySize = 36U;

inline uint16_t read_be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t read_be64(const uint8_t* p) {
    return (static_cast<uint64_t>(read_be32(p)) << 32) |
           static_cast<uint64_t>(read_be32(p + 4));
}

bool parse_xstr_chunk(const uint8_t* chunk,
                      size_t chunk_size,
                      std::unordered_map<uint16_t, std::string>& out_strings) {
    if (!chunk || chunk_size < 14U) {
        return false;
    }
    if (read_be32(chunk) != kXstrMagic) {
        return false;
    }
    const uint16_t count = read_be16(chunk + 12U);
    size_t pos = 14U;
    for (uint16_t i = 0; i < count; ++i) {
        if (pos + 4U > chunk_size) {
            break;
        }
        const uint16_t sid = read_be16(chunk + pos);
        const uint16_t slen = read_be16(chunk + pos + 2U);
        pos += 4U;
        if (pos + slen > chunk_size) {
            break;
        }
        out_strings[sid] = std::string(reinterpret_cast<const char*>(chunk + pos), slen);
        pos += slen;
    }
    return true;
}

}  // namespace

bool parse_xdbf_achievements(const uint8_t* data,
                             size_t size,
                             std::vector<AchievementDefinition>& out) {
    out.clear();
    if (!data || size < kXdbfHeaderSize) {
        return false;
    }
    if (read_be32(data) != kXdbfMagic) {
        return false;
    }

    const uint32_t max_entries = read_be32(data + 8U);
    const uint32_t num_entries = read_be32(data + 12U);
    const uint32_t free_max = read_be32(data + 16U);

    if (num_entries > max_entries || max_entries > 65536U || free_max > 65536U) {
        return false;
    }

    const size_t entries_bytes = static_cast<size_t>(max_entries) * kXdbfEntrySize;
    const size_t free_bytes = static_cast<size_t>(free_max) * kXdbfFreeEntrySize;
    const size_t data_base = kXdbfHeaderSize + entries_bytes + free_bytes;
    if (data_base > size) {
        return false;
    }

    struct RawEntry {
        uint16_t ns = 0;
        uint64_t id = 0;
        uint32_t off = 0;
        uint32_t len = 0;
    };

    const RawEntry* xach_entry = nullptr;
    const RawEntry* xstr_en = nullptr;
    const RawEntry* xstr_fallback = nullptr;
    std::vector<RawEntry> entries;
    entries.reserve(num_entries);

    for (uint32_t i = 0; i < num_entries; ++i) {
        const uint8_t* ep = data + kXdbfHeaderSize + static_cast<size_t>(i) * kXdbfEntrySize;
        RawEntry e{};
        e.ns = read_be16(ep + 0U);
        e.id = read_be64(ep + 2U);
        e.off = read_be32(ep + 10U);
        e.len = read_be32(ep + 14U);
        entries.push_back(e);
    }

    for (const auto& e : entries) {
        if (e.ns == kXdbfNsMetadata && e.id == kXdbfIdXach) {
            xach_entry = &e;
        } else if (e.ns == kXdbfNsStrings) {
            if (e.id == kXdbfLangEnglish) {
                xstr_en = &e;
            } else if (!xstr_fallback) {
                xstr_fallback = &e;
            }
        }
    }

    if (!xach_entry) {
        return false;
    }
    if (static_cast<size_t>(xach_entry->off) + static_cast<size_t>(xach_entry->len) > size - data_base) {
        return false;
    }

    std::unordered_map<uint16_t, std::string> strings;
    const RawEntry* str_entry = xstr_en ? xstr_en : xstr_fallback;
    if (str_entry &&
        static_cast<size_t>(str_entry->off) + static_cast<size_t>(str_entry->len) <= size - data_base) {
        parse_xstr_chunk(data + data_base + str_entry->off, str_entry->len, strings);
    }

    const uint8_t* xach = data + data_base + xach_entry->off;
    const size_t xach_len = xach_entry->len;
    if (xach_len < 14U || read_be32(xach) != kXachMagic) {
        return false;
    }

    const uint16_t ach_count = read_be16(xach + 12U);
    size_t pos = 14U;
    out.reserve(ach_count);
    for (uint16_t i = 0; i < ach_count; ++i) {
        if (pos + kXachEntrySize > xach_len) {
            break;
        }
        const uint8_t* rec = xach + pos;
        pos += kXachEntrySize;

        AchievementDefinition def{};
        def.id = read_be16(rec + 0x00U);
        const uint16_t label_id = read_be16(rec + 0x02U);
        const uint16_t desc_id = read_be16(rec + 0x04U);
        const uint16_t unach_id = read_be16(rec + 0x06U);
        def.image_id = read_be32(rec + 0x08U);
        def.gamerscore = read_be16(rec + 0x0CU);
        def.flags = read_be32(rec + 0x10U);

        if (auto it = strings.find(label_id); it != strings.end()) {
            def.title = it->second;
        }
        if (auto it = strings.find(desc_id); it != strings.end()) {
            def.description = it->second;
        }
        if (auto it = strings.find(unach_id); it != strings.end()) {
            def.unachieved_description = it->second;
        }
        out.push_back(std::move(def));
    }

    return !out.empty();
}

AchievementManager::~AchievementManager() {
    shutdown();
}

bool AchievementManager::initialize(const uint8_t* xdbf_data,
                                    size_t xdbf_size,
                                    const std::filesystem::path& unlock_store_path,
                                    bool init_sdk) {
    shutdown();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        unlock_store_path_ = unlock_store_path;
        definitions_.clear();
        unlocked_ids_.clear();

        if (xdbf_data && xdbf_size > 0) {
            if (!parse_xdbf_achievements(xdbf_data, xdbf_size, definitions_)) {
                log::warn("Achievements: failed to parse XDBF resource (%zu bytes)", xdbf_size);
            }
        }
        load_persisted_unlocks();
    }

    if (init_sdk) {
        rl_ach_set_info("islands-of-wakfu-recomp", "1.0.2");
        for (const auto& def : definitions_) {
            rl_ach_native_define(def.id,
                                 def.title.empty() ? nullptr : def.title.c_str(),
                                 def.description.empty() ? nullptr : def.description.c_str(),
                                 def.gamerscore);
        }
        sdk_connected_ = (rl_ach_init("x360", nullptr, nullptr) != 0);
        sdk_initialized_ = true;

        std::vector<uint32_t> earlier;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            earlier.assign(unlocked_ids_.begin(), unlocked_ids_.end());
        }
        std::sort(earlier.begin(), earlier.end());
        for (uint32_t id : earlier) {
            rl_ach_native_earlier(id);
        }

        log::info("Achievements: loaded %zu XDBF definitions, %zu unlocked (RecompLauncher=%s)",
                  definitions_.size(),
                  earlier.size(),
                  sdk_connected_ ? "connected" : "standalone");
    }

    return true;
}

void AchievementManager::shutdown() {
    if (sdk_initialized_) {
        rl_ach_shutdown();
        sdk_initialized_ = false;
        sdk_connected_ = false;
    }
}

bool AchievementManager::unlock(uint32_t achievement_id) {
    if (achievement_id == 0) {
        return false;
    }

    const AchievementDefinition* def = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!unlocked_ids_.insert(achievement_id).second) {
            return false;
        }
        save_persisted_unlocks();
        for (const auto& d : definitions_) {
            if (d.id == achievement_id) {
                def = &d;
                break;
            }
        }
    }

    if (def) {
        log::info("Achievement unlocked: id=%u \"%s\" (%uG)",
                  achievement_id,
                  def->title.c_str(),
                  def->gamerscore);
    } else {
        log::info("Achievement unlocked: id=%u", achievement_id);
    }

    if (sdk_initialized_) {
        rl_ach_native(achievement_id);
    }
    return true;
}

void AchievementManager::notify_save_loaded() {
    if (sdk_initialized_) {
        rl_ach_save_loaded();
    }
}

void AchievementManager::on_frame() {
    if (sdk_initialized_) {
        rl_ach_frame();
    }
}

const AchievementDefinition* AchievementManager::find_definition(uint32_t achievement_id) const noexcept {
    for (const auto& d : definitions_) {
        if (d.id == achievement_id) {
            return &d;
        }
    }
    return nullptr;
}

bool AchievementManager::is_unlocked(uint32_t achievement_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return unlocked_ids_.find(achievement_id) != unlocked_ids_.end();
}

size_t AchievementManager::unlocked_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return unlocked_ids_.size();
}

void AchievementManager::load_persisted_unlocks() {
    if (unlock_store_path_.empty()) {
        return;
    }
    std::ifstream in(unlock_store_path_);
    if (!in.is_open()) {
        return;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string content = ss.str();

    const size_t key_pos = content.find("\"unlocked\"");
    if (key_pos == std::string::npos) {
        return;
    }
    const size_t lb = content.find('[', key_pos);
    const size_t rb = (lb != std::string::npos) ? content.find(']', lb) : std::string::npos;
    if (lb == std::string::npos || rb == std::string::npos || rb <= lb) {
        return;
    }

    size_t pos = lb + 1U;
    while (pos < rb) {
        while (pos < rb && !std::isdigit(static_cast<unsigned char>(content[pos]))) {
            ++pos;
        }
        if (pos >= rb) {
            break;
        }
        uint64_t val = 0;
        while (pos < rb && std::isdigit(static_cast<unsigned char>(content[pos]))) {
            val = val * 10ULL + static_cast<uint64_t>(content[pos] - '0');
            ++pos;
        }
        if (val > 0 && val <= 0xFFFFFFFFULL) {
            unlocked_ids_.insert(static_cast<uint32_t>(val));
        }
    }
}

bool AchievementManager::save_persisted_unlocks() const {
    if (unlock_store_path_.empty()) {
        return false;
    }
    std::error_code ec;
    const auto parent = unlock_store_path_.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }

    std::vector<uint32_t> sorted(unlocked_ids_.begin(), unlocked_ids_.end());
    std::sort(sorted.begin(), sorted.end());

    const std::filesystem::path tmp_path = unlock_store_path_.string() + ".tmp";
    {
        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out << "{\n  \"unlocked\": [";
        for (size_t i = 0; i < sorted.size(); ++i) {
            if (i > 0) {
                out << ", ";
            }
            out << sorted[i];
        }
        out << "]\n}\n";
        out.flush();
        if (!out.good()) {
            return false;
        }
    }

    std::filesystem::rename(tmp_path, unlock_store_path_, ec);
    if (ec) {
        std::filesystem::copy_file(tmp_path, unlock_store_path_,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        std::filesystem::remove(tmp_path, ec);
        return !ec;
    }
    return true;
}

}  // namespace wakfu
