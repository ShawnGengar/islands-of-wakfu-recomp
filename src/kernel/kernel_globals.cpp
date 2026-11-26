#include "kernel/kernel_globals.h"

#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace wakfu {

namespace {

struct KernelVarBinding {
    const char* name;
    uint32_t ordinal;
    uint32_t iat_va;
    uint32_t guest_addr;
};

constexpr KernelVarBinding kBindings[] = {
    {"ExThreadObjectType", 27, KernelGlobals::kIatExThreadObjectType, KernelGlobals::kAddrExThreadObjectType},
    {"KeDebugMonitorData", 89, KernelGlobals::kIatKeDebugMonitorData, KernelGlobals::kAddrKeDebugMonitorData},
    {"KeTimeStampBundle", 173, KernelGlobals::kIatKeTimeStampBundle, KernelGlobals::kAddrKeTimeStampBundle},
    {"XboxHardwareInfo", 342, KernelGlobals::kIatXboxHardwareInfo, KernelGlobals::kAddrXboxHardwareInfo},
    {"XboxKrnlVersion", 344, KernelGlobals::kIatXboxKrnlVersion, KernelGlobals::kAddrXboxKrnlVersion},
    {"XexExecutableModuleHandle", 403, KernelGlobals::kIatXexExecutableModuleHandle, KernelGlobals::kAddrXexExecutableModuleHandle},
    {"ExLoadedCommandLine", 430, KernelGlobals::kIatExLoadedCommandLine, KernelGlobals::kAddrExLoadedCommandLine},
    {"VdGlobalDevice", 446, KernelGlobals::kIatVdGlobalDevice, KernelGlobals::kAddrVdGlobalDevice},
    {"VdGlobalXamDevice", 447, KernelGlobals::kIatVdGlobalXamDevice, KernelGlobals::kAddrVdGlobalXamDevice},
    {"VdGpuClockInMHz", 448, KernelGlobals::kIatVdGpuClockInMHz, KernelGlobals::kAddrVdGpuClockInMHz},
    {"VdHSIOCalibrationLock", 449, KernelGlobals::kIatVdHSIOCalibrationLock, KernelGlobals::kAddrVdHSIOCalibrationLock},
    {"KeCertMonitorData", 614, KernelGlobals::kIatKeCertMonitorData, KernelGlobals::kAddrKeCertMonitorData},
};

const auto g_boot_steady = std::chrono::steady_clock::now();

}  // namespace

bool KernelGlobals::initialize(GuestMemory& mem, const LoadedModuleInfo& mod) {
    if (!mem.commit(kKernelGlobalsBase, kKernelGlobalsSize, PAGE_READWRITE)) {
        return false;
    }
    std::memset(mem.translate(kKernelGlobalsBase), 0, kKernelGlobalsSize);

    // 1. ExThreadObjectType (ord 27): XE_OBJECT_TYPE (16 B) with PoolTag 'Thrd'
    mem.write_u32_be(kAddrExThreadObjectType + 0x00, 0x54687264U);

    // 2. KeDebugMonitorData (ord 89): NULL
    mem.write_u32_be(kAddrKeDebugMonitorData, 0U);

    // 3. KeTimeStampBundle (ord 173): initialized below
    update_timestamp_bundle(mem);

    // 4. XboxHardwareInfo (ord 342): flags=0x20 (HDD present), 6 CPU threads
    mem.write_u32_be(kAddrXboxHardwareInfo + 0x00, 0x00000020U);
    mem.write_u8(kAddrXboxHardwareInfo + 0x04, 6);

    // 5. XboxKrnlVersion (ord 344): 2.0.20353.64
    mem.write_u16_be(kAddrXboxKrnlVersion + 0x00, 2);
    mem.write_u16_be(kAddrXboxKrnlVersion + 0x02, 0);
    mem.write_u16_be(kAddrXboxKrnlVersion + 0x04, 20353);
    mem.write_u16_be(kAddrXboxKrnlVersion + 0x06, 64);

    // 6. XexExecutableModuleHandle (ord 403) -> XE_LDR_DATA_TABLE_ENTRY
    mem.write_u32_be(kAddrXexExecutableModuleHandle, kAddrLdrDataTableEntry);
    mem.write_u32_be(kAddrLdrDataTableEntry + 0x30, mod.image_base);
    mem.write_u32_be(kAddrLdrDataTableEntry + 0x38, mod.entry_point);
    mem.write_u32_be(kAddrLdrDataTableEntry + 0x40, mod.image_size);
    if (!mod.raw_xex_header.empty()) {
        const size_t max_hdr = kKernelGlobalsBase + kKernelGlobalsSize - kAddrXexHeaderCopy;
        const size_t copy_len = std::min(mod.raw_xex_header.size(), max_hdr);
        mem.write_bytes(kAddrXexHeaderCopy, mod.raw_xex_header.data(), copy_len);
        mem.write_u32_be(kAddrLdrDataTableEntry + 0x58, kAddrXexHeaderCopy);
    }

    // 7. ExLoadedCommandLine (ord 430): inline char[256]
    constexpr char kCmdLine[] = "default.xex";
    mem.write_bytes(kAddrExLoadedCommandLine, kCmdLine, sizeof(kCmdLine));

    // 8-10. VdGlobalDevice, VdGlobalXamDevice, VdGpuClockInMHz
    mem.write_u32_be(kAddrVdGlobalDevice, 0U);
    mem.write_u32_be(kAddrVdGlobalXamDevice, 0U);
    mem.write_u32_be(kAddrVdGpuClockInMHz, 500U);

    // 11. VdHSIOCalibrationLock (ord 449): RTL_CRITICAL_SECTION (28 B, LockCount = -1)
    mem.write_u32_be(kAddrVdHSIOCalibrationLock + 0x04, 0xFFFFFFFFU);
    mem.write_u32_be(kAddrVdHSIOCalibrationLock + 0x08, 0U);
    mem.write_u32_be(kAddrVdHSIOCalibrationLock + 0x0C, 0U);

    // 12. KeCertMonitorData (ord 614): NULL
    mem.write_u32_be(kAddrKeCertMonitorData, 0U);

    // Patch the 12 IAT slots in .rdata after verifying original XEX import descriptors
    for (const auto& b : kBindings) {
        const uint32_t expected_desc = 0x00010000U | b.ordinal;
        const uint32_t actual = mem.read_u32_be(b.iat_va);
        if (actual != expected_desc) {
            log::error("IAT mismatch for %s (ord %u) at 0x%08X: expected 0x%08X got 0x%08X",
                       b.name, b.ordinal, b.iat_va, expected_desc, actual);
            return false;
        }
        mem.write_u32_be(b.iat_va, b.guest_addr);
    }

    return true;
}

void KernelGlobals::update_timestamp_bundle(GuestMemory& mem) {
    const auto now_steady = std::chrono::steady_clock::now();
    const auto elapsed_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now_steady - g_boot_steady).count();
    const uint64_t interrupt_100ns = 10000000ULL + static_cast<uint64_t>(elapsed_ns / 100);
    const uint32_t tick_ms = 1000U + static_cast<uint32_t>(elapsed_ns / 1000000LL);

    const auto now_sys = std::chrono::system_clock::now();
    const auto unix_100ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now_sys.time_since_epoch()).count() / 100;
    constexpr uint64_t kWinFileTimeEpochOffset100ns = 116444736000000000ULL;
    const uint64_t system_time = kWinFileTimeEpochOffset100ns + static_cast<uint64_t>(unix_100ns);

    mem.write_u64_be(kAddrKeTimeStampBundle + 0x00, interrupt_100ns);
    mem.write_u64_be(kAddrKeTimeStampBundle + 0x08, system_time);
    mem.write_u32_be(kAddrKeTimeStampBundle + 0x10, tick_ms);
    mem.write_u32_be(kAddrKeTimeStampBundle + 0x14, 0U);
}

}  // namespace wakfu
