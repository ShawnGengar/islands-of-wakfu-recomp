#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace wakfu::log {

bool set_log_file(const std::filesystem::path& path);
void close_log_file();

void info(const char* fmt, ...);
void warn(const char* fmt, ...);
void error(const char* fmt, ...);

class StubTracker {
public:
    static constexpr uint32_t kMaxLogsPerStub = 3;

    void record_call(std::string_view module, uint32_t ordinal, const char* name);
    uint64_t get_count(std::string_view module, uint32_t ordinal) const;
    size_t distinct_called_count() const;
    void dump_summary() const;
    void reset();

private:
    struct Key {
        std::string module;
        uint32_t ordinal = 0;
        bool operator==(const Key& other) const noexcept {
            return ordinal == other.ordinal && module == other.module;
        }
    };

    struct KeyHash {
        size_t operator()(const Key& k) const noexcept {
            const size_t h1 = std::hash<std::string>{}(k.module);
            return h1 ^ (static_cast<size_t>(k.ordinal) * 2654435761ULL);
        }
    };

    struct Entry {
        const char* name = nullptr;
        uint64_t count = 0;
    };

    mutable std::mutex mutex_;
    std::unordered_map<Key, Entry, KeyHash> counts_;
};

StubTracker& stub_tracker();

}  // namespace wakfu::log
