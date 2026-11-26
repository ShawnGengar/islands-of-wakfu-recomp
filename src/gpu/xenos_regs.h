#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace wakfu {

namespace xenos {

// PM4 Type-3 Opcodes (ATI Xenos)
enum Pm4Opcode : uint32_t {
    PM4_ME_INIT = 0x48,
    PM4_NOP = 0x10,
    PM4_INTERRUPT = 0x40,
    PM4_INDIRECT_BUFFER_PFD = 0x37,
    PM4_WAIT_FOR_IDLE = 0x26,
    PM4_WAIT_REG_MEM = 0x3C,
    PM4_REG_RMW = 0x21,
    PM4_COND_WRITE = 0x45,
    PM4_EVENT_WRITE = 0x46,
    PM4_EVENT_WRITE_SHD = 0x58,
    PM4_EVENT_WRITE_EXT = 0x5A,
    PM4_EVENT_WRITE_ZPD = 0x5B,
    PM4_DRAW_INDX = 0x22,
    PM4_DRAW_INDX_2 = 0x36,
    PM4_SET_CONSTANT = 0x2D,
    PM4_SET_CONSTANT2 = 0x55,
    PM4_LOAD_ALU_CONSTANT = 0x2F,
    PM4_IM_LOAD = 0x27,
    PM4_IM_LOAD_IMMEDIATE = 0x2B,
    PM4_INVALIDATE_STATE = 0x3B,
    PM4_INDIRECT_BUFFER = 0x3F,
    PM4_MEM_WRITE = 0x3D,
    PM4_SET_BIN_MASK = 0x50,
    PM4_SET_BIN_SELECT = 0x51,
    PM4_SET_BIN_MASK_LO = 0x60,
    PM4_SET_BIN_MASK_HI = 0x61,
    PM4_SET_BIN_SELECT_LO = 0x62,
    PM4_SET_BIN_SELECT_HI = 0x63,
    PM4_XE_SWAP = 0x64,
};

// Verified Xenos / XDK 20353 Register Indices
enum Reg : uint32_t {
    REG_RB_SURFACE_INFO = 0x2000,
    REG_RB_COLOR_INFO = 0x2001,
    REG_RB_DEPTH_INFO = 0x2002,
    REG_RB_COLOR1_INFO = 0x2003,
    REG_RB_COLOR2_INFO = 0x2004,
    REG_RB_COLOR3_INFO = 0x2005,

    REG_PA_SC_WINDOW_OFFSET = 0x2080,
    REG_PA_SC_WINDOW_SCISSOR_TL = 0x2081,
    REG_PA_SC_WINDOW_SCISSOR_BR = 0x2082,

    REG_VGT_MAX_VTX_INDX = 0x2100,
    REG_VGT_MIN_VTX_INDX = 0x2101,
    REG_VGT_INDX_OFFSET = 0x2102,
    REG_VGT_MULTI_PRIM_IB_RESET_INDX_OLD = 0x2103,
    REG_RB_COLOR_MASK = 0x2104,
    REG_RB_BLEND_RED = 0x2105,
    REG_RB_BLEND_GREEN = 0x2106,
    REG_RB_BLEND_BLUE = 0x2107,
    REG_RB_BLEND_ALPHA = 0x2108,
    REG_RB_STENCILREFMASK = 0x210D,
    REG_RB_ALPHA_REF = 0x210E,
    REG_PA_CL_VPORT_XSCALE = 0x210F,
    REG_PA_CL_VPORT_XOFFSET = 0x2110,
    REG_PA_CL_VPORT_YSCALE = 0x2111,
    REG_PA_CL_VPORT_YOFFSET = 0x2112,
    REG_PA_CL_VPORT_ZSCALE = 0x2113,
    REG_PA_CL_VPORT_ZOFFSET = 0x2114,

    REG_SQ_PROGRAM_CNTL = 0x2180,
    REG_SQ_CONTEXT_MISC = 0x2181,
    REG_SQ_INTERPOLATOR_CNTL = 0x2182,
    REG_SQ_WRAPPING_0 = 0x2183,
    REG_SQ_WRAPPING_1 = 0x2184,

    REG_RB_DEPTHCONTROL = 0x2200,
    REG_RB_BLENDCONTROL0 = 0x2201,
    REG_RB_COLORCONTROL = 0x2202,
    REG_PA_CL_CLIP_CNTL = 0x2204,
    REG_PA_SU_SC_MODE_CNTL = 0x2205,
    REG_PA_CL_VTE_CNTL = 0x2206,
    REG_RB_MODECONTROL = 0x2208,

    REG_PA_SC_SCREEN_SCISSOR_TL = 0x2280,
    REG_PA_SC_SCREEN_SCISSOR_BR = 0x2281,
    REG_VGT_MULTI_PRIM_IB_RESET_INDX = 0x2288,

    REG_RB_EDRAM_INFO = 0x2300,
    REG_PA_SU_VTX_CNTL = 0x2302,
    REG_RB_COPY_CONTROL = 0x2318,
    REG_RB_COPY_DEST_BASE = 0x2319,
    REG_RB_COPY_DEST_PITCH = 0x231A,
    REG_RB_COPY_DEST_INFO = 0x231B,
    REG_RB_COPY_DEST_PIXEL_OFFSET = 0x231C,
    REG_RB_DEPTH_CLEAR = 0x231D,
    REG_RB_COLOR_CLEAR = 0x231E,
    REG_RB_COLOR_CLEAR_HI = 0x231F,
    REG_PA_SC_AA_CONFIG = 0x2320,

    // Constants block base indices
    REG_ALU_CONST_BASE = 0x4000,    // 512 float4 = 2048 DWORDs (VS 0..255, PS 256..511)
    REG_VS_CONST_BASE = 0x4000,
    REG_PS_CONST_BASE = 0x4400,
    REG_FETCH_CONST_BASE = 0x4800,  // 32 fetch constants * 6 DWORDs = 192 DWORDs (0x4800..0x48BF)
    REG_BOOL_CONST_BASE = 0x4900,   // 8 uint32 words (0x4900..0x4907)
    REG_LOOP_CONST_BASE = 0x4908,   // 32 uint32 loop constants (0x4908..0x4927)
};

// D3D / Xenos Primitive Types
enum PrimitiveType : uint32_t {
    PRIM_POINTLIST = 1,
    PRIM_LINELIST = 2,
    PRIM_LINESTRIP = 3,
    PRIM_TRILIST = 4,
    PRIM_TRIFAN = 5,
    PRIM_TRISTRIP = 6,
    PRIM_RECTLIST = 8,
    PRIM_QUADLIST = 13,
};

// Xenos Texture / Surface Format Codes (GPUTEXTURE_FETCH_CONSTANT::DataFormat / RB format)
enum TextureFormat : uint32_t {
    FMT_1_REVERSE = 0x00,
    FMT_1 = 0x01,
    FMT_8 = 0x02,
    FMT_1_5_5_5 = 0x03,
    FMT_5_6_5 = 0x04,
    FMT_6_5_5 = 0x05,
    FMT_8_8_8_8 = 0x06,
    FMT_2_10_10_10 = 0x07,
    FMT_8_A = 0x08,
    FMT_8_B = 0x09,
    FMT_8_8 = 0x0A,
    FMT_Cr_Y1_Cb_Y0_REP = 0x0B,
    FMT_Y1_Cr_Y0_Cb_REP = 0x0C,
    FMT_16_16_EDRAM = 0x0D,
    FMT_8_8_8_8_A = 0x0E,
    FMT_4_4_4_4 = 0x0F,
    FMT_10_11_11 = 0x10,
    FMT_11_11_10 = 0x11,
    FMT_DXT1 = 0x12,
    FMT_DXT2_3 = 0x13,
    FMT_DXT4_5 = 0x14,
    FMT_16_16_16_16_EDRAM = 0x15,
    FMT_24_8 = 0x16,
    FMT_24_8_FLOAT = 0x17,
    FMT_16 = 0x18,
    FMT_16_16 = 0x19,
    FMT_16_16_16_16 = 0x1A,
    FMT_16_EXPAND = 0x1B,
    FMT_16_16_EXPAND = 0x1C,
    FMT_16_16_16_16_EXPAND = 0x1D,
    FMT_16_FLOAT = 0x1E,
    FMT_16_16_FLOAT = 0x1F,
    FMT_16_16_16_16_FLOAT = 0x20,
    FMT_32 = 0x21,
    FMT_32_32 = 0x22,
    FMT_32_32_32_32 = 0x23,
    FMT_32_FLOAT = 0x24,
    FMT_32_32_FLOAT = 0x25,
    FMT_32_32_32_32_FLOAT = 0x26,
    FMT_32_AS_8 = 0x27,
    FMT_32_AS_8_8 = 0x28,
    FMT_16_MPEG = 0x29,
    FMT_16_16_MPEG = 0x2A,
    FMT_8_INTERLACED = 0x2B,
    FMT_32_AS_8_INTERLACED = 0x2C,
    FMT_32_AS_8_8_INTERLACED = 0x2D,
    FMT_16_INTERLACED = 0x2E,
    FMT_16_MPEG_INTERLACED = 0x2F,
    FMT_16_16_MPEG_INTERLACED = 0x30,
    FMT_DXN = 0x31,
    FMT_8_8_8_8_AS_16_16_16_16 = 0x32,
    FMT_DXT1_AS_16_16_16_16 = 0x33,
    FMT_DXT2_3_AS_16_16_16_16 = 0x34,
    FMT_DXT4_5_AS_16_16_16_16 = 0x35,
    FMT_2_10_10_10_AS_16_16_16_16 = 0x36,
    FMT_10_11_11_AS_16_16_16_16 = 0x37,
    FMT_11_11_10_AS_16_16_16_16 = 0x38,
    FMT_32_32_32_FLOAT = 0x39,
    FMT_DXT3A = 0x3A,
    FMT_DXT5A = 0x3B,
    FMT_CTX1 = 0x3C,
    FMT_DXT3A_AS_1_1_1_1 = 0x3D,
    FMT_8_8_8_8_GAMMA_EDRAM = 0x3E,
    FMT_2_10_10_10_FLOAT_EDRAM = 0x3F,
};

struct DecodedTextureFetch {
    uint32_t type = 0;         // 2 = texture
    bool tiled = false;
    uint32_t pitch_texels = 0; // (dw0 >> 22) * 32? Wait dw0 bits 22..30 * 32 texels
    uint32_t clamp_x = 0;
    uint32_t clamp_y = 0;
    uint32_t clamp_z = 0;

    uint32_t format = 0;
    uint32_t endianness = 0;
    uint32_t base_phys = 0;    // base page << 12 (byte address)

    uint32_t dimension = 1;    // 0=1D, 1=2D, 2=3D, 3=Cube (in dw5!)
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t depth = 1;

    uint32_t num_format = 0;   // 0=fraction, 1=int
    uint32_t swizzle = 0;      // 12 bits: R[0..2], G[3..5], B[6..8], A[9..11]
    int32_t exp_adjust = 0;
    uint32_t mag_filter = 0;
    uint32_t min_filter = 0;
    uint32_t mip_filter = 0;
    uint32_t mip_max_level = 0;
    uint32_t mip_min_level = 0;
};

inline DecodedTextureFetch decode_texture_fetch(const uint32_t dw[6]) noexcept {
    DecodedTextureFetch f{};
    f.type = dw[0] & 0x3U;
    f.clamp_x = (dw[0] >> 10) & 0x7U;
    f.clamp_y = (dw[0] >> 13) & 0x7U;
    f.clamp_z = (dw[0] >> 16) & 0x7U;
    f.pitch_texels = ((dw[0] >> 22) & 0x1FFU) << 5U;
    f.tiled = ((dw[0] >> 31) & 0x1U) != 0;

    f.format = dw[1] & 0x3FU;
    f.endianness = (dw[1] >> 6) & 0x3U;
    f.base_phys = dw[1] & 0xFFFFF000U;  // page_address << 12 = bits 12..31? Wait Xenos phys is 29-bit!
    f.base_phys &= 0x1FFFF000U;

    f.dimension = (dw[5] >> 9) & 0x3U;
    // Wait: GPUTEXTURE_FETCH_CONSTANT dw5 bit 9..10 is Dimension (0=1D,1=2D,2=3D,3=Cube) in Xenia!
    // Check dw2 depending on dimension:
    if (f.dimension == 0U) {
        f.width = (dw[2] & 0xFFFFFFU) + 1U;
        f.height = 1U;
        f.depth = 1U;
    } else if (f.dimension == 1U || f.dimension == 3U) {
        f.width = (dw[2] & 0x1FFFU) + 1U;
        f.height = ((dw[2] >> 13) & 0x1FFFU) + 1U;
        f.depth = (f.dimension == 3U) ? 6U : 1U;
    } else {
        f.width = (dw[2] & 0x7FFU) + 1U;
        f.height = ((dw[2] >> 11) & 0x7FFU) + 1U;
        f.depth = ((dw[2] >> 22) & 0x3FFU) + 1U;
    }

    f.num_format = dw[3] & 0x1U;
    f.swizzle = (dw[3] >> 1) & 0xFFFU;
    const uint32_t exp_raw = (dw[3] >> 13) & 0x3FU;
    f.exp_adjust = (exp_raw & 0x20U) ? static_cast<int32_t>(exp_raw | ~0x3FU) : static_cast<int32_t>(exp_raw);
    f.mag_filter = (dw[3] >> 19) & 0x3U;
    f.min_filter = (dw[3] >> 21) & 0x3U;
    f.mip_filter = (dw[3] >> 23) & 0x3U;

    f.mip_min_level = (dw[4] >> 2) & 0xFU;
    f.mip_max_level = (dw[4] >> 6) & 0xFU;
    return f;
}

inline uint32_t xg_address_2d_tiled_offset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t log2_bpp) noexcept {
    const uint32_t aligned_w = (pitch_elems + 31U) & ~31U;
    const uint32_t macro = ((x >> 5U) + (y >> 5U) * (aligned_w >> 5U)) << (log2_bpp + 7U);
    const uint32_t micro = (((x & 7U) + ((y & 6U) << 2U)) << log2_bpp);
    const uint32_t offset = macro + ((micro & ~15U) << 1U) + (micro & 15U) +
                            ((y & 8U) << (3U + log2_bpp)) + ((y & 1U) << 4U);
    const uint32_t byte_off = (((offset & ~511U) << 3U) + ((offset & 448U) << 2U) + (offset & 63U) +
                               ((y & 16U) << 7U) + (((((y & 8U) >> 2U) + (x >> 3U)) & 3U) << 6U));
    return byte_off >> log2_bpp;
}

inline void swap_endian_words(void* dst, const void* src, size_t byte_count, uint32_t endianness) noexcept {
    if (endianness == 1U) {  // 8-in-16
        const auto* s = static_cast<const uint16_t*>(src);
        auto* d = static_cast<uint16_t*>(dst);
        const size_t n = byte_count / 2U;
        for (size_t i = 0; i < n; ++i) {
            d[i] = __builtin_bswap16(s[i]);
        }
    } else if (endianness == 2U) {  // 8-in-32
        const auto* s = static_cast<const uint32_t*>(src);
        auto* d = static_cast<uint32_t*>(dst);
        const size_t n = byte_count / 4U;
        for (size_t i = 0; i < n; ++i) {
            d[i] = __builtin_bswap32(s[i]);
        }
    } else if (endianness == 3U) {  // 16-in-32
        const auto* s = static_cast<const uint32_t*>(src);
        auto* d = static_cast<uint32_t*>(dst);
        const size_t n = byte_count / 4U;
        for (size_t i = 0; i < n; ++i) {
            const uint32_t v = s[i];
            d[i] = (v >> 16U) | (v << 16U);
        }
    } else {
        if (dst != src) {
            std::copy_n(static_cast<const uint8_t*>(src), byte_count, static_cast<uint8_t*>(dst));
        }
    }
}

// Swap-unit size (bytes) of a Xenos GPUENDIAN mode: 0 = none, 1 = 8-in-16, 2 = 8-in-32, 3 = 16-in-32.
inline constexpr size_t endian_swap_unit(uint32_t endianness) noexcept {
    return endianness == 1U ? 2U : ((endianness == 2U || endianness == 3U) ? 4U : 1U);
}

// Reads one texel/block of `elem_bytes` at `byte_off` from a guest surface and applies the GPU endian swap.
// Unlike swap_endian_words, this handles elements smaller than the swap unit (e.g. 1-byte A8/L8 texels or
// 2-byte 4444/565/88 texels packed inside big-endian 32-bit words): the containing aligned unit is swapped
// and the requested element extracted. `avail_bytes` bounds reads of the containing unit.
inline void read_swapped_element(void* dst, const uint8_t* base, size_t byte_off, size_t elem_bytes,
                                 uint32_t endianness, size_t avail_bytes) noexcept {
    const size_t unit = endian_swap_unit(endianness);
    if (elem_bytes >= unit) {
        swap_endian_words(dst, base + byte_off, elem_bytes, endianness);
        return;
    }
    const size_t unit_off = byte_off & ~(unit - 1U);
    uint8_t raw[4]{};
    uint8_t sw[4]{};
    const size_t copy = (unit_off + unit <= avail_bytes) ? unit : (avail_bytes > unit_off ? avail_bytes - unit_off : 0U);
    std::copy_n(base + unit_off, copy, raw);
    swap_endian_words(sw, raw, unit, endianness);
    std::copy_n(sw + (byte_off - unit_off), elem_bytes, static_cast<uint8_t*>(dst));
}

inline uint64_t fast_hash64(const void* data, size_t len, uint64_t seed = 0x9E3779B185EBCA87ULL) noexcept {
    if (!data || len == 0U) {
        return seed;
    }
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h0 = seed ^ (static_cast<uint64_t>(len) * 0xBF58476D1CE4E5B9ULL);
    uint64_t h1 = seed ^ 0x94D049BB133111EBULL;
    uint64_t h2 = seed ^ 0x165667B19E3779F9ULL;
    uint64_t h3 = seed ^ 0xC2B2AE3D27D4EB4FULL;
    size_t i = 0U;
    while (i + 32U <= len) {
        uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        std::memcpy(&w0, p + i + 0U, 8U);
        std::memcpy(&w1, p + i + 8U, 8U);
        std::memcpy(&w2, p + i + 16U, 8U);
        std::memcpy(&w3, p + i + 24U, 8U);
        h0 = (h0 ^ w0) * 0xC2B2AE3D27D4EB4FULL;
        h1 = (h1 ^ w1) * 0x165667B19E3779F9ULL;
        h2 = (h2 ^ w2) * 0x85EBCA77C2B2AE63ULL;
        h3 = (h3 ^ w3) * 0x9E3779B185EBCA87ULL;
        i += 32U;
    }
    uint64_t h = (h0 ^ (h1 >> 17U)) ^ ((h2 << 13U) ^ (h3 * 0xBF58476D1CE4E5B9ULL));
    h ^= h >> 29U;
    while (i + 8U <= len) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8U);
        h = (h ^ w) * 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 31U;
        i += 8U;
    }
    if (i < len) {
        uint64_t tail = 0;
        std::memcpy(&tail, p + i, len - i);
        h = (h ^ tail) * 0x94D049BB133111EBULL;
    }
    h ^= h >> 30U;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27U;
    return h;
}

inline uint64_t fast_sample_hash64(const void* data, size_t len, uint64_t seed = 0x9E3779B185EBCA87ULL) noexcept {
    if (!data || len == 0U) {
        return seed;
    }
    if (len <= 16384U) {
        return fast_hash64(data, len, seed);
    }
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = fast_hash64(p, 2048U, seed ^ static_cast<uint64_t>(len));
    h = fast_hash64(p + len - 2048U, 2048U, h);
    constexpr size_t kBlocks = 16U;
    constexpr size_t kBlockBytes = 64U;
    const size_t span = len - 4096U - kBlockBytes;
    for (size_t b = 0; b < kBlocks; ++b) {
        const size_t off = 2048U + (b * span) / (kBlocks - 1U);
        h = fast_hash64(p + off, kBlockBytes, h);
    }
    return h;
}

}  // namespace xenos

}  // namespace wakfu
