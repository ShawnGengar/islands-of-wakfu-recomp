#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "kernel/threading.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct RuntimeShaderSpec {
    const char* name;
    uint32_t src_va;
    uint32_t entry_va;
    uint32_t profile_va;
};

// Exact runtime D3DXCompileShader call sites verified in ppc_recomp.38.cpp:
// - sub_823CDB78 (ApmVS / ApmPS)
// - sub_823CF2B8 (Ap3dVS / Ap3dPS)
// - sub_823D03C0 (apbVS / apbPS)
constexpr RuntimeShaderSpec kRuntimeShaders[] = {
    {"ApmVS",  0x82096FA0U, 0x820971ECU, 0x8204ECB4U},
    {"ApmPS",  0x82096F08U, 0x820971E4U, 0x8204ECACU},
    {"Ap3dVS", 0x820972C0U, 0x82097484U, 0x8204ECB4U},
    {"Ap3dPS", 0x820971F8U, 0x8209747CU, 0x8204ECACU},
    {"apbVS",  0x82097568U, 0x820977F0U, 0x8204ECB4U},
    {"apbPS",  0x82097490U, 0x820977E8U, 0x8204ECACU},
};

struct ExtractorState {
    wakfu::GuestMemory* mem = nullptr;
    wakfu::FunctionTable* fn_table = nullptr;
    std::filesystem::path out_dir;
    bool ok = false;
};

ExtractorState g_state;

uint32_t guest_strlen(const wakfu::GuestMemory& mem, uint32_t va) {
    uint32_t len = 0;
    while (mem.is_committed(va + len, 1U) && mem.read_u8(va + len) != 0U) {
        ++len;
        if (len > 1024U * 1024U) {
            break;
        }
    }
    return len;
}

void extract_entry(PPCContext& __restrict ctx, uint8_t* base) {
    auto* mem = g_state.mem;
    auto* fn_table = g_state.fn_table;

    auto call_va = [&](uint32_t va, PPCContext& c) -> bool {
        PPCFunc* fn = fn_table->lookup(va);
        if (!fn) {
            wakfu::log::error("extract_runtime_shaders: missing guest function 0x%08X", va);
            return false;
        }
        fn(c, base);
        return true;
    };

    // Initialize guest CRT security cookie, CRT heap/locks/TLS, and C initializers
    // in the exact order performed by _xstart (0x821A1090) prior to main().
    {
        PPCContext c = ctx;
        if (!call_va(0x821A2DC8U, c)) return;  // __security_init_cookie
    }
    {
        PPCContext c = ctx;
        c.r3.u64 = 1U;
        if (!call_va(0x821A2C18U, c)) return;  // early CRT init callback list
    }
    {
        PPCContext c = ctx;
        if (!call_va(0x823DEBF8U, c)) return;  // _heap_init + _mtinit + KeTlsAlloc
        if (c.r3.u32 == 0U) {
            wakfu::log::error("extract_runtime_shaders: _mtinit (0x823DEBF8) returned 0");
            return;
        }
    }
    {
        PPCContext c = ctx;
        if (!call_va(0x821A2BA0U, c)) return;  // .XI C initializers
    }

    PPCFunc* const fn_compile = fn_table->lookup(0x823F6A38U);
    if (!fn_compile) {
        wakfu::log::error("extract_runtime_shaders: missing D3DXCompileShader (0x823F6A38)");
        return;
    }

    std::error_code ec;
    std::filesystem::create_directories(g_state.out_dir, ec);

    const uint32_t frame_va = ctx.r1.u32 - 256U;
    const uint32_t out_shader_va = frame_va + 128U;
    const uint32_t out_err_va = frame_va + 132U;

    for (const auto& spec : kRuntimeShaders) {
        const uint32_t src_len = guest_strlen(*mem, spec.src_va);
        if (src_len == 0U) {
            wakfu::log::error("extract_runtime_shaders: empty source for %s at 0x%08X",
                              spec.name, spec.src_va);
            return;
        }

        mem->write_u32_be(out_shader_va, 0U);
        mem->write_u32_be(out_err_va, 0U);

        // sub_823F6A38 reads stacked args at new_sp+212 (caller sp+84 = ppErrorMsgs)
        // and new_sp+220 (caller sp+92 = ppConstantTable).
        mem->write_u32_be(frame_va + 84U, out_err_va);
        mem->write_u32_be(frame_va + 92U, 0U);

        PPCContext c = ctx;
        c.r1.u64 = frame_va;
        c.r3.u64 = spec.src_va;
        c.r4.u64 = src_len;
        c.r5.u64 = 0U;  // pDefines
        c.r6.u64 = 0U;  // pInclude
        c.r7.u64 = spec.entry_va;
        c.r8.u64 = spec.profile_va;
        c.r9.u64 = 0U;  // Flags
        c.r10.u64 = out_shader_va;
        fn_compile(c, base);

        const int32_t hr = static_cast<int32_t>(c.r3.u32);
        const uint32_t buf_va = mem->read_u32_be(out_shader_va);
        const uint32_t err_va = mem->read_u32_be(out_err_va);

        if (hr < 0 || buf_va == 0U) {
            std::string err_text;
            if (err_va != 0U && mem->is_committed(err_va, 4U)) {
                const uint32_t evtbl = mem->read_u32_be(err_va);
                PPCContext ep = ctx;
                ep.r1.u64 = frame_va - 128U;
                ep.r3.u64 = err_va;
                if (call_va(mem->read_u32_be(evtbl + 12U), ep) &&
                    ep.r3.u32 != 0U && mem->is_committed(ep.r3.u32, 1U)) {
                    err_text.assign(reinterpret_cast<const char*>(mem->translate(ep.r3.u32)));
                }
                PPCContext er = ctx;
                er.r1.u64 = frame_va - 128U;
                er.r3.u64 = err_va;
                call_va(mem->read_u32_be(evtbl + 8U), er);
            }
            wakfu::log::error("extract_runtime_shaders: D3DXCompileShader failed for %s (hr=0x%08X): %s",
                              spec.name, static_cast<uint32_t>(hr), err_text.c_str());
            return;
        }

        const uint32_t vtbl_va = mem->read_u32_be(buf_va);
        PPCContext pctx = ctx;
        pctx.r1.u64 = frame_va - 128U;
        pctx.r3.u64 = buf_va;
        if (!call_va(mem->read_u32_be(vtbl_va + 12U), pctx)) return;  // GetBufferPointer
        const uint32_t code_va = pctx.r3.u32;

        PPCContext sctx = ctx;
        sctx.r1.u64 = frame_va - 128U;
        sctx.r3.u64 = buf_va;
        if (!call_va(mem->read_u32_be(vtbl_va + 16U), sctx)) return;  // GetBufferSize
        const uint32_t code_sz = sctx.r3.u32;

        if (code_va == 0U || code_sz < 36U || !mem->is_committed(code_va, code_sz)) {
            wakfu::log::error("extract_runtime_shaders: invalid ID3DXBuffer for %s (va=0x%08X, sz=%u)",
                              spec.name, code_va, code_sz);
            return;
        }

        const uint32_t flags = mem->read_u32_be(code_va + 0U);
        const uint32_t vsize = mem->read_u32_be(code_va + 4U);
        const uint32_t psize = mem->read_u32_be(code_va + 8U);
        if ((flags & 0xFFFFFF00U) != 0x102A1100U ||
            vsize < 0x24U || psize == 0U ||
            static_cast<uint64_t>(vsize) + psize > code_sz) {
            wakfu::log::error("extract_runtime_shaders: invalid Xenos container for %s (flags=0x%08X vs=0x%X ps=0x%X sz=0x%X)",
                              spec.name, flags, vsize, psize, code_sz);
            return;
        }

        const uint32_t container_sz = vsize + psize;
        const std::filesystem::path out_path = g_state.out_dir / (std::string(spec.name) + ".bin");
        {
            std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(mem->translate(code_va)),
                      static_cast<std::streamsize>(container_sz));
            if (!ofs) {
                wakfu::log::error("extract_runtime_shaders: failed writing %s",
                                  out_path.string().c_str());
                return;
            }
        }

        PPCContext rctx = ctx;
        rctx.r1.u64 = frame_va - 128U;
        rctx.r3.u64 = buf_va;
        call_va(mem->read_u32_be(vtbl_va + 8U), rctx);  // Release
        if (err_va != 0U && mem->is_committed(err_va, 4U)) {
            const uint32_t evtbl = mem->read_u32_be(err_va);
            PPCContext er = ctx;
            er.r1.u64 = frame_va - 128U;
            er.r3.u64 = err_va;
            call_va(mem->read_u32_be(evtbl + 8U), er);
        }

        wakfu::log::info("Extracted runtime shader %-6s -> %s (%u B, vs=0x%X ps=0x%X)",
                         spec.name, out_path.string().c_str(), container_sz, vsize, psize);
    }

    g_state.ok = true;
}

}  // namespace

int main(int argc, char** argv) {
    std::filesystem::path pe_path = "extracted/default.pe";
    std::filesystem::path xex_path = "extracted/default.xex";
    std::filesystem::path out_dir = "build/shaders/runtime";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--pe" && i + 1 < argc) {
            pe_path = argv[++i];
        } else if (arg == "--xex" && i + 1 < argc) {
            xex_path = argv[++i];
        } else if (arg == "--out-dir" && i + 1 < argc) {
            out_dir = argv[++i];
        }
    }

    wakfu::GuestMemory memory;
    if (!memory.initialize()) {
        return 1;
    }
    wakfu::LoadedModuleInfo mod;
    if (!wakfu::PeLoader::load(memory, pe_path, xex_path, mod)) {
        return 1;
    }
    if (!wakfu::KernelGlobals::initialize(memory, mod)) {
        return 1;
    }
    wakfu::FunctionTable fn_table;
    if (!fn_table.initialize(memory, mod)) {
        return 1;
    }

    wakfu::Runtime runtime;
    if (!runtime.initialize(memory, mod, fn_table)) {
        wakfu::log::error("extract_runtime_shaders: failed to initialize runtime");
        return 1;
    }
    runtime.register_all_hooks();

    g_state.mem = &memory;
    g_state.fn_table = &fn_table;
    g_state.out_dir = out_dir;
    g_state.ok = false;

    runtime.threads().run_main_thread(0U, &extract_entry);
    const bool ok = g_state.ok;
    g_state.mem = nullptr;
    g_state.fn_table = nullptr;
    runtime.shutdown();
    return ok ? 0 : 1;
}
