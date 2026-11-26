#include "gpu/vd_headless.h"

#include "gpu/perf_stats.h"
#include "gpu/pm4_processor.h"
#include "kernel/import_stubs.h"
#include "kernel/kernel_globals.h"
#include "kernel/memory_manager.h"
#include "kernel/threading.h"
#include "memory/guest_memory.h"
#include "recomp/function_table.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

#include <chrono>
#include <cstring>
#include <windows.h>
#include <timeapi.h>

namespace wakfu {

namespace {

constexpr uint32_t kMmioCpRbWptr = 0x7FC80714U;
constexpr uint32_t kMmioVBlankStatus = 0x7FC86544U;

void write_coherent_u32_be(GuestMemory& mem, uint32_t va, uint32_t value) {
    if (va == 0) {
        return;
    }
    if (mem.is_committed(va, 4)) {
        mem.write_u32_be(va, value);
    }
    if (!mem.has_aliased_views()) {
        if (va >= 0xA4000000U && va < 0xC0000000U) {
            const uint32_t wc = va + 0x20000000U;
            if (mem.is_committed(wc, 4)) {
                mem.write_u32_be(wc, value);
            }
        } else if (va >= 0xC0000000U && va < 0xE0000000U) {
            const uint32_t cached = va - 0x20000000U;
            if (mem.is_committed(cached, 4)) {
                mem.write_u32_be(cached, value);
            }
        }
    }
}

uint32_t read_coherent_u32_be(const GuestMemory& mem, uint32_t va) {
    uint32_t val = 0;
    if (va != 0 && mem.is_committed(va, 4)) {
        val = mem.read_u32_be(va);
    }
    if (!mem.has_aliased_views() && val == 0 && va >= 0xA4000000U && va < 0xC0000000U) {
        const uint32_t wc = va + 0x20000000U;
        if (mem.is_committed(wc, 4)) {
            val = mem.read_u32_be(wc);
        }
    }
    return val;
}

void pace_frame_fps(uint32_t target_fps) {
    if (target_fps == 0U) {
        return;
    }
    using clock = std::chrono::steady_clock;
    const auto frame_period = std::chrono::nanoseconds(1000000000ULL / target_fps);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    thread_local struct PacerState {
        HANDLE timer = nullptr;
        bool initialized = false;
        uint32_t last_fps = 0;
        clock::time_point next_tick{};
        PacerState() {
            timer = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!timer) {
                timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
        }
        ~PacerState() {
            if (timer) {
                CloseHandle(timer);
            }
        }
    } st;

    const auto now = clock::now();
    if (!st.initialized || st.last_fps != target_fps) {
        st.initialized = true;
        st.last_fps = target_fps;
        st.next_tick = now + frame_period;
        return;
    }

    if (st.next_tick > now) {
        const auto wait_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(st.next_tick - now).count();
        // Leave a 600 us margin on OS timer wait and spin the tail for sub-ms accuracy at 144-240 FPS.
        if (wait_ns > 800000LL) {
            const long long timer_100ns = (wait_ns - 600000LL) / 100LL;
            if (st.timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -timer_100ns;
                SetWaitableTimer(st.timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(st.timer, 25);
            } else {
                const DWORD ms = static_cast<DWORD>(timer_100ns / 10000LL);
                if (ms > 0) {
                    Sleep(ms);
                }
            }
        }
        while (clock::now() < st.next_tick) {
            YieldProcessor();
        }
    }

    const auto after = clock::now();
    if (after - st.next_tick > std::chrono::milliseconds(50)) {
        st.next_tick = after + frame_period;
    } else {
        st.next_tick += frame_period;
    }
}

VdHeadless& vd_inst() {
    return Runtime::instance()->vd();
}

void hook_VdQueryVideoFlags(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    // HD widescreen HDMI flags (bit 0 = 0 means progressive / non-PAL50)
    ctx.r3.u64 = 0x0000001EU;
}

void hook_VdQueryVideoMode(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = vd_inst().memory();
    const uint32_t vm_va = ctx.r3.u32;
    if (vm_va != 0 && mem.is_committed(vm_va, 48)) {
        std::memset(mem.translate(vm_va), 0, 48);
        mem.write_u32_be(vm_va + 0x00, 1280U);
        mem.write_u32_be(vm_va + 0x04, 720U);
        mem.write_u32_be(vm_va + 0x08, 0U);
        mem.write_u32_be(vm_va + 0x0C, 1U);
        mem.write_u32_be(vm_va + 0x10, 1U);
        mem.write_u32_be(vm_va + 0x14, 0x42700000U);  // 60.0f
        mem.write_u32_be(vm_va + 0x18, 1U);
        mem.write_u32_be(vm_va + 0x1C, 74U);          // 0x4A = 720p60 pixel clock (MHz)
        mem.write_u32_be(vm_va + 0x20, 1U);
    }
    ctx.r3.u64 = 0;
}

void hook_VdSetDisplayMode(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void hook_VdGetCurrentDisplayInformation(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = vd_inst().memory();
    const uint32_t info_va = ctx.r3.u32;
    if (info_va != 0 && mem.is_committed(info_va, 96)) {
        std::memset(mem.translate(info_va), 0, 96);
        mem.write_u32_be(info_va + 0x00, 1280U);
        mem.write_u32_be(info_va + 0x04, 720U);
        // Verified against sub_821C7478 (lhz at +72, +74, +86 relative to struct start)
        mem.write_u16_be(info_va + 72U, 1280U);
        mem.write_u16_be(info_va + 74U, 720U);
        mem.write_u16_be(info_va + 84U, 1280U);
        mem.write_u16_be(info_va + 86U, 1280U);
        mem.write_u16_be(info_va + 88U, 720U);
    }
    ctx.r3.u64 = 0;
}

void hook_VdGetCurrentDisplayGamma(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = vd_inst().memory();
    if (ctx.r3.u32 != 0) {
        mem.write_u32_be(ctx.r3.u32, 2U);           // PWL gamma
    }
    if (ctx.r4.u32 != 0) {
        mem.write_u32_be(ctx.r4.u32, 0x400CCCCDU);  // 2.2f
    }
    ctx.r3.u64 = 0;
}

void hook_VdInitializeEngines(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void hook_VdShutdownEngines(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void hook_VdIsHSIOTrainingSucceeded(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 1U;
}

void hook_VdPersistDisplay(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

void hook_VdRetrainEDRAM(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

void hook_VdEnableDisableClockGating(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

void hook_VdCallGraphicsNotificationRoutines(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0U;
}

void hook_VdInitializeRingBuffer(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    vd_inst().set_ring_buffer(ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = 0;
}

void hook_VdEnableRingBufferRPtrWriteBack(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    vd_inst().set_rptr_writeback(ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = 0;
}

void hook_VdSetSystemCommandBufferGpuIdentifierAddress(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    vd_inst().set_gpu_id_address(ctx.r3.u32);
    ctx.r3.u64 = 0;
}

void hook_VdGetSystemCommandBuffer(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    auto& mem = vd_inst().memory();
    const uint32_t out_buf_va = ctx.r3.u32;
    const uint32_t out_size_va = ctx.r4.u32;

    if (out_buf_va != 0 && mem.is_committed(out_buf_va, 0x60)) {
        std::memset(mem.translate(out_buf_va), 0, 0x60);
    }
    if (out_size_va != 0 && mem.is_committed(out_size_va, 4)) {
        mem.write_u32_be(out_size_va, 0x60U);
    }
    ctx.r3.u64 = 0;
}

void hook_VdInitializeScalerCommandBuffer(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    // Return 0 DWORDs required in scaler command buffer
    ctx.r3.u64 = 0;
}

void hook_VdSetGraphicsInterruptCallback(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    vd_inst().set_interrupt_callback(ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = 0;
}

void hook_VdSwap(PPCContext& __restrict ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = vd_inst().on_vd_swap(
        ctx.r3.u32, ctx.r5.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32);
}

}  // namespace

VdHeadless::VdHeadless(GuestMemory& mem, MemoryManager& mm, FunctionTable& fn_table)
    : mem_(mem), mm_(mm), fn_table_(fn_table) {}

VdHeadless::~VdHeadless() {
    stop();
}

bool VdHeadless::initialize() {
    sys_cmd_buf_va_ = mm_.mm_allocate_physical(0, sys_cmd_buf_size_, 0x04U, 0, 0xFFFFFFFFU, 4096U);
    if (sys_cmd_buf_va_ == 0) {
        return false;
    }
    return mm_.allocate_thread_block(0x40000U, worker_stack_top_, worker_kpcr_va_, worker_kthread_va_);
}

void VdHeadless::register_hooks() {
    ImportHooks::register_xboxkrnl(433, &hook_VdCallGraphicsNotificationRoutines);
    ImportHooks::register_xboxkrnl(436, &hook_VdEnableDisableClockGating);
    ImportHooks::register_xboxkrnl(438, &hook_VdEnableRingBufferRPtrWriteBack);
    ImportHooks::register_xboxkrnl(441, &hook_VdGetCurrentDisplayGamma);
    ImportHooks::register_xboxkrnl(442, &hook_VdGetCurrentDisplayInformation);
    ImportHooks::register_xboxkrnl(445, &hook_VdGetSystemCommandBuffer);
    ImportHooks::register_xboxkrnl(450, &hook_VdInitializeEngines);
    ImportHooks::register_xboxkrnl(451, &hook_VdInitializeRingBuffer);
    ImportHooks::register_xboxkrnl(453, &hook_VdInitializeScalerCommandBuffer);
    ImportHooks::register_xboxkrnl(454, &hook_VdIsHSIOTrainingSucceeded);
    ImportHooks::register_xboxkrnl(455, &hook_VdPersistDisplay);
    ImportHooks::register_xboxkrnl(457, &hook_VdQueryVideoFlags);
    ImportHooks::register_xboxkrnl(458, &hook_VdQueryVideoMode);
    ImportHooks::register_xboxkrnl(467, &hook_VdSetDisplayMode);
    ImportHooks::register_xboxkrnl(469, &hook_VdSetGraphicsInterruptCallback);
    ImportHooks::register_xboxkrnl(473, &hook_VdSetSystemCommandBufferGpuIdentifierAddress);
    ImportHooks::register_xboxkrnl(476, &hook_VdShutdownEngines);
    ImportHooks::register_xboxkrnl(603, &hook_VdSwap);
    ImportHooks::register_xboxkrnl(617, &hook_VdRetrainEDRAM);
    ImportHooks::register_xboxkrnl(618, &hook_VdRetrainEDRAM);
}

void VdHeadless::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (wake_event_ == nullptr) {
        wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (swap_done_event_ == nullptr) {
        swap_done_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    mem_.write_u8(worker_kpcr_va_ + 0x10C, 5);
    mem_.write_u32_be(worker_kpcr_va_ + 0x100, worker_kthread_va_);
    mem_.write_u32_be(worker_kthread_va_ + 0x14C, 999U);

    worker_thread_ = std::thread([this]() { worker_loop(); });
}

void VdHeadless::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    frame_cv_.notify_all();
    wake_signaled_.store(true, std::memory_order_release);
    wake_cv_.notify_all();
    if (wake_event_ != nullptr) {
        SetEvent(static_cast<HANDLE>(wake_event_));
    }
    if (swap_done_event_ != nullptr) {
        SetEvent(static_cast<HANDLE>(swap_done_event_));
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    if (wake_event_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(wake_event_));
        wake_event_ = nullptr;
    }
    if (swap_done_event_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(swap_done_event_));
        swap_done_event_ = nullptr;
    }
}

void VdHeadless::set_headless_target_frames(uint64_t target, std::function<void()> on_reached) {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    target_frames_ = target;
    on_target_reached_ = std::move(on_reached);
    target_fired_ = false;
}

void VdHeadless::notify_frame_waiters() {
    frame_cv_.notify_all();
    if (swap_done_event_ != nullptr) {
        SetEvent(static_cast<HANDLE>(swap_done_event_));
    }
}

void VdHeadless::attach_pm4_processor(Pm4Processor* pm4) {
    pm4_ = pm4;
    submitted_swaps_.store(0, std::memory_order_release);
    swap_count_.store(0, std::memory_order_release);
}

void VdHeadless::notify_gpu_swap_completed(uint64_t completed_swaps) {
    swap_count_.store(completed_swaps, std::memory_order_release);
    if (completed_swaps == 1) {
        log::info("VdSwap #1 rendered and presented");
    }
    frame_cv_.notify_all();
    if (swap_done_event_ != nullptr) {
        SetEvent(static_cast<HANDLE>(swap_done_event_));
    }
}

void VdHeadless::on_fence_submit_hint() {
    wake_signaled_.store(true, std::memory_order_release);
    wake_cv_.notify_one();
    if (wake_event_ != nullptr) {
        SetEvent(static_cast<HANDLE>(wake_event_));
    }
}

void VdHeadless::set_ring_buffer(uint32_t phys_base, uint32_t size_log2_qwords) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    rb_va_base_ = MemoryManager::physical_to_va(phys_base);
    const uint32_t bytes = 1U << std::min<uint32_t>(size_log2_qwords + 3U, 24U);
    rb_size_dwords_ = bytes / 4U;
    rb_rptr_ = 0;
    bin_mask_lo_ = 0xFFFFFFFFU;
    bin_mask_hi_ = 0xFFFFFFFFU;
    bin_select_lo_ = 0xFFFFFFFFU;
    bin_select_hi_ = 0xFFFFFFFFU;
}

void VdHeadless::set_rptr_writeback(uint32_t phys_addr, uint32_t /*block_size_log2*/) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    rptr_wb_va_ = MemoryManager::physical_to_va(phys_addr);
    if (rptr_wb_va_ != 0) {
        write_coherent_u32_be(mem_, rptr_wb_va_, rb_rptr_);
    }
}

void VdHeadless::set_gpu_id_address(uint32_t va) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    gpu_id_va_ = va;
}

void VdHeadless::set_interrupt_callback(uint32_t callback_va, uint32_t user_data) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    irq_callback_va_ = callback_va;
    irq_user_data_ = user_data;
}

uint32_t VdHeadless::on_vd_swap(uint32_t ring_va,
                                uint32_t /*gpu_id_va*/,
                                uint32_t /*out_front_ptr_va*/,
                                uint32_t /*out_width_ptr_va*/,
                                uint32_t /*out_height_ptr_va*/) {
    bool rb_active = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        rb_active = (rb_va_base_ != 0U && rb_size_dwords_ != 0U);
    }
    const bool use_ring = (pm4_ != nullptr) || (rb_active && ring_va != 0U && mem_.is_committed(ring_va, 256U));

    if (use_ring) {
        const uint64_t seq = submitted_swaps_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (ring_va != 0 && mem_.is_committed(ring_va, 256U)) {
            write_coherent_u32_be(mem_, ring_va + 0U, 0xC0016400U);  // PM4_XE_SWAP (2 payload dwords)
            write_coherent_u32_be(mem_, ring_va + 4U, 0U);
            write_coherent_u32_be(mem_, ring_va + 8U, static_cast<uint32_t>(seq));
            // VdSwap slot spans 64 dwords (ring_va = r29 + 4 .. r29 + 256, indices 0..63); next packet starts at ring_va + 256 (dword 64).
            for (uint32_t i = 3; i < 64; ++i) {
                write_coherent_u32_be(mem_, ring_va + i * 4U, 0x80000000U);
            }
        }
        on_fence_submit_hint();

        const auto t_wait0 = PerfStats::enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        while (running_.load(std::memory_order_acquire) &&
               !(Runtime::instance() && Runtime::instance()->is_shutting_down()) &&
               (seq - swap_count_.load(std::memory_order_acquire)) > 1ULL) {
            on_fence_submit_hint();
            if (swap_done_event_ != nullptr) {
                WaitForSingleObject(static_cast<HANDLE>(swap_done_event_), 1);
            } else {
                std::this_thread::yield();
            }
        }
        if (PerfStats::enabled()) {
            const auto dt_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t_wait0).count();
            PerfStats::instance().cpu_swap_wait_ns.fetch_add(
                static_cast<uint64_t>(dt_ns), std::memory_order_relaxed);
        }

        if (Runtime::instance() && Runtime::instance()->is_shutting_down()) {
            if (auto* slot = ThreadManager::current_slot()) {
                if (slot->is_main_thread) {
                    throw GuestProcessExit(Runtime::instance()->process_exit_code());
                }
                throw GuestThreadExit(0);
            }
        }
        const uint32_t fps_lim = target_fps_.load(std::memory_order_acquire);
        if (pm4_ != nullptr && fps_lim > 0U) {
            pace_frame_fps(fps_lim);
        }
        return 0;
    }

    // Fallback headless path when no primary ring buffer has been initialized yet.
    if (ring_va != 0 && mem_.is_committed(ring_va, 256U)) {
        for (uint32_t i = 0; i < 64; ++i) {
            write_coherent_u32_be(mem_, ring_va + i * 4U, 0x80000000U);
        }
    }

    complete_headless_swap();
    on_fence_submit_hint();
    if (Runtime::instance() && Runtime::instance()->is_shutting_down()) {
        if (auto* slot = ThreadManager::current_slot()) {
            if (slot->is_main_thread) {
                throw GuestProcessExit(Runtime::instance()->process_exit_code());
            }
            throw GuestThreadExit(0);
        }
    }
    return 0;
}

bool VdHeadless::has_pending_ring_packets() const {
    uint32_t rb_va = 0;
    uint32_t rb_dwords = 0;
    uint32_t rptr = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        rb_va = rb_va_base_;
        rb_dwords = rb_size_dwords_;
        rptr = rb_rptr_;
    }
    if (rb_va == 0U || rb_dwords == 0U) {
        return false;
    }
    const uint32_t wptr = mem_.read_u32_be(kMmioCpRbWptr) & (rb_dwords - 1U);
    return wptr != rptr;
}

void VdHeadless::complete_headless_swap() {
    const uint64_t count = swap_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (count == 1) {
        log::info("VdSwap #1 reached (entering main loop)");
    }
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (target_frames_ > 0 && count >= target_frames_ && !target_fired_) {
            target_fired_ = true;
            cb = on_target_reached_;
        }
    }
    frame_cv_.notify_all();
    if (swap_done_event_ != nullptr) {
        SetEvent(static_cast<HANDLE>(swap_done_event_));
    }
    if (cb) {
        cb();
    }
}

void VdHeadless::worker_loop() {
    timeBeginPeriod(1);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) {
        timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }

    ThreadRuntimeSlot slot{};
    slot.thread_id = 999U;
    slot.hw_thread = 5U;
    slot.kpcr_va = worker_kpcr_va_;
    slot.kthread_va = worker_kthread_va_;
    slot.is_main_thread = false;
    ThreadManager::set_current_slot(&slot);

    uint64_t last_vblank_swap = 0;
    auto last_vblank = std::chrono::steady_clock::now();
    while (running_.load(std::memory_order_acquire)) {
        process_ring_buffer();
        if (pm4_ != nullptr) {
            pm4_->tick_idle();
        }

        const uint64_t cur_swaps = std::max(
            submitted_swaps_.load(std::memory_order_acquire),
            swap_count_.load(std::memory_order_acquire));

        const bool paced = target_fps_.load(std::memory_order_acquire) > 0U;
        if (!paced && cur_swaps > last_vblank_swap) {
            last_vblank_swap = cur_swaps;
            last_vblank = std::chrono::steady_clock::now();
            // Advance VBlanks on each uncapped swap so D3D9 PresentInterval<=2
            // completes without overflowing the 16-entry VBlank ring.
            fire_vblank_from_worker();
            fire_vblank_from_worker();
        } else {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_vblank >= std::chrono::milliseconds(4)) {
                last_vblank = now;
                fire_vblank_from_worker();
            }
        }

        if (has_pending_ring_packets()) {
            continue;
        }
        if (!paced) {
            bool got_work = false;
            for (int s = 0; s < 64; ++s) {
                if (has_pending_ring_packets()) {
                    got_work = true;
                    break;
                }
                YieldProcessor();
            }
            if (got_work) {
                continue;
            }
        }

        if (timer) {
            LARGE_INTEGER due{};
            due.QuadPart = paced ? -10000LL : -2000LL;  // 1.0 ms paced, 0.2 ms uncapped
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            if (wake_event_ != nullptr) {
                HANDLE hdls[2] = {static_cast<HANDLE>(wake_event_), timer};
                WaitForMultipleObjects(2, hdls, FALSE, 2);
            } else {
                WaitForSingleObject(timer, 2);
            }
        } else {
            Sleep(1);
        }
    }

    if (timer) {
        CloseHandle(timer);
    }
    ThreadManager::set_current_slot(nullptr);
    timeEndPeriod(1);
}

void VdHeadless::process_ring_buffer() {
    ScopedPerfNs ring_timer(PerfStats::instance().pm4_ring_ns);
    uint32_t rb_va = 0;
    uint32_t rb_dwords = 0;
    uint32_t rptr = 0;
    uint32_t wb_va = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        rb_va = rb_va_base_;
        rb_dwords = rb_size_dwords_;
        rptr = rb_rptr_;
        wb_va = rptr_wb_va_;
    }

    if (rb_va == 0 || rb_dwords == 0 || !mem_.is_committed(rb_va, rb_dwords * 4U)) {
        return;
    }

    auto flush_rptr = [&](uint32_t next_rptr) {
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (rb_va_base_ == rb_va) {
                rb_rptr_ = next_rptr;
            }
        }
        if (wb_va != 0) {
            write_coherent_u32_be(mem_, wb_va, next_rptr);
        }
    };

    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t wptr = mem_.read_u32_be(kMmioCpRbWptr) & (rb_dwords - 1U);
    if (rptr == wptr) {
        return;
    }

    uint32_t guard = 0;
    bool trigger_cp_irq = false;
    while (rptr != wptr && guard < rb_dwords) {
        uint32_t avail = (wptr - rptr) & (rb_dwords - 1U);
        const uint32_t hdr = read_coherent_u32_be(mem_, rb_va + rptr * 4U);
        const uint32_t type = hdr >> 30U;
        const uint32_t count = (type == 0U || type == 3U) ? (((hdr >> 16U) & 0x3FFFU) + 1U) : 0U;
        const uint32_t pkt_dwords = 1U + count;

        if (pkt_dwords > avail) {
            std::atomic_thread_fence(std::memory_order_acquire);
            wptr = mem_.read_u32_be(kMmioCpRbWptr) & (rb_dwords - 1U);
            avail = (wptr - rptr) & (rb_dwords - 1U);
            if (pkt_dwords > avail) {
                if (ring_warn_count_ < 3U) {
                    ++ring_warn_count_;
                    log::warn("PM4 ring truncated packet: rptr=%u wptr=%u avail=%u hdr=0x%08X pkt_dwords=%u",
                              rptr, wptr, avail, hdr, pkt_dwords);
                }
                break;
            }
        }

        if (type == 0U || type == 3U) {
            ring_payload_.resize(count);
            for (uint32_t idx = 0; idx < count; ++idx) {
                const uint32_t pos = (rptr + 1U + idx) & (rb_dwords - 1U);
                ring_payload_[idx] = read_coherent_u32_be(mem_, rb_va + pos * 4U);
            }
        }

        const uint32_t next_rptr = (rptr + pkt_dwords) & (rb_dwords - 1U);
        if (type == 3U) {
            // Expose freed ring slots before dispatching Type-3 packets (IBs, IRQs, swaps).
            flush_rptr(next_rptr);
            if (pm4_ != nullptr) {
                pm4_->process_ring_packet(hdr, ring_payload_.data(), count, trigger_cp_irq);
            } else {
                execute_headless_type3(hdr, ring_payload_.data(), count, 1);
            }
        } else if (type == 0U) {
            if (pm4_ != nullptr) {
                pm4_->process_ring_packet(hdr, ring_payload_.data(), count, trigger_cp_irq);
            } else {
                const uint32_t base_reg = hdr & 0x7FFFU;
                const bool one_reg = ((hdr >> 15U) & 0x1U) != 0U;
                for (uint32_t idx = 0; idx < count; ++idx) {
                    write_headless_reg(base_reg + (one_reg ? 0U : idx), ring_payload_[idx]);
                }
            }
        }

        rptr = next_rptr;
        guard += pkt_dwords;
        pm4_packets_processed_.fetch_add(1, std::memory_order_relaxed);
    }

    flush_rptr(rptr);
    if (trigger_cp_irq) {
        invoke_guest_irq(1U);
    }
}

void VdHeadless::execute_headless_type3(uint32_t hdr,
                                        const uint32_t* payload,
                                        uint32_t count,
                                        int ib_depth) {
    const uint32_t opcode = (hdr >> 8U) & 0x7FU;
    switch (opcode) {
    case 0x50U:  // PM4_SET_BIN_MASK
        if (count >= 2U) {
            bin_mask_lo_ = payload[0];
            bin_mask_hi_ = payload[1];
        }
        return;
    case 0x51U:  // PM4_SET_BIN_SELECT
        if (count >= 2U) {
            bin_select_lo_ = payload[0];
            bin_select_hi_ = payload[1];
        }
        return;
    case 0x60U:  // PM4_SET_BIN_MASK_LO
        if (count >= 1U) bin_mask_lo_ = payload[0];
        return;
    case 0x61U:  // PM4_SET_BIN_MASK_HI
        if (count >= 1U) bin_mask_hi_ = payload[0];
        return;
    case 0x62U:  // PM4_SET_BIN_SELECT_LO
        if (count >= 1U) bin_select_lo_ = payload[0];
        return;
    case 0x63U:  // PM4_SET_BIN_SELECT_HI
        if (count >= 1U) bin_select_hi_ = payload[0];
        return;
    default:
        break;
    }

    if ((hdr & 1U) != 0U && !headless_predicate_passes()) {
        return;
    }

    if ((opcode == 0x37U || opcode == 0x3FU || opcode == 0x33U) && count >= 2U) {
        const uint32_t ib_phys = payload[0] & 0x1FFFFFFCU;
        const uint32_t ib_dw = payload[1] & 0xFFFFFU;
        process_pm4_slice(MemoryManager::physical_to_va(ib_phys), ib_dw, ib_depth);
    } else if (opcode == 0x3DU && count >= 2U) {
        const uint32_t dst_va = MemoryManager::gpu_write_addr_to_va(payload[0]);
        write_coherent_u32_be(mem_, dst_va, payload[1]);
    } else if (opcode == 0x58U && count >= 3U) {
        const uint32_t addr_dw = payload[1];
        const uint32_t data = payload[2];
        const bool is_l2_addr = (addr_dw & 0xFF000000U) == 0xC0000000U;
        const uint32_t dst_va = MemoryManager::gpu_write_addr_to_va(addr_dw);
        write_coherent_u32_be(mem_, dst_va, data);
        if (!is_l2_addr && (addr_dw & 0x80000000U) != 0U) {
            fire_cp_irq_from_worker(0U);
        }
    } else if (opcode == 0x45U && count >= 6U) {
        if (payload[0] & 0x100U) {
            const uint32_t dst_va = MemoryManager::gpu_write_addr_to_va(payload[4]);
            write_coherent_u32_be(mem_, dst_va, payload[5]);
        }
    } else if (opcode == 0x54U || opcode == 0x40U) {
        const uint32_t cpu_mask = (count >= 1U) ? (payload[0] & 0x3FU) : 0U;
        fire_cp_irq_from_worker(cpu_mask);
    } else if (opcode == 0x64U) {
        complete_headless_swap();
    }
}

void VdHeadless::write_headless_reg(uint32_t reg, uint32_t val) {
    if (reg == 0x01DCU) {
        scratch_umsk_ = val;
    } else if (reg == 0x01DDU) {
        scratch_addr_ = val;
    } else if (reg >= 0x0578U && reg <= 0x057FU) {
        const uint32_t umsk = scratch_umsk_ & 0xFFU;
        const uint32_t scratch_phys = scratch_addr_ & 0x1FFFFFFCU;
        const uint32_t bit = 1U << (reg - 0x0578U);
        if (scratch_phys != 0U && (umsk == 0U || (umsk & bit) != 0U)) {
            const uint32_t dst_va =
                MemoryManager::physical_to_va(scratch_phys + (reg - 0x0578U) * 4U);
            const uint32_t out_val = (reg == 0x057CU && val == 0x0BADF00DU) ? 0U : val;
            write_coherent_u32_be(mem_, dst_va, out_val);
        }
    }
}

void VdHeadless::fire_cp_irq_from_worker(uint32_t cpu_mask) {
    const uint32_t mask = cpu_mask & 0x3FU;
    if (mask == 0U) {
        invoke_guest_irq(1U, 5U);
        return;
    }
    for (uint8_t core = 0; core < 6U; ++core) {
        if ((mask & (1U << core)) != 0U) {
            invoke_guest_irq(1U, core);
        }
    }
}

void VdHeadless::fire_vblank_from_worker() {
    KernelGlobals::update_timestamp_bundle(mem_);
    mem_.write_u32_be(kMmioVBlankStatus, 1U);
    vblank_count_.fetch_add(1, std::memory_order_relaxed);
    invoke_guest_irq(0U);  // VBlank interrupt source
}

void VdHeadless::process_pm4_slice(uint32_t va, uint32_t dwords, int depth) {
    if (depth > 3 || va == 0 || dwords == 0 || !mem_.is_committed(va, dwords * 4U)) {
        return;
    }
    uint32_t cur = 0;
    while (cur < dwords) {
        const uint32_t hdr = read_coherent_u32_be(mem_, va + cur * 4U);
        const uint32_t type = hdr >> 30U;
        if (type == 2U) {
            ++cur;
            pm4_packets_processed_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (type == 1U) {
            ++cur;
            continue;
        }
        const uint32_t count = ((hdr >> 16U) & 0x3FFFU) + 1U;
        if (cur + 1U + count > dwords) {
            break;
        }
        if (type == 0U) {
            const uint32_t base_reg = hdr & 0x7FFFU;
            const bool one_reg = ((hdr >> 15U) & 0x1U) != 0U;
            for (uint32_t idx = 0; idx < count; ++idx) {
                const uint32_t val = read_coherent_u32_be(mem_, va + (cur + 1U + idx) * 4U);
                write_headless_reg(base_reg + (one_reg ? 0U : idx), val);
            }
        } else if (type == 3U) {
            uint32_t pkt[8]{};
            const uint32_t copy_n = std::min<uint32_t>(count, 8U);
            for (uint32_t idx = 0; idx < copy_n; ++idx) {
                pkt[idx] = read_coherent_u32_be(mem_, va + (cur + 1U + idx) * 4U);
            }
            execute_headless_type3(hdr, pkt, copy_n, depth + 1);
        }
        pm4_packets_processed_.fetch_add(1, std::memory_order_relaxed);
        cur += 1U + count;
    }
}

void VdHeadless::invoke_guest_irq(uint32_t source, uint8_t hw_thread) {
    uint32_t cb_va = 0;
    uint32_t user_data = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        cb_va = irq_callback_va_;
        user_data = irq_user_data_;
    }
    if (cb_va == 0 || !running_.load(std::memory_order_acquire)) {
        return;
    }
    PPCFunc* const fn = fn_table_.lookup(cb_va);
    if (!fn) {
        return;
    }
    if (worker_kpcr_va_ != 0U) {
        mem_.write_u8(worker_kpcr_va_ + 0x10CU, hw_thread);
    }
    ThreadRuntimeSlot* const slot = ThreadManager::current_slot();
    const uint32_t prev_slot_hw = slot ? slot->hw_thread : 5U;
    if (slot != nullptr) {
        slot->hw_thread = hw_thread;
    }

    PPCContext ctx{};
    ctx.fpscr.loadFromHost();
    ctx.r1.u64 = worker_stack_top_;
    ctx.r13.u64 = worker_kpcr_va_;
    ctx.r3.u64 = source;
    ctx.r4.u64 = user_data;
    try {
        fn(ctx, mem_.base());
    } catch (...) {
    }

    if (slot != nullptr) {
        slot->hw_thread = prev_slot_hw;
    }
    if (worker_kpcr_va_ != 0U) {
        mem_.write_u8(worker_kpcr_va_ + 0x10CU, 5U);
    }
}

}  // namespace wakfu
