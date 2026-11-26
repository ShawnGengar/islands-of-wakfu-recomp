#pragma once

#include "ppc_context.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace wakfu {

class FunctionTable;
class GuestMemory;
class MemoryManager;

class KernelObject {
public:
    enum class Type {
        Unknown,
        Event,
        Semaphore,
        Mutant,
        Timer,
        Thread,
        File,
        NotifyListener,
        Enumerator,
    };

    explicit KernelObject(Type type) : type_(type) {}
    virtual ~KernelObject() = default;

    Type type() const noexcept { return type_; }
    virtual bool is_signaled() const { return false; }
    // Attempt non-blocking wait acquisition according to object type.
    // Returns true if acquired (and updates state for auto-reset/semaphore/mutant).
    virtual bool try_acquire() { return is_signaled(); }

    virtual void notify_waiters() {}

private:
    Type type_;
};

class SyncObject : public KernelObject {
public:
    SyncObject(Type type, bool manual_reset, int32_t initial_state, int32_t max_count = 1);
    ~SyncObject() override;

    bool is_signaled() const override;
    bool try_acquire() override;

    int32_t set_event();
    int32_t reset_event();
    int32_t pulse_event();
    int32_t release_semaphore(int32_t count, int32_t* prev_count);
    int32_t release_mutant(int32_t* prev_count);
    void signal_thread_exit();

    int32_t wait(int64_t timeout_100ns);
    static int32_t wait_multiple(const std::vector<std::shared_ptr<SyncObject>>& objects,
                                 bool wait_all,
                                 int64_t timeout_100ns);
    void notify_all();

    int32_t signal_state() const noexcept;
    bool manual_reset() const noexcept { return manual_reset_; }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    void* win_event_ = nullptr;
    bool manual_reset_ = false;
    int32_t state_ = 0;
    int32_t max_count_ = 1;
};

struct ThreadRuntimeSlot {
    uint32_t thread_id = 0;
    uint32_t hw_thread = 0;
    uint32_t kpcr_va = 0;
    uint32_t kthread_va = 0;
    bool is_main_thread = false;
    std::array<uint32_t, 256> tls_slots{};
};

class ThreadManager {
public:
    static constexpr uint32_t kFirstHandle = 0x1000U;
    static constexpr uint32_t kHandleStep = 4U;

    ThreadManager(GuestMemory& mem, MemoryManager& mm, FunctionTable& fn_table);
    ~ThreadManager();

    bool initialize();
    void register_hooks();

    // Handle management
    uint32_t allocate_handle(std::shared_ptr<KernelObject> obj);
    std::shared_ptr<KernelObject> lookup_handle(uint32_t handle) const;
    bool close_handle(uint32_t handle);

    // Inline guest dispatcher object / critical section maps
    std::shared_ptr<SyncObject> get_or_create_dispatcher(uint32_t obj_va);
    void sync_dispatcher_header_to_guest(uint32_t obj_va, int32_t signal_state);
    std::shared_ptr<SyncObject> resolve_waitable(uint32_t handle_or_ptr, bool by_handle);

    std::recursive_timed_mutex& get_or_create_critsec(uint32_t cs_va);
    void delete_critsec(uint32_t cs_va);

    // Main thread & worker threads
    uint32_t run_main_thread(uint32_t entry_va, PPCFunc* entry_fn);
    bool create_guest_thread(uint32_t stack_size,
                             uint32_t startup_va,
                             uint32_t start_va,
                             uint32_t param_va,
                             uint32_t creation_flags,
                             uint32_t* out_handle,
                             uint32_t* out_thread_id,
                             bool is_system = false);
    uint32_t resume_thread(uint32_t handle);
    uint32_t suspend_thread(uint32_t handle);
    void join_all_workers();
    void notify_all_waiters();

    // TLS
    uint32_t tls_alloc();
    bool tls_free(uint32_t slot);
    uint32_t tls_get(uint32_t slot);
    bool tls_set(uint32_t slot, uint32_t value);

    // Spinlocks
    void acquire_spinlock(uint32_t lock_va);
    void release_spinlock(uint32_t lock_va);

    // Time & calibration
    uint64_t rdtsc_frequency() const noexcept { return rdtsc_freq_; }
    static uint64_t current_filetime_100ns() noexcept;

    uint32_t total_threads_created() const noexcept {
        return total_threads_created_.load(std::memory_order_acquire);
    }

    static ThreadRuntimeSlot* current_slot() noexcept { return tls_current_slot_; }
    static void set_current_slot(ThreadRuntimeSlot* slot) noexcept { tls_current_slot_ = slot; }

private:
    struct WorkerThreadEntry : public SyncObject {
        WorkerThreadEntry() : SyncObject(KernelObject::Type::Thread, true, 0, 1) {}
        uint32_t handle = 0;
        uint32_t thread_id = 0;
        uint32_t kpcr_va = 0;
        uint32_t kthread_va = 0;
        uint32_t stack_top = 0;
        uint32_t startup_va = 0;
        uint32_t start_va = 0;
        uint32_t param_va = 0;
        uint32_t suspend_count = 0;
        std::mutex start_mutex;
        std::condition_variable start_cv;
        std::thread host_thread;
    };

    void init_kpcr_kthread(uint32_t kpcr_va, uint32_t kthread_va, uint32_t thread_id, uint32_t hw_thread);
    void calibrate_rdtsc();

    GuestMemory& mem_;
    MemoryManager& mm_;
    FunctionTable& fn_table_;

    mutable std::mutex handle_mutex_;
    uint32_t next_handle_ = kFirstHandle;
    std::unordered_map<uint32_t, std::shared_ptr<KernelObject>> handles_;

    mutable std::mutex sync_mutex_;
    std::unordered_map<uint32_t, std::shared_ptr<SyncObject>> dispatchers_;

    mutable std::mutex cs_mutex_;
    std::unordered_map<uint32_t, std::unique_ptr<std::recursive_timed_mutex>> critsecs_;

    std::mutex tls_bitmap_mutex_;
    std::array<bool, 256> tls_used_{};

    static constexpr size_t kSpinlockStripes = 256;
    std::array<std::atomic_flag, kSpinlockStripes> spinlocks_{};

    std::mutex workers_mutex_;
    std::vector<std::shared_ptr<WorkerThreadEntry>> workers_;
    std::atomic<uint32_t> next_thread_id_{1};
    std::atomic<uint32_t> total_threads_created_{0};

    uint64_t rdtsc_freq_ = 3000000000ULL;

    static thread_local ThreadRuntimeSlot* tls_current_slot_;
};

}  // namespace wakfu
