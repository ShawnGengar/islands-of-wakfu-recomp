#include "kernel/import_stubs.h"
#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "kernel/threading.h"
#include "kernel/vfs.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"
#include "runtime/runtime.h"

#include <cstdio>
#include <cstring>
#include <string>

#define ASSERT_TRUE(cond)                                                              \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::fprintf(stderr, "ASSERT_TRUE failed (%s:%d): %s\n",                   \
                         __FILE__, __LINE__, #cond);                                   \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

#define ASSERT_EQ(a, b)                                                                \
    do {                                                                               \
        if ((a) != (b)) {                                                              \
            std::fprintf(stderr, "ASSERT_EQ failed (%s:%d): %s != %s\n",               \
                         __FILE__, __LINE__, #a, #b);                                  \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

namespace {
__attribute__((noinline)) void invoke_longjmp_unaligned(void* buf) {
    longjmp(*reinterpret_cast<jmp_buf*>(buf), 1);
}

__attribute__((noinline)) int run_ppc_setjmp_test(void* buf) {
    PPCContext env{};
    env.r3.u64 = 0x12345678ULL;
    const int rc = setjmp(*reinterpret_cast<jmp_buf*>(buf));
    if (rc == 0) {
        invoke_longjmp_unaligned(buf);
        return -1;
    }
    return (env.r3.u64 == 0x12345678ULL) ? rc : -2;
}
}  // namespace

int main() {
    wakfu::GuestMemory mem;
    ASSERT_TRUE(mem.initialize());

    wakfu::LoadedModuleInfo mod;
    ASSERT_TRUE(wakfu::PeLoader::load(mem, "extracted/default.pe", "extracted/default.xex", mod));
    ASSERT_TRUE(wakfu::KernelGlobals::initialize(mem, mod));

    wakfu::FunctionTable fn_table;
    ASSERT_TRUE(fn_table.initialize(mem, mod));

    wakfu::Runtime rt;
    ASSERT_TRUE(rt.initialize(mem, mod, fn_table));
    rt.register_all_hooks();

    // 1. Test MemoryManager virtual + physical allocation
    uint32_t vbase = 0;
    uint32_t vsize = 0x12000;
    ASSERT_TRUE(rt.memory_manager().nt_allocate_virtual(&vbase, &vsize, 0x3000U, 0x04U, 0) >= 0);
    ASSERT_TRUE(vbase >= wakfu::MemoryManager::kVirtualHeapBase);
    ASSERT_TRUE(vsize >= 0x12000U);
    ASSERT_TRUE(mem.is_committed(vbase, vsize));

    const uint32_t pva = rt.memory_manager().mm_allocate_physical(0, 8192U, 0x04U, 0, 0xFFFFFFFFU, 4096U);
    ASSERT_TRUE(pva >= wakfu::MemoryManager::kPhysHeapBase);
    const uint32_t phys = wakfu::MemoryManager::va_to_physical(pva);
    ASSERT_EQ(wakfu::MemoryManager::physical_to_va(phys), pva);
    ASSERT_EQ(rt.memory_manager().mm_query_allocation_size(pva), 8192U);

    // 2. Test VFS case-insensitive resolution + file open/read/query on extracted game assets
    uint32_t hfile = 0;
    uint32_t io_info = 0;
    ASSERT_EQ(rt.vfs().nt_open_or_create_file(
                  &hfile, 0x80000000U, "game:\\media\\data\\config.inf", 0, 1, 0, &io_info),
              0U);
    ASSERT_TRUE(hfile != 0);

    const uint32_t read_buf = vbase;
    uint32_t got = 0;
    int64_t zero_off = 0;
    ASSERT_TRUE(rt.vfs().nt_read_file(hfile, 0, read_buf, 256, &zero_off, &got) >= 0);
    ASSERT_TRUE(got > 0);
    ASSERT_TRUE(rt.threads().close_handle(hfile));

    // Directory enumeration on game:\Media\Strings\en-en
    uint32_t hdir = 0;
    ASSERT_EQ(rt.vfs().nt_open_or_create_file(
                  &hdir, 0x80000000U, "game:\\Media\\Strings\\en-en", 0, 1, 1U, &io_info),
              0U);
    uint32_t enum_written = 0;
    const std::string pat = "*.xus";
    ASSERT_EQ(rt.vfs().nt_query_directory(hdir, read_buf, 4096, 3, &pat, true, true, &enum_written),
              0);
    ASSERT_TRUE(enum_written > 64U);
    ASSERT_TRUE(rt.threads().close_handle(hdir));

    // Regression test: Xbox 360 Win32 CreateFileA sets RootDirectory = 0xFFFFFFFD (-3, ObDosDevicesDirectory)
    const uint32_t xex_str_va = vbase + 0x2000U;
    const uint32_t xex_ansi_va = vbase + 0x2040U;
    const uint32_t xex_oa_va = vbase + 0x2060U;
    const uint32_t xex_iosb_va = vbase + 0x2080U;
    const uint32_t xex_hdl_va = vbase + 0x2090U;
    const uint32_t xex_info_va = vbase + 0x20A0U;
    constexpr char kXexPath[] = "game:\\default.xex";
    mem.write_bytes(xex_str_va, kXexPath, sizeof(kXexPath));
    mem.write_u16_be(xex_ansi_va + 0x00, static_cast<uint16_t>(sizeof(kXexPath) - 1));
    mem.write_u16_be(xex_ansi_va + 0x02, static_cast<uint16_t>(sizeof(kXexPath)));
    mem.write_u32_be(xex_ansi_va + 0x04, xex_str_va);
    mem.write_u32_be(xex_oa_va + 0x00, 0xFFFFFFFDU);  // ObDosDevicesDirectory (-3)
    mem.write_u32_be(xex_oa_va + 0x04, xex_ansi_va);
    mem.write_u32_be(xex_oa_va + 0x08, 0x40U);        // OBJ_CASE_INSENSITIVE
    mem.write_u32_be(xex_hdl_va, 0U);

    PPCContext vfs_ctx{};
    uint8_t* const base = mem.base();
    vfs_ctx.r1.u64 = vbase + 0x4000U;
    vfs_ctx.r3.u64 = xex_hdl_va;
    vfs_ctx.r4.u64 = 0x80100080U;
    vfs_ctx.r5.u64 = xex_oa_va;
    vfs_ctx.r6.u64 = xex_iosb_va;
    vfs_ctx.r7.u64 = 0;
    vfs_ctx.r8.u64 = 0x80U;
    vfs_ctx.r9.u64 = 1U;
    vfs_ctx.r10.u64 = 1U;  // FILE_OPEN
    mem.write_u32_be(vfs_ctx.r1.u32 + 0x54U, 0x20U);
    {
        PPCContext& ctx = vfs_ctx;
        PPC_CALL_INDIRECT_FUNC(0x8262505CU);  // NtCreateFile
        ASSERT_EQ(ctx.r3.u32, 0U);
        const uint32_t opened_hdl = mem.read_u32_be(xex_hdl_va);
        ASSERT_TRUE(opened_hdl != 0);
        ctx.r3.u64 = opened_hdl;
        ctx.r4.u64 = xex_iosb_va;
        ctx.r5.u64 = xex_info_va;
        ctx.r6.u64 = 24U;
        ctx.r7.u64 = 5U;  // FileStandardInformation
        PPC_CALL_INDIRECT_FUNC(0x826251BCU);  // NtQueryInformationFile
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_TRUE(mem.read_u64_be(xex_info_va + 0x08) > 0ULL);  // EndOfFile > 0
        ctx.r3.u64 = opened_hdl;
        PPC_CALL_INDIRECT_FUNC(0x8262514CU);  // NtClose
        ASSERT_EQ(ctx.r3.u32, 0U);
    }

    // 3. Test PPC TLS + sprintf formatting + XexGetModuleSection via IAT thunks
    wakfu::ThreadRuntimeSlot slot{};
    slot.thread_id = 1;
    wakfu::ThreadManager::set_current_slot(&slot);

    PPCContext ctx{};
    ctx.r1.u64 = vbase + 0x4000U;

    // KeTlsAlloc / KeTlsSetValue / KeTlsGetValue
    PPC_CALL_INDIRECT_FUNC(0x8262571CU);  // KeTlsAlloc
    const uint32_t tls_idx = ctx.r3.u32;
    ASSERT_TRUE(tls_idx != UINT32_MAX);
    ctx.r3.u64 = tls_idx;
    ctx.r4.u64 = 0xCAFEBABEU;
    PPC_CALL_INDIRECT_FUNC(0x8262572CU);  // KeTlsSetValue
    ASSERT_EQ(ctx.r3.u32, 1U);
    ctx.r3.u64 = tls_idx;
    PPC_CALL_INDIRECT_FUNC(0x8262573CU);  // KeTlsGetValue
    ASSERT_EQ(ctx.r3.u32, 0xCAFEBABEU);

    // sprintf("game:\\Media\\Scripts\\%d.lua", 100)
    const uint32_t out_str_va = vbase + 0x1000U;
    const uint32_t fmt_str_va = vbase + 0x1200U;
    constexpr char kFmt[] = "game:\\Media\\Scripts\\%d.lua";
    mem.write_bytes(fmt_str_va, kFmt, sizeof(kFmt));
    ctx.r3.u64 = out_str_va;
    ctx.r4.u64 = fmt_str_va;
    ctx.r5.u64 = 100U;
    PPC_CALL_INDIRECT_FUNC(0x8262537CU);  // sprintf
    ASSERT_TRUE(std::strcmp(reinterpret_cast<const char*>(mem.translate(out_str_va)),
                            "game:\\Media\\Scripts\\100.lua") == 0);

    // XexGetModuleSection(NULL, "584109AA", &ptr, &size)
    const uint32_t sec_name_va = vbase + 0x1300U;
    const uint32_t sec_ptr_out = vbase + 0x1320U;
    const uint32_t sec_sz_out = vbase + 0x1324U;
    constexpr char kSecName[] = "584109AA";
    mem.write_bytes(sec_name_va, kSecName, sizeof(kSecName));
    ctx.r3.u64 = 0;
    ctx.r4.u64 = sec_name_va;
    ctx.r5.u64 = sec_ptr_out;
    ctx.r6.u64 = sec_sz_out;
    PPC_CALL_INDIRECT_FUNC(0x8262522CU);  // XexGetModuleSection
    ASSERT_EQ(ctx.r3.u32, 0U);
    ASSERT_EQ(mem.read_u32_be(sec_ptr_out), mod.xdbf.va);
    ASSERT_EQ(mem.read_u32_be(sec_sz_out), mod.xdbf.size);

    // Regression test: unaligned guest jmp_buf (+4) with alignas(64) PPCContext env
    ASSERT_EQ(run_ppc_setjmp_test(mem.translate(vbase + 0x1404U)), 1);

    wakfu::ThreadManager::set_current_slot(nullptr);
    rt.shutdown();
    std::printf("[PASS] unit_vfs_and_kernel OK\n");
    return 0;
}
