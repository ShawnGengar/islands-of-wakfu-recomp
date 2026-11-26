#include "recomp/function_table.h"

#include "kernel/import_stubs.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "runtime/log.h"

#include <cstdlib>
#include <windows.h>

namespace wakfu {

namespace {

void unresolved_guest_call_stub(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    log::error("Unresolved indirect guest function call (r1=0x%08X, r3=0x%08X, r4=0x%08X, r5=0x%08X, r11=0x%08X, r12=0x%08X)",
               ctx.r1.u32, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r11.u32, ctx.r12.u32);
    RaiseException(0xE0574B46U, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    std::abort();
}

}  // namespace

bool FunctionTable::initialize(GuestMemory& mem, const LoadedModuleInfo& /*module_info*/) {
    functions_.clear();
    patched_iat_count_ = 0;

    if (!mem.commit(kLookupTableBase, kLookupTableBytes, PAGE_READWRITE)) {
        log::error("FunctionTable: failed to commit lookup table [0x%08X..0x%08zX)",
                   kLookupTableBase, static_cast<size_t>(kLookupTableBase) + kLookupTableBytes);
        return false;
    }

    uint8_t* const base = mem.base();
    for (uint32_t va = kCodeBase; va < kCodeBase + kCodeSize; va += 4) {
        PPC_LOOKUP_FUNC(base, va) = &unresolved_guest_call_stub;
    }

    size_t mapping_count = 0;
    for (size_t i = 0; PPCFuncMappings[i].host != nullptr; ++i) {
        ++mapping_count;
    }
    functions_.reserve(mapping_count);

    for (size_t i = 0; PPCFuncMappings[i].host != nullptr; ++i) {
        const size_t guest = PPCFuncMappings[i].guest;
        PPCFunc* const host = PPCFuncMappings[i].host;
        if (guest < kCodeBase || guest >= kCodeBase + kCodeSize || (guest & 3u) != 0) {
            log::error("FunctionTable: invalid mapping guest=0x%zX outside [.text]", guest);
            return false;
        }
        const uint32_t guest_va = static_cast<uint32_t>(guest);
        PPC_LOOKUP_FUNC(base, guest_va) = host;
        functions_[guest_va] = host;
    }

    for (const auto& imp : ImportHooks::all_function_imports()) {
        if (!mem.is_committed(imp.iat_va, 4)) {
            log::error("FunctionTable: IAT slot 0x%08X (%s!%s) not committed",
                       imp.iat_va, imp.module_name, imp.name);
            return false;
        }
        if (lookup(imp.thunk_va) != imp.host_func ||
            PPC_LOOKUP_FUNC(base, imp.thunk_va) != imp.host_func) {
            log::error("FunctionTable: import thunk 0x%08X (%s!%s) mismatch against %p",
                       imp.thunk_va, imp.module_name, imp.name,
                       reinterpret_cast<const void*>(imp.host_func));
            return false;
        }
        mem.write_u32_be(imp.iat_va, imp.thunk_va);
        ++patched_iat_count_;
    }

    return true;
}

PPCFunc* FunctionTable::lookup(uint32_t guest_va) const noexcept {
    const auto it = functions_.find(guest_va);
    return (it != functions_.end()) ? it->second : nullptr;
}

}  // namespace wakfu
