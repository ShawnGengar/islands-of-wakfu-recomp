#include "kernel/import_stubs.h"
#include "kernel/kernel_globals.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "ppc_recomp_shared.h"
#include "recomp/function_table.h"
#include "runtime/log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#define WAKFU_CHECK(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__,    \
                         #cond);                                              \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

namespace {

void custom_dbgprint_hook(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0x1337C0DEULL;
}

}  // namespace

int main() {
    wakfu::GuestMemory mem;
    WAKFU_CHECK(mem.initialize());

    wakfu::LoadedModuleInfo mod;
    WAKFU_CHECK(wakfu::PeLoader::load(mem, "extracted/default.pe", "extracted/default.xex", mod));
    WAKFU_CHECK(wakfu::KernelGlobals::initialize(mem, mod));

    wakfu::FunctionTable fn_table;
    WAKFU_CHECK(fn_table.initialize(mem, mod));

    // 1. Verify import metadata count (136 xboxkrnl + 43 xam = 179)
    const auto imports = wakfu::ImportHooks::all_function_imports();
    WAKFU_CHECK(imports.size() == 179);

    size_t krnl_count = 0;
    size_t xam_count = 0;
    const wakfu::ImportFuncMeta* xam_input_get_state = nullptr;
    for (const auto& imp : imports) {
        if (std::strcmp(imp.module_name, "xboxkrnl.exe") == 0) {
            ++krnl_count;
        } else if (std::strcmp(imp.module_name, "xam.xex") == 0) {
            ++xam_count;
            if (imp.ordinal == 401 && std::strcmp(imp.name, "XamInputGetState") == 0) {
                xam_input_get_state = &imp;
            }
        } else {
            WAKFU_CHECK(false && "Unexpected module name in import table");
        }
    }
    WAKFU_CHECK(krnl_count == 136);
    WAKFU_CHECK(xam_count == 43);
    WAKFU_CHECK(xam_input_get_state != nullptr);

    // 2. Verify FunctionTable sizes and entry point 0x821A1090 -> &_xstart
    WAKFU_CHECK(fn_table.patched_iat_count() == 179);
    WAKFU_CHECK(fn_table.size() >= 11420);

    WAKFU_CHECK(fn_table.lookup(0x821A1090U) == &_xstart);
    WAKFU_CHECK(PPC_LOOKUP_FUNC(mem.base(), 0x821A1090U) == &_xstart);

    // 3. Verify every .pdata function resolves in both FunctionTable and guest lookup table
    WAKFU_CHECK(mod.pdata.size() == 11241);
    for (const auto& p : mod.pdata) {
        PPCFunc* const f = fn_table.lookup(p.begin_va);
        WAKFU_CHECK(f != nullptr);
        WAKFU_CHECK(PPC_LOOKUP_FUNC(mem.base(), p.begin_va) == f);
    }

    // 4. Verify all 179 IAT slots point to valid mapped thunks
    for (const auto& imp : imports) {
        WAKFU_CHECK(mem.read_u32_be(imp.iat_va) == imp.thunk_va);
        WAKFU_CHECK(PPC_LOOKUP_FUNC(mem.base(), imp.thunk_va) == imp.host_func);
    }

    // 5. Verify indirect call dispatch through patched IAT + StubTracker rate limiting
    wakfu::log::stub_tracker().reset();
    alignas(64) PPCContext ctx{};

    // xboxkrnl.exe!DbgPrint (ord 3, IAT 0x820005E4) -> 5 calls
    const uint32_t dbg_thunk = mem.read_u32_be(0x820005E4U);
    WAKFU_CHECK(dbg_thunk == 0x8262517CU);
    for (int i = 0; i < 5; ++i) {
        ctx.r3.u64 = 0xCAFEBABEULL;
        (PPC_LOOKUP_FUNC(mem.base(), dbg_thunk))(ctx, mem.base());
        WAKFU_CHECK(ctx.r3.u64 == 0ULL);
    }
    WAKFU_CHECK(wakfu::log::stub_tracker().get_count("xboxkrnl.exe", 3) == 5);

    // xam.xex!XamInputGetState (ord 401) -> 4 calls
    const uint32_t xinput_thunk = mem.read_u32_be(xam_input_get_state->iat_va);
    WAKFU_CHECK(xinput_thunk == xam_input_get_state->thunk_va);
    for (int i = 0; i < 4; ++i) {
        ctx.r3.u64 = 0x12345678ULL;
        (PPC_LOOKUP_FUNC(mem.base(), xinput_thunk))(ctx, mem.base());
        WAKFU_CHECK(ctx.r3.u64 == 0ULL);
    }
    WAKFU_CHECK(wakfu::log::stub_tracker().get_count("xam.xex", 401) == 4);
    WAKFU_CHECK(wakfu::log::stub_tracker().distinct_called_count() == 2);

    // 6. Verify ImportHooks custom override & reset
    wakfu::ImportHooks::register_xboxkrnl(3, &custom_dbgprint_hook);
    ctx.r3.u64 = 0ULL;
    (PPC_LOOKUP_FUNC(mem.base(), dbg_thunk))(ctx, mem.base());
    WAKFU_CHECK(ctx.r3.u64 == 0x1337C0DEULL);
    WAKFU_CHECK(wakfu::log::stub_tracker().get_count("xboxkrnl.exe", 3) == 5);

    wakfu::ImportHooks::reset_hooks();
    ctx.r3.u64 = 0x9999ULL;
    (PPC_LOOKUP_FUNC(mem.base(), dbg_thunk))(ctx, mem.base());
    WAKFU_CHECK(ctx.r3.u64 == 0ULL);
    WAKFU_CHECK(wakfu::log::stub_tracker().get_count("xboxkrnl.exe", 3) == 6);

    wakfu::log::stub_tracker().dump_summary();
    wakfu::log::stub_tracker().reset();
    std::printf("[PASS] test_recomp_dispatch\n");
    return 0;
}

