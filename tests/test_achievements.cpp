#include "kernel/achievements.h"
#include "kernel/import_stubs.h"
#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "kernel/threading.h"
#include "kernel/vfs.h"
#include "kernel/xam.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"
#include "runtime/runtime.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#define ASSERT_TRUE(cond)                                                            \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "ASSERT_TRUE failed (%s:%d): %s\n",                 \
                         __FILE__, __LINE__, #cond);                                 \
            return 1;                                                                \
        }                                                                            \
    } while (0)

#define ASSERT_EQ(a, b)                                                              \
    do {                                                                             \
        const auto _va = (a);                                                        \
        const auto _vb = (b);                                                        \
        if (_va != _vb) {                                                            \
            std::fprintf(stderr, "ASSERT_EQ failed (%s:%d): %s != %s (%lld vs %lld)\n", \
                         __FILE__, __LINE__, #a, #b,                                 \
                         static_cast<long long>(_va), static_cast<long long>(_vb));  \
            return 1;                                                                \
        }                                                                            \
    } while (0)

namespace {

constexpr uint32_t kThunkXMsgStartIORequest = 0x82624E0CU;

}  // namespace

int main() {
    // 1. Load default.pe into guest memory and verify XDBF parsing on real game data.
    wakfu::GuestMemory mem;
    ASSERT_TRUE(mem.initialize());

    wakfu::LoadedModuleInfo info{};
    const auto pe_path = std::filesystem::path("extracted/default.pe");
    const auto xex_path = std::filesystem::path("extracted/default.xex");
    ASSERT_TRUE(wakfu::PeLoader::load(mem, pe_path, xex_path, info));
    ASSERT_TRUE(wakfu::KernelGlobals::initialize(mem, info));
    ASSERT_TRUE(info.xdbf.va != 0);
    ASSERT_TRUE(info.xdbf.size > 0);
    ASSERT_TRUE(mem.is_committed(info.xdbf.va, info.xdbf.size));

    std::vector<wakfu::AchievementDefinition> defs;
    ASSERT_TRUE(wakfu::parse_xdbf_achievements(
        mem.translate(info.xdbf.va), info.xdbf.size, defs));
    ASSERT_EQ(defs.size(), 12U);

    uint32_t total_gamerscore = 0;
    for (const auto& d : defs) {
        ASSERT_TRUE(d.id >= 1U && d.id <= 12U);
        ASSERT_TRUE(!d.title.empty());
        ASSERT_TRUE(!d.description.empty());
        total_gamerscore += d.gamerscore;
    }
    ASSERT_EQ(total_gamerscore, 200U);
    ASSERT_TRUE(defs[0].id == 1U && defs[0].title == "The Chosen One" && defs[0].gamerscore == 5U);
    ASSERT_TRUE(defs[6].id == 7U && defs[6].title == "Achiever" && defs[6].gamerscore == 40U);
    ASSERT_TRUE(defs[11].id == 12U && defs[11].title == "Puff" && defs[11].gamerscore == 10U);

    // 2. Test XMsgStartIORequest (0x000B0008 = XGI_USER_WRITE_ACHIEVEMENTS) via full Runtime.
    const auto tmp_dir = std::filesystem::temp_directory_path() / "wakfu_test_achievements";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    wakfu::FunctionTable ftable;
    ASSERT_TRUE(ftable.initialize(mem, info));

    wakfu::Runtime runtime;
    ASSERT_TRUE(runtime.initialize(mem, info, ftable));
    runtime.register_all_hooks();

    // Re-point achievement persistence to isolated temp directory so we don't touch user saves/.
    const auto store_path = tmp_dir / "achievements.json";
    ASSERT_TRUE(runtime.xam().achievements().initialize(
        mem.translate(info.xdbf.va), info.xdbf.size, store_path, /*init_sdk=*/true));
    ASSERT_EQ(runtime.xam().achievements().definitions().size(), 12U);
    ASSERT_EQ(runtime.xam().achievements().unlocked_count(), 0U);

    uint32_t scratch_va = 0;
    uint32_t scratch_sz = 0x4000U;
    ASSERT_TRUE(runtime.memory_manager().nt_allocate_virtual(
                    &scratch_va, &scratch_sz, 0x3000U, 0x04U, 0) >= 0);

    uint8_t* const base = mem.base();
    const uint32_t stack_va = scratch_va + 0x3800U;
    const uint32_t ov_va = scratch_va + 0x0100U;
    const uint32_t req_va = scratch_va + 0x0200U;
    const uint32_t items_va = scratch_va + 0x0300U;

    // 2a. Non-achievement message (0x000B0006 = XUserSetContext) must NOT unlock anything.
    {
        std::memset(mem.translate(ov_va), 0, 0x20);
        mem.write_u32_be(req_va + 0x00, 1U);
        mem.write_u32_be(req_va + 0x04, items_va);
        mem.write_u32_be(items_va + 0x00, 0U);
        mem.write_u32_be(items_va + 0x04, 2U);

        PPCContext ctx{};
        ctx.r1.u64 = stack_va;
        ctx.r3.u64 = 0xFBU;         // XGI app
        ctx.r4.u64 = 0x000B0006U;   // XUserSetContext (not achievements)
        ctx.r5.u64 = ov_va;
        ctx.r6.u64 = req_va;
        ctx.r7.u64 = 8U;
        PPC_CALL_INDIRECT_FUNC(kThunkXMsgStartIORequest);
        ASSERT_EQ(runtime.xam().achievements().unlocked_count(), 0U);
    }

    // 2b. XGI_USER_WRITE_ACHIEVEMENTS (0x000B0008) with 2 achievements: ID 1 and ID 5.
    {
        std::memset(mem.translate(ov_va), 0, 0x20);
        mem.write_u32_be(req_va + 0x00, 2U);        // count = 2
        mem.write_u32_be(req_va + 0x04, items_va);  // pAchievements
        mem.write_u32_be(items_va + 0x00, 0U);      // user_index = 0
        mem.write_u32_be(items_va + 0x04, 1U);      // achievement_id = 1 ("The Chosen One")
        mem.write_u32_be(items_va + 0x08, 0U);      // user_index = 0
        mem.write_u32_be(items_va + 0x0C, 5U);      // achievement_id = 5 ("Guardian")

        PPCContext ctx{};
        ctx.r1.u64 = stack_va;
        ctx.r3.u64 = 0xFBU;         // XGI app
        ctx.r4.u64 = 0x000B0008U;   // XGI_USER_WRITE_ACHIEVEMENTS
        ctx.r5.u64 = ov_va;
        ctx.r6.u64 = req_va;
        ctx.r7.u64 = 8U;
        PPC_CALL_INDIRECT_FUNC(kThunkXMsgStartIORequest);

        ASSERT_EQ(ctx.r3.u32, 997U);                // ERROR_IO_PENDING (overlapped completed)
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x00), 0U);  // InternalLow = ERROR_SUCCESS
        ASSERT_TRUE(runtime.xam().achievements().is_unlocked(1U));
        ASSERT_TRUE(runtime.xam().achievements().is_unlocked(5U));
        ASSERT_TRUE(!runtime.xam().achievements().is_unlocked(2U));
        ASSERT_EQ(runtime.xam().achievements().unlocked_count(), 2U);
    }

    // 3. Verify persistence to achievements.json and reload without duplicate unlocks.
    ASSERT_TRUE(std::filesystem::exists(store_path));
    {
        wakfu::AchievementManager reloaded;
        ASSERT_TRUE(reloaded.initialize(
            mem.translate(info.xdbf.va), info.xdbf.size, store_path, /*init_sdk=*/false));
        ASSERT_EQ(reloaded.definitions().size(), 12U);
        ASSERT_EQ(reloaded.unlocked_count(), 2U);
        ASSERT_TRUE(reloaded.is_unlocked(1U));
        ASSERT_TRUE(reloaded.is_unlocked(5U));
        ASSERT_TRUE(!reloaded.unlock(1U));  // already unlocked
        ASSERT_TRUE(reloaded.unlock(12U));  // newly unlocked
        ASSERT_EQ(reloaded.unlocked_count(), 3U);
    }

    // 4. Smoke-test on_frame() and notify_save_loaded() (must be safe no-ops standalone).
    runtime.xam().achievements().notify_save_loaded();
    runtime.xam().achievements().on_frame();
    runtime.shutdown();

    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("test_achievements PASSED (12 XDBF achievements, 200G, XGI unlock + persistence verified)\n");
    return 0;
}
