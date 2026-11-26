#include "kernel/vfs.h"

#include "kernel/import_stubs.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <unordered_set>

namespace wakfu {

namespace {

constexpr uint32_t kStatusSuccess = 0x00000000U;
constexpr uint32_t kStatusNoMoreFiles = 0x80000006U;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008U;
constexpr uint32_t kStatusInvalidParameter = 0xC000000DU;
constexpr uint32_t kStatusNoSuchFile = 0xC000000FU;
constexpr uint32_t kStatusEndOfFile = 0xC0000011U;
constexpr uint32_t kStatusBufferTooSmall = 0xC0000023U;
constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034U;
constexpr uint32_t kStatusObjectNameCollision = 0xC0000035U;
constexpr uint32_t kStatusFileIsADirectory = 0xC00000BAU;
constexpr uint32_t kStatusNotADirectory = 0xC0000103U;

constexpr uint32_t kFileSupersede = 0;
constexpr uint32_t kFileOpen = 1;
constexpr uint32_t kFileCreate = 2;
constexpr uint32_t kFileOpenIf = 3;
constexpr uint32_t kFileOverwrite = 4;
constexpr uint32_t kFileOverwriteIf = 5;

constexpr uint32_t kFileDirectoryFile = 0x00000001U;

std::string read_ansi_string(const GuestMemory& mem, uint32_t ansi_va) {
    if (ansi_va == 0 || !mem.is_committed(ansi_va, 8)) {
        return {};
    }
    const uint16_t len = mem.read_u16_be(ansi_va + 0x00);
    const uint32_t buf = mem.read_u32_be(ansi_va + 0x04);
    if (len == 0 || buf == 0 || !mem.is_committed(buf, len)) {
        return {};
    }
    std::string out(len, '\0');
    mem.read_bytes(buf, out.data(), len);
    while (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

std::string read_object_attributes_name(const GuestMemory& mem,
                                        uint32_t oa_va,
                                        uint32_t* out_root_handle) {
    if (out_root_handle) {
        *out_root_handle = 0;
    }
    if (oa_va == 0 || !mem.is_committed(oa_va, 12)) {
        return {};
    }
    const uint32_t root_dir = mem.read_u32_be(oa_va + 0x00);
    const uint32_t obj_name = mem.read_u32_be(oa_va + 0x04);
    if (out_root_handle) {
        *out_root_handle = root_dir;
    }
    return read_ansi_string(mem, obj_name);
}

void write_io_status(GuestMemory& mem, uint32_t io_status_va, uint32_t status, uint32_t info) {
    if (io_status_va != 0 && mem.is_committed(io_status_va, 8)) {
        mem.write_u32_be(io_status_va + 0x00, status);
        mem.write_u32_be(io_status_va + 0x04, info);
    }
}

uint64_t fs_file_time_to_filetime(const std::filesystem::file_time_type& ft) {
    const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ft - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    const int64_t unix_100ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(sctp.time_since_epoch()).count() / 100;
    return 116444736000000000ULL + static_cast<uint64_t>(std::max<int64_t>(unix_100ns, 0));
}

bool wildcard_match(const char* pat, const char* str) {
    if (!pat || *pat == '\0' || std::strcmp(pat, "*") == 0 || std::strcmp(pat, "*.*") == 0) {
        return true;
    }
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') {
                ++pat;
            }
            if (*pat == '\0') {
                return true;
            }
            for (; *str; ++str) {
                if (wildcard_match(pat, str)) {
                    return true;
                }
            }
            return false;
        }
        if (*str == '\0') {
            return false;
        }
        if (*pat == '?' ||
            std::tolower(static_cast<unsigned char>(*pat)) ==
                std::tolower(static_cast<unsigned char>(*str))) {
            ++pat;
            ++str;
        } else {
            return false;
        }
    }
    return *str == '\0';
}

Vfs& vfs_inst() {
    return Runtime::instance()->vfs();
}

// WAKFU_VFS_TRACE=1: log guest file opens (name -> NTSTATUS), capped at 600 lines; failures always flagged.
void vfs_trace_open(const char* api, const std::string& name, uint32_t status) {
    static const bool enabled = [] {
        const char* e = std::getenv("WAKFU_VFS_TRACE");
        return e != nullptr && e[0] != '\0' && e[0] != '0';
    }();
    static std::atomic<uint32_t> budget{600};
    if (!enabled || budget.load(std::memory_order_relaxed) == 0U) {
        return;
    }
    static std::mutex seen_mutex;
    static std::unordered_set<std::string> seen;
    {
        std::lock_guard<std::mutex> lock(seen_mutex);
        if (!seen.insert(name + (static_cast<int32_t>(status) < 0 ? "|F" : "|S")).second) {
            return;  // log each unique (path, outcome) once
        }
    }
    budget.fetch_sub(1, std::memory_order_relaxed);
    log::info("[VFS] %s %s '%s' -> 0x%08X", api, static_cast<int32_t>(status) < 0 ? "FAIL" : "ok", name.c_str(), status);
}

void hook_ObCreateSymbolicLink(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const std::string link = read_ansi_string(mem, ctx.r3.u32);
    const std::string target = read_ansi_string(mem, ctx.r4.u32);
    ctx.r3.u64 = vfs.add_symlink(link, target) ? kStatusSuccess : kStatusInvalidParameter;
}

void hook_ObDeleteSymbolicLink(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const std::string link = read_ansi_string(mem, ctx.r3.u32);
    ctx.r3.u64 = vfs.remove_symlink(link) ? kStatusSuccess : kStatusObjectNameNotFound;
}

// NtCreateFile(PHANDLE Handle=r3, ACCESS_MASK DesiredAccess=r4, POBJECT_ATTRIBUTES OA=r5,
//              PIO_STATUS_BLOCK IoStatus=r6, PLARGE_INTEGER AllocSize=r7, ULONG FileAttribs=r8,
//              ULONG ShareAccess=r9, ULONG CreateDisposition=r10, ULONG CreateOptions=stack[0x54])
void hook_NtCreateFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t handle_out_va = ctx.r3.u32;
    const uint32_t access = ctx.r4.u32;
    const uint32_t oa_va = ctx.r5.u32;
    const uint32_t io_status_va = ctx.r6.u32;
    const uint32_t disposition = ctx.r10.u32;
    const uint32_t create_options = mem.is_committed(ctx.r1.u32 + 0x54U, 4)
                                        ? mem.read_u32_be(ctx.r1.u32 + 0x54U)
                                        : 0U;

    if (handle_out_va == 0 || oa_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }

    uint32_t root_dir = 0;
    const std::string guest_name = read_object_attributes_name(mem, oa_va, &root_dir);
    uint32_t out_handle = 0;
    uint32_t io_info = 0;
    const uint32_t st = vfs.nt_open_or_create_file(
        &out_handle, access, guest_name, root_dir, disposition, create_options, &io_info);
    vfs_trace_open("NtCreateFile", guest_name, st);

    write_io_status(mem, io_status_va, st, io_info);
    if (static_cast<int32_t>(st) >= 0) {
        mem.write_u32_be(handle_out_va, out_handle);
    }
    ctx.r3.u64 = st;
}

// NtOpenFile(PHANDLE Handle=r3, ACCESS_MASK DesiredAccess=r4, POBJECT_ATTRIBUTES OA=r5,
//            PIO_STATUS_BLOCK IoStatus=r6, ULONG ShareAccess=r7, ULONG OpenOptions=r8)
void hook_NtOpenFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t handle_out_va = ctx.r3.u32;
    const uint32_t access = ctx.r4.u32;
    const uint32_t oa_va = ctx.r5.u32;
    const uint32_t io_status_va = ctx.r6.u32;
    const uint32_t open_options = ctx.r8.u32;

    if (handle_out_va == 0 || oa_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }

    uint32_t root_dir = 0;
    const std::string guest_name = read_object_attributes_name(mem, oa_va, &root_dir);
    uint32_t out_handle = 0;
    uint32_t io_info = 0;
    const uint32_t st = vfs.nt_open_or_create_file(
        &out_handle, access, guest_name, root_dir, kFileOpen, open_options, &io_info);
    vfs_trace_open("NtOpenFile", guest_name, st);

    write_io_status(mem, io_status_va, st, io_info);
    if (static_cast<int32_t>(st) >= 0) {
        mem.write_u32_be(handle_out_va, out_handle);
    }
    ctx.r3.u64 = st;
}

// NtReadFile(HANDLE h=r3, HANDLE Event=r4, APC=r5, ApcCtx=r6,
//            PIO_STATUS_BLOCK IoStatus=r7, PVOID Buf=r8, ULONG Len=r9, PLARGE_INTEGER Offset=r10)
void hook_NtReadFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t handle = ctx.r3.u32;
    const uint32_t event_h = ctx.r4.u32;
    const uint32_t io_status_va = ctx.r7.u32;
    const uint32_t buf_va = ctx.r8.u32;
    const uint32_t length = ctx.r9.u32;
    const uint32_t offset_ptr = ctx.r10.u32;

    int64_t offset_val = 0;
    int64_t* offset_p = nullptr;
    if (offset_ptr != 0 && mem.is_committed(offset_ptr, 8)) {
        offset_val = static_cast<int64_t>(mem.read_u64_be(offset_ptr));
        offset_p = &offset_val;
    }

    uint32_t read_bytes = 0;
    const int32_t st = vfs.nt_read_file(handle, event_h, buf_va, length, offset_p, &read_bytes);
    write_io_status(mem, io_status_va, static_cast<uint32_t>(st), read_bytes);
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

void hook_NtReadFileScatter(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t handle = ctx.r3.u32;
    const uint32_t event_h = ctx.r4.u32;
    const uint32_t io_status_va = ctx.r7.u32;
    const uint32_t seg_array_va = ctx.r8.u32;
    const uint32_t length = ctx.r9.u32;
    const uint32_t offset_ptr = ctx.r10.u32;

    int64_t offset_val = 0;
    int64_t* offset_p = nullptr;
    if (offset_ptr != 0 && mem.is_committed(offset_ptr, 8)) {
        offset_val = static_cast<int64_t>(mem.read_u64_be(offset_ptr));
        offset_p = &offset_val;
    }

    uint32_t total_read = 0;
    uint32_t remaining = length;
    int32_t final_st = static_cast<int32_t>(kStatusSuccess);
    for (uint32_t i = 0; remaining > 0; ++i) {
        const uint64_t seg = mem.read_u64_be(seg_array_va + i * 8U);
        const uint32_t seg_va = static_cast<uint32_t>(seg);
        if (seg_va == 0) {
            break;
        }
        const uint32_t chunk = std::min(remaining, 4096U);
        uint32_t got = 0;
        final_st = vfs.nt_read_file(handle, 0, seg_va, chunk, (i == 0) ? offset_p : nullptr, &got);
        total_read += got;
        remaining -= got;
        if (final_st < 0 || got < chunk) {
            break;
        }
    }
    if (event_h != 0) {
        if (auto evt = std::dynamic_pointer_cast<SyncObject>(vfs.threads().lookup_handle(event_h))) {
            evt->set_event();
        }
    }
    write_io_status(mem, io_status_va, static_cast<uint32_t>(final_st), total_read);
    ctx.r3.u64 = static_cast<uint32_t>(final_st);
}

void hook_NtWriteFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t handle = ctx.r3.u32;
    const uint32_t event_h = ctx.r4.u32;
    const uint32_t io_status_va = ctx.r7.u32;
    const uint32_t buf_va = ctx.r8.u32;
    const uint32_t length = ctx.r9.u32;
    const uint32_t offset_ptr = ctx.r10.u32;

    int64_t offset_val = 0;
    int64_t* offset_p = nullptr;
    if (offset_ptr != 0 && mem.is_committed(offset_ptr, 8)) {
        offset_val = static_cast<int64_t>(mem.read_u64_be(offset_ptr));
        offset_p = &offset_val;
    }

    uint32_t written = 0;
    const int32_t st = vfs.nt_write_file(handle, event_h, buf_va, length, offset_p, &written);
    write_io_status(mem, io_status_va, static_cast<uint32_t>(st), written);
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

void hook_NtFlushBuffersFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto file = std::dynamic_pointer_cast<FileObject>(vfs.threads().lookup_handle(ctx.r3.u32));
    if (!file) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(file->io_mutex);
        if (file->stream.is_open()) {
            file->stream.flush();
        }
    }
    write_io_status(vfs.memory(), ctx.r4.u32, kStatusSuccess, 0);
    ctx.r3.u64 = kStatusSuccess;
}

void hook_NtQueryInformationFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t handle = ctx.r3.u32;
    const uint32_t io_status_va = ctx.r4.u32;
    const uint32_t info_va = ctx.r5.u32;
    const uint32_t len = ctx.r6.u32;
    const uint32_t cls = ctx.r7.u32;

    auto file = std::dynamic_pointer_cast<FileObject>(vfs.threads().lookup_handle(handle));
    if (!file) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    std::lock_guard<std::mutex> lock(file->io_mutex);
    uint32_t written = 0;
    uint32_t st = kStatusSuccess;

    switch (cls) {
        case 4:  // FileBasicInformation (40 B)
            if (len < 40) {
                st = kStatusBufferTooSmall;
            } else {
                std::memset(mem.translate(info_va), 0, 40);
                const uint64_t ts = 130000000000000000ULL;
                mem.write_u64_be(info_va + 0x00, ts);
                mem.write_u64_be(info_va + 0x08, ts);
                mem.write_u64_be(info_va + 0x10, ts);
                mem.write_u64_be(info_va + 0x18, ts);
                mem.write_u32_be(info_va + 0x20, file->is_directory ? 0x10U : 0x80U);
                written = 40;
            }
            break;
        case 5:  // FileStandardInformation (24 B)
            if (len < 24) {
                st = kStatusBufferTooSmall;
            } else {
                const uint64_t alloc = (file->file_size + 4095ULL) & ~4095ULL;
                mem.write_u64_be(info_va + 0x00, alloc);
                mem.write_u64_be(info_va + 0x08, file->file_size);
                mem.write_u32_be(info_va + 0x10, 1U);
                mem.write_u8(info_va + 0x14, 0);
                mem.write_u8(info_va + 0x15, file->is_directory ? 1 : 0);
                mem.write_u16_be(info_va + 0x16, 0);
                written = 24;
            }
            break;
        case 14:  // FilePositionInformation (8 B)
            if (len < 8) {
                st = kStatusBufferTooSmall;
            } else {
                mem.write_u64_be(info_va, file->offset);
                written = 8;
            }
            break;
        case 34:  // FileNetworkOpenInformation (56 B)
            if (len < 56) {
                st = kStatusBufferTooSmall;
            } else {
                std::memset(mem.translate(info_va), 0, 56);
                const uint64_t ts = 130000000000000000ULL;
                const uint64_t alloc = (file->file_size + 4095ULL) & ~4095ULL;
                mem.write_u64_be(info_va + 0x00, ts);
                mem.write_u64_be(info_va + 0x08, ts);
                mem.write_u64_be(info_va + 0x10, ts);
                mem.write_u64_be(info_va + 0x18, ts);
                mem.write_u64_be(info_va + 0x20, alloc);
                mem.write_u64_be(info_va + 0x28, file->file_size);
                mem.write_u32_be(info_va + 0x30, file->is_directory ? 0x10U : 0x80U);
                written = 56;
            }
            break;
        default:
            if (len > 0 && info_va != 0) {
                std::memset(mem.translate(info_va), 0, len);
                written = len;
            }
            break;
    }

    write_io_status(mem, io_status_va, st, written);
    ctx.r3.u64 = st;
}

void hook_NtSetInformationFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t handle = ctx.r3.u32;
    const uint32_t io_status_va = ctx.r4.u32;
    const uint32_t info_va = ctx.r5.u32;
    const uint32_t len = ctx.r6.u32;
    const uint32_t cls = ctx.r7.u32;

    auto file = std::dynamic_pointer_cast<FileObject>(vfs.threads().lookup_handle(handle));
    if (!file) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    std::lock_guard<std::mutex> lock(file->io_mutex);
    uint32_t st = kStatusSuccess;
    if (cls == 14 && len >= 8) {  // FilePositionInformation
        file->offset = mem.read_u64_be(info_va);
    } else if (cls == 20 && len >= 8) {  // FileEndOfFileInformation
        const uint64_t new_size = mem.read_u64_be(info_va);
        file->file_size = new_size;
        if (!file->is_directory && std::filesystem::exists(file->host_path)) {
            std::error_code ec;
            file->stream.close();
            std::filesystem::resize_file(file->host_path, new_size, ec);
            file->stream.open(file->host_path,
                              std::ios::binary | std::ios::in |
                                  (file->writable ? std::ios::out : std::ios::openmode(0)));
        }
    }
    write_io_status(mem, io_status_va, st, 0);
    ctx.r3.u64 = st;
}

void hook_NtQueryFullAttributesFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t oa_va = ctx.r3.u32;
    const uint32_t info_va = ctx.r4.u32;
    if (oa_va == 0 || info_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const std::string guest_name = read_object_attributes_name(mem, oa_va, nullptr);
    std::filesystem::path host_path;
    if (!vfs.resolve_guest_path(guest_name, host_path, false)) {
        vfs_trace_open("NtQueryFullAttributesFile", guest_name, kStatusObjectNameNotFound);
        ctx.r3.u64 = kStatusObjectNameNotFound;
        return;
    }
    std::error_code ec;
    if (!std::filesystem::exists(host_path, ec)) {
        vfs_trace_open("NtQueryFullAttributesFile", guest_name, kStatusObjectNameNotFound);
        ctx.r3.u64 = kStatusObjectNameNotFound;
        return;
    }
    const bool is_dir = std::filesystem::is_directory(host_path, ec);
    const uint64_t fsize = is_dir ? 0ULL : std::filesystem::file_size(host_path, ec);
    const uint64_t alloc = (fsize + 4095ULL) & ~4095ULL;
    const uint64_t ts = fs_file_time_to_filetime(std::filesystem::last_write_time(host_path, ec));

    std::memset(mem.translate(info_va), 0, 56);
    mem.write_u64_be(info_va + 0x00, ts);
    mem.write_u64_be(info_va + 0x08, ts);
    mem.write_u64_be(info_va + 0x10, ts);
    mem.write_u64_be(info_va + 0x18, ts);
    mem.write_u64_be(info_va + 0x20, alloc);
    mem.write_u64_be(info_va + 0x28, fsize);
    mem.write_u32_be(info_va + 0x30, is_dir ? 0x10U : 0x80U);
    ctx.r3.u64 = kStatusSuccess;
}

void hook_NtQueryVolumeInformationFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t io_status_va = ctx.r4.u32;
    const uint32_t info_va = ctx.r5.u32;
    const uint32_t len = ctx.r6.u32;
    const uint32_t cls = ctx.r7.u32;

    if (info_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }

    uint32_t written = 0;
    if (cls == 3 && len >= 24) {  // FileFsSizeInformation
        // Verified against sub_823F4B70
        mem.write_u64_be(info_va + 0x00, 0x100000ULL);  // TotalAllocationUnits (~4GB)
        mem.write_u64_be(info_va + 0x08, 0x080000ULL);  // AvailableAllocationUnits (~2GB)
        mem.write_u32_be(info_va + 0x10, 8U);           // SectorsPerAllocationUnit
        mem.write_u32_be(info_va + 0x14, 512U);         // BytesPerSector
        written = 24;
    } else if (len > 0) {
        std::memset(mem.translate(info_va), 0, len);
        written = len;
    }
    write_io_status(mem, io_status_va, kStatusSuccess, written);
    ctx.r3.u64 = kStatusSuccess;
}

// NtQueryDirectoryFile(HANDLE h=r3, HANDLE Event=r4, APC=r5, ApcCtx=r6, PIO_STATUS_BLOCK=r7,
//                      PVOID FileInfo=r8, ULONG Length=r9, FILE_INFORMATION_CLASS=r10,
//                      PANSI_STRING FileName=[r1+0x54], BOOLEAN RestartScan=[r1+0x58])
void hook_NtQueryDirectoryFile(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& vfs = vfs_inst();
    auto& mem = vfs.memory();
    const uint32_t handle = ctx.r3.u32;
    const uint32_t io_status_va = ctx.r7.u32;
    const uint32_t info_va = ctx.r8.u32;
    const uint32_t len = ctx.r9.u32;
    const uint32_t cls = ctx.r10.u32;
    const uint32_t fn_str_va =
        mem.is_committed(ctx.r1.u32 + 0x54U, 4) ? mem.read_u32_be(ctx.r1.u32 + 0x54U) : 0U;
    const bool restart =
        mem.is_committed(ctx.r1.u32 + 0x5CU, 4) ? (mem.read_u32_be(ctx.r1.u32 + 0x5CU) != 0) : false;

    std::string pattern;
    const std::string* pattern_ptr = nullptr;
    if (fn_str_va != 0) {
        pattern = read_ansi_string(mem, fn_str_va);
        pattern_ptr = &pattern;
    }

    uint32_t written = 0;
    const int32_t st = vfs.nt_query_directory(
        handle, info_va, len, cls, pattern_ptr, restart, true, &written);
    write_io_status(mem, io_status_va, static_cast<uint32_t>(st), written);
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

}  // namespace

Vfs::Vfs(GuestMemory& mem, ThreadManager& threads) : mem_(mem), threads_(threads) {}

bool Vfs::initialize(const std::filesystem::path& game_root,
                     const std::filesystem::path& user_root,
                     const std::filesystem::path& saves_root) {
    game_root_ = std::filesystem::absolute(game_root);
    user_root_ = std::filesystem::absolute(user_root);
    const char* env_saves = std::getenv("WAKFU_SAVES_ROOT");
    saves_root_ = !saves_root.empty()
                      ? std::filesystem::absolute(saves_root)
                      : ((env_saves && env_saves[0] != '\0')
                             ? std::filesystem::absolute(env_saves)
                             : std::filesystem::absolute("saves"));

    std::error_code ec;
    std::filesystem::create_directories(user_root_, ec);
    std::filesystem::create_directories(saves_root_, ec);

    add_symlink("\\??\\game:", "game_root");
    add_symlink("\\??\\d:", "game_root");
    add_symlink("game:", "game_root");
    add_symlink("d:", "game_root");
    add_symlink("\\Device\\Cdrom0", "game_root");
    add_symlink("\\Device\\Harddisk0\\Partition1", "game_root");

    add_symlink("\\??\\cache:", "user_root");
    add_symlink("cache:", "user_root");
    add_symlink("\\??\\hdd:", "user_root");
    add_symlink("hdd:", "user_root");

    return true;
}

void Vfs::set_saves_root(const std::filesystem::path& saves_root) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    saves_root_ = std::filesystem::absolute(saves_root);
    std::error_code ec;
    std::filesystem::create_directories(saves_root_, ec);
}

bool Vfs::mount_content_root(const std::string& root_name, const std::filesystem::path& host_dir) {
    std::string key = normalize_key(root_name);
    while (!key.empty() && (key.back() == ':' || key.back() == '\\')) {
        key.pop_back();
    }
    if (key.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(map_mutex_);
    content_mounts_[key] = std::filesystem::absolute(host_dir);
    return true;
}

bool Vfs::unmount_content_root(const std::string& root_name) {
    std::string key = normalize_key(root_name);
    while (!key.empty() && (key.back() == ':' || key.back() == '\\')) {
        key.pop_back();
    }
    if (key.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(map_mutex_);
    return content_mounts_.erase(key) > 0;
}

bool Vfs::is_content_root_mounted(const std::string& root_name) const {
    std::string key = normalize_key(root_name);
    while (!key.empty() && (key.back() == ':' || key.back() == '\\')) {
        key.pop_back();
    }
    if (key.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(map_mutex_);
    return content_mounts_.find(key) != content_mounts_.end();
}

void Vfs::register_hooks() {
    ImportHooks::register_xboxkrnl(210, &hook_NtCreateFile);
    ImportHooks::register_xboxkrnl(219, &hook_NtFlushBuffersFile);
    ImportHooks::register_xboxkrnl(223, &hook_NtOpenFile);
    ImportHooks::register_xboxkrnl(228, &hook_NtQueryDirectoryFile);
    ImportHooks::register_xboxkrnl(231, &hook_NtQueryFullAttributesFile);
    ImportHooks::register_xboxkrnl(232, &hook_NtQueryInformationFile);
    ImportHooks::register_xboxkrnl(239, &hook_NtQueryVolumeInformationFile);
    ImportHooks::register_xboxkrnl(240, &hook_NtReadFile);
    ImportHooks::register_xboxkrnl(241, &hook_NtReadFileScatter);
    ImportHooks::register_xboxkrnl(247, &hook_NtSetInformationFile);
    ImportHooks::register_xboxkrnl(255, &hook_NtWriteFile);
    ImportHooks::register_xboxkrnl(259, &hook_ObCreateSymbolicLink);
    ImportHooks::register_xboxkrnl(260, &hook_ObDeleteSymbolicLink);
}

std::string Vfs::normalize_key(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c == '/' ? '\\' : c))));
    }
    while (out.size() > 1 && out.back() == '\\') {
        out.pop_back();
    }
    return out;
}

bool Vfs::add_symlink(const std::string& link_name, const std::string& target) {
    if (link_name.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(map_mutex_);
    symlinks_[normalize_key(link_name)] = normalize_key(target);
    return true;
}

bool Vfs::remove_symlink(const std::string& link_name) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return symlinks_.erase(normalize_key(link_name)) > 0;
}

std::string Vfs::expand_symlinks(const std::string& raw) const {
    std::string cur = raw;
    for (char& c : cur) {
        if (c == '/') {
            c = '\\';
        }
    }
    // Strip trailing backslashes except root
    for (int iter = 0; iter < 4; ++iter) {
        std::string low = cur;
        std::transform(low.begin(), low.end(), low.begin(), ::tolower);

        std::lock_guard<std::mutex> lock(map_mutex_);
        std::string best_prefix;
        std::string best_target;
        for (const auto& [k, v] : symlinks_) {
            if (low.size() >= k.size() &&
                low.compare(0, k.size(), k) == 0 &&
                (low.size() == k.size() || low[k.size()] == '\\')) {
                if (k.size() > best_prefix.size()) {
                    best_prefix = k;
                    best_target = v;
                }
            }
        }
        if (best_prefix.empty() && !low.empty() && low[0] != '\\') {
            const std::string dos_low = "\\??\\" + low;
            for (const auto& [k, v] : symlinks_) {
                if (dos_low.size() >= k.size() &&
                    dos_low.compare(0, k.size(), k) == 0 &&
                    (dos_low.size() == k.size() || dos_low[k.size()] == '\\')) {
                    if (k.size() > best_prefix.size()) {
                        best_prefix = k.substr(4);
                        best_target = v;
                    }
                }
            }
        }
        if (best_prefix.empty()) {
            break;
        }
        if (best_target == "game_root" || best_target == "user_root") {
            cur = best_target + cur.substr(best_prefix.size());
            break;
        }
        cur = best_target + cur.substr(best_prefix.size());
    }
    return cur;
}

std::filesystem::path Vfs::match_case_insensitive(const std::filesystem::path& root,
                                                  const std::vector<std::string>& components,
                                                  bool resolve_last_component) {
    std::filesystem::path cur = root;
    std::error_code ec;
    for (size_t i = 0; i < components.size(); ++i) {
        const std::string& comp = components[i];
        const bool is_last = (i + 1 == components.size());
        std::filesystem::path exact = cur / comp;
        if (std::filesystem::exists(exact, ec)) {
            cur = exact;
            continue;
        }
        bool found = false;
        if (std::filesystem::is_directory(cur, ec)) {
            std::string comp_low = comp;
            std::transform(comp_low.begin(), comp_low.end(), comp_low.begin(), ::tolower);
            for (const auto& entry : std::filesystem::directory_iterator(cur, ec)) {
                std::string ename = entry.path().filename().string();
                std::transform(ename.begin(), ename.end(), ename.begin(), ::tolower);
                if (ename == comp_low) {
                    cur = entry.path();
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            if (is_last && !resolve_last_component) {
                cur /= comp;
            } else {
                cur /= comp;
            }
        }
    }
    return cur;
}

bool Vfs::resolve_guest_path(const std::string& guest_path,
                             std::filesystem::path& out_host_path,
                             bool create_missing_parents) const {
    if (guest_path.empty()) {
        return false;
    }

    const std::string expanded = expand_symlinks(guest_path);
    std::filesystem::path root = game_root_;
    std::string rel = expanded;

    auto starts_ci = [](const std::string& s, const char* prefix) {
        const size_t n = std::strlen(prefix);
        if (s.size() < n) return false;
        for (size_t i = 0; i < n; ++i) {
            if (std::tolower(static_cast<unsigned char>(s[i])) !=
                std::tolower(static_cast<unsigned char>(prefix[i]))) {
                return false;
            }
        }
        return s.size() == n || s[n] == '\\' || s[n] == '/';
    };

    if (starts_ci(rel, "game_root")) {
        root = game_root_;
        rel = rel.substr(9);
    } else if (starts_ci(rel, "user_root")) {
        root = user_root_;
        rel = rel.substr(9);
    } else {
        // Fallback: strip leading \??\ or drive prefix if unmapped
        std::string low = rel;
        std::transform(low.begin(), low.end(), low.begin(), ::tolower);
        if (low.rfind("\\??\\", 0) == 0) {
            rel = rel.substr(4);
        }
        const size_t colon = rel.find(':');
        if (colon != std::string::npos && colon < 16) {
            const std::string drive = rel.substr(0, colon);
            std::string dlow = drive;
            std::transform(dlow.begin(), dlow.end(), dlow.begin(), ::tolower);

            bool matched_mount = false;
            {
                std::lock_guard<std::mutex> lock(map_mutex_);
                auto it = content_mounts_.find(dlow);
                if (it != content_mounts_.end()) {
                    root = it->second;
                    matched_mount = true;
                }
            }
            if (!matched_mount) {
                if (dlow == "save") {
                    root = saves_root_;
                } else if (dlow == "cache" || dlow == "hdd") {
                    root = user_root_;
                } else {
                    root = game_root_;
                }
            }
            rel = rel.substr(colon + 1);
        }
    }

    std::vector<std::string> comps;
    std::stringstream ss(rel);
    std::string part;
    while (std::getline(ss, part, '\\')) {
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            if (!comps.empty()) {
                comps.pop_back();
            }
            continue;
        }
        comps.push_back(part);
    }

    if (comps.empty()) {
        out_host_path = root;
        return true;
    }

    out_host_path = match_case_insensitive(root, comps, !create_missing_parents);
    if (create_missing_parents && !out_host_path.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(out_host_path.parent_path(), ec);
    }
    return true;
}

uint32_t Vfs::nt_open_or_create_file(uint32_t* out_handle,
                                     uint32_t desired_access,
                                     const std::string& guest_name,
                                     uint32_t root_dir_handle,
                                     uint32_t create_disposition,
                                     uint32_t create_options,
                                     uint32_t* out_io_info) {
    if (!out_handle) {
        return kStatusInvalidParameter;
    }

    std::filesystem::path host_path;
    const bool want_write =
        (desired_access & 0x40000002U) != 0 ||  // GENERIC_WRITE / FILE_WRITE_DATA
        create_disposition == kFileCreate ||
        create_disposition == kFileOverwrite ||
        create_disposition == kFileOverwriteIf ||
        create_disposition == kFileSupersede;

    // Xbox 360 kernel pseudo-handles: -3 (0xFFFFFFFD = ObDosDevicesDirectory '\??\'),
    // -2 (0xFFFFFFFE), -1 (0xFFFFFFFF) resolve from DOS devices / global namespace root.
    if (root_dir_handle != 0 && root_dir_handle < 0xFFFFFFF0U) {
        auto root_file = std::dynamic_pointer_cast<FileObject>(threads_.lookup_handle(root_dir_handle));
        if (!root_file) {
            return kStatusInvalidHandle;
        }
        std::string norm_rel = guest_name;
        for (char& c : norm_rel) {
            if (c == '/') {
                c = '\\';
            }
        }
        std::vector<std::string> comps;
        std::stringstream ss(norm_rel);
        std::string part;
        while (std::getline(ss, part, '\\')) {
            if (part.empty() || part == ".") {
                continue;
            }
            if (part == "..") {
                if (!comps.empty()) {
                    comps.pop_back();
                }
                continue;
            }
            comps.push_back(part);
        }
        host_path = match_case_insensitive(root_file->host_path, comps, !want_write);
    } else {
        if (!resolve_guest_path(guest_name, host_path, want_write)) {
            return kStatusObjectNameNotFound;
        }
    }

    std::error_code ec;
    const bool exists = std::filesystem::exists(host_path, ec);
    const bool is_dir = exists && std::filesystem::is_directory(host_path, ec);
    const bool want_dir = (create_options & kFileDirectoryFile) != 0;

    if (want_dir) {
        if (!exists && (create_disposition == kFileCreate || create_disposition == kFileOpenIf)) {
            std::filesystem::create_directories(host_path, ec);
        }
        if (!std::filesystem::exists(host_path, ec)) {
            return kStatusObjectNameNotFound;
        }
        if (!std::filesystem::is_directory(host_path, ec)) {
            return kStatusNotADirectory;
        }
        auto fobj = std::make_shared<FileObject>();
        fobj->host_path = host_path;
        fobj->is_directory = true;
        *out_handle = threads_.allocate_handle(std::move(fobj));
        if (out_io_info) *out_io_info = 1;  // FILE_OPENED
        files_opened_.fetch_add(1, std::memory_order_relaxed);
        return kStatusSuccess;
    }

    if (is_dir) {
        auto fobj = std::make_shared<FileObject>();
        fobj->host_path = host_path;
        fobj->is_directory = true;
        *out_handle = threads_.allocate_handle(std::move(fobj));
        if (out_io_info) *out_io_info = 1;
        files_opened_.fetch_add(1, std::memory_order_relaxed);
        return kStatusSuccess;
    }

    if (create_disposition == kFileOpen || create_disposition == kFileOverwrite) {
        if (!exists) {
            return kStatusObjectNameNotFound;
        }
    } else if (create_disposition == kFileCreate) {
        if (exists) {
            return kStatusObjectNameCollision;
        }
    }

    auto fobj = std::make_shared<FileObject>();
    fobj->host_path = host_path;
    fobj->is_directory = false;
    fobj->writable = want_write;

    std::ios::openmode mode = std::ios::binary | std::ios::in;
    if (want_write) {
        mode |= std::ios::out;
        if (!exists || create_disposition == kFileOverwrite ||
            create_disposition == kFileOverwriteIf || create_disposition == kFileSupersede) {
            mode |= std::ios::trunc;
        }
    }

    fobj->stream.open(host_path, mode);
    if (!fobj->stream.is_open() && want_write) {
        // File might not exist yet when opened with in|out
        fobj->stream.open(host_path, std::ios::binary | std::ios::out | std::ios::trunc);
        fobj->stream.close();
        fobj->stream.open(host_path, std::ios::binary | std::ios::in | std::ios::out);
    }
    if (!fobj->stream.is_open()) {
        return kStatusNoSuchFile;
    }

    fobj->stream.seekg(0, std::ios::end);
    fobj->file_size = static_cast<uint64_t>(fobj->stream.tellg());
    fobj->stream.seekg(0, std::ios::beg);
    fobj->offset = 0;

    *out_handle = threads_.allocate_handle(std::move(fobj));
    if (out_io_info) {
        *out_io_info = exists ? 1U : 2U;  // FILE_OPENED / FILE_CREATED
    }
    files_opened_.fetch_add(1, std::memory_order_relaxed);
    return kStatusSuccess;
}

int32_t Vfs::nt_read_file(uint32_t handle,
                          uint32_t event_handle,
                          uint32_t buffer_va,
                          uint32_t length,
                          int64_t* byte_offset,
                          uint32_t* out_bytes_read) {
    if (out_bytes_read) *out_bytes_read = 0;
    auto file = std::dynamic_pointer_cast<FileObject>(threads_.lookup_handle(handle));
    if (!file) {
        return static_cast<int32_t>(kStatusInvalidHandle);
    }
    if (file->is_directory) {
        return static_cast<int32_t>(kStatusFileIsADirectory);
    }
    if (length == 0) {
        if (event_handle != 0) {
            if (auto evt = std::dynamic_pointer_cast<SyncObject>(threads_.lookup_handle(event_handle))) {
                evt->set_event();
            }
        }
        return static_cast<int32_t>(kStatusSuccess);
    }

    std::lock_guard<std::mutex> lock(file->io_mutex);
    if (byte_offset != nullptr && *byte_offset >= 0) {
        file->offset = static_cast<uint64_t>(*byte_offset);
    }
    if (file->offset >= file->file_size) {
        return static_cast<int32_t>(kStatusEndOfFile);
    }

    const uint64_t avail = file->file_size - file->offset;
    const uint32_t to_read = static_cast<uint32_t>(std::min<uint64_t>(length, avail));
    if (!mem_.is_committed(buffer_va, to_read)) {
        return static_cast<int32_t>(kStatusInvalidParameter);
    }

    file->stream.clear();
    file->stream.seekg(static_cast<std::streamoff>(file->offset), std::ios::beg);
    file->stream.read(reinterpret_cast<char*>(mem_.translate(buffer_va)), to_read);
    const uint32_t got = static_cast<uint32_t>(file->stream.gcount());
    file->offset += got;
    bytes_read_.fetch_add(got, std::memory_order_relaxed);
    if (out_bytes_read) {
        *out_bytes_read = got;
    }

    if (event_handle != 0) {
        if (auto evt = std::dynamic_pointer_cast<SyncObject>(threads_.lookup_handle(event_handle))) {
            evt->set_event();
        }
    }
    return static_cast<int32_t>(kStatusSuccess);
}

int32_t Vfs::nt_write_file(uint32_t handle,
                           uint32_t event_handle,
                           uint32_t buffer_va,
                           uint32_t length,
                           int64_t* byte_offset,
                           uint32_t* out_bytes_written) {
    if (out_bytes_written) *out_bytes_written = 0;
    auto file = std::dynamic_pointer_cast<FileObject>(threads_.lookup_handle(handle));
    if (!file) {
        return static_cast<int32_t>(kStatusInvalidHandle);
    }
    if (file->is_directory) {
        return static_cast<int32_t>(kStatusFileIsADirectory);
    }
    if (length == 0) {
        return static_cast<int32_t>(kStatusSuccess);
    }
    std::lock_guard<std::mutex> lock(file->io_mutex);
    if (!file->writable || !mem_.is_committed(buffer_va, length)) {
        return static_cast<int32_t>(kStatusInvalidParameter);
    }
    if (byte_offset != nullptr) {
        if (*byte_offset == -1) {
            file->offset = file->file_size;
        } else if (*byte_offset >= 0) {
            file->offset = static_cast<uint64_t>(*byte_offset);
        }
    }
    file->stream.clear();
    file->stream.seekp(static_cast<std::streamoff>(file->offset), std::ios::beg);
    file->stream.write(reinterpret_cast<const char*>(mem_.translate(buffer_va)), length);
    file->stream.flush();
    file->offset += length;
    if (file->offset > file->file_size) {
        file->file_size = file->offset;
    }
    if (out_bytes_written) *out_bytes_written = length;
    if (event_handle != 0) {
        if (auto evt = std::dynamic_pointer_cast<SyncObject>(threads_.lookup_handle(event_handle))) {
            evt->set_event();
        }
    }
    return static_cast<int32_t>(kStatusSuccess);
}

int32_t Vfs::nt_query_directory(uint32_t handle,
                                uint32_t buffer_va,
                                uint32_t length,
                                uint32_t /*info_class*/,
                                const std::string* file_name,
                                bool restart_scan,
                                bool /*return_single*/,
                                uint32_t* out_bytes_written) {
    if (out_bytes_written) *out_bytes_written = 0;
    auto dir = std::dynamic_pointer_cast<FileObject>(threads_.lookup_handle(handle));
    if (!dir) {
        return static_cast<int32_t>(kStatusInvalidHandle);
    }
    if (!dir->is_directory) {
        return static_cast<int32_t>(kStatusNotADirectory);
    }

    std::lock_guard<std::mutex> lock(dir->io_mutex);
    if (restart_scan || !dir->dir_enumerated) {
        dir->dir_entries.clear();
        dir->dir_index = 0;
        dir->dir_pattern = (file_name && !file_name->empty()) ? *file_name : "*";
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dir->host_path, ec)) {
            const std::string fname = entry.path().filename().string();
            if (wildcard_match(dir->dir_pattern.c_str(), fname.c_str())) {
                dir->dir_entries.push_back(entry);
            }
        }
        std::sort(dir->dir_entries.begin(), dir->dir_entries.end(),
                  [](const auto& a, const auto& b) {
                      return a.path().filename().string() < b.path().filename().string();
                  });
        dir->dir_enumerated = true;
    }

    if (dir->dir_index >= dir->dir_entries.size()) {
        return static_cast<int32_t>(kStatusNoMoreFiles);
    }

    const auto& entry = dir->dir_entries[dir->dir_index++];
    const std::string fname = entry.path().filename().string();
    const uint32_t header_sz = 64;
    const uint32_t name_bytes = static_cast<uint32_t>(fname.size());
    const uint32_t needed = header_sz + name_bytes;
    if (length < needed) {
        return static_cast<int32_t>(kStatusBufferTooSmall);
    }

    std::error_code ec;
    const bool is_sub = entry.is_directory(ec);
    const uint64_t fsize = is_sub ? 0ULL : entry.file_size(ec);
    const uint64_t alloc = (fsize + 4095ULL) & ~4095ULL;
    const uint64_t ts = fs_file_time_to_filetime(entry.last_write_time(ec));

    std::memset(mem_.translate(buffer_va), 0, needed);
    mem_.write_u32_be(buffer_va + 0x00, 0U);            // NextEntryOffset
    mem_.write_u32_be(buffer_va + 0x04, 0U);            // FileIndex
    mem_.write_u64_be(buffer_va + 0x08, ts);            // CreationTime
    mem_.write_u64_be(buffer_va + 0x10, ts);            // LastAccessTime
    mem_.write_u64_be(buffer_va + 0x18, ts);            // LastWriteTime
    mem_.write_u64_be(buffer_va + 0x20, ts);            // ChangeTime
    mem_.write_u64_be(buffer_va + 0x28, fsize);         // EndOfFile
    mem_.write_u64_be(buffer_va + 0x30, alloc);         // AllocationSize
    mem_.write_u32_be(buffer_va + 0x38, is_sub ? 0x10U : 0x80U);
    mem_.write_u32_be(buffer_va + 0x3C, name_bytes);    // FileNameLength
    mem_.write_bytes(buffer_va + 0x40, fname.data(), name_bytes);

    if (out_bytes_written) *out_bytes_written = needed;
    return static_cast<int32_t>(kStatusSuccess);
}

}  // namespace wakfu
