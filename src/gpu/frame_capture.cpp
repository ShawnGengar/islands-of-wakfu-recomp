#include "gpu/frame_capture.h"

#include "runtime/log.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace wakfu {

namespace {

void append_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool table_init = false;
    if (!table_init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1U) ? (0xEDB88320U ^ (c >> 1U)) : (c >> 1U);
            }
            table[i] = c;
        }
        table_init = true;
    }
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFFU;
}

uint32_t adler32_update(uint32_t state, const uint8_t* data, size_t len) {
    uint32_t s1 = state & 0xFFFFU;
    uint32_t s2 = (state >> 16) & 0xFFFFU;
    constexpr uint32_t kMod = 65521U;
    for (size_t i = 0; i < len; ++i) {
        s1 += data[i];
        if (s1 >= kMod) s1 -= kMod;
        s2 += s1;
        if (s2 >= kMod) s2 -= kMod;
    }
    return (s2 << 16) | s1;
}

void write_png_chunk(std::vector<uint8_t>& out, const char tag[4], const uint8_t* data, size_t len) {
    append_be32(out, static_cast<uint32_t>(len));
    const size_t crc_start = out.size();
    out.insert(out.end(), tag, tag + 4);
    if (len > 0 && data != nullptr) {
        out.insert(out.end(), data, data + len);
    }
    const uint32_t crc = crc32_ieee(out.data() + crc_start, 4 + len);
    append_be32(out, crc);
}

bool write_ppm(const std::filesystem::path& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        return false;
    }
    const std::string hdr = "P6\n" + std::to_string(w) + " " + std::to_string(h) + "\n255\n";
    ofs.write(hdr.data(), static_cast<std::streamsize>(hdr.size()));

    std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3U);
    const size_t n = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < n; ++i) {
        rgb[i * 3 + 0] = rgba[i * 4 + 0];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
    }
    ofs.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
    return ofs.good();
}

bool write_png(const std::filesystem::path& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    const size_t row_bytes = 1U + static_cast<size_t>(w) * 4U;
    std::vector<uint8_t> scanlines(row_bytes * h);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* dst = scanlines.data() + static_cast<size_t>(y) * row_bytes;
        dst[0] = 0x00;  // Filter type: None
        std::memcpy(dst + 1, rgba + static_cast<size_t>(y) * w * 4U, static_cast<size_t>(w) * 4U);
    }

    // Zlib stored deflate stream (CMF=0x78, FLG=0x01) + stored blocks (max 65535 B each)
    std::vector<uint8_t> zlib_stream;
    zlib_stream.reserve(scanlines.size() + 64 + (scanlines.size() / 65535 + 1) * 5);
    zlib_stream.push_back(0x78U);
    zlib_stream.push_back(0x01U);

    uint32_t adler = 1U;
    size_t pos = 0;
    while (pos < scanlines.size()) {
        const size_t chunk = std::min<size_t>(65535U, scanlines.size() - pos);
        const bool is_final = (pos + chunk == scanlines.size());
        const uint16_t len16 = static_cast<uint16_t>(chunk);
        const uint16_t nlen16 = static_cast<uint16_t>(~len16);
        zlib_stream.push_back(is_final ? 0x01U : 0x00U);
        zlib_stream.push_back(static_cast<uint8_t>(len16 & 0xFFU));
        zlib_stream.push_back(static_cast<uint8_t>((len16 >> 8) & 0xFFU));
        zlib_stream.push_back(static_cast<uint8_t>(nlen16 & 0xFFU));
        zlib_stream.push_back(static_cast<uint8_t>((nlen16 >> 8) & 0xFFU));
        zlib_stream.insert(zlib_stream.end(), scanlines.data() + pos, scanlines.data() + pos + chunk);
        adler = adler32_update(adler, scanlines.data() + pos, chunk);
        pos += chunk;
    }
    append_be32(zlib_stream, adler);

    std::vector<uint8_t> png;
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png.insert(png.end(), kSig, kSig + 8);

    std::vector<uint8_t> ihdr;
    append_be32(ihdr, w);
    append_be32(ihdr, h);
    ihdr.push_back(8);  // bit depth
    ihdr.push_back(6);  // RGBA
    ihdr.push_back(0);  // compression
    ihdr.push_back(0);  // filter
    ihdr.push_back(0);  // interlace
    write_png_chunk(png, "IHDR", ihdr.data(), ihdr.size());
    write_png_chunk(png, "IDAT", zlib_stream.data(), zlib_stream.size());
    write_png_chunk(png, "IEND", nullptr, 0);

    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return ofs.good();
}

}  // namespace

FrameImageStats FrameCapture::analyze_rgba8(const uint8_t* rgba, uint32_t width, uint32_t height) {
    FrameImageStats stats{};
    if (!rgba || width == 0 || height == 0) {
        return stats;
    }

    const uint64_t total = static_cast<uint64_t>(width) * height;
    stats.total_pixels = total;

    // Compact open-addressed set for fast unique color counting without allocations per pixel
    constexpr size_t kTableBits = 17;  // 131072 slots
    constexpr size_t kTableSize = 1U << kTableBits;
    constexpr uint64_t kEmpty = ~0ULL;
    std::vector<uint64_t> seen(kTableSize, kEmpty);
    size_t unique_count = 0;

    double luma_sum = 0.0;
    uint64_t non_black = 0;

    for (uint64_t i = 0; i < total; ++i) {
        const uint8_t r = rgba[i * 4 + 0];
        const uint8_t g = rgba[i * 4 + 1];
        const uint8_t b = rgba[i * 4 + 2];
        const uint32_t rgb = (static_cast<uint32_t>(r) << 16) |
                             (static_cast<uint32_t>(g) << 8) |
                             static_cast<uint32_t>(b);
        if (rgb != 0) {
            ++non_black;
        }
        luma_sum += 0.2126 * r + 0.7152 * g + 0.0722 * b;

        if (unique_count < (kTableSize / 2)) {
            uint32_t slot = ((rgb * 2654435761U) >> (32 - kTableBits)) & (kTableSize - 1U);
            while (true) {
                const uint64_t cur = seen[slot];
                if (cur == kEmpty) {
                    seen[slot] = rgb;
                    ++unique_count;
                    break;
                }
                if (cur == rgb) {
                    break;
                }
                slot = (slot + 1U) & (kTableSize - 1U);
            }
        }
    }

    stats.non_black_pixels = non_black;
    stats.unique_colors = unique_count;
    stats.avg_luma = luma_sum / static_cast<double>(total);
    return stats;
}

bool FrameCapture::write_image(const std::filesystem::path& path,
                               const uint8_t* rgba,
                               uint32_t width,
                               uint32_t height) {
    if (!rgba || width == 0 || height == 0) {
        return false;
    }
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".ppm") {
        return write_ppm(path, rgba, width, height);
    }
    return write_png(path, rgba, width, height);
}

}  // namespace wakfu
