#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace wakfu {

class FunctionTable;
class GuestMemory;
class MemoryManager;
class Pm4Processor;

class VdHeadless {
public:
    VdHeadless(GuestMemory& mem, MemoryManager& mm, FunctionTable& fn_table);
    ~VdHeadless();

    bool initialize();
    void register_hooks();

    void start();
    void stop();

    void set_headless_target_frames(uint64_t target, std::function<void()> on_reached);
    void notify_frame_waiters();

    void attach_pm4_processor(Pm4Processor* pm4);
    void notify_gpu_swap_completed(uint64_t completed_swaps);

    // State updates from Vd* hooks
    void set_ring_buffer(uint32_t phys_base, uint32_t size_log2_qwords);
    void set_rptr_writeback(uint32_t phys_addr, uint32_t block_size_log2);
    void set_gpu_id_address(uint32_t va);
    void set_interrupt_callback(uint32_t callback_va, uint32_t user_data);
    uint32_t on_vd_swap(uint32_t ring_va,
                        uint32_t gpu_id_va,
                        uint32_t out_front_ptr_va,
                        uint32_t out_width_ptr_va,
                        uint32_t out_height_ptr_va);

    void on_fence_submit_hint();
    void set_fps_limit(uint32_t fps) noexcept { target_fps_.store(fps, std::memory_order_release); }
    uint32_t fps_limit() const noexcept { return target_fps_.load(std::memory_order_acquire); }
    void set_pace_60hz(bool enable) noexcept { set_fps_limit(enable ? 60U : 0U); }
    void fire_cp_irq_from_worker(uint32_t cpu_mask = 0U);
    void fire_vblank_from_worker();

    uint64_t swap_count() const noexcept { return swap_count_.load(std::memory_order_acquire); }
    uint64_t vblank_count() const noexcept { return vblank_count_.load(std::memory_order_acquire); }
    uint64_t pm4_packets_processed() const noexcept {
        return pm4_packets_processed_.load(std::memory_order_acquire);
    }

    GuestMemory& memory() noexcept { return mem_; }
    MemoryManager& memory_manager() noexcept { return mm_; }
    uint32_t sys_cmd_buf_va() const noexcept { return sys_cmd_buf_va_; }
    uint32_t sys_cmd_buf_size() const noexcept { return sys_cmd_buf_size_; }

private:
    void worker_loop();
    bool has_pending_ring_packets() const;
    void complete_headless_swap();
    void process_ring_buffer();
    void process_pm4_slice(uint32_t va, uint32_t dwords, int depth);
    void execute_headless_type3(uint32_t hdr, const uint32_t* payload, uint32_t count, int ib_depth);
    bool headless_predicate_passes() const noexcept {
        return ((bin_mask_lo_ & bin_select_lo_) | (bin_mask_hi_ & bin_select_hi_)) != 0U;
    }
    void write_headless_reg(uint32_t reg, uint32_t val);
    void invoke_guest_irq(uint32_t source, uint8_t hw_thread = 5U);

    GuestMemory& mem_;
    MemoryManager& mm_;
    FunctionTable& fn_table_;

    mutable std::mutex state_mutex_;
    uint32_t rb_va_base_ = 0;
    uint32_t rb_size_dwords_ = 0;
    uint32_t rb_rptr_ = 0;
    uint32_t rptr_wb_va_ = 0;
    uint32_t gpu_id_va_ = 0;
    uint32_t irq_callback_va_ = 0;
    uint32_t irq_user_data_ = 0;
    uint32_t scratch_umsk_ = 0;
    uint32_t scratch_addr_ = 0;
    uint32_t bin_mask_lo_ = 0xFFFFFFFFU;
    uint32_t bin_mask_hi_ = 0xFFFFFFFFU;
    uint32_t bin_select_lo_ = 0xFFFFFFFFU;
    uint32_t bin_select_hi_ = 0xFFFFFFFFU;
    uint32_t ring_warn_count_ = 0;

    uint32_t sys_cmd_buf_va_ = 0;
    uint32_t sys_cmd_buf_size_ = 0x20000U;  // 128 KB

    uint32_t worker_kpcr_va_ = 0;
    uint32_t worker_kthread_va_ = 0;
    uint32_t worker_stack_top_ = 0;

    std::atomic<bool> running_{false};
    std::atomic<uint32_t> target_fps_{0};
    std::atomic<uint64_t> swap_count_{0};
    std::atomic<uint64_t> submitted_swaps_{0};
    std::atomic<uint64_t> vblank_count_{0};
    std::atomic<uint64_t> pm4_packets_processed_{0};

    Pm4Processor* pm4_ = nullptr;
    std::vector<uint32_t> ring_payload_;

    std::mutex frame_mutex_;
    std::condition_variable frame_cv_;
    uint64_t target_frames_ = 0;
    std::function<void()> on_target_reached_;
    bool target_fired_ = false;

    std::mutex wake_mutex_;
    std::condition_variable wake_cv_;
    std::atomic<bool> wake_signaled_{false};
    void* wake_event_ = nullptr;
    void* swap_done_event_ = nullptr;

    std::thread worker_thread_;
};

}  // namespace wakfu
