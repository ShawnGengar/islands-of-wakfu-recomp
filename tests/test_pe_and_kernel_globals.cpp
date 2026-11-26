#include "kernel/kernel_globals.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#define WAKFU_CHECK(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__,    \
                         #cond);                                              \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

int main() {
    wakfu::GuestMemory mem;
    WAKFU_CHECK(mem.initialize());

    wakfu::LoadedModuleInfo mod;
    WAKFU_CHECK(wakfu::PeLoader::load(mem, "extracted/default.pe", "extracted/default.xex", mod));

    // Verify module metadata & Entry Point
    WAKFU_CHECK(mod.image_base == 0x82000000U);
    WAKFU_CHECK(mod.image_size == 0x006C0000U);
    WAKFU_CHECK(mod.entry_point == 0x821A1090U);
    WAKFU_CHECK(mod.title_id == 0x584109AAU);
    WAKFU_CHECK(mod.default_stack_size == 0x00040000U);

    // Verify first 4 PPC big-endian instructions at 0x821A1090
    WAKFU_CHECK(mem.read_u32_be(0x821A1090U) == 0x7D8802A6U);
    WAKFU_CHECK(mem.read_u32_be(0x821A1094U) == 0x48235F45U);
    WAKFU_CHECK(mem.read_u32_be(0x821A1098U) == 0x3BE1FE10U);
    WAKFU_CHECK(mem.read_u32_be(0x821A109CU) == 0x9421FE10U);

    // Verify PE sections and .pdata functions
    WAKFU_CHECK(mod.sections.size() == 8);
    const auto* rdata = mod.find_section(".rdata");
    const auto* pdata = mod.find_section(".pdata");
    const auto* text = mod.find_section(".text");
    const auto* data = mod.find_section(".data");
    const auto* xbmovie = mod.find_section(".XBMOVIE");
    WAKFU_CHECK(rdata && rdata->va == 0x82000400U && rdata->virtual_size == 0x0DE15CU && !rdata->replaced_by_xdbf);
    WAKFU_CHECK(pdata && pdata->va == 0x820DE600U && pdata->virtual_size == 0x015F48U);
    WAKFU_CHECK(text && text->va == 0x82100000U && text->virtual_size == 0x5258FCU);
    WAKFU_CHECK(data && data->va == 0x82630000U && data->virtual_size == 0x05B7FCU);
    WAKFU_CHECK(xbmovie && xbmovie->va == 0x8268B800U && xbmovie->virtual_size == 0x00000CU);

    WAKFU_CHECK(mod.pdata.size() == 11241);
    for (const auto& fn : mod.pdata) {
        WAKFU_CHECK(fn.begin_va >= text->va && fn.begin_va < text->va + text->virtual_size);
    }

    // Verify XDBF 584109AA mapped at 0x82690000
    WAKFU_CHECK(mod.xdbf.valid);
    WAKFU_CHECK(mod.xdbf.va == 0x82690000U);
    WAKFU_CHECK(mod.xdbf.size == 187645U);
    WAKFU_CHECK(mem.read_u32_be(0x82690000U) == 0x58444246U);  // 'XDBF'

    // Verify IAT counts before patching
    WAKFU_CHECK(mod.xam_import_count() == 43);
    WAKFU_CHECK(mod.xboxkrnl_import_count() == 148);
    WAKFU_CHECK(mod.iat_slots.size() == 191);

    // Initialize the 12 kernel globals and verify every one through its patched IAT slot
    WAKFU_CHECK(wakfu::KernelGlobals::initialize(mem, mod));

    const uint32_t ver_ptr = mem.read_u32_be(wakfu::KernelGlobals::kIatXboxKrnlVersion);
    WAKFU_CHECK(ver_ptr == wakfu::KernelGlobals::kAddrXboxKrnlVersion);
    WAKFU_CHECK(mem.read_u16_be(ver_ptr + 0) == 2);
    WAKFU_CHECK(mem.read_u16_be(ver_ptr + 2) == 0);
    WAKFU_CHECK(mem.read_u16_be(ver_ptr + 4) == 20353);
    WAKFU_CHECK(mem.read_u16_be(ver_ptr + 6) == 64);

    const uint32_t hw_ptr = mem.read_u32_be(wakfu::KernelGlobals::kIatXboxHardwareInfo);
    WAKFU_CHECK(hw_ptr == wakfu::KernelGlobals::kAddrXboxHardwareInfo);
    WAKFU_CHECK(mem.read_u32_be(hw_ptr + 0) == 0x20U);
    WAKFU_CHECK(mem.read_u8(hw_ptr + 4) == 6);

    const uint32_t ts_ptr = mem.read_u32_be(wakfu::KernelGlobals::kIatKeTimeStampBundle);
    WAKFU_CHECK(ts_ptr == wakfu::KernelGlobals::kAddrKeTimeStampBundle);
    const uint32_t tick_before = mem.read_u32_be(ts_ptr + 0x10);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    wakfu::KernelGlobals::update_timestamp_bundle(mem);
    const uint32_t tick_after = mem.read_u32_be(ts_ptr + 0x10);
    WAKFU_CHECK(tick_after > tick_before);

    const uint32_t xex_mod_ptr = mem.read_u32_be(wakfu::KernelGlobals::kIatXexExecutableModuleHandle);
    WAKFU_CHECK(xex_mod_ptr == wakfu::KernelGlobals::kAddrXexExecutableModuleHandle);
    const uint32_t ldr_entry = mem.read_u32_be(xex_mod_ptr);
    WAKFU_CHECK(ldr_entry == wakfu::KernelGlobals::kAddrLdrDataTableEntry);
    WAKFU_CHECK(mem.read_u32_be(ldr_entry + 0x30) == 0x82000000U);
    WAKFU_CHECK(mem.read_u32_be(ldr_entry + 0x38) == 0x821A1090U);
    WAKFU_CHECK(mem.read_u32_be(ldr_entry + 0x40) == 0x006C0000U);
    const uint32_t xex_hdr_va = mem.read_u32_be(ldr_entry + 0x58);
    WAKFU_CHECK(xex_hdr_va == wakfu::KernelGlobals::kAddrXexHeaderCopy);
    WAKFU_CHECK(mem.read_u32_be(xex_hdr_va) == 0x58455832U);  // 'XEX2'

    const uint32_t cmd_ptr = mem.read_u32_be(wakfu::KernelGlobals::kIatExLoadedCommandLine);
    WAKFU_CHECK(cmd_ptr == wakfu::KernelGlobals::kAddrExLoadedCommandLine);
    WAKFU_CHECK(std::strcmp(reinterpret_cast<const char*>(mem.translate(cmd_ptr)), "default.xex") == 0);

    const uint32_t thr_obj_ptr = mem.read_u32_be(wakfu::KernelGlobals::kIatExThreadObjectType);
    WAKFU_CHECK(thr_obj_ptr == wakfu::KernelGlobals::kAddrExThreadObjectType);
    WAKFU_CHECK(mem.read_u32_be(thr_obj_ptr) == 0x54687264U);  // 'Thrd'

    const uint32_t gpu_clk_ptr = mem.read_u32_be(wakfu::KernelGlobals::kIatVdGpuClockInMHz);
    WAKFU_CHECK(gpu_clk_ptr == wakfu::KernelGlobals::kAddrVdGpuClockInMHz);
    WAKFU_CHECK(mem.read_u32_be(gpu_clk_ptr) == 500U);

    const uint32_t lock_ptr = mem.read_u32_be(wakfu::KernelGlobals::kIatVdHSIOCalibrationLock);
    WAKFU_CHECK(lock_ptr == wakfu::KernelGlobals::kAddrVdHSIOCalibrationLock);
    WAKFU_CHECK(mem.read_u32_be(lock_ptr + 0x04) == 0xFFFFFFFFU);

    WAKFU_CHECK(mem.read_u32_be(mem.read_u32_be(wakfu::KernelGlobals::kIatKeDebugMonitorData)) == 0U);
    WAKFU_CHECK(mem.read_u32_be(mem.read_u32_be(wakfu::KernelGlobals::kIatKeCertMonitorData)) == 0U);
    WAKFU_CHECK(mem.read_u32_be(mem.read_u32_be(wakfu::KernelGlobals::kIatVdGlobalDevice)) == 0U);
    WAKFU_CHECK(mem.read_u32_be(mem.read_u32_be(wakfu::KernelGlobals::kIatVdGlobalXamDevice)) == 0U);

    std::printf("[PASS] test_pe_and_kernel_globals\n");
    return 0;
}
