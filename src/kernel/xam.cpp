#include "kernel/xam.h"

#include "input/input_manager.h"
#include "kernel/import_stubs.h"
#include "kernel/memory_manager.h"
#include "kernel/threading.h"
#include "kernel/vfs.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <string>

namespace wakfu {

namespace {

constexpr uint32_t kErrSuccess = 0U;
constexpr uint32_t kErrPathNotFound = 3U;
constexpr uint32_t kErrNoMoreFiles = 18U;
constexpr uint32_t kErrInvalidParameter = 87U;
constexpr uint32_t kErrInsufficientBuffer = 122U;
constexpr uint32_t kErrIoPending = 997U;             // ERROR_IO_PENDING
constexpr uint32_t kErrDeviceNotConnected = 1167U;   // ERROR_DEVICE_NOT_CONNECTED
constexpr uint32_t kErrNotFound = 1168U;             // ERROR_NOT_FOUND
constexpr uint32_t kErrEmpty = 4306U;                // ERROR_EMPTY

// XContent creation flags (low nibble)
[[maybe_unused]] constexpr uint32_t kContentCreateNew = 1U;
[[maybe_unused]] constexpr uint32_t kContentCreateAlways = 2U;
[[maybe_unused]] constexpr uint32_t kContentOpenExisting = 3U;
[[maybe_unused]] constexpr uint32_t kContentOpenAlways = 4U;

// XContent dispositions
constexpr uint32_t kContentCreatedNew = 1U;
constexpr uint32_t kContentOpenedExisting = 2U;

constexpr uint32_t kXContentDataSize = 308U;  // 4 + 4 + 256 + 42 (+ 2 pad)
constexpr uint32_t kXUserProfileSettingSize = 40U;  // 0x28 on Xbox 360 PPC

uint32_t align_up_u32(uint32_t value, uint32_t align) noexcept {
    return (value + align - 1U) & ~(align - 1U);
}

uint64_t make_profile_key(uint32_t user_idx, uint32_t setting_id) noexcept {
    return (static_cast<uint64_t>(user_idx) << 32) | static_cast<uint64_t>(setting_id);
}

XamState& xam_inst() {
    return Runtime::instance()->xam();
}

std::string read_cstr(const GuestMemory& mem, uint32_t va, size_t max_len = 256) {
    if (va == 0 || !mem.is_committed(va, 1)) {
        return {};
    }
    std::string s;
    for (size_t i = 0; i < max_len; ++i) {
        const uint8_t ch = mem.read_u8(va + static_cast<uint32_t>(i));
        if (ch == 0) break;
        s.push_back(static_cast<char>(ch));
    }
    return s;
}

std::string sanitize_package_name(const std::string& raw, const std::string& fallback) {
    std::string out;
    for (char c : raw) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_' || c == '-' || c == '.') {
            out.push_back(c);
        }
    }
    while (!out.empty() && out.front() == '.') {
        out.erase(out.begin());
    }
    if (out.empty()) {
        return fallback;
    }
    return out;
}

void write_utf16_be(GuestMemory& mem, uint32_t va, const std::string& ascii, size_t max_wchars) {
    if (va == 0 || max_wchars == 0 || !mem.is_committed(va, max_wchars * 2U)) {
        return;
    }
    std::memset(mem.translate(va), 0, max_wchars * 2U);
    const size_t n = std::min(ascii.size(), max_wchars - 1U);
    for (size_t i = 0; i < n; ++i) {
        mem.write_u16_be(va + static_cast<uint32_t>(i * 2U),
                         static_cast<uint16_t>(static_cast<unsigned char>(ascii[i])));
    }
}

uint32_t win32_to_hr(uint32_t win32_err) noexcept {
    if (win32_err == 0) {
        return 0;
    }
    if ((win32_err & 0x80000000U) != 0) {
        return win32_err;
    }
    return 0x80070000U | (win32_err & 0xFFFFU);
}

// Completes an XAM operation synchronously (if overlapped_va == 0) or asynchronously
// (if overlapped_va != 0), returning win32_status when sync and ERROR_IO_PENDING (997)
// when overlapped.
uint32_t complete_overlapped(GuestMemory& mem,
                             ThreadManager& threads,
                             uint32_t overlapped_va,
                             uint32_t result_status,
                             uint32_t internal_high = 0,
                             uint32_t ext_error = 0) {
    if (overlapped_va == 0) {
        return result_status;
    }
    if (mem.is_committed(overlapped_va, 28)) {
        // 32-bit PPC XOVERLAPPED layout (28 bytes):
        // +0x00: InternalLow     (DWORD win32 status)
        // +0x04: InternalHigh    (DWORD transferred/items)
        // +0x08: InternalContext (DWORD)
        // +0x0C: hEvent          (HANDLE)
        // +0x10: pCompletionRoutine (DWORD)
        // +0x14: dwCompletionContext (DWORD)
        // +0x18: dwExtendedError (HRESULT)
        const uint32_t hr = (result_status == 0) ? 0U : (ext_error ? ext_error : win32_to_hr(result_status));
        const uint32_t hevent = mem.read_u32_be(overlapped_va + 0x0C);
        mem.write_u32_be(overlapped_va + 0x00, result_status);
        mem.write_u32_be(overlapped_va + 0x04, internal_high);
        mem.write_u32_be(overlapped_va + 0x18, hr);
        if (hevent != 0) {
            if (auto evt = std::dynamic_pointer_cast<SyncObject>(threads.lookup_handle(hevent))) {
                evt->set_event();
            }
        }
    }
    return kErrIoPending;
}

void write_xinput_gamepad_be(GuestMemory& mem, uint32_t va, const GuestGamepad& g) {
    mem.write_u16_be(va + 0x00, g.buttons);
    mem.write_u8(va + 0x02, g.left_trigger);
    mem.write_u8(va + 0x03, g.right_trigger);
    mem.write_u16_be(va + 0x04, static_cast<uint16_t>(g.thumb_lx));
    mem.write_u16_be(va + 0x06, static_cast<uint16_t>(g.thumb_ly));
    mem.write_u16_be(va + 0x08, static_cast<uint16_t>(g.thumb_rx));
    mem.write_u16_be(va + 0x0A, static_cast<uint16_t>(g.thumb_ry));
}

// xam!XGetAVPack (ord 971)
void hook_XGetAVPack(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 6U;  // XC_AV_PACK_HDMI
}

// xam!XGetGameRegion (ord 972)
void hook_XGetGameRegion(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0x00FFU;  // NTSC-U / North America
}

// xam!XGetLanguage (ord 973)
void hook_XGetLanguage(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 1U;  // XC_LANGUAGE_ENGLISH
}

// xam!XGetVideoMode (ord 977)
void hook_XGetVideoMode(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = xam_inst().memory();
    const uint32_t vm_va = ctx.r3.u32;
    if (vm_va != 0 && mem.is_committed(vm_va, 48)) {
        std::memset(mem.translate(vm_va), 0, 48);
        mem.write_u32_be(vm_va + 0x00, 1280U);
        mem.write_u32_be(vm_va + 0x04, 720U);
        mem.write_u32_be(vm_va + 0x08, 0U);
        mem.write_u32_be(vm_va + 0x0C, 1U);
        mem.write_u32_be(vm_va + 0x10, 1U);
        mem.write_u32_be(vm_va + 0x14, 0x42700000U);  // 60.0f
        mem.write_u32_be(vm_va + 0x18, 1U);
        mem.write_u32_be(vm_va + 0x1C, 74U);
        mem.write_u32_be(vm_va + 0x20, 1U);
    }
    ctx.r3.u64 = 0;
}

// xboxkrnl!ExGetXConfigSetting (ord 16)
void hook_ExGetXConfigSetting(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = xam_inst().memory();
    const uint16_t category = static_cast<uint16_t>(ctx.r3.u32);
    const uint16_t setting = static_cast<uint16_t>(ctx.r4.u32);
    const uint32_t buf_va = ctx.r5.u32;
    const uint32_t buf_size = ctx.r6.u32;
    const uint32_t req_size_va = ctx.r7.u32;

    if (req_size_va != 0) {
        mem.write_u16_be(req_size_va, 4);
    }
    if (buf_va != 0 && buf_size > 0) {
        std::memset(mem.translate(buf_va), 0, buf_size);
        if (buf_size >= 4) {
            uint32_t val = 0;
            if (category == 3 && setting == 1) {
                val = 1U;  // English
            } else if (category == 2 && setting == 2) {
                val = 0x00000100U;  // NTSC-U
            }
            mem.write_u32_be(buf_va, val);
        }
    }
    ctx.r3.u64 = 0;
}

// xam!XamGetExecutionId (ord 640)
void hook_XamGetExecutionId(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = xam_inst().memory();
    if (ctx.r3.u32 != 0) {
        mem.write_u32_be(ctx.r3.u32, XamState::kExecutionIdAddr);
    }
    ctx.r3.u64 = kErrSuccess;
}

// xam!XamGetSystemVersion (ord 642)
void hook_XamGetSystemVersion(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0x20000000U | (20353U << 4);
}

// xam!XamAlloc (ord 490)
void hook_XamAlloc(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t size = ctx.r4.u32;
    const uint32_t out_ptr = ctx.r5.u32;
    const uint32_t va = xam_inst().memory_manager().alloc_virtual_bytes(size ? size : 4096U);
    if (out_ptr != 0) {
        xam_inst().memory().write_u32_be(out_ptr, va);
    }
    ctx.r3.u64 = (va != 0) ? 0U : 0x8007000EU;
}

// xam!XamFree (ord 492)
void hook_XamFree(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    xam_inst().memory_manager().free_virtual_bytes(ctx.r3.u32);
    ctx.r3.u64 = 0;
}

// xam!XamContentGetLicenseMask (ord 614)
void hook_XamContentGetLicenseMask(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    if (ctx.r3.u32 != 0) {
        xs.memory().write_u32_be(ctx.r3.u32, 0xFFFFFFFFU);  // Full XBLA license unlocked
    }
    ctx.r3.u64 = complete_overlapped(xs.memory(), xs.threads(), ctx.r4.u32, kErrSuccess);
}

// xam!XamContentGetDeviceState (ord 613)
void hook_XamContentGetDeviceState(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    const uint32_t device_id = ctx.r3.u32;
    const uint32_t overlapped_va = ctx.r4.u32;
    const uint32_t status = (device_id != 0) ? kErrSuccess : kErrDeviceNotConnected;
    ctx.r3.u64 = complete_overlapped(xs.memory(), xs.threads(), overlapped_va, status);
}

// xam!XamContentGetDeviceData (ord 606)
void hook_XamContentGetDeviceData(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = xam_inst().memory();
    const uint32_t device_id = ctx.r3.u32;
    const uint32_t data_va = ctx.r4.u32;
    if (device_id == 0) {
        ctx.r3.u64 = kErrDeviceNotConnected;
        return;
    }
    if (data_va != 0 && mem.is_committed(data_va, 40)) {
        const size_t clr_sz = mem.is_committed(data_va, 80) ? 80U : 40U;
        std::memset(mem.translate(data_va), 0, clr_sz);
        mem.write_u32_be(data_va + 0x00, device_id);
        mem.write_u32_be(data_va + 0x04, 1U);                // XCONTENTDEVICETYPE_HDD
        mem.write_u64_be(data_va + 0x08, 0x280000000ULL);    // 10 GB total
        mem.write_u64_be(data_va + 0x10, 0x200000000ULL);    // 8 GB free
        if (clr_sz >= 80U) {
            write_utf16_be(mem, data_va + 0x18, "Hard Drive", 27);
        }
    }
    ctx.r3.u64 = kErrSuccess;
}

// xam!XamShowDeviceSelectorUI (ord 715)
// (user_idx=r3, content_type=r4, content_flags=r5, total_requested=r6, pDeviceID=r7, pOverlapped=r8)
void hook_XamShowDeviceSelectorUI(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t device_id_ptr = ctx.r7.u32;
    const uint32_t overlapped_va = ctx.r8.u32;
    if (device_id_ptr != 0 && mem.is_committed(device_id_ptr, 4)) {
        mem.write_u32_be(device_id_ptr, 1U);  // Hard Drive DeviceID = 1
    }
    ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrSuccess, 0, 0);
}

// xam!XamContentCreateEx (ord 601)
// (user=r3, root=r4, content_data=r5, flags=r6, disp_ptr=r7, lic_ptr=r8, cache_sz=r9, content_sz=r10, overlapped=[r1+0x54])
void hook_XamContentCreateEx(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    Vfs* const vfs = xs.vfs() ? xs.vfs() : (Runtime::instance() ? &Runtime::instance()->vfs() : nullptr);

    const uint32_t root_name_va = ctx.r4.u32;
    const uint32_t content_data_va = ctx.r5.u32;
    const uint32_t flags = ctx.r6.u32;
    const uint32_t disp_ptr = ctx.r7.u32;
    const uint32_t license_ptr = ctx.r8.u32;
    const uint32_t overlapped_va =
        mem.is_committed(ctx.r1.u32 + 0x54U, 4) ? mem.read_u32_be(ctx.r1.u32 + 0x54U) : 0U;

    const std::string root_name = read_cstr(mem, root_name_va);
    if (root_name.empty()) {
        ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrInvalidParameter);
        return;
    }

    uint32_t content_type = 0U;
    if (content_data_va != 0 && mem.is_committed(content_data_va + 0x04U, 4)) {
        content_type = mem.read_u32_be(content_data_va + 0x04U);
    }

    std::string raw_pkg_name;
    if (content_data_va != 0 && mem.is_committed(content_data_va + 0x108U, 4)) {
        raw_pkg_name = read_cstr(mem, content_data_va + 0x108U, 42);
    }
    const std::string pkg_name = sanitize_package_name(raw_pkg_name, root_name);

    const std::filesystem::path saves_root = vfs ? vfs->saves_root() : std::filesystem::absolute("saves");
    const std::filesystem::path pkg_dir = saves_root / pkg_name;

    std::error_code ec;
    const bool dir_exists = std::filesystem::is_directory(pkg_dir, ec);
    const uint32_t mode = flags & 0xFU;

    if (mode == kContentOpenExisting) {
        if (!dir_exists) {
            if (disp_ptr != 0 && mem.is_committed(disp_ptr, 4)) {
                mem.write_u32_be(disp_ptr, 0U);
            }
            ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrPathNotFound);
            return;
        }
        if (vfs) {
            vfs->mount_content_root(root_name, pkg_dir);
        }
        if (disp_ptr != 0 && mem.is_committed(disp_ptr, 4)) {
            mem.write_u32_be(disp_ptr, kContentOpenedExisting);
        }
        if (license_ptr != 0 && mem.is_committed(license_ptr, 4)) {
            mem.write_u32_be(license_ptr, 0xFFFFFFFFU);
        }
        if (content_type == 1U /* XCONTENTTYPE_SAVEDGAME */) {
            xs.achievements().notify_save_loaded();
        }
        ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrSuccess);
        return;
    }

    // CreateNew (1), CreateAlways (2), OpenAlways (4)
    if (mode == kContentCreateNew && dir_exists) {
        if (disp_ptr != 0 && mem.is_committed(disp_ptr, 4)) {
            mem.write_u32_be(disp_ptr, kContentOpenedExisting);
        }
        ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, 80U /* ERROR_FILE_EXISTS */);
        return;
    }

    if (!std::filesystem::create_directories(pkg_dir, ec) && !dir_exists) {
        ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrPathNotFound);
        return;
    }
    if (vfs) {
        vfs->mount_content_root(root_name, pkg_dir);
    }

    const uint32_t disp = dir_exists ? kContentOpenedExisting : kContentCreatedNew;
    if (disp_ptr != 0 && mem.is_committed(disp_ptr, 4)) {
        mem.write_u32_be(disp_ptr, disp);
    }
    if (license_ptr != 0 && mem.is_committed(license_ptr, 4)) {
        mem.write_u32_be(license_ptr, 0xFFFFFFFFU);
    }
    if (dir_exists && content_type == 1U /* XCONTENTTYPE_SAVEDGAME */) {
        xs.achievements().notify_save_loaded();
    }
    ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrSuccess);
}

// xam!XamContentClose (ord 602)
void hook_XamContentClose(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    Vfs* const vfs = xs.vfs() ? xs.vfs() : (Runtime::instance() ? &Runtime::instance()->vfs() : nullptr);
    const std::string root_name = read_cstr(mem, ctx.r3.u32);
    if (vfs && !root_name.empty()) {
        vfs->unmount_content_root(root_name);
    }
    ctx.r3.u64 = complete_overlapped(mem, xs.threads(), ctx.r4.u32, kErrSuccess);
}

// xam!XamUserGetSigninState (ord 528)
void hook_XamUserGetSigninState(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t user_idx = ctx.r3.u32;
    ctx.r3.u64 = (user_idx == 0) ? 1U : 0U;  // eXUserSigninState_SignedInLocally
}

// xam!XamUserGetXUID (ord 522)
void hook_XamUserGetXUID(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = xam_inst().memory();
    const uint32_t user_idx = ctx.r3.u32;
    const uint32_t xuid_ptr = ctx.r5.u32;
    if (user_idx == 0) {
        if (xuid_ptr != 0) {
            mem.write_u64_be(xuid_ptr, XamState::kDefaultXuid);
        }
        ctx.r3.u64 = kErrSuccess;
    } else {
        if (xuid_ptr != 0) {
            mem.write_u64_be(xuid_ptr, 0);
        }
        ctx.r3.u64 = kErrNotFound;
    }
}

// xam!XamUserGetSigninInfo (ord 551)
void hook_XamUserGetSigninInfo(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = xam_inst().memory();
    const uint32_t user_idx = ctx.r3.u32;
    const uint32_t info_va = ctx.r5.u32;
    if (user_idx != 0) {
        ctx.r3.u64 = 0x80070490U;
        return;
    }
    if (info_va != 0 && mem.is_committed(info_va, 40)) {
        std::memset(mem.translate(info_va), 0, 40);
        mem.write_u64_be(info_va + 0x00, XamState::kDefaultXuid);
        mem.write_u32_be(info_va + 0x0C, 1U);
        constexpr char kName[] = "Player1";
        mem.write_bytes(info_va + 0x18, kName, sizeof(kName));
    }
    ctx.r3.u64 = 0;
}

// xam!XamUserReadProfileSettings (ord 537)
// (dwTitleId=r3, dwUserIndex=r4, dwNumXuids=r5, pXuids=r6, dwNumSettingIds=r7,
//  pdwSettingIds=r8, pcbResults=r9, pResults=r10, pOverlapped=[r1+0x54])
void hook_XamUserReadProfileSettings(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t user_idx = ctx.r4.u32;
    const uint32_t num_xuids = ctx.r5.u32;
    const uint32_t xuids_va = ctx.r6.u32;
    const uint32_t num_ids = ctx.r7.u32;
    const uint32_t ids_va = ctx.r8.u32;
    const uint32_t cb_ptr = ctx.r9.u32;
    const uint32_t results_va = ctx.r10.u32;
    const uint32_t overlapped_va =
        mem.is_committed(ctx.r1.u32 + 0x54U, 4) ? mem.read_u32_be(ctx.r1.u32 + 0x54U) : 0U;

    if (cb_ptr == 0 || !mem.is_committed(cb_ptr, 4) || num_ids == 0) {
        ctx.r3.u64 = kErrInvalidParameter;
        return;
    }

    const bool by_xuid = (num_xuids > 0 && xuids_va != 0);
    const uint32_t user_count = by_xuid ? num_xuids : 1U;
    if (user_count > 64U || num_ids > 4096U ||
        static_cast<uint64_t>(user_count) * num_ids > 4096ULL) {
        ctx.r3.u64 = kErrInvalidParameter;
        return;
    }

    std::vector<uint32_t> sids(num_ids, 0U);
    if (ids_va != 0 && mem.is_committed(ids_va, num_ids * 4U)) {
        for (uint32_t i = 0; i < num_ids; ++i) {
            sids[i] = mem.read_u32_be(ids_va + i * 4U);
        }
    }

    std::vector<uint64_t> xuids;
    if (by_xuid) {
        if (!mem.is_committed(xuids_va, user_count * 8U)) {
            ctx.r3.u64 = kErrInvalidParameter;
            return;
        }
        xuids.resize(user_count);
        for (uint32_t u = 0; u < user_count; ++u) {
            xuids[u] = mem.read_u64_be(xuids_va + u * 8U);
        }
    }

    struct ResolvedSetting {
        uint64_t xuid = 0;
        uint32_t sid = 0;
        bool found = false;
        StoredProfileSetting val{};
    };
    const uint32_t total_entries = user_count * num_ids;
    std::vector<ResolvedSetting> resolved;
    resolved.reserve(total_entries);

    uint32_t extra_bytes = 0U;
    for (uint32_t u = 0; u < user_count; ++u) {
        const uint32_t lookup_user =
            by_xuid ? ((xuids[u] == XamState::kDefaultXuid) ? 0U : u) : user_idx;
        for (uint32_t i = 0; i < num_ids; ++i) {
            ResolvedSetting rs{};
            rs.xuid = by_xuid ? xuids[u] : 0ULL;
            rs.sid = sids[i];
            rs.found = xs.get_profile_setting(lookup_user, rs.sid, rs.val);
            if (rs.found && (rs.val.type == 4U || rs.val.type == 6U) && !rs.val.blob.empty()) {
                extra_bytes += align_up_u32(static_cast<uint32_t>(rs.val.blob.size()), 8U);
            }
            resolved.push_back(std::move(rs));
        }
    }

    const uint32_t array_bytes = total_entries * kXUserProfileSettingSize;
    const uint32_t needed = 8U + array_bytes + extra_bytes;
    if (results_va == 0 || mem.read_u32_be(cb_ptr) < needed ||
        !mem.is_committed(results_va, needed)) {
        mem.write_u32_be(cb_ptr, needed);
        ctx.r3.u64 = kErrInsufficientBuffer;
        return;
    }

    std::memset(mem.translate(results_va), 0, needed);
    mem.write_u32_be(results_va + 0x00, total_entries);
    const uint32_t settings_arr = results_va + 8U;
    mem.write_u32_be(results_va + 0x04, settings_arr);
    uint32_t payload_cursor = settings_arr + array_bytes;

    for (uint32_t idx = 0; idx < total_entries; ++idx) {
        const auto& rs = resolved[idx];
        const uint32_t entry = settings_arr + idx * kXUserProfileSettingSize;
        if (by_xuid) {
            mem.write_u64_be(entry + 0x08, rs.xuid);
        } else {
            mem.write_u32_be(entry + 0x08, user_idx);
        }
        mem.write_u32_be(entry + 0x10, rs.sid);
        if (rs.found) {
            mem.write_u32_be(entry + 0x00, 2U);  // XSOURCE_TITLE
            mem.write_u8(entry + 0x18, rs.val.type);
            if (rs.val.type == 4U || rs.val.type == 6U) {
                if (!rs.val.blob.empty()) {
                    const uint32_t sz = static_cast<uint32_t>(rs.val.blob.size());
                    mem.write_bytes(payload_cursor, rs.val.blob.data(), sz);
                    mem.write_u32_be(entry + 0x20, sz);
                    mem.write_u32_be(entry + 0x24, payload_cursor);
                    payload_cursor += align_up_u32(sz, 8U);
                }
            } else {
                mem.write_u64_be(entry + 0x20, rs.val.raw_u64);
            }
        } else {
            mem.write_u32_be(entry + 0x00, 0U);  // XSOURCE_NO_VALUE
            mem.write_u8(entry + 0x18, 0U);      // XUSER_DATA_TYPE_CONTEXT
        }
    }

    mem.write_u32_be(cb_ptr, needed);
    ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrSuccess);
}

// xam!XamUserWriteProfileSettings (ord 538)
// (dwFlags=r3, dwUserIndex=r4, dwNumSettings=r5, pSettings=r6, pOverlapped=r7)
void hook_XamUserWriteProfileSettings(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t user_idx = ctx.r4.u32;
    const uint32_t num_settings = std::min<uint32_t>(ctx.r5.u32, 256U);
    const uint32_t settings_va = ctx.r6.u32;
    const uint32_t overlapped_va = ctx.r7.u32;

    if (settings_va != 0 && num_settings > 0) {
        for (uint32_t i = 0; i < num_settings; ++i) {
            const uint32_t entry = settings_va + i * kXUserProfileSettingSize;
            if (!mem.is_committed(entry, kXUserProfileSettingSize)) {
                break;
            }
            const uint32_t sid = mem.read_u32_be(entry + 0x10);
            const uint8_t type = mem.read_u8(entry + 0x18);
            StoredProfileSetting val{};
            val.type = type;
            if (type == 4U || type == 6U) {
                const uint32_t cb = mem.read_u32_be(entry + 0x20);
                const uint32_t ptr = mem.read_u32_be(entry + 0x24);
                if (cb > 0 && cb <= 4096U && ptr != 0 && mem.is_committed(ptr, cb)) {
                    val.blob.resize(cb);
                    std::memcpy(val.blob.data(), mem.translate(ptr), cb);
                }
            } else {
                val.raw_u64 = mem.read_u64_be(entry + 0x20);
            }
            xs.set_profile_setting(user_idx, sid, std::move(val));
        }
    }

    ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrSuccess);
}

// xam!XamUserCreateStatsEnumerator (ord 759)
void hook_XamUserCreateStatsEnumerator(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t out_cb_ptr = ctx.r8.u32;
    const uint32_t out_handle_ptr = ctx.r9.u32;
    if (out_cb_ptr != 0) {
        mem.write_u32_be(out_cb_ptr, 256U);
    }
    if (out_handle_ptr != 0) {
        auto obj = std::make_shared<XamEnumeratorObject>();
        obj->kind = XamEnumeratorObject::Kind::StatsOrAchievements;
        mem.write_u32_be(out_handle_ptr, xs.threads().allocate_handle(std::move(obj)));
    }
    ctx.r3.u64 = kErrSuccess;
}

// xam!XamEnumerate (ord 592)
// (hEnum=r3, dwFlags=r4, pvBuffer=r5, cbBuffer=r6, pcItemsReturned=r7, pOverlapped=r8)
void hook_XamEnumerate(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t handle = ctx.r3.u32;
    const uint32_t buf_va = ctx.r5.u32;
    const uint32_t cb_buf = ctx.r6.u32;
    const uint32_t items_ret_ptr = ctx.r7.u32;
    const uint32_t overlapped_va = ctx.r8.u32;

    uint32_t written_items = 0;
    uint32_t status = kErrNoMoreFiles;

    if (auto obj = std::dynamic_pointer_cast<XamEnumeratorObject>(xs.threads().lookup_handle(handle))) {
        if (obj->kind == XamEnumeratorObject::Kind::Content && obj->cursor < obj->items.size()) {
            const uint32_t max_fit = cb_buf / kXContentDataSize;
            if (max_fit == 0 || buf_va == 0 || !mem.is_committed(buf_va, kXContentDataSize)) {
                status = kErrInsufficientBuffer;
            } else {
                while (obj->cursor < obj->items.size() && written_items < max_fit) {
                    const auto& item = obj->items[obj->cursor++];
                    const uint32_t dst = buf_va + written_items * kXContentDataSize;
                    std::memset(mem.translate(dst), 0, kXContentDataSize);
                    mem.write_u32_be(dst + 0x00, item.device_id);
                    mem.write_u32_be(dst + 0x04, item.content_type);
                    write_utf16_be(mem, dst + 0x08, item.display_name, 128);
                    const size_t fn_len = std::min<size_t>(item.file_name.size(), 41);
                    if (fn_len > 0) {
                        mem.write_bytes(dst + 0x108U, item.file_name.data(), fn_len);
                    }
                    ++written_items;
                }
                status = (written_items > 0) ? kErrSuccess : kErrNoMoreFiles;
            }
        }
    }

    if (items_ret_ptr != 0 && mem.is_committed(items_ret_ptr, 4)) {
        mem.write_u32_be(items_ret_ptr, written_items);
    }
    ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, status, written_items, 0);
}

// xam!XamNotifyCreateListener (ord 650)
void hook_XamNotifyCreateListener(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto obj = std::make_shared<KernelObject>(KernelObject::Type::NotifyListener);
    ctx.r3.u64 = xam_inst().threads().allocate_handle(std::move(obj));
}

// xam!XNotifyGetNext (ord 651)
void hook_XNotifyGetNext(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

// xam!XNotifyPositionUI (ord 652)
void hook_XNotifyPositionUI(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

// xam!XamInputGetCapabilities (ord 400)
// (dwUserIndex=r3, dwFlags=r4, pCapabilities=r5)
void hook_XamInputGetCapabilities(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t user_idx = ctx.r3.u32;
    const uint32_t caps_va = ctx.r5.u32;
    InputManager* const inp = xs.input() ? xs.input() : (Runtime::instance() ? &Runtime::instance()->input() : nullptr);

    GuestInputCapabilities caps{};
    const bool ok = inp ? inp->get_capabilities(user_idx, caps) : (user_idx == 0);
    if (!ok) {
        ctx.r3.u64 = kErrDeviceNotConnected;
        return;
    }

    if (caps_va != 0 && mem.is_committed(caps_va, 20)) {
        std::memset(mem.translate(caps_va), 0, 20);
        mem.write_u8(caps_va + 0x00, caps.type);
        mem.write_u8(caps_va + 0x01, caps.sub_type);
        mem.write_u16_be(caps_va + 0x02, caps.flags);
        write_xinput_gamepad_be(mem, caps_va + 0x04, caps.gamepad_mask);
        mem.write_u16_be(caps_va + 0x10, caps.left_motor_speed);
        mem.write_u16_be(caps_va + 0x12, caps.right_motor_speed);
    }
    ctx.r3.u64 = kErrSuccess;
}

// xam!XamInputGetState (ord 401)
// (dwUserIndex=r3, dwFlags=r4, pState=r5)
void hook_XamInputGetState(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t user_idx = ctx.r3.u32;
    const uint32_t state_va = ctx.r5.u32;
    InputManager* const inp = xs.input() ? xs.input() : (Runtime::instance() ? &Runtime::instance()->input() : nullptr);

    GuestInputState st{};
    const bool ok = inp ? inp->get_state(user_idx, st) : (user_idx == 0);
    if (!ok) {
        ctx.r3.u64 = kErrDeviceNotConnected;
        return;
    }

    if (state_va != 0 && mem.is_committed(state_va, 16)) {
        std::memset(mem.translate(state_va), 0, 16);
        mem.write_u32_be(state_va + 0x00, st.connected ? st.packet_number : 1U);
        write_xinput_gamepad_be(mem, state_va + 0x04, st.gamepad);
    }
    ctx.r3.u64 = kErrSuccess;
}

// xam!XamInputSetState (ord 402)
// (dwUserIndex=r3, dwFlags=r4, pVibration=r5)
void hook_XamInputSetState(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t user_idx = ctx.r3.u32;
    const uint32_t vib_va = ctx.r5.u32;
    InputManager* const inp = xs.input() ? xs.input() : (Runtime::instance() ? &Runtime::instance()->input() : nullptr);

    uint16_t left_motor = 0;
    uint16_t right_motor = 0;
    if (vib_va != 0 && mem.is_committed(vib_va, 4)) {
        left_motor = mem.read_u16_be(vib_va + 0x00);
        right_motor = mem.read_u16_be(vib_va + 0x02);
    }
    const bool ok = inp ? inp->set_vibration(user_idx, left_motor, right_motor) : (user_idx == 0);
    ctx.r3.u64 = ok ? kErrSuccess : kErrDeviceNotConnected;
}

// xam!XamInputGetKeystrokeEx (ord 408)
// (pdwUserIndex=r3, dwFlags=r4, pKeystroke=r5)
void hook_XamInputGetKeystrokeEx(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t user_ptr_va = ctx.r3.u32;
    const uint32_t flags = ctx.r4.u32;
    const uint32_t ks_va = ctx.r5.u32;
    InputManager* const inp = xs.input() ? xs.input() : (Runtime::instance() ? &Runtime::instance()->input() : nullptr);

    if (!inp) {
        ctx.r3.u64 = kErrEmpty;
        return;
    }

    const uint32_t req_user =
        (user_ptr_va != 0 && mem.is_committed(user_ptr_va, 4)) ? mem.read_u32_be(user_ptr_va) : 255U;
    const bool any_user = ((flags & 0x40000000U) != 0) || (req_user == 255U);

    GuestKeystroke ks{};
    if (!inp->pop_keystroke(req_user, any_user, ks)) {
        ctx.r3.u64 = kErrEmpty;
        return;
    }

    if (user_ptr_va != 0 && mem.is_committed(user_ptr_va, 4)) {
        mem.write_u32_be(user_ptr_va, static_cast<uint32_t>(ks.user_index));
    }
    if (ks_va != 0 && mem.is_committed(ks_va, 8)) {
        mem.write_u16_be(ks_va + 0x00, ks.virtual_key);
        mem.write_u16_be(ks_va + 0x02, ks.unicode);
        mem.write_u16_be(ks_va + 0x04, ks.flags);
        mem.write_u8(ks_va + 0x06, ks.user_index);
        mem.write_u8(ks_va + 0x07, ks.hid_code);
    }
    ctx.r3.u64 = kErrSuccess;
}

// xam!XamLoaderTerminateTitle (ord 425), XamLoaderLaunchTitle (ord 420)
void hook_XamLoaderTerminateTitle(PPCContext& __restrict /*ctx*/, uint8_t* /*base*/) {
    log::info("Guest called XamLoaderTerminateTitle()");
    Runtime::instance()->request_shutdown(0);
    throw GuestProcessExit(0);
}

// xam!XMsgStartIORequest (503), XMsgStartIORequestEx (508), XMsgCancelIORequest (504), XMsgInProcessCall (500)
// (app_id=r3, message=r4, overlapped=r5, buffer=r6, buffer_len=r7)
void hook_XMsgStartIORequest(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t app_id = ctx.r3.u32;
    const uint32_t message = ctx.r4.u32;
    const uint32_t overlapped_va = ctx.r5.u32;
    const uint32_t buffer_va = ctx.r6.u32;
    const uint32_t buffer_len = ctx.r7.u32;

    // XGI (app 0xFB) XGI_USER_WRITE_ACHIEVEMENTS (0x000B0008):
    // buffer = { be<uint32_t> count; be<uint32_t> pAchievements; }
    // pAchievements[i] = XUSER_ACHIEVEMENT { be<uint32_t> dwUserIndex; be<uint32_t> dwAchievementId; }
    if (app_id == 0xFBU && message == 0x000B0008U &&
        buffer_va != 0 && buffer_len >= 8U && mem.is_committed(buffer_va, 8U)) {
        const uint32_t count = std::min<uint32_t>(mem.read_u32_be(buffer_va + 0x00U), 64U);
        const uint32_t items_va = mem.read_u32_be(buffer_va + 0x04U);
        if (items_va != 0 && count > 0 && mem.is_committed(items_va, count * 8U)) {
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t ach_id = mem.read_u32_be(items_va + i * 8U + 0x04U);
                xs.achievements().unlock(ach_id);
            }
        }
    }

    ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrSuccess);
}

void hook_XMsgCancelIORequest(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

void hook_XMsgInProcessCall(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

// Non-blocking UI & Net stubs
void hook_XamShowUI(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = kErrSuccess;
}

// xam!XamShowMessageBoxUIEx (ord 732)
// (pResult=[r1+0x54], pOverlapped=[r1+0x5C])
void hook_XamShowMessageBoxUIEx(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& xs = xam_inst();
    auto& mem = xs.memory();
    const uint32_t result_va =
        mem.is_committed(ctx.r1.u32 + 0x54U, 4) ? mem.read_u32_be(ctx.r1.u32 + 0x54U) : 0U;
    const uint32_t overlapped_va =
        mem.is_committed(ctx.r1.u32 + 0x5CU, 4) ? mem.read_u32_be(ctx.r1.u32 + 0x5CU) : 0U;
    if (result_va != 0 && mem.is_committed(result_va, 4)) {
        mem.write_u32_be(result_va, 0U);
    }
    ctx.r3.u64 = complete_overlapped(mem, xs.threads(), overlapped_va, kErrSuccess);
}

void hook_XamSessionCreateHandle(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    if (ctx.r3.u32 != 0) {
        auto obj = std::make_shared<KernelObject>(KernelObject::Type::Unknown);
        xam_inst().memory().write_u32_be(ctx.r3.u32, xam_inst().threads().allocate_handle(std::move(obj)));
    }
    ctx.r3.u64 = 0;
}

void hook_NetDll_WSAStartup(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = xam_inst().memory();
    if (ctx.r4.u32 != 0 && mem.is_committed(ctx.r4.u32, 4)) {
        mem.write_u16_be(ctx.r4.u32 + 0x00, 0x0202);
        mem.write_u16_be(ctx.r4.u32 + 0x02, 0x0202);
    }
    ctx.r3.u64 = 0U;
}

}  // namespace

XamState::XamState(GuestMemory& mem,
                   MemoryManager& mm,
                   ThreadManager& threads,
                   const LoadedModuleInfo& module_info,
                   Vfs* vfs,
                   InputManager* input)
    : mem_(mem), mm_(mm), threads_(threads), module_info_(module_info), vfs_(vfs), input_(input) {}

bool XamState::initialize() {
    mem_.write_u32_be(kExecutionIdAddr + 0x00, module_info_.media_id);
    mem_.write_u32_be(kExecutionIdAddr + 0x04, 0x00000001U);
    mem_.write_u32_be(kExecutionIdAddr + 0x08, 0x00000001U);
    mem_.write_u32_be(kExecutionIdAddr + 0x0C, module_info_.title_id);
    mem_.write_u8(kExecutionIdAddr + 0x10, 0);
    mem_.write_u8(kExecutionIdAddr + 0x11, 0);
    mem_.write_u8(kExecutionIdAddr + 0x12, 0);
    mem_.write_u8(kExecutionIdAddr + 0x13, 1);
    mem_.write_u32_be(kExecutionIdAddr + 0x14, module_info_.title_id);

    const uint8_t* xdbf_ptr = nullptr;
    size_t xdbf_size = 0;
    if (module_info_.xdbf.va != 0 && module_info_.xdbf.size > 0 &&
        mem_.is_committed(module_info_.xdbf.va, module_info_.xdbf.size)) {
        xdbf_ptr = mem_.translate(module_info_.xdbf.va);
        xdbf_size = module_info_.xdbf.size;
    }
    const std::filesystem::path saves_root =
        vfs_ ? vfs_->saves_root() : std::filesystem::absolute("saves");
    achievements_.initialize(xdbf_ptr, xdbf_size, saves_root / "achievements.json", true);
    return true;
}

void XamState::shutdown() {
    achievements_.shutdown();
}

uint32_t XamState::create_content_enumerator(uint32_t /*user_idx*/, uint32_t content_type) {
    auto obj = std::make_shared<XamEnumeratorObject>();
    obj->kind = XamEnumeratorObject::Kind::Content;
    const std::filesystem::path saves_root = vfs_ ? vfs_->saves_root() : std::filesystem::absolute("saves");
    std::error_code ec;
    if (std::filesystem::is_directory(saves_root, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(saves_root, ec)) {
            if (entry.is_directory(ec)) {
                ContentEntry ce{};
                ce.device_id = 1U;
                ce.content_type = content_type ? content_type : 1U;
                ce.file_name = entry.path().filename().string();
                ce.display_name = ce.file_name;
                obj->items.push_back(std::move(ce));
            }
        }
        std::sort(obj->items.begin(), obj->items.end(),
                  [](const ContentEntry& a, const ContentEntry& b) {
                      return a.file_name < b.file_name;
                  });
    }
    return threads_.allocate_handle(std::move(obj));
}

void XamState::set_profile_setting(uint32_t user_idx, uint32_t setting_id, StoredProfileSetting val) {
    std::lock_guard<std::mutex> lock(profile_mutex_);
    profile_settings_[make_profile_key(user_idx, setting_id)] = std::move(val);
}

bool XamState::get_profile_setting(uint32_t user_idx,
                                   uint32_t setting_id,
                                   StoredProfileSetting& out) const {
    std::lock_guard<std::mutex> lock(profile_mutex_);
    const auto it = profile_settings_.find(make_profile_key(user_idx, setting_id));
    if (it == profile_settings_.end()) {
        return false;
    }
    out = it->second;
    return true;
}

void XamState::register_hooks() {
    ImportHooks::register_xboxkrnl(16, &hook_ExGetXConfigSetting);

    ImportHooks::register_xam(1, &hook_NetDll_WSAStartup);
    ImportHooks::register_xam(400, &hook_XamInputGetCapabilities);
    ImportHooks::register_xam(401, &hook_XamInputGetState);
    ImportHooks::register_xam(402, &hook_XamInputSetState);
    ImportHooks::register_xam(408, &hook_XamInputGetKeystrokeEx);
    ImportHooks::register_xam(420, &hook_XamLoaderTerminateTitle);
    ImportHooks::register_xam(425, &hook_XamLoaderTerminateTitle);
    ImportHooks::register_xam(490, &hook_XamAlloc);
    ImportHooks::register_xam(492, &hook_XamFree);
    ImportHooks::register_xam(500, &hook_XMsgInProcessCall);
    ImportHooks::register_xam(503, &hook_XMsgStartIORequest);
    ImportHooks::register_xam(504, &hook_XMsgCancelIORequest);
    ImportHooks::register_xam(508, &hook_XMsgStartIORequest);
    ImportHooks::register_xam(522, &hook_XamUserGetXUID);
    ImportHooks::register_xam(528, &hook_XamUserGetSigninState);
    ImportHooks::register_xam(537, &hook_XamUserReadProfileSettings);
    ImportHooks::register_xam(538, &hook_XamUserWriteProfileSettings);
    ImportHooks::register_xam(551, &hook_XamUserGetSigninInfo);
    ImportHooks::register_xam(592, &hook_XamEnumerate);
    ImportHooks::register_xam(601, &hook_XamContentCreateEx);
    ImportHooks::register_xam(602, &hook_XamContentClose);
    ImportHooks::register_xam(606, &hook_XamContentGetDeviceData);
    ImportHooks::register_xam(613, &hook_XamContentGetDeviceState);
    ImportHooks::register_xam(614, &hook_XamContentGetLicenseMask);
    ImportHooks::register_xam(640, &hook_XamGetExecutionId);
    ImportHooks::register_xam(642, &hook_XamGetSystemVersion);
    ImportHooks::register_xam(650, &hook_XamNotifyCreateListener);
    ImportHooks::register_xam(651, &hook_XNotifyGetNext);
    ImportHooks::register_xam(652, &hook_XNotifyPositionUI);
    ImportHooks::register_xam(700, &hook_XamShowUI);
    ImportHooks::register_xam(709, &hook_XamShowUI);
    ImportHooks::register_xam(711, &hook_XamShowUI);
    ImportHooks::register_xam(715, &hook_XamShowDeviceSelectorUI);
    ImportHooks::register_xam(725, &hook_XamShowUI);
    ImportHooks::register_xam(732, &hook_XamShowMessageBoxUIEx);
    ImportHooks::register_xam(752, &hook_XamShowUI);
    ImportHooks::register_xam(759, &hook_XamUserCreateStatsEnumerator);
    ImportHooks::register_xam(790, &hook_XamSessionCreateHandle);
    ImportHooks::register_xam(791, &hook_XamShowUI);
    ImportHooks::register_xam(971, &hook_XGetAVPack);
    ImportHooks::register_xam(972, &hook_XGetGameRegion);
    ImportHooks::register_xam(973, &hook_XGetLanguage);
    ImportHooks::register_xam(977, &hook_XGetVideoMode);
}

}  // namespace wakfu
