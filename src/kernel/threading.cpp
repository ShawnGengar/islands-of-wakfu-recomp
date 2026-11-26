#include "kernel/threading.h"

#include "gpu/vd_headless.h"
#include "kernel/import_stubs.h"
#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

namespace wakfu {

namespace {

constexpr uint32_t kStatusSuccess = 0x00000000U;
constexpr uint32_t kStatusTimeout = 0x00000102U;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008U;
constexpr uint32_t kStatusInvalidParameter = 0xC000000DU;
constexpr uint32_t kStatusSemaphoreLimitExceeded = 0xC0000047U;

uint64_t read_tsc() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    return __rdtsc();
#else
    return 0;
#endif
}

// Convert Xbox 360 LARGE_INTEGER timeout pointer (BE 64-bit, 100ns units)
// into relative milliseconds/microseconds for waiting:
// returns <0 for infinite wait, 0 for poll, >0 for finite 100ns ticks.
int64_t decode_timeout_100ns(const GuestMemory& mem, uint32_t timeout_ptr) {
    if (timeout_ptr == 0 || !mem.is_committed(timeout_ptr, 8)) {
        return -1;  // infinite
    }
    const int64_t raw = static_cast<int64_t>(mem.read_u64_be(timeout_ptr));
    if (raw == 0) {
        return 0;  // poll
    }
    if (raw < 0) {
        // Negative = relative in 100ns ticks
        return (raw == INT64_MIN) ? INT64_MAX : -raw;
    }
    // Positive = absolute FILETIME in 100ns ticks
    const uint64_t now = ThreadManager::current_filetime_100ns();
    if (static_cast<uint64_t>(raw) <= now) {
        return 0;
    }
    return static_cast<int64_t>(static_cast<uint64_t>(raw) - now);
}

ThreadManager& tm() {
    return Runtime::instance()->threads();
}

GuestMemory& gm() {
    return Runtime::instance()->memory();
}

[[noreturn]] void throw_for_shutdown() {
    const uint32_t code = Runtime::instance() ? Runtime::instance()->process_exit_code() : 0U;
    if (auto* slot = ThreadManager::current_slot(); slot && slot->is_main_thread) {
        throw GuestProcessExit(code);
    }
    throw GuestThreadExit(0);
}

void sync_cs_guest_fields(GuestMemory& mem, uint32_t cs_va, int32_t lock_count, int32_t recursion, uint32_t owner) {
    if (cs_va != 0 && mem.is_committed(cs_va, 28)) {
        mem.write_u32_be(cs_va + 0x04, static_cast<uint32_t>(lock_count));
        mem.write_u32_be(cs_va + 0x08, static_cast<uint32_t>(recursion));
        mem.write_u32_be(cs_va + 0x0C, owner);
    }
}

void hook_ExCreateThread(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    const uint32_t handle_ptr = ctx.r3.u32;
    const uint32_t stack_size = ctx.r4.u32;
    const uint32_t tid_ptr = ctx.r5.u32;
    const uint32_t startup_va = ctx.r6.u32;
    const uint32_t start_va = ctx.r7.u32;
    const uint32_t param_va = ctx.r8.u32;
    const uint32_t flags = ctx.r9.u32;

    uint32_t handle = 0;
    uint32_t tid = 0;
    if (!tm().create_guest_thread(stack_size, startup_va, start_va, param_va, flags,
                                  &handle, &tid, false)) {
        ctx.r3.u64 = 0xC0000017U;
        return;
    }
    if (handle_ptr != 0) {
        mem.write_u32_be(handle_ptr, handle);
    }
    if (tid_ptr != 0) {
        mem.write_u32_be(tid_ptr, tid);
    }
    ctx.r3.u64 = kStatusSuccess;
}

void hook_ExTerminateThread(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t code = ctx.r3.u32;
    if (auto* slot = ThreadManager::current_slot(); slot && slot->is_main_thread) {
        throw GuestProcessExit(code);
    }
    throw GuestThreadExit(code);
}

void hook_HalReturnToFirmware(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    log::info("Guest called HalReturnToFirmware(routine=%u)", ctx.r3.u32);
    Runtime::instance()->request_shutdown(0);
    throw GuestProcessExit(0);
}

void hook_KeBugCheck(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    log::error("KeBugCheck(code=0x%08X)", ctx.r3.u32);
    Runtime::instance()->request_shutdown(1);
    throw GuestProcessExit(1);
}

void hook_KeBugCheckEx(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    log::error("KeBugCheckEx(code=0x%08X, p1=0x%08X, p2=0x%08X, p3=0x%08X, p4=0x%08X)",
               ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    Runtime::instance()->request_shutdown(1);
    throw GuestProcessExit(1);
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

void high_res_sleep_100ns(int64_t ticks_100ns) {
    if (ticks_100ns <= 0) {
        std::this_thread::yield();
        return;
    }
    thread_local struct TimerHolder {
        HANDLE handle = nullptr;
        TimerHolder() {
            handle = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!handle) {
                handle = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
        }
        ~TimerHolder() {
            if (handle) CloseHandle(handle);
        }
    } tl_timer;

    if (tl_timer.handle) {
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<int64_t>(ticks_100ns, 1000LL);
        SetWaitableTimer(tl_timer.handle, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(tl_timer.handle, 10);
    } else {
        const DWORD ms = static_cast<DWORD>(std::max<int64_t>(1LL, ticks_100ns / 10000LL));
        Sleep(ms);
    }
}

void hook_KeDelayExecutionThread(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    if (Runtime::instance()->is_shutting_down()) {
        throw_for_shutdown();
    }
    const int64_t ticks_100ns = decode_timeout_100ns(gm(), ctx.r5.u32);
    if (ticks_100ns <= 0) {
        std::this_thread::yield();
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    const int64_t total_100ns = std::min<int64_t>(ticks_100ns, 50000000LL);
    int64_t remaining = total_100ns;
    while (remaining > 0) {
        if (Runtime::instance()->is_shutting_down()) {
            throw_for_shutdown();
        }
        const int64_t slice = std::min<int64_t>(remaining, 50000LL);  // up to 5 ms slices
        high_res_sleep_100ns(slice);
        remaining -= slice;
    }
    ctx.r3.u64 = kStatusSuccess;
}

void hook_KeQueryPerformanceFrequency(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = tm().rdtsc_frequency();
}

void hook_KeQuerySystemTime(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    const uint64_t now = ThreadManager::current_filetime_100ns();
    if (ctx.r3.u32 != 0) {
        mem.write_u64_be(ctx.r3.u32, now);
    }
    KernelGlobals::update_timestamp_bundle(mem);
    ctx.r3.u64 = 0;
}

void hook_KeGetCurrentProcessType(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 1U;  // PROC_USER (title)
}

void hook_KeSetAffinityThread(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 1U;
}

void hook_KeQueryBasePriorityThread(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

void hook_KeSetBasePriorityThread(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

void hook_KeLockL2(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t addr = ctx.r4.u32;
    const uint32_t size = ctx.r5.u32;
    if (addr >= MemoryManager::kL2LockBase && size > 0U &&
        static_cast<uint64_t>(addr) + size <= MemoryManager::kMmioBase) {
        auto& mem = gm();
        if (!mem.is_committed(addr, size)) {
            mem.commit(addr, size, PAGE_READWRITE);
        }
    }
    ctx.r3.u64 = 1U;
}

void hook_KeUnlockL2(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

void hook_KeInitializeDpc(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    const uint32_t dpc_va = ctx.r3.u32;
    const uint32_t routine_va = ctx.r4.u32;
    const uint32_t context_va = ctx.r5.u32;
    if (dpc_va != 0 && mem.is_committed(dpc_va, 28)) {
        std::memset(mem.translate(dpc_va), 0, 28);
        mem.write_u32_be(dpc_va + 0x0C, routine_va);
        mem.write_u32_be(dpc_va + 0x10, context_va);
    }
    ctx.r3.u64 = 0;
}

void hook_KeInsertQueueDpc(PPCContext& __restrict ctx, uint8_t* base) {
    auto& mem = gm();
    const uint32_t dpc_va = ctx.r3.u32;
    const uint32_t arg1 = ctx.r4.u32;
    const uint32_t arg2 = ctx.r5.u32;
    if (dpc_va == 0 || !mem.is_committed(dpc_va, 20)) {
        ctx.r3.u64 = 0;
        return;
    }
    const uint32_t routine_va = mem.read_u32_be(dpc_va + 0x0C);
    const uint32_t deferred_ctx = mem.read_u32_be(dpc_va + 0x10);
    if (routine_va != 0) {
        if (PPCFunc* fn = Runtime::instance()->function_table().lookup(routine_va)) {
            PPCContext dpc_ctx{};
            dpc_ctx.fpscr.loadFromHost();
            dpc_ctx.r1.u64 = (ctx.r1.u32 - 512U) & ~0xFU;
            dpc_ctx.r13 = ctx.r13;
            dpc_ctx.r3.u64 = dpc_va;
            dpc_ctx.r4.u64 = deferred_ctx;
            dpc_ctx.r5.u64 = arg1;
            dpc_ctx.r6.u64 = arg2;
            fn(dpc_ctx, base);
        }
    }
    ctx.r3.u64 = 1U;
}

void hook_KfAcquireSpinLock(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    tm().acquire_spinlock(ctx.r3.u32);
    ctx.r3.u64 = 0;  // previous IRQL
}

void hook_KfReleaseSpinLock(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    tm().release_spinlock(ctx.r3.u32);
    ctx.r3.u64 = 0;
}

void hook_KeSetEvent(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto sync = tm().get_or_create_dispatcher(ctx.r3.u32);
    const int32_t prev = sync->set_event();
    tm().sync_dispatcher_header_to_guest(ctx.r3.u32, sync->signal_state());
    ctx.r3.u64 = static_cast<uint32_t>(prev);
}

void hook_KeResetEvent(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto sync = tm().get_or_create_dispatcher(ctx.r3.u32);
    const int32_t prev = sync->reset_event();
    tm().sync_dispatcher_header_to_guest(ctx.r3.u32, sync->signal_state());
    ctx.r3.u64 = static_cast<uint32_t>(prev);
}

void hook_KeWaitForSingleObject(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t obj_va = ctx.r3.u32;
    const int64_t timeout = decode_timeout_100ns(gm(), ctx.r7.u32);
    auto sync = tm().resolve_waitable(obj_va, false);
    if (!sync) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (timeout != 0 && !sync->is_signaled() && Runtime::instance()) {
        Runtime::instance()->vd().on_fence_submit_hint();
    }
    const int32_t st = sync->wait(timeout);
    tm().sync_dispatcher_header_to_guest(obj_va, sync->signal_state());
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

void hook_KeWaitForMultipleObjects(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    const uint32_t count = ctx.r3.u32;
    const uint32_t objs_ptr = ctx.r4.u32;
    const uint32_t wait_type = ctx.r5.u32;  // 0=WaitAll, 1=WaitAny
    const uint32_t timeout_ptr = mem.read_u32_be(ctx.r1.u32 + 0x54U);  // or r9 if 7 args
    // Check both ABI slot: KeWaitForMultipleObjects(r3=Count, r4=Objects[], r5=WaitType,
    // r6=WaitReason, r7=WaitMode, r8=Alertable, r9=Timeout, r10=WaitBlockArray)
    const int64_t timeout = decode_timeout_100ns(mem, ctx.r9.u32 ? ctx.r9.u32 : timeout_ptr);

    if (count == 0 || count > 64 || objs_ptr == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    std::vector<uint32_t> obj_vas(count);
    std::vector<std::shared_ptr<SyncObject>> objs;
    objs.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        obj_vas[i] = mem.read_u32_be(objs_ptr + i * 4U);
        auto obj = tm().resolve_waitable(obj_vas[i], false);
        if (!obj) {
            ctx.r3.u64 = kStatusInvalidParameter;
            return;
        }
        objs.push_back(std::move(obj));
    }
    const int32_t st = SyncObject::wait_multiple(objs, wait_type == 0, timeout);
    for (uint32_t i = 0; i < count; ++i) {
        tm().sync_dispatcher_header_to_guest(obj_vas[i], objs[i]->signal_state());
    }
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

void hook_NtCreateEvent(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    const uint32_t handle_out = ctx.r3.u32;
    const uint32_t event_type = ctx.r5.u32;  // 0=Notification(manual), 1=Synchronization(auto)
    const uint32_t init_state = ctx.r6.u32;
    if (handle_out == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    auto evt = std::make_shared<SyncObject>(
        KernelObject::Type::Event, event_type == 0, init_state ? 1 : 0, 1);
    const uint32_t h = tm().allocate_handle(std::move(evt));
    mem.write_u32_be(handle_out, h);
    ctx.r3.u64 = kStatusSuccess;
}

void hook_NtSetEvent(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    auto obj = std::dynamic_pointer_cast<SyncObject>(tm().lookup_handle(ctx.r3.u32));
    if (!obj) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    const int32_t prev = obj->set_event();
    if (ctx.r4.u32 != 0) {
        mem.write_u32_be(ctx.r4.u32, static_cast<uint32_t>(prev));
    }
    ctx.r3.u64 = kStatusSuccess;
}

void hook_NtClearEvent(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto obj = std::dynamic_pointer_cast<SyncObject>(tm().lookup_handle(ctx.r3.u32));
    if (!obj) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    obj->reset_event();
    ctx.r3.u64 = kStatusSuccess;
}

void hook_NtCreateSemaphore(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    const uint32_t handle_out = ctx.r3.u32;
    const int32_t init_count = ctx.r5.s32;
    const int32_t max_count = ctx.r6.s32;
    if (handle_out == 0 || max_count <= 0 || init_count < 0 || init_count > max_count) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    auto sem = std::make_shared<SyncObject>(
        KernelObject::Type::Semaphore, false, init_count, max_count);
    mem.write_u32_be(handle_out, tm().allocate_handle(std::move(sem)));
    ctx.r3.u64 = kStatusSuccess;
}

void hook_NtReleaseSemaphore(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    auto obj = std::dynamic_pointer_cast<SyncObject>(tm().lookup_handle(ctx.r3.u32));
    if (!obj || obj->type() != KernelObject::Type::Semaphore) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    int32_t prev = 0;
    const int32_t st = obj->release_semaphore(ctx.r4.s32, &prev);
    if (st >= 0 && ctx.r5.u32 != 0) {
        mem.write_u32_be(ctx.r5.u32, static_cast<uint32_t>(prev));
    }
    ctx.r3.u64 = static_cast<uint32_t>(st);
}

void hook_NtWaitForSingleObjectEx(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto sync = tm().resolve_waitable(ctx.r3.u32, true);
    if (!sync) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    const int64_t timeout = decode_timeout_100ns(gm(), ctx.r6.u32);
    if (timeout != 0 && !sync->is_signaled() && Runtime::instance()) {
        Runtime::instance()->vd().on_fence_submit_hint();
    }
    ctx.r3.u64 = static_cast<uint32_t>(sync->wait(timeout));
}

void hook_NtWaitForMultipleObjectsEx(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    const uint32_t count = ctx.r3.u32;
    const uint32_t handles_ptr = ctx.r4.u32;
    const uint32_t wait_type = ctx.r5.u32;
    const int64_t timeout = decode_timeout_100ns(mem, ctx.r8.u32);
    if (count == 0 || count > 64 || handles_ptr == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    std::vector<std::shared_ptr<SyncObject>> objs;
    objs.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t h = mem.read_u32_be(handles_ptr + i * 4U);
        auto obj = tm().resolve_waitable(h, true);
        if (!obj) {
            ctx.r3.u64 = kStatusInvalidHandle;
            return;
        }
        objs.push_back(std::move(obj));
    }
    ctx.r3.u64 = static_cast<uint32_t>(
        SyncObject::wait_multiple(objs, wait_type == 0, timeout));
}

void hook_NtResumeThread(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t prev = tm().resume_thread(ctx.r3.u32);
    if (ctx.r4.u32 != 0) {
        gm().write_u32_be(ctx.r4.u32, prev);
    }
    ctx.r3.u64 = (prev == UINT32_MAX) ? kStatusInvalidHandle : kStatusSuccess;
}

void hook_NtSuspendThread(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t prev = tm().suspend_thread(ctx.r3.u32);
    if (ctx.r4.u32 != 0) {
        gm().write_u32_be(ctx.r4.u32, prev);
    }
    ctx.r3.u64 = (prev == UINT32_MAX) ? kStatusInvalidHandle : kStatusSuccess;
}

void hook_NtClose(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = tm().close_handle(ctx.r3.u32) ? kStatusSuccess : kStatusInvalidHandle;
}

void hook_NtDuplicateObject(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = gm();
    const uint32_t src_h = ctx.r3.u32;
    const uint32_t dst_ptr = ctx.r4.u32;
    auto obj = tm().lookup_handle(src_h);
    if (!obj || dst_ptr == 0) {
        ctx.r3.u64 = obj ? kStatusInvalidParameter : kStatusInvalidHandle;
        return;
    }
    mem.write_u32_be(dst_ptr, tm().allocate_handle(std::move(obj)));
    ctx.r3.u64 = kStatusSuccess;
}

void hook_ObReferenceObjectByHandle(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t handle = ctx.r3.u32;
    const uint32_t out_obj_ptr = ctx.r5.u32;
    auto obj = tm().lookup_handle(handle);
    if (!obj) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    if (out_obj_ptr != 0) {
        // Store synthetic or handle-backed object token
        gm().write_u32_be(out_obj_ptr, handle);
    }
    ctx.r3.u64 = kStatusSuccess;
}

void hook_ObDereferenceObject(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void hook_KeTlsAlloc(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = tm().tls_alloc();
}

void hook_KeTlsFree(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = tm().tls_free(ctx.r3.u32) ? 1ULL : 0ULL;
}

void hook_KeTlsGetValue(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = tm().tls_get(ctx.r3.u32);
}

void hook_KeTlsSetValue(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = tm().tls_set(ctx.r3.u32, ctx.r4.u32) ? 1ULL : 0ULL;
}

void hook_RtlInitializeCriticalSection(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t cs_va = ctx.r3.u32;
    (void)tm().get_or_create_critsec(cs_va);
    if (cs_va != 0 && gm().is_committed(cs_va, 28)) {
        std::memset(gm().translate(cs_va), 0, 28);
        sync_cs_guest_fields(gm(), cs_va, -1, 0, 0);
    }
    ctx.r3.u64 = kStatusSuccess;
}

void hook_RtlInitializeCriticalSectionAndSpinCount(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    hook_RtlInitializeCriticalSection(ctx, nullptr);
    ctx.r3.u64 = kStatusSuccess;
}

void hook_RtlEnterCriticalSection(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t cs_va = ctx.r3.u32;
    if (cs_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    auto& mu = tm().get_or_create_critsec(cs_va);
    while (!mu.try_lock_for(std::chrono::milliseconds(5))) {
        if (Runtime::instance() && Runtime::instance()->is_shutting_down()) {
            throw_for_shutdown();
        }
    }
    ctx.r3.u64 = kStatusSuccess;
}

void hook_RtlTryEnterCriticalSection(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t cs_va = ctx.r3.u32;
    if (cs_va == 0) {
        ctx.r3.u64 = 0;
        return;
    }
    auto& mu = tm().get_or_create_critsec(cs_va);
    ctx.r3.u64 = mu.try_lock() ? 1ULL : 0ULL;
}

void hook_RtlLeaveCriticalSection(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    const uint32_t cs_va = ctx.r3.u32;
    if (cs_va == 0) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    auto& mu = tm().get_or_create_critsec(cs_va);
    mu.unlock();
    ctx.r3.u64 = kStatusSuccess;
}

void hook_noop_zero(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

}  // namespace

thread_local ThreadRuntimeSlot* ThreadManager::tls_current_slot_ = nullptr;

// ---------------- SyncObject ----------------

SyncObject::SyncObject(Type type, bool manual_reset, int32_t initial_state, int32_t max_count)
    : KernelObject(type),
      win_event_(CreateEventW(nullptr, FALSE, initial_state > 0 ? TRUE : FALSE, nullptr)),
      manual_reset_(manual_reset),
      state_(initial_state),
      max_count_(max_count) {}

SyncObject::~SyncObject() {
    if (win_event_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(win_event_));
        win_event_ = nullptr;
    }
}

bool SyncObject::is_signaled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ > 0;
}

bool SyncObject::try_acquire() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ <= 0) {
        return false;
    }
    if (type() == Type::Event) {
        if (!manual_reset_) {
            state_ = 0;
        }
    } else if (type() == Type::Semaphore || type() == Type::Mutant) {
        --state_;
    }
    if (state_ <= 0 && win_event_ != nullptr) {
        ResetEvent(static_cast<HANDLE>(win_event_));
    }
    return true;
}

int32_t SyncObject::set_event() {
    int32_t prev = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        prev = state_;
        state_ = 1;
        if (win_event_ != nullptr) {
            SetEvent(static_cast<HANDLE>(win_event_));
        }
    }
    if (manual_reset_) {
        cv_.notify_all();
    } else {
        cv_.notify_one();
    }
    return prev;
}

int32_t SyncObject::reset_event() {
    std::lock_guard<std::mutex> lock(mutex_);
    const int32_t prev = state_;
    state_ = 0;
    if (win_event_ != nullptr) {
        ResetEvent(static_cast<HANDLE>(win_event_));
    }
    return prev;
}

int32_t SyncObject::pulse_event() {
    int32_t prev = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        prev = state_;
        state_ = 1;
        if (win_event_ != nullptr) {
            SetEvent(static_cast<HANDLE>(win_event_));
        }
    }
    cv_.notify_all();
    std::this_thread::yield();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = 0;
        if (win_event_ != nullptr) {
            ResetEvent(static_cast<HANDLE>(win_event_));
        }
    }
    return prev;
}

int32_t SyncObject::release_semaphore(int32_t count, int32_t* prev_count) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (prev_count) {
            *prev_count = state_;
        }
        if (count <= 0 || state_ + count > max_count_) {
            return static_cast<int32_t>(kStatusSemaphoreLimitExceeded);
        }
        state_ += count;
        if (win_event_ != nullptr) {
            SetEvent(static_cast<HANDLE>(win_event_));
        }
    }
    cv_.notify_all();
    return static_cast<int32_t>(kStatusSuccess);
}

int32_t SyncObject::release_mutant(int32_t* prev_count) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (prev_count) {
            *prev_count = state_;
        }
        state_ = 1;
        if (win_event_ != nullptr) {
            SetEvent(static_cast<HANDLE>(win_event_));
        }
    }
    cv_.notify_one();
    return static_cast<int32_t>(kStatusSuccess);
}

void SyncObject::signal_thread_exit() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = 1;
        if (win_event_ != nullptr) {
            SetEvent(static_cast<HANDLE>(win_event_));
        }
    }
    cv_.notify_all();
}

void SyncObject::notify_all() {
    if (win_event_ != nullptr) {
        SetEvent(static_cast<HANDLE>(win_event_));
    }
    cv_.notify_all();
}

int32_t SyncObject::signal_state() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

int32_t SyncObject::wait(int64_t timeout_100ns) {
    if (timeout_100ns == 0) {
        return try_acquire() ? static_cast<int32_t>(kStatusSuccess)
                             : static_cast<int32_t>(kStatusTimeout);
    }

    thread_local struct WaitTimerHolder {
        HANDLE handle = nullptr;
        WaitTimerHolder() {
            handle = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!handle) {
                handle = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
        }
        ~WaitTimerHolder() {
            if (handle) CloseHandle(handle);
        }
    } tl_wait_timer;

    const auto start = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        if (state_ > 0) {
            if (type() == Type::Event) {
                if (!manual_reset_) {
                    state_ = 0;
                }
            } else if (type() == Type::Semaphore || type() == Type::Mutant) {
                --state_;
            }
            if (state_ > 0 && win_event_ != nullptr) {
                SetEvent(static_cast<HANDLE>(win_event_));
            }
            return static_cast<int32_t>(kStatusSuccess);
        }
        if (Runtime::instance() && Runtime::instance()->is_shutting_down()) {
            lock.unlock();
            throw_for_shutdown();
        }
        int64_t slice_100ns = 50000LL;
        if (timeout_100ns > 0) {
            const auto elapsed_100ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count() /
                100;
            if (elapsed_100ns >= timeout_100ns) {
                return static_cast<int32_t>(kStatusTimeout);
            }
            slice_100ns = std::min<int64_t>(timeout_100ns - elapsed_100ns, 50000LL);
        }
        lock.unlock();
        if (win_event_ != nullptr && timeout_100ns > 0 && tl_wait_timer.handle != nullptr) {
            LARGE_INTEGER due{};
            due.QuadPart = -std::max<int64_t>(slice_100ns, 500LL);
            SetWaitableTimer(tl_wait_timer.handle, &due, 0, nullptr, nullptr, FALSE);
            HANDLE hdls[2] = {static_cast<HANDLE>(win_event_), tl_wait_timer.handle};
            WaitForMultipleObjects(2, hdls, FALSE, 10);
        } else if (win_event_ != nullptr) {
            WaitForSingleObject(static_cast<HANDLE>(win_event_), 5);
        } else {
            high_res_sleep_100ns(slice_100ns);
        }
        lock.lock();
    }
}

int32_t SyncObject::wait_multiple(const std::vector<std::shared_ptr<SyncObject>>& objects,
                                  bool wait_all,
                                  int64_t timeout_100ns) {
    const auto start = std::chrono::steady_clock::now();
    while (true) {
        if (!wait_all) {
            for (size_t i = 0; i < objects.size(); ++i) {
                if (objects[i]->try_acquire()) {
                    return static_cast<int32_t>(i);  // STATUS_WAIT_0 + i
                }
            }
        } else {
            bool all_ready = true;
            for (const auto& obj : objects) {
                if (!obj->is_signaled()) {
                    all_ready = false;
                    break;
                }
            }
            if (all_ready) {
                bool acquired_all = true;
                for (const auto& obj : objects) {
                    if (!obj->try_acquire()) {
                        acquired_all = false;
                        break;
                    }
                }
                if (acquired_all) {
                    return static_cast<int32_t>(kStatusSuccess);
                }
            }
        }

        if (timeout_100ns == 0) {
            return static_cast<int32_t>(kStatusTimeout);
        }
        if (Runtime::instance() && Runtime::instance()->is_shutting_down()) {
            throw_for_shutdown();
        }
        if (timeout_100ns > 0) {
            const auto elapsed_100ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count() /
                100;
            if (elapsed_100ns >= timeout_100ns) {
                return static_cast<int32_t>(kStatusTimeout);
            }
        }
        high_res_sleep_100ns(10000LL);
    }
}

// ---------------- ThreadManager ----------------

ThreadManager::ThreadManager(GuestMemory& mem, MemoryManager& mm, FunctionTable& fn_table)
    : mem_(mem), mm_(mm), fn_table_(fn_table) {}

ThreadManager::~ThreadManager() {
    join_all_workers();
}

bool ThreadManager::initialize() {
    calibrate_rdtsc();
    // Reserve TLS slots 0..1? No, start dynamic TLS from 0; KeTlsAlloc finds first unused.
    std::fill(tls_used_.begin(), tls_used_.end(), false);
    return true;
}

void ThreadManager::register_hooks() {
    ImportHooks::register_xboxkrnl(13, &hook_ExCreateThread);
    ImportHooks::register_xboxkrnl(21, &hook_noop_zero);
    ImportHooks::register_xboxkrnl(25, &hook_ExTerminateThread);
    ImportHooks::register_xboxkrnl(40, &hook_HalReturnToFirmware);
    ImportHooks::register_xboxkrnl(77, &hook_KfAcquireSpinLock);
    ImportHooks::register_xboxkrnl(82, &hook_KeBugCheck);
    ImportHooks::register_xboxkrnl(83, &hook_KeBugCheckEx);
    ImportHooks::register_xboxkrnl(90, &hook_KeDelayExecutionThread);
    ImportHooks::register_xboxkrnl(93, &hook_noop_zero);
    ImportHooks::register_xboxkrnl(95, &hook_noop_zero);
    ImportHooks::register_xboxkrnl(102, &hook_KeGetCurrentProcessType);
    ImportHooks::register_xboxkrnl(107, &hook_KeLockL2);
    ImportHooks::register_xboxkrnl(108, &hook_KeUnlockL2);
    ImportHooks::register_xboxkrnl(111, &hook_KeInitializeDpc);
    ImportHooks::register_xboxkrnl(123, &hook_KeInsertQueueDpc);
    ImportHooks::register_xboxkrnl(125, &hook_noop_zero);
    ImportHooks::register_xboxkrnl(129, &hook_KeQueryBasePriorityThread);
    ImportHooks::register_xboxkrnl(131, &hook_KeQueryPerformanceFrequency);
    ImportHooks::register_xboxkrnl(132, &hook_KeQuerySystemTime);
    ImportHooks::register_xboxkrnl(137, &hook_KfReleaseSpinLock);
    ImportHooks::register_xboxkrnl(143, &hook_KeResetEvent);
    ImportHooks::register_xboxkrnl(151, &hook_KeSetAffinityThread);
    ImportHooks::register_xboxkrnl(153, &hook_KeSetBasePriorityThread);
    ImportHooks::register_xboxkrnl(154, &hook_noop_zero);
    ImportHooks::register_xboxkrnl(157, &hook_KeSetEvent);
    ImportHooks::register_xboxkrnl(175, &hook_KeWaitForMultipleObjects);
    ImportHooks::register_xboxkrnl(176, &hook_KeWaitForSingleObject);
    ImportHooks::register_xboxkrnl(177, &hook_KfAcquireSpinLock);
    ImportHooks::register_xboxkrnl(180, &hook_KfReleaseSpinLock);

    ImportHooks::register_xboxkrnl(206, &hook_NtClearEvent);
    ImportHooks::register_xboxkrnl(207, &hook_NtClose);
    ImportHooks::register_xboxkrnl(209, &hook_NtCreateEvent);
    ImportHooks::register_xboxkrnl(213, &hook_NtCreateSemaphore);
    ImportHooks::register_xboxkrnl(218, &hook_NtDuplicateObject);
    ImportHooks::register_xboxkrnl(243, &hook_NtReleaseSemaphore);
    ImportHooks::register_xboxkrnl(245, &hook_NtResumeThread);
    ImportHooks::register_xboxkrnl(246, &hook_NtSetEvent);
    ImportHooks::register_xboxkrnl(252, &hook_NtSuspendThread);
    ImportHooks::register_xboxkrnl(253, &hook_NtWaitForSingleObjectEx);
    ImportHooks::register_xboxkrnl(254, &hook_NtWaitForMultipleObjectsEx);
    ImportHooks::register_xboxkrnl(261, &hook_ObDereferenceObject);
    ImportHooks::register_xboxkrnl(272, &hook_ObReferenceObjectByHandle);

    ImportHooks::register_xboxkrnl(293, &hook_RtlEnterCriticalSection);
    ImportHooks::register_xboxkrnl(302, &hook_RtlInitializeCriticalSection);
    ImportHooks::register_xboxkrnl(303, &hook_RtlInitializeCriticalSectionAndSpinCount);
    ImportHooks::register_xboxkrnl(304, &hook_RtlLeaveCriticalSection);
    ImportHooks::register_xboxkrnl(321, &hook_RtlTryEnterCriticalSection);

    ImportHooks::register_xboxkrnl(338, &hook_KeTlsAlloc);
    ImportHooks::register_xboxkrnl(339, &hook_KeTlsFree);
    ImportHooks::register_xboxkrnl(340, &hook_KeTlsGetValue);
    ImportHooks::register_xboxkrnl(341, &hook_KeTlsSetValue);
}

void ThreadManager::calibrate_rdtsc() {
    LARGE_INTEGER qpc_freq{};
    QueryPerformanceFrequency(&qpc_freq);
    LARGE_INTEGER q0{}, q1{};
    const uint64_t t0 = read_tsc();
    QueryPerformanceCounter(&q0);
    Sleep(15);
    const uint64_t t1 = read_tsc();
    QueryPerformanceCounter(&q1);

    if (t1 > t0 && q1.QuadPart > q0.QuadPart && qpc_freq.QuadPart > 0) {
        const double elapsed_sec =
            static_cast<double>(q1.QuadPart - q0.QuadPart) / static_cast<double>(qpc_freq.QuadPart);
        const uint64_t measured = static_cast<uint64_t>(static_cast<double>(t1 - t0) / elapsed_sec);
        rdtsc_freq_ = std::clamp<uint64_t>(measured, 500000000ULL, 10000000000ULL);
    }
}

uint64_t ThreadManager::current_filetime_100ns() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

void ThreadManager::init_kpcr_kthread(uint32_t kpcr_va,
                                      uint32_t kthread_va,
                                      uint32_t thread_id,
                                      uint32_t hw_thread) {
    // KPCR fields read by recompiled PPC code (r13 + offset)
    mem_.write_u32_be(kpcr_va + 0x000, kpcr_va);
    mem_.write_u32_be(kpcr_va + 0x100, kthread_va);
    mem_.write_u8(kpcr_va + 0x10C, static_cast<uint8_t>(hw_thread % 6U));
    mem_.write_u32_be(kpcr_va + 0x150, 0U);

    // KTHREAD fields
    mem_.write_u8(kthread_va + 0x000, 6);        // DispatcherHeader.Type = ThreadObject
    mem_.write_u32_be(kthread_va + 0x004, 0U);   // SignalState = 0
    mem_.write_u32_be(kthread_va + 0x058, 0U);   // Wait/Lock counter (D3D9 sub_821BA0D0)
    mem_.write_u32_be(kthread_va + 0x14C, thread_id);  // ThreadId (GetCurrentThreadId)
    mem_.write_u32_be(kthread_va + 0x160, 0U);         // LastError
}

uint32_t ThreadManager::allocate_handle(std::shared_ptr<KernelObject> obj) {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    const uint32_t h = next_handle_;
    next_handle_ += kHandleStep;
    handles_[h] = std::move(obj);
    return h;
}

std::shared_ptr<KernelObject> ThreadManager::lookup_handle(uint32_t handle) const {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    auto it = handles_.find(handle);
    return (it != handles_.end()) ? it->second : nullptr;
}

bool ThreadManager::close_handle(uint32_t handle) {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    return handles_.erase(handle) > 0;
}

std::shared_ptr<SyncObject> ThreadManager::get_or_create_dispatcher(uint32_t obj_va) {
    std::lock_guard<std::mutex> lock(sync_mutex_);
    auto it = dispatchers_.find(obj_va);
    if (it != dispatchers_.end()) {
        return it->second;
    }
    uint8_t disp_type = 0;
    int32_t sig = 0;
    if (obj_va != 0 && mem_.is_committed(obj_va, 8)) {
        disp_type = mem_.read_u8(obj_va + 0x00);
        sig = static_cast<int32_t>(mem_.read_u32_be(obj_va + 0x04));
    }
    KernelObject::Type ktype = KernelObject::Type::Event;
    bool manual = (disp_type == 0);
    int32_t max_count = 1;
    if (disp_type == 5 || disp_type == 2) {
        ktype = KernelObject::Type::Semaphore;
        manual = false;
        max_count = 0x7FFFFFFF;
    } else if (disp_type == 6) {
        ktype = KernelObject::Type::Thread;
        manual = true;
    }
    auto sync = std::make_shared<SyncObject>(ktype, manual, sig, max_count);
    dispatchers_[obj_va] = sync;
    return sync;
}

void ThreadManager::sync_dispatcher_header_to_guest(uint32_t obj_va, int32_t signal_state) {
    if (obj_va != 0 && mem_.is_committed(obj_va, 8)) {
        mem_.write_u32_be(obj_va + 0x04, static_cast<uint32_t>(signal_state));
    }
}

std::shared_ptr<SyncObject> ThreadManager::resolve_waitable(uint32_t handle_or_ptr, bool by_handle) {
    if (by_handle) {
        return std::dynamic_pointer_cast<SyncObject>(lookup_handle(handle_or_ptr));
    }
    return get_or_create_dispatcher(handle_or_ptr);
}

std::recursive_timed_mutex& ThreadManager::get_or_create_critsec(uint32_t cs_va) {
    std::lock_guard<std::mutex> lock(cs_mutex_);
    auto& ptr = critsecs_[cs_va];
    if (!ptr) {
        ptr = std::make_unique<std::recursive_timed_mutex>();
    }
    return *ptr;
}

void ThreadManager::delete_critsec(uint32_t cs_va) {
    std::lock_guard<std::mutex> lock(cs_mutex_);
    critsecs_.erase(cs_va);
}

uint32_t ThreadManager::run_main_thread(uint32_t /*entry_va*/, PPCFunc* entry_fn) {
    uint32_t stack_top = 0;
    uint32_t kpcr_va = 0;
    uint32_t kthread_va = 0;
    if (!mm_.allocate_thread_block(0x100000U, stack_top, kpcr_va, kthread_va)) {
        return 1U;
    }

    const uint32_t tid = next_thread_id_.fetch_add(1, std::memory_order_relaxed);
    init_kpcr_kthread(kpcr_va, kthread_va, tid, 0U);
    total_threads_created_.fetch_add(1, std::memory_order_relaxed);

    ThreadRuntimeSlot slot{};
    slot.thread_id = tid;
    slot.hw_thread = 0U;
    slot.kpcr_va = kpcr_va;
    slot.kthread_va = kthread_va;
    slot.is_main_thread = true;
    set_current_slot(&slot);

    PPCContext ctx{};
    ctx.fpscr.loadFromHost();
    ctx.r1.u64 = stack_top;
    ctx.r13.u64 = kpcr_va;

    uint32_t exit_code = 0;
    try {
        entry_fn(ctx, mem_.base());
        exit_code = ctx.r3.u32;
    } catch (const GuestProcessExit& ex) {
        exit_code = ex.exit_code;
    } catch (const GuestThreadExit& ex) {
        exit_code = ex.exit_code;
    }

    set_current_slot(nullptr);
    return exit_code;
}

bool ThreadManager::create_guest_thread(uint32_t stack_size,
                                        uint32_t startup_va,
                                        uint32_t start_va,
                                        uint32_t param_va,
                                        uint32_t creation_flags,
                                        uint32_t* out_handle,
                                        uint32_t* out_thread_id,
                                        bool /*is_system*/) {
    auto entry = std::make_shared<WorkerThreadEntry>();
    const uint32_t sz = (stack_size >= 0x10000U) ? stack_size : 0x40000U;
    if (!mm_.allocate_thread_block(sz, entry->stack_top, entry->kpcr_va, entry->kthread_va)) {
        return false;
    }
    entry->thread_id = next_thread_id_.fetch_add(1, std::memory_order_relaxed);
    entry->startup_va = startup_va;
    entry->start_va = start_va;
    entry->param_va = param_va;
    entry->suspend_count = (creation_flags & 0x1U) ? 1U : 0U;

    const uint32_t hw = (entry->thread_id - 1U) % 6U;
    init_kpcr_kthread(entry->kpcr_va, entry->kthread_va, entry->thread_id, hw);
    entry->handle = allocate_handle(entry);

    if (out_handle) {
        *out_handle = entry->handle;
    }
    if (out_thread_id) {
        *out_thread_id = entry->thread_id;
    }

    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        workers_.push_back(entry);
    }
    total_threads_created_.fetch_add(1, std::memory_order_relaxed);

    entry->host_thread = std::thread([this, entry, hw]() {
        {
            std::unique_lock<std::mutex> lock(entry->start_mutex);
            entry->start_cv.wait(lock, [&]() {
                return entry->suspend_count == 0 ||
                       (Runtime::instance() && Runtime::instance()->is_shutting_down());
            });
        }
        if (Runtime::instance() && Runtime::instance()->is_shutting_down()) {
            entry->signal_thread_exit();
            return;
        }

        ThreadRuntimeSlot slot{};
        slot.thread_id = entry->thread_id;
        slot.hw_thread = hw;
        slot.kpcr_va = entry->kpcr_va;
        slot.kthread_va = entry->kthread_va;
        slot.is_main_thread = false;
        set_current_slot(&slot);

        const uint32_t target_va = (entry->startup_va != 0) ? entry->startup_va : entry->start_va;
        PPCFunc* const fn = fn_table_.lookup(target_va);
        if (fn) {
            PPCContext ctx{};
            ctx.fpscr.loadFromHost();
            ctx.r1.u64 = entry->stack_top;
            ctx.r13.u64 = entry->kpcr_va;
            if (entry->startup_va != 0) {
                ctx.r3.u64 = entry->start_va;
                ctx.r4.u64 = entry->param_va;
            } else {
                ctx.r3.u64 = entry->param_va;
            }
            try {
                fn(ctx, mem_.base());
            } catch (const GuestThreadExit&) {
            } catch (const GuestProcessExit& ex) {
                if (Runtime::instance()) {
                    Runtime::instance()->request_shutdown(ex.exit_code);
                }
            }
        } else {
            log::error("Worker thread entry 0x%08X not in FunctionTable", target_va);
        }

        set_current_slot(nullptr);
        mem_.write_u32_be(entry->kthread_va + 0x004, 1U);
        entry->signal_thread_exit();
    });

    return true;
}

uint32_t ThreadManager::resume_thread(uint32_t handle) {
    auto worker = std::dynamic_pointer_cast<WorkerThreadEntry>(lookup_handle(handle));
    if (!worker) {
        return UINT32_MAX;
    }
    uint32_t prev = 0;
    {
        std::lock_guard<std::mutex> lock(worker->start_mutex);
        prev = worker->suspend_count;
        if (worker->suspend_count > 0) {
            --worker->suspend_count;
        }
    }
    worker->start_cv.notify_all();
    return prev;
}

uint32_t ThreadManager::suspend_thread(uint32_t handle) {
    auto worker = std::dynamic_pointer_cast<WorkerThreadEntry>(lookup_handle(handle));
    if (!worker) {
        return UINT32_MAX;
    }
    std::lock_guard<std::mutex> lock(worker->start_mutex);
    return worker->suspend_count++;
}

void ThreadManager::join_all_workers() {
    notify_all_waiters();
    std::vector<std::shared_ptr<WorkerThreadEntry>> snapshot;
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        snapshot = workers_;
    }
    for (auto& w : snapshot) {
        {
            std::lock_guard<std::mutex> lock(w->start_mutex);
            w->suspend_count = 0;
        }
        w->start_cv.notify_all();
        if (w->host_thread.joinable()) {
            w->host_thread.join();
        }
    }
}

void ThreadManager::notify_all_waiters() {
    {
        std::lock_guard<std::mutex> lock(sync_mutex_);
        for (auto& [va, sync] : dispatchers_) {
            sync->notify_all();
        }
    }
    {
        std::lock_guard<std::mutex> lock(handle_mutex_);
        for (auto& [h, obj] : handles_) {
            if (auto sync = std::dynamic_pointer_cast<SyncObject>(obj)) {
                sync->notify_all();
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        for (auto& w : workers_) {
            w->start_cv.notify_all();
        }
    }
}

uint32_t ThreadManager::tls_alloc() {
    std::lock_guard<std::mutex> lock(tls_bitmap_mutex_);
    for (size_t i = 0; i < tls_used_.size(); ++i) {
        if (!tls_used_[i]) {
            tls_used_[i] = true;
            return static_cast<uint32_t>(i);
        }
    }
    return UINT32_MAX;
}

bool ThreadManager::tls_free(uint32_t slot) {
    std::lock_guard<std::mutex> lock(tls_bitmap_mutex_);
    if (slot >= tls_used_.size() || !tls_used_[slot]) {
        return false;
    }
    tls_used_[slot] = false;
    return true;
}

uint32_t ThreadManager::tls_get(uint32_t slot) {
    ThreadRuntimeSlot* cur = current_slot();
    if (!cur || slot >= cur->tls_slots.size()) {
        return 0;
    }
    return cur->tls_slots[slot];
}

bool ThreadManager::tls_set(uint32_t slot, uint32_t value) {
    ThreadRuntimeSlot* cur = current_slot();
    if (!cur || slot >= cur->tls_slots.size()) {
        return false;
    }
    cur->tls_slots[slot] = value;
    return true;
}

void ThreadManager::acquire_spinlock(uint32_t lock_va) {
    const size_t stripe = (lock_va >> 4) & (kSpinlockStripes - 1U);
    while (spinlocks_[stripe].test_and_set(std::memory_order_acquire)) {
        if (Runtime::instance() && Runtime::instance()->is_shutting_down()) {
            throw_for_shutdown();
        }
        std::this_thread::yield();
    }
}

void ThreadManager::release_spinlock(uint32_t lock_va) {
    const size_t stripe = (lock_va >> 4) & (kSpinlockStripes - 1U);
    spinlocks_[stripe].clear(std::memory_order_release);
}

}  // namespace wakfu
