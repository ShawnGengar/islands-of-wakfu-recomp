#include "input/input_manager.h"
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

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include <windows.h>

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

// IAT thunk VAs (verified in src/kernel/import_table.inc)
constexpr uint32_t kThunkXamInputGetCapabilities = 0x82624EDCU;
constexpr uint32_t kThunkXamInputGetState = 0x82624EECU;
constexpr uint32_t kThunkXamInputSetState = 0x82624EFCU;
constexpr uint32_t kThunkXamInputGetKeystrokeEx = 0x82624F0CU;
constexpr uint32_t kThunkXamEnumerate = 0x82624E7CU;
constexpr uint32_t kThunkXamContentCreateEx = 0x82624E8CU;
constexpr uint32_t kThunkXamContentClose = 0x82624E9CU;
constexpr uint32_t kThunkXamContentGetDeviceData = 0x82624ECCU;
constexpr uint32_t kThunkXamContentGetDeviceState = 0x82624EBCU;
constexpr uint32_t kThunkXamShowDeviceSelectorUI = 0x82624F5CU;
constexpr uint32_t kThunkXamShowMessageBoxUIEx = 0x82624F8CU;
constexpr uint32_t kThunkXamUserReadProfileSettings = 0x8262560CU;
constexpr uint32_t kThunkXamUserWriteProfileSettings = 0x8262561CU;
constexpr uint32_t kThunkNtCreateEvent = 0x8262503CU;
constexpr uint32_t kThunkNtClose = 0x8262514CU;

uint32_t create_guest_event(wakfu::GuestMemory& mem, uint8_t* base, uint32_t stack_va, uint32_t scratch_va) {
    PPCContext ctx{};
    ctx.r1.u64 = stack_va;
    ctx.r3.u64 = scratch_va;
    ctx.r4.u64 = 0;  // ObjectAttributes
    ctx.r5.u64 = 1;  // SynchronizationEvent (auto-reset)
    ctx.r6.u64 = 0;  // InitialState = nonsignaled
    PPC_CALL_INDIRECT_FUNC(kThunkNtCreateEvent);
    if (ctx.r3.u32 != 0) return 0;
    return mem.read_u32_be(scratch_va);
}

void write_ansi_oa(wakfu::GuestMemory& mem,
                   uint32_t base_va,
                   const std::string& path,
                   uint32_t& out_oa_va) {
    const uint32_t str_va = base_va + 0x00;
    const uint32_t ansi_va = base_va + 0x80;
    out_oa_va = base_va + 0x90;
    mem.write_bytes(str_va, path.data(), path.size() + 1);
    mem.write_u16_be(ansi_va + 0x00, static_cast<uint16_t>(path.size()));
    mem.write_u16_be(ansi_va + 0x02, static_cast<uint16_t>(path.size() + 1));
    mem.write_u32_be(ansi_va + 0x04, str_va);
    mem.write_u32_be(out_oa_va + 0x00, 0xFFFFFFFDU);  // ObDosDevicesDirectory (-3)
    mem.write_u32_be(out_oa_va + 0x04, ansi_va);
    mem.write_u32_be(out_oa_va + 0x08, 0x40U);        // OBJ_CASE_INSENSITIVE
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

    // Disable physical XInput hardware polling during unit test so ports 1..3 remain deterministic
    rt.input().set_xinput_enabled(false);

    // Isolated temporary directory for save:\ tests
    const auto unique_tag =
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path temp_saves =
        std::filesystem::temp_directory_path() / ("wakfu_test_saves_" + unique_tag);
    std::error_code ec;
    std::filesystem::remove_all(temp_saves, ec);
    rt.vfs().set_saves_root(temp_saves);

    // Allocate guest workspace + stack
    uint32_t vbase = 0;
    uint32_t vsize = 0x20000;
    ASSERT_TRUE(rt.memory_manager().nt_allocate_virtual(&vbase, &vsize, 0x3000U, 0x04U, 0) >= 0);

    wakfu::ThreadRuntimeSlot slot{};
    slot.thread_id = 1;
    wakfu::ThreadManager::set_current_slot(&slot);

    uint8_t* const base = mem.base();
    const uint32_t stack_top = vbase + 0x4000U;

    // ------------------------------------------------------------------------
    // PART 1: Input Subsystem (XamInputGetState / Capabilities / SetState / KeystrokeEx)
    // ------------------------------------------------------------------------
    {
        const uint32_t state_va = vbase + 0x5000U;
        const uint32_t caps_va = vbase + 0x5100U;
        const uint32_t vib_va = vbase + 0x5200U;
        const uint32_t user_ptr_va = vbase + 0x5300U;
        const uint32_t ks_va = vbase + 0x5310U;

        // Disconnected high port (user 1)
        PPCContext ctx{};
        ctx.r1.u64 = stack_top;
        ctx.r3.u64 = 1U;
        ctx.r4.u64 = 1U;
        ctx.r5.u64 = state_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetState);
        ASSERT_EQ(ctx.r3.u32, 1167U);  // ERROR_DEVICE_NOT_CONNECTED

        // Port 0 capabilities
        ctx.r3.u64 = 0U;
        ctx.r4.u64 = 1U;
        ctx.r5.u64 = caps_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetCapabilities);
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_EQ(mem.read_u8(caps_va + 0x00), 1U);
        ASSERT_EQ(mem.read_u8(caps_va + 0x01), 1U);
        ASSERT_EQ(mem.read_u16_be(caps_va + 0x10), 0xFFFFU);
        ASSERT_EQ(mem.read_u16_be(caps_va + 0x12), 0xFFFFU);

        // Keyboard mapping -> Port 0 XINPUT_STATE (verify r5 target, not r4!)
        rt.input().on_key_event('W', true);
        rt.input().on_key_event('D', true);
        rt.input().on_key_event('J', true);
        rt.input().on_key_event(VK_SPACE, true);
        rt.input().on_key_event(VK_UP, true);
        rt.input().on_key_event('Q', true);
        rt.input().on_key_event('E', true);
        rt.input().on_key_event('U', true);
        rt.input().on_key_event('I', true);
        rt.input().on_key_event('K', true);
        rt.input().on_key_event(VK_TAB, true);

        ctx.r3.u64 = 0U;
        ctx.r4.u64 = 1U;  // dwFlags (must NOT be used as pointer!)
        ctx.r5.u64 = state_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetState);
        ASSERT_EQ(ctx.r3.u32, 0U);
        const uint32_t pkt1 = mem.read_u32_be(state_va + 0x00);
        const uint16_t btns1 = mem.read_u16_be(state_va + 0x04);
        const int16_t lx1 = static_cast<int16_t>(mem.read_u16_be(state_va + 0x08));
        const int16_t ly1 = static_cast<int16_t>(mem.read_u16_be(state_va + 0x0A));
        ASSERT_EQ(lx1, 32767);
        ASSERT_EQ(ly1, 32767);
        ASSERT_EQ(btns1,
                  static_cast<uint16_t>(wakfu::xbtn::kDpadUp | wakfu::xbtn::kA | wakfu::xbtn::kB |
                                        wakfu::xbtn::kX | wakfu::xbtn::kY |
                                        wakfu::xbtn::kLeftShoulder | wakfu::xbtn::kRightShoulder |
                                        wakfu::xbtn::kStart | wakfu::xbtn::kBack));

        // Release keys -> clear -> Enter & Backspace aliases + A/S negative axes + arrows
        rt.input().clear_keyboard();
        rt.input().on_key_event('A', true);
        rt.input().on_key_event('S', true);
        rt.input().on_key_event(VK_RETURN, true);
        rt.input().on_key_event(VK_BACK, true);
        rt.input().on_key_event(VK_LEFT, true);
        rt.input().on_key_event(VK_RIGHT, true);
        rt.input().on_key_event(VK_DOWN, true);

        ctx.r3.u64 = 0U;
        ctx.r4.u64 = 1U;
        ctx.r5.u64 = state_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetState);
        ASSERT_EQ(ctx.r3.u32, 0U);
        const uint32_t pkt2 = mem.read_u32_be(state_va + 0x00);
        ASSERT_TRUE(pkt2 > pkt1);
        ASSERT_EQ(static_cast<int16_t>(mem.read_u16_be(state_va + 0x08)), -32768);
        ASSERT_EQ(static_cast<int16_t>(mem.read_u16_be(state_va + 0x0A)), -32768);
        ASSERT_EQ(mem.read_u16_be(state_va + 0x04),
                  static_cast<uint16_t>(wakfu::xbtn::kA | wakfu::xbtn::kB |
                                        wakfu::xbtn::kDpadLeft | wakfu::xbtn::kDpadRight |
                                        wakfu::xbtn::kDpadDown));

        // Drain keystroke queue and verify XamInputGetKeystrokeEx for a clean VK_SPACE press/release
        while (true) {
            mem.write_u32_be(user_ptr_va, 255U);
            ctx.r3.u64 = user_ptr_va;
            ctx.r4.u64 = 0x40000001U;
            ctx.r5.u64 = ks_va;
            PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetKeystrokeEx);
            if (ctx.r3.u32 == 4306U) break;
            ASSERT_EQ(ctx.r3.u32, 0U);
        }

        rt.input().clear_keyboard();
        // Drain KEYUPs from clear_keyboard
        while (true) {
            mem.write_u32_be(user_ptr_va, 255U);
            ctx.r3.u64 = user_ptr_va;
            ctx.r4.u64 = 0x40000001U;
            ctx.r5.u64 = ks_va;
            PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetKeystrokeEx);
            if (ctx.r3.u32 == 4306U) break;
            ASSERT_EQ(ctx.r3.u32, 0U);
        }

        rt.input().on_key_event(VK_SPACE, true);
        rt.input().on_key_event(VK_SPACE, false);

        mem.write_u32_be(user_ptr_va, 255U);
        ctx.r3.u64 = user_ptr_va;
        ctx.r4.u64 = 0x40000001U;
        ctx.r5.u64 = ks_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetKeystrokeEx);
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_EQ(mem.read_u16_be(ks_va + 0x00), wakfu::xvk::kPadStart);
        ASSERT_EQ(mem.read_u16_be(ks_va + 0x04), wakfu::xvk::kKeyDown);
        ASSERT_EQ(mem.read_u32_be(user_ptr_va), 0U);

        mem.write_u32_be(user_ptr_va, 255U);
        ctx.r3.u64 = user_ptr_va;
        ctx.r4.u64 = 0x40000001U;
        ctx.r5.u64 = ks_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetKeystrokeEx);
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_EQ(mem.read_u16_be(ks_va + 0x00), wakfu::xvk::kPadStart);
        ASSERT_EQ(mem.read_u16_be(ks_va + 0x04), wakfu::xvk::kKeyUp);

        ctx.r3.u64 = user_ptr_va;
        ctx.r4.u64 = 0x40000001U;
        ctx.r5.u64 = ks_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetKeystrokeEx);
        ASSERT_EQ(ctx.r3.u32, 4306U);  // ERROR_EMPTY

        // XamInputSetState vibration on port 0
        mem.write_u16_be(vib_va + 0x00, 0x7FFFU);
        mem.write_u16_be(vib_va + 0x02, 0x3FFFU);
        ctx.r3.u64 = 0U;
        ctx.r4.u64 = 0U;
        ctx.r5.u64 = vib_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputSetState);
        ASSERT_EQ(ctx.r3.u32, 0U);
        uint16_t lv = 0, rv = 0;
        ASSERT_TRUE(rt.input().last_vibration(0U, lv, rv));
        ASSERT_EQ(lv, 0x7FFFU);
        ASSERT_EQ(rv, 0x3FFFU);

        // Synthetic hotplug on port 1
        wakfu::GuestGamepad pad1{};
        pad1.buttons = wakfu::xbtn::kY;
        pad1.left_trigger = 200;
        pad1.thumb_rx = 12345;
        rt.input().set_synthetic_pad(1U, true, pad1);
        ctx.r3.u64 = 1U;
        ctx.r4.u64 = 1U;
        ctx.r5.u64 = state_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamInputGetState);
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_EQ(mem.read_u16_be(state_va + 0x04), wakfu::xbtn::kY);
        ASSERT_EQ(mem.read_u8(state_va + 0x06), 200U);
        ASSERT_EQ(static_cast<int16_t>(mem.read_u16_be(state_va + 0x0C)), 12345);
        rt.input().clear_synthetic_pad(1U);
    }

    // ------------------------------------------------------------------------
    // PART 2: Saves & XOVERLAPPED + XamShowDeviceSelectorUI + XamContent* + XamEnumerate
    // ------------------------------------------------------------------------
    {
        const uint32_t evt_out_va = vbase + 0x6000U;
        const uint32_t dev_id_va = vbase + 0x6010U;
        const uint32_t dev_data_va = vbase + 0x6020U;
        const uint32_t ov_va = vbase + 0x6100U;
        const uint32_t root_va = vbase + 0x6200U;
        const uint32_t cdata_va = vbase + 0x6300U;
        const uint32_t disp_va = vbase + 0x6500U;
        const uint32_t enum_buf_va = vbase + 0x6600U;
        const uint32_t enum_cnt_va = vbase + 0x6900U;

        const uint32_t hevt = create_guest_event(mem, base, stack_top, evt_out_va);
        ASSERT_TRUE(hevt != 0U);
        auto sync_evt = std::dynamic_pointer_cast<wakfu::SyncObject>(rt.threads().lookup_handle(hevt));
        ASSERT_TRUE(sync_evt != nullptr);

        // XamShowDeviceSelectorUI writes *pDeviceID = 1 and signals XOVERLAPPED+0x0C, returns 997
        std::memset(mem.translate(ov_va), 0, 28);
        mem.write_u32_be(ov_va + 0x00, 997U);
        mem.write_u32_be(ov_va + 0x0C, hevt);
        mem.write_u32_be(dev_id_va, 0U);

        PPCContext ctx{};
        ctx.r1.u64 = stack_top;
        ctx.r3.u64 = 0U;
        ctx.r4.u64 = 1U;
        ctx.r5.u64 = 0U;
        ctx.r6.u64 = 0x20000ULL;
        ctx.r7.u64 = dev_id_va;
        ctx.r8.u64 = ov_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamShowDeviceSelectorUI);
        ASSERT_EQ(ctx.r3.u32, 997U);
        ASSERT_EQ(mem.read_u32_be(dev_id_va), 1U);
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x00), 0U);
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x18), 0U);
        ASSERT_TRUE(sync_evt->is_signaled());
        sync_evt->reset_event();

        // XamContentGetDeviceState & XamContentGetDeviceData
        ctx.r3.u64 = 1U;
        ctx.r4.u64 = 0U;
        PPC_CALL_INDIRECT_FUNC(kThunkXamContentGetDeviceState);
        ASSERT_EQ(ctx.r3.u32, 0U);

        ctx.r3.u64 = 1U;
        ctx.r4.u64 = dev_data_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamContentGetDeviceData);
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_EQ(mem.read_u32_be(dev_data_va + 0x00), 1U);
        ASSERT_EQ(mem.read_u32_be(dev_data_va + 0x04), 1U);
        ASSERT_TRUE(mem.read_u64_be(dev_data_va + 0x10) >= 0x20000ULL);

        // Prepare XCONTENT_DATA for "save" / "wakfu_save"
        constexpr char kRoot[] = "save";
        constexpr char kPkg[] = "wakfu_save";
        mem.write_bytes(root_va, kRoot, sizeof(kRoot));
        std::memset(mem.translate(cdata_va), 0, 312);
        mem.write_u32_be(cdata_va + 0x00, 1U);  // DeviceID
        mem.write_u32_be(cdata_va + 0x04, 1U);  // XCONTENTTYPE_SAVEDGAME
        mem.write_bytes(cdata_va + 0x108U, kPkg, sizeof(kPkg));

        // 1) OPENEXISTING before save exists -> synchronous ERROR_PATH_NOT_FOUND (3), disp != 2
        mem.write_u32_be(disp_va, 99U);
        ctx.r3.u64 = 0U;
        ctx.r4.u64 = root_va;
        ctx.r5.u64 = cdata_va;
        ctx.r6.u64 = 3U;  // XCONTENTFLAG_OPENEXISTING
        ctx.r7.u64 = disp_va;
        ctx.r8.u64 = 0U;
        ctx.r9.u64 = 0U;
        ctx.r10.u64 = 0U;
        mem.write_u32_be(stack_top + 0x54U, 0U);
        PPC_CALL_INDIRECT_FUNC(kThunkXamContentCreateEx);
        ASSERT_EQ(ctx.r3.u32, 3U);
        ASSERT_TRUE(mem.read_u32_be(disp_va) != 2U);

        // 2) CREATEALWAYS with XOVERLAPPED -> returns 997, signals +0x0C hEvent, mounts save:\
        std::memset(mem.translate(ov_va), 0, 28);
        mem.write_u32_be(ov_va + 0x00, 997U);
        mem.write_u32_be(ov_va + 0x0C, hevt);
        ctx.r3.u64 = 0U;
        ctx.r4.u64 = root_va;
        ctx.r5.u64 = cdata_va;
        ctx.r6.u64 = 2U;  // XCONTENTFLAG_CREATEALWAYS
        ctx.r7.u64 = disp_va;
        ctx.r8.u64 = 0U;
        ctx.r9.u64 = 0U;
        ctx.r10.u64 = 0U;
        mem.write_u32_be(stack_top + 0x54U, ov_va);
        PPC_CALL_INDIRECT_FUNC(kThunkXamContentCreateEx);
        ASSERT_EQ(ctx.r3.u32, 997U);
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x00), 0U);
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x18), 0U);
        ASSERT_EQ(mem.read_u32_be(disp_va), 1U);  // XCONTENT_CREATED_NEW
        ASSERT_TRUE(sync_evt->is_signaled());
        sync_evt->reset_event();
        ASSERT_TRUE(rt.vfs().is_content_root_mounted("save"));

        // 3) Write save:\savegame.txt via VFS
        uint32_t h_save = 0;
        uint32_t io_info = 0;
        ASSERT_EQ(rt.vfs().nt_open_or_create_file(
                      &h_save, 0x40000000U, "save:\\savegame.txt", 0xFFFFFFFDU, 5U, 0, &io_info),
                  0U);
        const uint8_t payload[6] = {0x07, 'W', 'A', 'K', 'F', 'U'};
        const uint32_t write_va = vbase + 0x7000U;
        mem.write_bytes(write_va, payload, sizeof(payload));
        uint32_t written = 0;
        ASSERT_EQ(rt.vfs().nt_write_file(h_save, 0, write_va, sizeof(payload), nullptr, &written), 0);
        ASSERT_EQ(written, 6U);
        ASSERT_TRUE(rt.threads().close_handle(h_save));
        ASSERT_TRUE(std::filesystem::exists(temp_saves / "wakfu_save" / "savegame.txt"));

        // 4) Close content asynchronously -> returns 997, unmounts save:\
        std::memset(mem.translate(ov_va), 0, 28);
        mem.write_u32_be(ov_va + 0x00, 997U);
        mem.write_u32_be(ov_va + 0x0C, hevt);
        ctx.r3.u64 = root_va;
        ctx.r4.u64 = ov_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamContentClose);
        ASSERT_EQ(ctx.r3.u32, 997U);
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x00), 0U);
        ASSERT_TRUE(sync_evt->is_signaled());
        sync_evt->reset_event();
        ASSERT_TRUE(!rt.vfs().is_content_root_mounted("save"));

        // 5) Re-open with OPENEXISTING -> disp == 2 (XCONTENT_OPENED_EXISTING), read back savegame.txt
        ctx.r3.u64 = 0U;
        ctx.r4.u64 = root_va;
        ctx.r5.u64 = cdata_va;
        ctx.r6.u64 = 3U;  // XCONTENTFLAG_OPENEXISTING
        ctx.r7.u64 = disp_va;
        ctx.r8.u64 = 0U;
        ctx.r9.u64 = 0U;
        ctx.r10.u64 = 0U;
        mem.write_u32_be(stack_top + 0x54U, 0U);
        PPC_CALL_INDIRECT_FUNC(kThunkXamContentCreateEx);
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_EQ(mem.read_u32_be(disp_va), 2U);

        uint32_t oa_va = 0;
        write_ansi_oa(mem, vbase + 0x7200U, "save:\\savegame.txt", oa_va);
        const uint32_t h_out_va = vbase + 0x7300U;
        const uint32_t iosb_va = vbase + 0x7310U;
        ctx.r3.u64 = h_out_va;
        ctx.r4.u64 = 0x80000000U;
        ctx.r5.u64 = oa_va;
        ctx.r6.u64 = iosb_va;
        ctx.r7.u64 = 0U;
        ctx.r8.u64 = 0x80U;
        ctx.r9.u64 = 1U;
        ctx.r10.u64 = 1U;  // FILE_OPEN
        mem.write_u32_be(stack_top + 0x54U, 0U);
        PPC_CALL_INDIRECT_FUNC(0x8262505CU);  // NtCreateFile
        ASSERT_EQ(ctx.r3.u32, 0U);
        const uint32_t h_read = mem.read_u32_be(h_out_va);
        ASSERT_TRUE(h_read != 0U);

        const uint32_t read_va = vbase + 0x7400U;
        std::memset(mem.translate(read_va), 0, 16);
        uint32_t got = 0;
        int64_t zero_off = 0;
        ASSERT_EQ(rt.vfs().nt_read_file(h_read, 0, read_va, 6U, &zero_off, &got), 0);
        ASSERT_EQ(got, 6U);
        ASSERT_TRUE(std::memcmp(mem.translate(read_va), payload, 6) == 0);
        ASSERT_TRUE(rt.threads().close_handle(h_read));

        ctx.r3.u64 = root_va;
        ctx.r4.u64 = 0U;
        PPC_CALL_INDIRECT_FUNC(kThunkXamContentClose);
        ASSERT_EQ(ctx.r3.u32, 0U);

        // 6) Content enumeration via XamEnumerate
        const uint32_t h_enum = rt.xam().create_content_enumerator(0U, 1U);
        ASSERT_TRUE(h_enum != 0U);
        mem.write_u32_be(enum_cnt_va, 0U);
        ctx.r3.u64 = h_enum;
        ctx.r4.u64 = 0U;
        ctx.r5.u64 = enum_buf_va;
        ctx.r6.u64 = 308U;
        ctx.r7.u64 = enum_cnt_va;
        ctx.r8.u64 = 0U;
        PPC_CALL_INDIRECT_FUNC(kThunkXamEnumerate);
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_EQ(mem.read_u32_be(enum_cnt_va), 1U);
        ASSERT_EQ(mem.read_u32_be(enum_buf_va + 0x00), 1U);
        ASSERT_TRUE(std::strcmp(reinterpret_cast<const char*>(mem.translate(enum_buf_va + 0x108U)),
                                "wakfu_save") == 0);

        // Second enumerate yields ERROR_NO_MORE_FILES (18)
        ctx.r3.u64 = h_enum;
        ctx.r4.u64 = 0U;
        ctx.r5.u64 = enum_buf_va;
        ctx.r6.u64 = 308U;
        ctx.r7.u64 = enum_cnt_va;
        ctx.r8.u64 = 0U;
        PPC_CALL_INDIRECT_FUNC(kThunkXamEnumerate);
        ASSERT_EQ(ctx.r3.u32, 18U);
        ASSERT_EQ(mem.read_u32_be(enum_cnt_va), 0U);
        ASSERT_TRUE(rt.threads().close_handle(h_enum));

        ctx.r3.u64 = hevt;
        PPC_CALL_INDIRECT_FUNC(kThunkNtClose);
        ASSERT_EQ(ctx.r3.u32, 0U);
    }

    // ---- Test 3: XamUserReadProfileSettings (40B layout) / WriteProfileSettings / MessageBoxUIEx ----
    {
        uint32_t pbase = 0U;
        uint32_t committed = 0x10000U;
        ASSERT_TRUE(rt.memory_manager().nt_allocate_virtual(&pbase, &committed, 0x3000U, 0x04U, 0) >= 0);

        const uint32_t stack_top = pbase + 0xE000U;
        const uint32_t hevt = create_guest_event(mem, base, stack_top, pbase + 0x100U);
        ASSERT_TRUE(hevt != 0U);
        auto sync_evt = std::dynamic_pointer_cast<wakfu::SyncObject>(rt.threads().lookup_handle(hevt));
        ASSERT_TRUE(sync_evt != nullptr);

        const uint32_t sids_va = pbase + 0x200U;
        const uint32_t cb_va = pbase + 0x210U;
        const uint32_t res_va = pbase + 0x300U;
        const uint32_t ov_va = pbase + 0x500U;
        const uint32_t write_arr_va = pbase + 0x600U;
        const uint32_t blob_va = pbase + 0x700U;
        const uint32_t msg_res_va = pbase + 0x800U;

        mem.write_u32_be(sids_va + 0x00, 0x63E83FFFU);  // XPROFILE_TITLE_SPECIFIC1
        mem.write_u32_be(sids_va + 0x04, 0x63E83FFEU);  // XPROFILE_TITLE_SPECIFIC2

        // 1) Sizing pass with results_va == 0 -> returns 122 (ERROR_INSUFFICIENT_BUFFER) and needed == 88 (8 + 2 * 40)
        mem.write_u32_be(cb_va, 0U);
        PPCContext ctx{};
        ctx.r1.u64 = stack_top;
        ctx.r3.u64 = 0x584109AAU;
        ctx.r4.u64 = 0U;
        ctx.r5.u64 = 0U;
        ctx.r6.u64 = 0U;
        ctx.r7.u64 = 2U;
        ctx.r8.u64 = sids_va;
        ctx.r9.u64 = cb_va;
        ctx.r10.u64 = 0U;
        mem.write_u32_be(stack_top + 0x54U, 0U);
        PPC_CALL_INDIRECT_FUNC(kThunkXamUserReadProfileSettings);
        ASSERT_EQ(ctx.r3.u32, 122U);
        ASSERT_EQ(mem.read_u32_be(cb_va), 88U);

        // 2) Read pass with 88-byte buffer -> 2 unset entries (source=0, pbData=0 at +36 and +76)
        std::memset(mem.translate(res_va), 0xCC, 128);
        ctx.r3.u64 = 0x584109AAU;
        ctx.r4.u64 = 0U;
        ctx.r5.u64 = 0U;
        ctx.r6.u64 = 0U;
        ctx.r7.u64 = 2U;
        ctx.r8.u64 = sids_va;
        ctx.r9.u64 = cb_va;
        ctx.r10.u64 = res_va;
        mem.write_u32_be(stack_top + 0x54U, 0U);
        PPC_CALL_INDIRECT_FUNC(kThunkXamUserReadProfileSettings);
        ASSERT_EQ(ctx.r3.u32, 0U);
        ASSERT_EQ(mem.read_u32_be(cb_va), 88U);
        ASSERT_EQ(mem.read_u32_be(res_va + 0x00), 2U);
        const uint32_t arr_va = mem.read_u32_be(res_va + 0x04);
        ASSERT_EQ(arr_va, res_va + 8U);
        ASSERT_EQ(mem.read_u32_be(arr_va + 0x00), 0U);
        ASSERT_EQ(mem.read_u32_be(arr_va + 0x10), 0x63E83FFFU);
        ASSERT_EQ(mem.read_u32_be(arr_va + 36U), 0U);  // Guards against old 0x01000000 corruption
        ASSERT_EQ(mem.read_u32_be(arr_va + 40U + 0x00), 0U);
        ASSERT_EQ(mem.read_u32_be(arr_va + 40U + 0x10), 0x63E83FFEU);
        ASSERT_EQ(mem.read_u32_be(arr_va + 76U), 0U);

        // 3) Write 40B binary profile setting via XamUserWriteProfileSettings and read it back
        std::memset(mem.translate(write_arr_va), 0, 40);
        mem.write_u32_be(write_arr_va + 0x00, 2U);
        mem.write_u32_be(write_arr_va + 0x08, 0U);
        mem.write_u32_be(write_arr_va + 0x10, 0x63E83FFFU);
        mem.write_u8(write_arr_va + 0x18, 6U);  // XUSER_DATA_TYPE_BINARY
        mem.write_u32_be(write_arr_va + 0x20, 2U);
        mem.write_u32_be(write_arr_va + 0x24, blob_va);
        mem.write_u8(blob_va + 0, 80U);
        mem.write_u8(blob_va + 1, 60U);

        std::memset(mem.translate(ov_va), 0, 28);
        mem.write_u32_be(ov_va + 0x00, 997U);
        mem.write_u32_be(ov_va + 0x0C, hevt);
        ctx.r3.u64 = 0U;
        ctx.r4.u64 = 0U;
        ctx.r5.u64 = 1U;
        ctx.r6.u64 = write_arr_va;
        ctx.r7.u64 = ov_va;
        PPC_CALL_INDIRECT_FUNC(kThunkXamUserWriteProfileSettings);
        ASSERT_EQ(ctx.r3.u32, 997U);
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x00), 0U);
        ASSERT_TRUE(sync_evt->is_signaled());
        sync_evt->reset_event();

        // Sizing pass now expects 8 + 80 + 8 = 96
        mem.write_u32_be(cb_va, 0U);
        ctx.r3.u64 = 0x584109AAU;
        ctx.r4.u64 = 0U;
        ctx.r5.u64 = 0U;
        ctx.r6.u64 = 0U;
        ctx.r7.u64 = 2U;
        ctx.r8.u64 = sids_va;
        ctx.r9.u64 = cb_va;
        ctx.r10.u64 = 0U;
        mem.write_u32_be(stack_top + 0x54U, 0U);
        PPC_CALL_INDIRECT_FUNC(kThunkXamUserReadProfileSettings);
        ASSERT_EQ(ctx.r3.u32, 122U);
        ASSERT_EQ(mem.read_u32_be(cb_va), 96U);

        // Overlapped read pass with 96B buffer returns stored blob
        std::memset(mem.translate(ov_va), 0, 28);
        mem.write_u32_be(ov_va + 0x00, 997U);
        mem.write_u32_be(ov_va + 0x0C, hevt);
        ctx.r3.u64 = 0x584109AAU;
        ctx.r4.u64 = 0U;
        ctx.r5.u64 = 0U;
        ctx.r6.u64 = 0U;
        ctx.r7.u64 = 2U;
        ctx.r8.u64 = sids_va;
        ctx.r9.u64 = cb_va;
        ctx.r10.u64 = res_va;
        mem.write_u32_be(stack_top + 0x54U, ov_va);
        PPC_CALL_INDIRECT_FUNC(kThunkXamUserReadProfileSettings);
        ASSERT_EQ(ctx.r3.u32, 997U);
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x00), 0U);
        ASSERT_TRUE(sync_evt->is_signaled());
        sync_evt->reset_event();
        ASSERT_EQ(mem.read_u32_be(arr_va + 0x00), 2U);  // XSOURCE_TITLE
        ASSERT_EQ(mem.read_u8(arr_va + 0x18), 6U);      // XUSER_DATA_TYPE_BINARY
        ASSERT_EQ(mem.read_u32_be(arr_va + 0x20), 2U);  // cbData
        const uint32_t out_pb = mem.read_u32_be(arr_va + 0x24);
        ASSERT_TRUE(out_pb >= res_va + 88U && out_pb + 2U <= res_va + 96U);
        ASSERT_EQ(mem.read_u8(out_pb + 0), 80U);
        ASSERT_EQ(mem.read_u8(out_pb + 1), 60U);
        ASSERT_EQ(mem.read_u32_be(arr_va + 40U + 0x00), 0U);
        ASSERT_EQ(mem.read_u32_be(arr_va + 76U), 0U);

        // 4) XamShowMessageBoxUIEx sets *pResult = 0 and completes overlapped
        std::memset(mem.translate(ov_va), 0, 28);
        mem.write_u32_be(ov_va + 0x00, 997U);
        mem.write_u32_be(ov_va + 0x0C, hevt);
        mem.write_u32_be(msg_res_va, 99U);
        ctx.r1.u64 = stack_top;
        ctx.r3.u64 = 0U;
        mem.write_u32_be(stack_top + 0x54U, msg_res_va);
        mem.write_u32_be(stack_top + 0x5CU, ov_va);
        PPC_CALL_INDIRECT_FUNC(kThunkXamShowMessageBoxUIEx);
        ASSERT_EQ(ctx.r3.u32, 997U);
        ASSERT_EQ(mem.read_u32_be(msg_res_va), 0U);
        ASSERT_EQ(mem.read_u32_be(ov_va + 0x00), 0U);
        ASSERT_TRUE(sync_evt->is_signaled());

        ctx.r3.u64 = hevt;
        PPC_CALL_INDIRECT_FUNC(kThunkNtClose);
        ASSERT_EQ(ctx.r3.u32, 0U);
    }

    wakfu::ThreadManager::set_current_slot(nullptr);
    rt.shutdown();
    std::filesystem::remove_all(temp_saves, ec);
    std::printf("[PASS] unit_input_and_saves OK\n");
    return 0;
}
