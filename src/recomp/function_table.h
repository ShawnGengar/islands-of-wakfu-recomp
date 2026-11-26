#pragma once

#include "ppc_context.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace wakfu {

class GuestMemory;
struct LoadedModuleInfo;

class FunctionTable {
public:
    static constexpr uint32_t kLookupTableBase = static_cast<uint32_t>(PPC_IMAGE_BASE + PPC_IMAGE_SIZE);
    static constexpr size_t kLookupTableBytes = static_cast<size_t>(PPC_CODE_SIZE * 2);
    static constexpr uint32_t kCodeBase = static_cast<uint32_t>(PPC_CODE_BASE);
    static constexpr uint32_t kCodeSize = static_cast<uint32_t>(PPC_CODE_SIZE);

    bool initialize(GuestMemory& mem, const LoadedModuleInfo& module_info);

    PPCFunc* lookup(uint32_t guest_va) const noexcept;
    size_t size() const noexcept { return functions_.size(); }
    size_t patched_iat_count() const noexcept { return patched_iat_count_; }

private:
    std::unordered_map<uint32_t, PPCFunc*> functions_;
    size_t patched_iat_count_ = 0;
};

}  // namespace wakfu

