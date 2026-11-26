#pragma once

#include <cstdint>
#include <filesystem>

namespace wakfu {

struct FrameImageStats {
    uint64_t total_pixels = 0;
    uint64_t non_black_pixels = 0;
    size_t unique_colors = 0;
    double avg_luma = 0.0;
};

class FrameCapture {
public:
    static FrameImageStats analyze_rgba8(const uint8_t* rgba, uint32_t width, uint32_t height);
    static bool write_image(const std::filesystem::path& path,
                            const uint8_t* rgba,
                            uint32_t width,
                            uint32_t height);
};

}  // namespace wakfu
