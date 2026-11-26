#include "kernel/rtl_xex.h"

#include "kernel/import_stubs.h"
#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "kernel/threading.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

namespace wakfu {

namespace {

constexpr uint32_t kStatusSuccess = 0x00000000U;
constexpr uint32_t kStatusInvalidParameter = 0xC000000DU;
constexpr uint32_t kStatusBufferTooSmall = 0xC0000023U;
constexpr uint32_t kStatusDllNotFound = 0xC0000135U;
constexpr uint32_t kStatusOrdinalNotFound = 0xC0000138U;
constexpr uint32_t kStatusNotFound = 0xC0000225U;

std::string read_guest_cstr(const GuestMemory& mem, uint32_t va, size_t max_len = 4096) {
    if (va == 0 || !mem.is_committed(va, 1)) {
        return {};
    }
    std::string out;
    out.reserve(64);
    for (size_t i = 0; i < max_len; ++i) {
        const uint8_t ch = mem.read_u8(va + static_cast<uint32_t>(i));
        if (ch == 0) {
            break;
        }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::u16string read_guest_wstr_be(const GuestMemory& mem, uint32_t va, size_t max_chars = 2048) {
    if (va == 0 || !mem.is_committed(va, 2)) {
        return {};
    }
    std::u16string out;
    out.reserve(64);
    for (size_t i = 0; i < max_chars; ++i) {
        const uint16_t ch = mem.read_u16_be(va + static_cast<uint32_t>(i * 2));
        if (ch == 0) {
            break;
        }
        out.push_back(static_cast<char16_t>(ch));
    }
    return out;
}

// PPC ABI arg extraction for printf-family functions:
// arg_index = 0 -> r3, ..., arg_index = 7 -> r10, arg_index >= 8 -> stack [r1 + 0x50 + (k - 8)*8]
// (64-bit big-endian slot whose low 32-bit word for stw sits at +0x54)
// or via va_list pointer where each argument slot is 8 bytes big-endian.
struct PpcArgReader {
    const PPCContext* ctx = nullptr;
    const GuestMemory* mem = nullptr;
    uint32_t va_cursor = 0;
    size_t direct_index = 0;
    bool use_va_list = false;

    uint64_t next_u64() {
        if (use_va_list) {
            if (va_cursor == 0 || !mem->is_committed(va_cursor, 8)) {
                return 0;
            }
            const uint64_t v = mem->read_u64_be(va_cursor);
            va_cursor += 8;
            return v;
        }
        const size_t idx = direct_index++;
        switch (idx) {
            case 0: return ctx->r3.u64;
            case 1: return ctx->r4.u64;
            case 2: return ctx->r5.u64;
            case 3: return ctx->r6.u64;
            case 4: return ctx->r7.u64;
            case 5: return ctx->r8.u64;
            case 6: return ctx->r9.u64;
            case 7: return ctx->r10.u64;
            default: {
                const uint32_t addr = ctx->r1.u32 + 0x50U + static_cast<uint32_t>((idx - 8) * 8);
                return mem->is_committed(addr, 8) ? mem->read_u64_be(addr) : 0ULL;
            }
        }
    }

    uint32_t next_u32() { return static_cast<uint32_t>(next_u64()); }

    double next_f64() {
        const uint64_t bits = next_u64();
        return std::bit_cast<double>(bits);
    }
};

template <typename CharT>
std::string format_ppc_printf(const GuestMemory& mem, const char* fmt, PpcArgReader& args) {
    std::string out;
    out.reserve(128);
    if (!fmt) {
        return out;
    }

    for (size_t i = 0; fmt[i] != '\0';) {
        if (fmt[i] != '%') {
            out.push_back(fmt[i++]);
            continue;
        }
        if (fmt[i + 1] == '%') {
            out.push_back('%');
            i += 2;
            continue;
        }

        const size_t spec_start = i++;
        std::string spec = "%";
        while (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '#' || fmt[i] == '0') {
            spec.push_back(fmt[i++]);
        }
        if (fmt[i] == '*') {
            const int width = static_cast<int32_t>(args.next_u32());
            spec += std::to_string(width);
            ++i;
        } else {
            while (fmt[i] >= '0' && fmt[i] <= '9') {
                spec.push_back(fmt[i++]);
            }
        }
        if (fmt[i] == '.') {
            spec.push_back(fmt[i++]);
            if (fmt[i] == '*') {
                const int prec = static_cast<int32_t>(args.next_u32());
                spec += std::to_string(prec);
                ++i;
            } else {
                while (fmt[i] >= '0' && fmt[i] <= '9') {
                    spec.push_back(fmt[i++]);
                }
            }
        }

        bool is_long = false;
        bool is_longlong = false;
        bool is_short = false;
        if (fmt[i] == 'l') {
            if (fmt[i + 1] == 'l') {
                is_longlong = true;
                spec += "ll";
                i += 2;
            } else {
                is_long = true;
                spec.push_back('l');
                ++i;
            }
        } else if (fmt[i] == 'h') {
            is_short = true;
            spec.push_back('h');
            if (fmt[i + 1] == 'h') {
                spec.push_back('h');
                i += 2;
            } else {
                ++i;
            }
        } else if (fmt[i] == 'I') {
            if (fmt[i + 1] == '6' && fmt[i + 2] == '4') {
                is_longlong = true;
                spec += "ll";
                i += 3;
            } else if (fmt[i + 1] == '3' && fmt[i + 2] == '2') {
                i += 3;
            } else {
                ++i;
            }
        } else if (fmt[i] == 'z') {
            ++i;
        }

        const char conv = fmt[i];
        if (conv == '\0') {
            break;
        }
        ++i;

        char buf[512]{};
        switch (conv) {
            case 's':
            case 'S': {
                const uint32_t ptr = args.next_u32();
                const bool wide = (conv == 'S' && sizeof(CharT) == 1) ||
                                  (conv == 's' && (is_long || (sizeof(CharT) == 2 && !is_short))) ||
                                  (conv == 'S' && sizeof(CharT) == 2 && is_long);
                std::string s;
                if (ptr != 0) {
                    if (wide) {
                        const auto ws = read_guest_wstr_be(mem, ptr);
                        s.reserve(ws.size());
                        for (char16_t wc : ws) {
                            s.push_back(static_cast<char>(wc & 0xFF));
                        }
                    } else {
                        s = read_guest_cstr(mem, ptr);
                    }
                } else {
                    s = "(null)";
                }
                if (spec == "%") {
                    out += s;
                } else {
                    std::string sspec = spec;
                    if (!sspec.empty() && (sspec.back() == 'l' || sspec.back() == 'h')) {
                        sspec.pop_back();
                    }
                    sspec.push_back('s');
                    const int needed = std::snprintf(nullptr, 0, sspec.c_str(), s.c_str());
                    if (needed > 0) {
                        std::string tmp(static_cast<size_t>(needed) + 1, '\0');
                        std::snprintf(tmp.data(), tmp.size(), sspec.c_str(), s.c_str());
                        tmp.resize(static_cast<size_t>(needed));
                        out += tmp;
                    }
                }
                break;
            }
            case 'c':
            case 'C': {
                const uint32_t ch = args.next_u32();
                out.push_back(static_cast<char>(ch & 0xFF));
                break;
            }
            case 'd':
            case 'i': {
                const int64_t val = is_longlong ? static_cast<int64_t>(args.next_u64())
                                                : static_cast<int64_t>(static_cast<int32_t>(args.next_u32()));
                std::string sspec = spec;
                if (is_longlong) {
                    sspec.push_back(conv);
                    std::snprintf(buf, sizeof(buf), sspec.c_str(), static_cast<long long>(val));
                } else {
                    if (!sspec.empty() && sspec.back() == 'l') {
                        sspec.pop_back();
                    }
                    sspec.push_back(conv);
                    std::snprintf(buf, sizeof(buf), sspec.c_str(), static_cast<int>(val));
                }
                out += buf;
                break;
            }
            case 'u':
            case 'x':
            case 'X':
            case 'o': {
                const uint64_t val = is_longlong ? args.next_u64() : static_cast<uint64_t>(args.next_u32());
                std::string sspec = spec;
                if (is_longlong) {
                    sspec.push_back(conv);
                    std::snprintf(buf, sizeof(buf), sspec.c_str(), static_cast<unsigned long long>(val));
                } else {
                    if (!sspec.empty() && sspec.back() == 'l') {
                        sspec.pop_back();
                    }
                    sspec.push_back(conv);
                    std::snprintf(buf, sizeof(buf), sspec.c_str(), static_cast<unsigned int>(val));
                }
                out += buf;
                break;
            }
            case 'p': {
                const uint32_t ptr = args.next_u32();
                std::snprintf(buf, sizeof(buf), "%08X", ptr);
                out += buf;
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G': {
                const double val = args.next_f64();
                std::string sspec = spec;
                sspec.push_back(conv);
                std::snprintf(buf, sizeof(buf), sspec.c_str(), val);
                out += buf;
                break;
            }
            default: {
                out.append(fmt + spec_start, i - spec_start);
                break;
            }
        }
    }
    return out;
}

int32_t write_ansi_result(GuestMemory& mem, uint32_t dst_va, int32_t max_chars, const std::string& formatted) {
    if (dst_va == 0 || max_chars == 0) {
        return static_cast<int32_t>(formatted.size());
    }
    if (max_chars < 0) {
        mem.write_bytes(dst_va, formatted.data(), formatted.size());
        mem.write_u8(dst_va + static_cast<uint32_t>(formatted.size()), 0);
        return static_cast<int32_t>(formatted.size());
    }
    const size_t cap = static_cast<size_t>(max_chars);
    if (formatted.size() < cap) {
        mem.write_bytes(dst_va, formatted.data(), formatted.size());
        mem.write_u8(dst_va + static_cast<uint32_t>(formatted.size()), 0);
        return static_cast<int32_t>(formatted.size());
    }
    if (cap > 0) {
        mem.write_bytes(dst_va, formatted.data(), cap - 1);
        mem.write_u8(dst_va + static_cast<uint32_t>(cap - 1), 0);
    }
    return -1;
}

int32_t write_wide_result_be(GuestMemory& mem, uint32_t dst_va, int32_t max_chars, const std::string& formatted) {
    if (dst_va == 0 || max_chars == 0) {
        return static_cast<int32_t>(formatted.size());
    }
    const size_t count = (max_chars < 0)
                             ? formatted.size()
                             : std::min(formatted.size(), static_cast<size_t>(max_chars - 1));
    for (size_t i = 0; i < count; ++i) {
        mem.write_u16_be(dst_va + static_cast<uint32_t>(i * 2),
                         static_cast<uint16_t>(static_cast<uint8_t>(formatted[i])));
    }
    if (max_chars < 0 || static_cast<size_t>(max_chars) > 0) {
        mem.write_u16_be(dst_va + static_cast<uint32_t>(count * 2), 0);
    }
    if (max_chars >= 0 && formatted.size() >= static_cast<size_t>(max_chars)) {
        return -1;
    }
    return static_cast<int32_t>(count);
}

std::string wide_guest_fmt_to_utf8(const GuestMemory& mem, uint32_t fmt_va) {
    const auto ws = read_guest_wstr_be(mem, fmt_va);
    std::string out;
    out.reserve(ws.size());
    for (char16_t c : ws) {
        out.push_back(static_cast<char>(c & 0x7F ? c : (c ? '?' : '\0')));
    }
    return out;
}

// xboxkrnl!sprintf (ord 315)
void hook_sprintf(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst = ctx.r3.u32;
    const std::string fmt = read_guest_cstr(mem, ctx.r4.u32);
    PpcArgReader args{&ctx, &mem, 0, 2, false};
    const std::string res = format_ppc_printf<char>(mem, fmt.c_str(), args);
    ctx.r3.u64 = static_cast<uint32_t>(write_ansi_result(mem, dst, -1, res));
}

// xboxkrnl!_vsnprintf (ord 333)
void hook_vsnprintf(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst = ctx.r3.u32;
    const int32_t count = ctx.r4.s32;
    const std::string fmt = read_guest_cstr(mem, ctx.r5.u32);
    PpcArgReader args{&ctx, &mem, ctx.r6.u32, 0, true};
    const std::string res = format_ppc_printf<char>(mem, fmt.c_str(), args);
    ctx.r3.u64 = static_cast<uint32_t>(write_ansi_result(mem, dst, count, res));
}

// xboxkrnl!swprintf (ord 318)
void hook_swprintf(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst = ctx.r3.u32;
    const std::string fmt = wide_guest_fmt_to_utf8(mem, ctx.r4.u32);
    PpcArgReader args{&ctx, &mem, 0, 2, false};
    const std::string res = format_ppc_printf<char16_t>(mem, fmt.c_str(), args);
    ctx.r3.u64 = static_cast<uint32_t>(write_wide_result_be(mem, dst, -1, res));
}

// xboxkrnl!_snwprintf (ord 317)
void hook_snwprintf(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst = ctx.r3.u32;
    const int32_t count = ctx.r4.s32;
    const std::string fmt = wide_guest_fmt_to_utf8(mem, ctx.r5.u32);
    PpcArgReader args{&ctx, &mem, 0, 3, false};
    const std::string res = format_ppc_printf<char16_t>(mem, fmt.c_str(), args);
    ctx.r3.u64 = static_cast<uint32_t>(write_wide_result_be(mem, dst, count, res));
}

// xboxkrnl!vswprintf (ord 337)
void hook_vswprintf(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst = ctx.r3.u32;
    const std::string fmt = wide_guest_fmt_to_utf8(mem, ctx.r4.u32);
    PpcArgReader args{&ctx, &mem, ctx.r5.u32, 0, true};
    const std::string res = format_ppc_printf<char16_t>(mem, fmt.c_str(), args);
    ctx.r3.u64 = static_cast<uint32_t>(write_wide_result_be(mem, dst, -1, res));
}

// xboxkrnl!_vscwprintf (ord 335)
void hook_vscwprintf(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const std::string fmt = wide_guest_fmt_to_utf8(mem, ctx.r3.u32);
    PpcArgReader args{&ctx, &mem, ctx.r4.u32, 0, true};
    const std::string res = format_ppc_printf<char16_t>(mem, fmt.c_str(), args);
    ctx.r3.u64 = static_cast<uint32_t>(res.size());
}

// xboxkrnl!DbgPrint (ord 3)
void hook_DbgPrint(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const std::string fmt = read_guest_cstr(mem, ctx.r3.u32);
    PpcArgReader args{&ctx, &mem, 0, 1, false};
    std::string msg = format_ppc_printf<char>(mem, fmt.c_str(), args);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) {
        msg.pop_back();
    }
    static std::mutex dbg_mu;
    static uint32_t dbg_count = 0;
    std::lock_guard<std::mutex> lock(dbg_mu);
    ++dbg_count;
    if (!msg.empty() && dbg_count <= 40) {
        log::info("[DbgPrint] %s", msg.c_str());
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!RtlInitAnsiString (ord 300)
void hook_RtlInitAnsiString(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst_va = ctx.r3.u32;
    const uint32_t src_va = ctx.r4.u32;
    uint16_t len = 0;
    if (src_va != 0 && mem.is_committed(src_va, 1)) {
        const std::string s = read_guest_cstr(mem, src_va, 65534);
        len = static_cast<uint16_t>(s.size());
    }
    if (dst_va != 0) {
        mem.write_u16_be(dst_va + 0x00, len);
        mem.write_u16_be(dst_va + 0x02, src_va ? static_cast<uint16_t>(len + 1) : 0);
        mem.write_u32_be(dst_va + 0x04, src_va);
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!RtlInitUnicodeString (ord 301)
void hook_RtlInitUnicodeString(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst_va = ctx.r3.u32;
    const uint32_t src_va = ctx.r4.u32;
    uint16_t byte_len = 0;
    if (src_va != 0 && mem.is_committed(src_va, 2)) {
        const auto ws = read_guest_wstr_be(mem, src_va, 32766);
        byte_len = static_cast<uint16_t>(ws.size() * 2U);
    }
    if (dst_va != 0) {
        mem.write_u16_be(dst_va + 0x00, byte_len);
        mem.write_u16_be(dst_va + 0x02, src_va ? static_cast<uint16_t>(byte_len + 2) : 0);
        mem.write_u32_be(dst_va + 0x04, src_va);
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!RtlFreeAnsiString (ord 295)
void hook_RtlFreeAnsiString(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& rt = *Runtime::instance();
    const uint32_t str_va = ctx.r3.u32;
    if (str_va != 0) {
        const uint32_t buf = rt.memory().read_u32_be(str_va + 0x04);
        if (buf != 0) {
            rt.memory_manager().free_virtual_bytes(buf);
        }
        rt.memory().write_u16_be(str_va + 0x00, 0);
        rt.memory().write_u16_be(str_va + 0x02, 0);
        rt.memory().write_u32_be(str_va + 0x04, 0);
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!RtlUnicodeStringToAnsiString (ord 322)
void hook_RtlUnicodeStringToAnsiString(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& rt = *Runtime::instance();
    auto& mem = rt.memory();
    const uint32_t dst_va = ctx.r3.u32;
    const uint32_t src_va = ctx.r4.u32;
    const bool alloc_dst = (ctx.r5.u32 & 0xFFU) != 0;
    if (dst_va == 0 || src_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const uint16_t src_bytes = mem.read_u16_be(src_va + 0x00);
    const uint32_t src_buf = mem.read_u32_be(src_va + 0x04);
    const uint16_t char_count = src_bytes / 2U;

    std::string ansi;
    ansi.reserve(char_count);
    for (uint16_t i = 0; i < char_count; ++i) {
        const uint16_t ch = mem.read_u16_be(src_buf + i * 2U);
        ansi.push_back(static_cast<char>(ch & 0xFF));
    }

    uint32_t dst_buf = mem.read_u32_be(dst_va + 0x04);
    uint16_t dst_max = mem.read_u16_be(dst_va + 0x02);
    if (alloc_dst) {
        dst_buf = rt.memory_manager().alloc_virtual_bytes(std::max<uint32_t>(char_count + 1U, 64U));
        if (dst_buf == 0) {
            ctx.r3.u64 = 0xC0000017U;
            return;
        }
        dst_max = static_cast<uint16_t>(char_count + 1U);
        mem.write_u32_be(dst_va + 0x04, dst_buf);
        mem.write_u16_be(dst_va + 0x02, dst_max);
    }
    if (dst_buf == 0 || dst_max < char_count + 1U) {
        ctx.r3.u64 = kStatusBufferTooSmall;
        return;
    }
    mem.write_bytes(dst_buf, ansi.data(), ansi.size());
    mem.write_u8(dst_buf + static_cast<uint32_t>(ansi.size()), 0);
    mem.write_u16_be(dst_va + 0x00, static_cast<uint16_t>(ansi.size()));
    ctx.r3.u64 = kStatusSuccess;
}

// xboxkrnl!RtlMultiByteToUnicodeN (ord 307)
void hook_RtlMultiByteToUnicodeN(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst_va = ctx.r3.u32;
    const uint32_t max_dst_bytes = ctx.r4.u32;
    const uint32_t bytes_written_ptr = ctx.r5.u32;
    const uint32_t src_va = ctx.r6.u32;
    const uint32_t src_bytes = ctx.r7.u32;

    const uint32_t max_chars = max_dst_bytes / 2U;
    const uint32_t chars = std::min(src_bytes, max_chars);
    for (uint32_t i = 0; i < chars; ++i) {
        const uint8_t b = mem.read_u8(src_va + i);
        mem.write_u16_be(dst_va + i * 2U, static_cast<uint16_t>(b));
    }
    if (bytes_written_ptr != 0) {
        mem.write_u32_be(bytes_written_ptr, chars * 2U);
    }
    ctx.r3.u64 = kStatusSuccess;
}

// xboxkrnl!RtlUnicodeToMultiByteN (ord 323)
void hook_RtlUnicodeToMultiByteN(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t dst_va = ctx.r3.u32;
    const uint32_t max_dst_bytes = ctx.r4.u32;
    const uint32_t bytes_written_ptr = ctx.r5.u32;
    const uint32_t src_va = ctx.r6.u32;
    const uint32_t src_bytes = ctx.r7.u32;

    const uint32_t src_chars = src_bytes / 2U;
    const uint32_t chars = std::min(src_chars, max_dst_bytes);
    for (uint32_t i = 0; i < chars; ++i) {
        const uint16_t w = mem.read_u16_be(src_va + i * 2U);
        mem.write_u8(dst_va + i, static_cast<uint8_t>(w & 0xFF));
    }
    if (bytes_written_ptr != 0) {
        mem.write_u32_be(bytes_written_ptr, chars);
    }
    ctx.r3.u64 = kStatusSuccess;
}

// xboxkrnl!RtlCompareMemoryUlong (ord 283)
void hook_RtlCompareMemoryUlong(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t ptr = ctx.r3.u32;
    const uint32_t len = ctx.r4.u32;
    const uint32_t pattern = ctx.r5.u32;
    const uint32_t count = len / 4U;
    uint32_t matched = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (mem.read_u32_be(ptr + i * 4U) != pattern) {
            break;
        }
        matched += 4U;
    }
    ctx.r3.u64 = matched;
}

// xboxkrnl!RtlFillMemoryUlong (ord 294)
void hook_RtlFillMemoryUlong(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t ptr = ctx.r3.u32;
    const uint32_t len = ctx.r4.u32;
    const uint32_t pattern = ctx.r5.u32;
    const uint32_t count = len / 4U;
    for (uint32_t i = 0; i < count; ++i) {
        mem.write_u32_be(ptr + i * 4U, pattern);
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!RtlNtStatusToDosError (ord 309)
void hook_RtlNtStatusToDosError(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t st = ctx.r3.u32;
    uint32_t err = 317U;  // ERROR_MR_MID_NOT_FOUND
    switch (st) {
        case 0x00000000U: err = 0U; break;
        case 0x00000102U: err = 1460U; break;  // STATUS_TIMEOUT -> ERROR_TIMEOUT
        case 0x00000103U: err = 997U; break;   // STATUS_PENDING -> ERROR_IO_PENDING
        case 0x80000006U: err = 18U; break;    // STATUS_NO_MORE_FILES
        case 0x8000001AU: err = 259U; break;   // STATUS_NO_MORE_ENTRIES
        case 0xC0000008U: err = 6U; break;     // ERROR_INVALID_HANDLE
        case 0xC000000DU: err = 87U; break;    // ERROR_INVALID_PARAMETER
        case 0xC000000FU: err = 2U; break;     // STATUS_NO_SUCH_FILE -> ERROR_FILE_NOT_FOUND
        case 0xC0000011U: err = 38U; break;    // STATUS_END_OF_FILE -> ERROR_HANDLE_EOF
        case 0xC0000017U: err = 8U; break;     // STATUS_NO_MEMORY -> ERROR_NOT_ENOUGH_MEMORY
        case 0xC0000022U: err = 5U; break;     // STATUS_ACCESS_DENIED -> ERROR_ACCESS_DENIED
        case 0xC0000023U: err = 122U; break;   // STATUS_BUFFER_TOO_SMALL -> ERROR_INSUFFICIENT_BUFFER
        case 0xC0000033U: err = 123U; break;   // STATUS_OBJECT_NAME_INVALID -> ERROR_INVALID_NAME
        case 0xC0000034U: err = 2U; break;     // STATUS_OBJECT_NAME_NOT_FOUND -> ERROR_FILE_NOT_FOUND
        case 0xC0000035U: err = 80U; break;    // STATUS_OBJECT_NAME_COLLISION -> ERROR_FILE_EXISTS
        case 0xC000003AU: err = 3U; break;     // STATUS_OBJECT_PATH_NOT_FOUND -> ERROR_PATH_NOT_FOUND
        case 0xC0000043U: err = 32U; break;    // STATUS_SHARING_VIOLATION -> ERROR_SHARING_VIOLATION
        case 0xC00000BAU: err = 5U; break;     // STATUS_FILE_IS_A_DIRECTORY
        case 0xC0000225U: err = 1168U; break;  // STATUS_NOT_FOUND -> ERROR_NOT_FOUND
        default: break;
    }
    ctx.r3.u64 = err;
}

// xboxkrnl!RtlTimeToTimeFields (ord 320)
void hook_RtlTimeToTimeFields(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint64_t time_100ns = mem.read_u64_be(ctx.r3.u32);
    const uint32_t tf_va = ctx.r4.u32;
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(time_100ns & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(time_100ns >> 32);
    SYSTEMTIME st{};
    FileTimeToSystemTime(&ft, &st);
    mem.write_u16_be(tf_va + 0x00, st.wYear);
    mem.write_u16_be(tf_va + 0x02, st.wMonth);
    mem.write_u16_be(tf_va + 0x04, st.wDay);
    mem.write_u16_be(tf_va + 0x06, st.wHour);
    mem.write_u16_be(tf_va + 0x08, st.wMinute);
    mem.write_u16_be(tf_va + 0x0A, st.wSecond);
    mem.write_u16_be(tf_va + 0x0C, st.wMilliseconds);
    mem.write_u16_be(tf_va + 0x0E, st.wDayOfWeek);
    ctx.r3.u64 = 0;
}

// xboxkrnl!RtlTimeFieldsToTime (ord 319)
void hook_RtlTimeFieldsToTime(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t tf_va = ctx.r3.u32;
    SYSTEMTIME st{};
    st.wYear = mem.read_u16_be(tf_va + 0x00);
    st.wMonth = mem.read_u16_be(tf_va + 0x02);
    st.wDay = mem.read_u16_be(tf_va + 0x04);
    st.wHour = mem.read_u16_be(tf_va + 0x06);
    st.wMinute = mem.read_u16_be(tf_va + 0x08);
    st.wSecond = mem.read_u16_be(tf_va + 0x0A);
    st.wMilliseconds = mem.read_u16_be(tf_va + 0x0C);
    st.wDayOfWeek = mem.read_u16_be(tf_va + 0x0E);
    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) {
        ctx.r3.u64 = 0;
        return;
    }
    const uint64_t val =
        (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    mem.write_u64_be(ctx.r4.u32, val);
    ctx.r3.u64 = 1;
}

// xboxkrnl!RtlImageXexHeaderField (ord 299)
void hook_RtlImageXexHeaderField(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t hdr_va = ctx.r3.u32;
    const uint32_t key = ctx.r4.u32;
    if (hdr_va == 0 || !mem.is_committed(hdr_va, 24) || mem.read_u32_be(hdr_va) != 0x58455832U) {
        ctx.r3.u64 = 0;
        return;
    }
    const uint32_t count = mem.read_u32_be(hdr_va + 20);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t entry_va = hdr_va + 24 + i * 8;
        const uint32_t k = mem.read_u32_be(entry_va + 0);
        const uint32_t v = mem.read_u32_be(entry_va + 4);
        if (k == key) {
            const uint32_t size_type = k & 0xFFU;
            if (size_type == 0) {
                ctx.r3.u64 = v;
            } else if (size_type == 1) {
                ctx.r3.u64 = entry_va + 4;
            } else {
                ctx.r3.u64 = hdr_va + v;
            }
            return;
        }
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!XexCheckExecutablePrivilege (ord 404)
void hook_XexCheckExecutablePrivilege(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    // Privilege 10 = PAL50_INCOMPATIBLE; returning 0 allows all video modes smoothly.
    ctx.r3.u64 = 0;
}

// xboxkrnl!XexGetModuleHandle (ord 405)
void hook_XexGetModuleHandle(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t name_va = ctx.r3.u32;
    const uint32_t out_handle_va = ctx.r4.u32;
    if (out_handle_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (name_va == 0) {
        mem.write_u32_be(out_handle_va, KernelGlobals::kAddrLdrDataTableEntry);
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    std::string name = read_guest_cstr(mem, name_va);
    std::transform(name.begin(), name.end(), name.begin(), ::tolower);
    if (name.find("default") != std::string::npos || name.find("wakfu") != std::string::npos) {
        mem.write_u32_be(out_handle_va, KernelGlobals::kAddrLdrDataTableEntry);
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    if (name == "xboxkrnl.exe") {
        mem.write_u32_be(out_handle_va, 0x8E000F00U);
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    if (name == "xam.xex") {
        mem.write_u32_be(out_handle_va, 0x8E000F10U);
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    mem.write_u32_be(out_handle_va, 0);
    ctx.r3.u64 = kStatusDllNotFound;
}

// xboxkrnl!XexGetModuleSection (ord 406)
void hook_XexGetModuleSection(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& rt = *Runtime::instance();
    auto& mem = rt.memory();
    const uint32_t name_va = ctx.r4.u32;
    const uint32_t out_data_va = ctx.r5.u32;
    const uint32_t out_size_va = ctx.r6.u32;
    if (name_va == 0 || out_data_va == 0 || out_size_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const std::string name = read_guest_cstr(mem, name_va);
    const auto& mod = rt.module_info();
    if (mod.xdbf.valid && name == mod.xdbf.name) {
        mem.write_u32_be(out_data_va, mod.xdbf.va);
        mem.write_u32_be(out_size_va, mod.xdbf.size);
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    if (const auto* sec = mod.find_section(name)) {
        mem.write_u32_be(out_data_va, sec->va);
        mem.write_u32_be(out_size_va, sec->virtual_size);
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    mem.write_u32_be(out_data_va, 0);
    mem.write_u32_be(out_size_va, 0);
    ctx.r3.u64 = kStatusNotFound;
}

// xboxkrnl!XexGetProcedureAddress (ord 407)
void hook_XexGetProcedureAddress(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    const uint32_t mod_handle = ctx.r3.u32;
    const uint32_t ord_or_name = ctx.r4.u32;
    const uint32_t out_addr_va = ctx.r5.u32;
    if (out_addr_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const char* target_mod = nullptr;
    if (mod_handle == 0x8E000F00U) {
        target_mod = "xboxkrnl.exe";
    } else if (mod_handle == 0x8E000F10U) {
        target_mod = "xam.xex";
    }
    if (target_mod != nullptr && ord_or_name < 0x10000U) {
        for (const auto& imp : ImportHooks::all_function_imports()) {
            if (std::strcmp(imp.module_name, target_mod) == 0 && imp.ordinal == ord_or_name) {
                mem.write_u32_be(out_addr_va, imp.thunk_va);
                ctx.r3.u64 = kStatusSuccess;
                return;
            }
        }
    }
    mem.write_u32_be(out_addr_va, 0);
    ctx.r3.u64 = kStatusOrdinalNotFound;
}

// xboxkrnl!KiApcNormalRoutineNop (ord 479), RtlCaptureContext (ord 281), RtlUnwind (ord 327),
// __C_specific_handler (ord 421), XeCrypt* (ord 358, 398, 402), XeKeysGetKey (ord 580)
void hook_noop_success(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void hook_XeCryptBnQwBeSigVerify(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 1;  // TRUE (valid)
}

void hook_XeKeysGetKey(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = Runtime::instance()->memory();
    if (ctx.r4.u32 != 0 && ctx.r5.u32 != 0) {
        const uint32_t len = mem.read_u32_be(ctx.r5.u32);
        std::memset(mem.translate(ctx.r4.u32), 0x11, std::min<uint32_t>(len, 256U));
    }
    ctx.r3.u64 = kStatusSuccess;
}

}  // namespace

void RtlXex::register_hooks() {
    ImportHooks::register_xboxkrnl(3, &hook_DbgPrint);
    ImportHooks::register_xboxkrnl(281, &hook_noop_success);
    ImportHooks::register_xboxkrnl(283, &hook_RtlCompareMemoryUlong);
    ImportHooks::register_xboxkrnl(294, &hook_RtlFillMemoryUlong);
    ImportHooks::register_xboxkrnl(295, &hook_RtlFreeAnsiString);
    ImportHooks::register_xboxkrnl(299, &hook_RtlImageXexHeaderField);
    ImportHooks::register_xboxkrnl(300, &hook_RtlInitAnsiString);
    ImportHooks::register_xboxkrnl(301, &hook_RtlInitUnicodeString);
    ImportHooks::register_xboxkrnl(307, &hook_RtlMultiByteToUnicodeN);
    ImportHooks::register_xboxkrnl(309, &hook_RtlNtStatusToDosError);
    ImportHooks::register_xboxkrnl(315, &hook_sprintf);
    ImportHooks::register_xboxkrnl(317, &hook_snwprintf);
    ImportHooks::register_xboxkrnl(318, &hook_swprintf);
    ImportHooks::register_xboxkrnl(319, &hook_RtlTimeFieldsToTime);
    ImportHooks::register_xboxkrnl(320, &hook_RtlTimeToTimeFields);
    ImportHooks::register_xboxkrnl(322, &hook_RtlUnicodeStringToAnsiString);
    ImportHooks::register_xboxkrnl(323, &hook_RtlUnicodeToMultiByteN);
    ImportHooks::register_xboxkrnl(327, &hook_noop_success);
    ImportHooks::register_xboxkrnl(333, &hook_vsnprintf);
    ImportHooks::register_xboxkrnl(335, &hook_vscwprintf);
    ImportHooks::register_xboxkrnl(337, &hook_vswprintf);
    ImportHooks::register_xboxkrnl(358, &hook_XeCryptBnQwBeSigVerify);
    ImportHooks::register_xboxkrnl(398, &hook_noop_success);
    ImportHooks::register_xboxkrnl(402, &hook_noop_success);
    ImportHooks::register_xboxkrnl(404, &hook_XexCheckExecutablePrivilege);
    ImportHooks::register_xboxkrnl(405, &hook_XexGetModuleHandle);
    ImportHooks::register_xboxkrnl(406, &hook_XexGetModuleSection);
    ImportHooks::register_xboxkrnl(407, &hook_XexGetProcedureAddress);
    ImportHooks::register_xboxkrnl(479, &hook_noop_success);
    ImportHooks::register_xboxkrnl(580, &hook_XeKeysGetKey);
}

}  // namespace wakfu
