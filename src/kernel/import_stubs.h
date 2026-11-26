#pragma once

#include "ppc_context.h"

#include <cstdint>
#include <span>

namespace wakfu {

struct ImportFuncMeta {
    const char* module_name;
    uint32_t ordinal;
    const char* name;
    uint32_t iat_va;
    uint32_t thunk_va;
    PPCFunc* host_func;
};

class ImportHooks {
public:
    static std::span<const ImportFuncMeta> all_function_imports() noexcept;
    static void register_xboxkrnl(uint32_t ordinal, PPCFunc* hook);
    static void register_xam(uint32_t ordinal, PPCFunc* hook);
    static PPCFunc* get_xboxkrnl(uint32_t ordinal) noexcept;
    static PPCFunc* get_xam(uint32_t ordinal) noexcept;
    static void reset_hooks() noexcept;
};

}  // namespace wakfu

