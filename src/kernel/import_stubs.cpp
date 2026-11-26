#include "kernel/import_stubs.h"

#include "ppc_recomp_shared.h"
#include "runtime/log.h"

#include <array>
#include <atomic>

namespace {

constexpr size_t kMaxHookOrdinals = 4096;
std::array<std::atomic<PPCFunc*>, kMaxHookOrdinals> g_xboxkrnl_hooks{};
std::array<std::atomic<PPCFunc*>, kMaxHookOrdinals> g_xam_hooks{};

}  // namespace

#define WAKFU_XBOXKRNL_FUNC(ordinal, name, iat_va, thunk_va)                 \
    PPC_FUNC(__imp__##name) {                                                \
        if (PPCFunc* hook = wakfu::ImportHooks::get_xboxkrnl(ordinal)) {     \
            hook(ctx, base);                                                 \
            return;                                                          \
        }                                                                    \
        wakfu::log::stub_tracker().record_call("xboxkrnl.exe", ordinal, #name); \
        ctx.r3.u64 = 0;                                                      \
    }

#define WAKFU_XAM_FUNC(ordinal, name, iat_va, thunk_va)                      \
    PPC_FUNC(__imp__##name) {                                                \
        if (PPCFunc* hook = wakfu::ImportHooks::get_xam(ordinal)) {          \
            hook(ctx, base);                                                 \
            return;                                                          \
        }                                                                    \
        wakfu::log::stub_tracker().record_call("xam.xex", ordinal, #name);   \
        ctx.r3.u64 = 0;                                                      \
    }

#include "kernel/import_table.inc"

namespace wakfu {

namespace {

const ImportFuncMeta kAllFunctionImports[] = {
#define WAKFU_XBOXKRNL_FUNC(ordinal, name, iat_va, thunk_va) \
    {"xboxkrnl.exe", (ordinal), #name, (iat_va), (thunk_va), &__imp__##name},
#define WAKFU_XAM_FUNC(ordinal, name, iat_va, thunk_va) \
    {"xam.xex", (ordinal), #name, (iat_va), (thunk_va), &__imp__##name},
#include "kernel/import_table.inc"
};

}  // namespace

std::span<const ImportFuncMeta> ImportHooks::all_function_imports() noexcept {
    return kAllFunctionImports;
}

void ImportHooks::register_xboxkrnl(uint32_t ordinal, PPCFunc* hook) {
    if (ordinal < kMaxHookOrdinals) {
        g_xboxkrnl_hooks[ordinal].store(hook, std::memory_order_release);
    }
}

void ImportHooks::register_xam(uint32_t ordinal, PPCFunc* hook) {
    if (ordinal < kMaxHookOrdinals) {
        g_xam_hooks[ordinal].store(hook, std::memory_order_release);
    }
}

PPCFunc* ImportHooks::get_xboxkrnl(uint32_t ordinal) noexcept {
    if (ordinal < kMaxHookOrdinals) {
        return g_xboxkrnl_hooks[ordinal].load(std::memory_order_acquire);
    }
    return nullptr;
}

PPCFunc* ImportHooks::get_xam(uint32_t ordinal) noexcept {
    if (ordinal < kMaxHookOrdinals) {
        return g_xam_hooks[ordinal].load(std::memory_order_acquire);
    }
    return nullptr;
}

void ImportHooks::reset_hooks() noexcept {
    for (auto& slot : g_xboxkrnl_hooks) {
        slot.store(nullptr, std::memory_order_release);
    }
    for (auto& slot : g_xam_hooks) {
        slot.store(nullptr, std::memory_order_release);
    }
}

}  // namespace wakfu

