#include "runtime/log.h"

#include <cstdarg>
#include <cstdio>
#include <system_error>

namespace wakfu::log {

namespace {
std::mutex g_log_mutex;
FILE* g_log_file = nullptr;

std::filesystem::path rotated_log_path(const std::filesystem::path& base, int index) {
    std::filesystem::path out = base;
    out.replace_extension("." + std::to_string(index) + base.extension().string());
    return out;
}

void vprint_line(FILE* stream, const char* level, const char* fmt, va_list args) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    va_list args_copy;
    va_copy(args_copy, args);

    std::fprintf(stream, "[%s] ", level);
    std::vfprintf(stream, fmt, args);
    std::fputc('\n', stream);
    std::fflush(stream);

    if (g_log_file != nullptr) {
        std::fprintf(g_log_file, "[%s] ", level);
        std::vfprintf(g_log_file, fmt, args_copy);
        std::fputc('\n', g_log_file);
        std::fflush(g_log_file);
    }
    va_end(args_copy);
}
}  // namespace

bool set_log_file(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file != nullptr) {
        std::fclose(g_log_file);
        g_log_file = nullptr;
    }
    if (path.empty()) {
        return true;
    }

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    const std::filesystem::path rot2 = rotated_log_path(path, 2);
    const std::filesystem::path rot1 = rotated_log_path(path, 1);
    if (std::filesystem::exists(rot1, ec)) {
        std::filesystem::remove(rot2, ec);
        ec.clear();
        std::filesystem::rename(rot1, rot2, ec);
        ec.clear();
    }
    if (std::filesystem::exists(path, ec)) {
        std::filesystem::remove(rot1, ec);
        ec.clear();
        std::filesystem::rename(path, rot1, ec);
        ec.clear();
    }

    g_log_file = _wfopen(path.c_str(), L"wb");
    return g_log_file != nullptr;
}

void close_log_file() {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file != nullptr) {
        std::fflush(g_log_file);
        std::fclose(g_log_file);
        g_log_file = nullptr;
    }
}

void info(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprint_line(stdout, "INFO", fmt, args);
    va_end(args);
}

void warn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprint_line(stderr, "WARN", fmt, args);
    va_end(args);
}

void error(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprint_line(stderr, "ERR", fmt, args);
    va_end(args);
}

void StubTracker::record_call(std::string_view module, uint32_t ordinal, const char* name) {
    uint64_t count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& entry = counts_[Key{std::string(module), ordinal}];
        entry.name = name;
        count = ++entry.count;
    }
    if (count <= kMaxLogsPerStub) {
        warn("Stub %.*s!%s (ord %u) [call %llu/%u]",
             static_cast<int>(module.size()), module.data(),
             name ? name : "?", ordinal,
             static_cast<unsigned long long>(count), kMaxLogsPerStub);
    }
}

uint64_t StubTracker::get_count(std::string_view module, uint32_t ordinal) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = counts_.find(Key{std::string(module), ordinal});
    return (it != counts_.end()) ? it->second.count : 0ULL;
}

size_t StubTracker::distinct_called_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return counts_.size();
}

void StubTracker::dump_summary() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (counts_.empty()) {
        return;
    }
    info("=== Stub Summary (%zu distinct stubs called) ===", counts_.size());
    for (const auto& [key, entry] : counts_) {
        info("  %s!%s (ord %u): %llu calls",
             key.module.c_str(), entry.name ? entry.name : "?", key.ordinal,
             static_cast<unsigned long long>(entry.count));
    }
}

void StubTracker::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    counts_.clear();
}

StubTracker& stub_tracker() {
    static StubTracker instance;
    return instance;
}

}  // namespace wakfu::log
