#pragma once

#include <cstdint>

namespace wakfu {

class GuestMemory;
struct LoadedModuleInfo;

class KernelGlobals {
public:
    static constexpr uint32_t kKernelGlobalsBase = 0x8E000000U;
    static constexpr uint32_t kKernelGlobalsSize = 0x00010000U;  // 64 KB

    // Guest addresses of the 12 xboxkrnl.exe kVariable objects
    static constexpr uint32_t kAddrExThreadObjectType = 0x8E000100U;     // ord 27
    static constexpr uint32_t kAddrKeDebugMonitorData = 0x8E000120U;     // ord 89
    static constexpr uint32_t kAddrKeTimeStampBundle = 0x8E000140U;      // ord 173
    static constexpr uint32_t kAddrXboxHardwareInfo = 0x8E000160U;       // ord 342
    static constexpr uint32_t kAddrXboxKrnlVersion = 0x8E000180U;        // ord 344
    static constexpr uint32_t kAddrXexExecutableModuleHandle = 0x8E0001A0U; // ord 403
    static constexpr uint32_t kAddrExLoadedCommandLine = 0x8E000200U;    // ord 430
    static constexpr uint32_t kAddrVdGlobalDevice = 0x8E000300U;         // ord 446
    static constexpr uint32_t kAddrVdGlobalXamDevice = 0x8E000304U;      // ord 447
    static constexpr uint32_t kAddrVdGpuClockInMHz = 0x8E000308U;        // ord 448
    static constexpr uint32_t kAddrVdHSIOCalibrationLock = 0x8E000320U;  // ord 449
    static constexpr uint32_t kAddrKeCertMonitorData = 0x8E000340U;      // ord 614

    // Backing structures
    static constexpr uint32_t kAddrLdrDataTableEntry = 0x8E000400U;
    static constexpr uint32_t kAddrXexHeaderCopy = 0x8E001000U;

    // IAT slot virtual addresses in .rdata (verified in docs/XEX_ANALYSIS.md)
    static constexpr uint32_t kIatExThreadObjectType = 0x820005A0U;
    static constexpr uint32_t kIatKeDebugMonitorData = 0x82000590U;
    static constexpr uint32_t kIatKeTimeStampBundle = 0x82000658U;
    static constexpr uint32_t kIatXboxHardwareInfo = 0x8200056CU;
    static constexpr uint32_t kIatXboxKrnlVersion = 0x820006B8U;
    static constexpr uint32_t kIatXexExecutableModuleHandle = 0x82000584U;
    static constexpr uint32_t kIatExLoadedCommandLine = 0x8200058CU;
    static constexpr uint32_t kIatVdGlobalDevice = 0x82000564U;
    static constexpr uint32_t kIatVdGlobalXamDevice = 0x82000560U;
    static constexpr uint32_t kIatVdGpuClockInMHz = 0x82000508U;
    static constexpr uint32_t kIatVdHSIOCalibrationLock = 0x820004F4U;
    static constexpr uint32_t kIatKeCertMonitorData = 0x82000548U;

    static bool initialize(GuestMemory& mem, const LoadedModuleInfo& mod);
    static void update_timestamp_bundle(GuestMemory& mem);
};

}  // namespace wakfu
