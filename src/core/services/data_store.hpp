#pragma once

#include "../model/process_info.hpp"
#include "../../platform/interfaces/i_process_data_provider.hpp"
#include "../../platform/interfaces/i_system_data_provider.hpp"
#include "../../platform/interfaces/i_process_event_source.hpp"
#include "../model/errors.hpp"
#include "../model/system_info.hpp"
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <functional>

namespace pex {

class HistoryStore;

struct ProcessNode {
    ProcessInfo info;
    std::vector<std::unique_ptr<ProcessNode>> children;
    bool is_expanded = true;

    // Tree aggregate values
    int64_t tree_working_set = 0;
    double tree_memory_percent = 0.0;
    double tree_cpu_percent = 0.0;
    double tree_total_cpu_percent = 0.0;
};

// Snapshot of all system data - returned to UI.
// INVARIANT: process_map contains raw pointers into process_tree.
// These pointers remain valid for the lifetime of this DataSnapshot,
// because process_tree owns the nodes via unique_ptr and snapshots
// are shared via shared_ptr. The collection thread never touches a
// snapshot after publishing it. Exception to immutability: the UI thread
// (sole consumer after publication) syncs ProcessNode::is_expanded from
// its own view state each frame; no other field may be mutated.
struct DataSnapshot {
    std::vector<std::unique_ptr<ProcessNode>> process_tree;
    std::unordered_map<int, ProcessNode*> process_map;  // Non-owning pointers into process_tree

    // System stats
    int process_count = 0;
    int thread_count = 0;
    int running_count = 0;
    double cpu_usage = 0.0;
    int64_t memory_used = 0;
    int64_t memory_total = 0;

    // Per-CPU usage (total, user, system percentages)
    std::vector<double> per_cpu_usage;
    std::vector<double> per_cpu_user;
    std::vector<double> per_cpu_system;

    // Additional system info
    SwapInfo swap_info;
    LoadAverage load_average;
    UptimeInfo uptime_info;

    // Process churn since the previous tick, from the kernel event feed
    // (issue #60). Only meaningful when events_active; all zero otherwise.
    bool events_active = false;
    int fork_events = 0;
    int exec_events = 0;
    int exit_events = 0;
    // Exits of processes that appeared in no snapshot (lived < one tick) —
    // the processes a poll-based monitor never sees.
    int short_lived_exits = 0;

    // Timestamp of this snapshot
    std::chrono::steady_clock::time_point timestamp;
};

class DataStore {
public:
    // Constructor with dependency injection for platform abstraction.
    // LIFETIME: The provided pointers must remain valid for the lifetime of
    // this DataStore. The destructor calls stop() which joins the background
    // thread, so callers must ensure providers outlive this object.
    DataStore(IProcessDataProvider* process_provider, ISystemDataProvider* system_provider);
    ~DataStore();

    // Non-copyable
    DataStore(const DataStore&) = delete;
    DataStore& operator=(const DataStore&) = delete;

    // Start/stop the background collection thread
    void start();
    void stop();

    // Set refresh interval in milliseconds
    void set_refresh_interval(int ms);
    [[nodiscard]] int get_refresh_interval() const;

    // Get a snapshot of current data (thread-safe)
    [[nodiscard]] std::shared_ptr<DataSnapshot> get_snapshot() const;

    // Force an immediate refresh
    void refresh_now();

    // Pause/resume data collection
    void pause();
    void resume();
    [[nodiscard]] bool is_paused() const;

    // Register callback for when new data is available.
    // LIFETIME: The callback is invoked from the background collection thread.
    // The callback (and any objects it captures) must remain valid for the
    // lifetime of the DataStore, or until replaced by another call to this method.
    void set_on_data_updated(std::function<void()> callback);

    // Get recent parse errors for status bar display
    [[nodiscard]] std::vector<ParseError> get_recent_errors() const;

    // Optional history recorder; every collected snapshot is recorded into it.
    // LIFETIME: must outlive this DataStore (or be detached with nullptr first).
    void set_history_store(HistoryStore* history);

    // Optional kernel process-event feed (issue #60). Must be set before
    // start(); DataStore drives its lifecycle (started with start(), stopped
    // with stop()) and drains it every collection tick.
    // LIFETIME: must outlive this DataStore.
    void set_event_source(IProcessEventSource* source);

private:
    void collection_thread_func();
    void collect_data();
    static void calculate_tree_totals(ProcessNode& node);
    static void build_process_map(ProcessNode* node, std::unordered_map<int, ProcessNode*>& map);

    // Injected providers (owned externally)
    IProcessDataProvider* process_provider_;
    ISystemDataProvider* system_provider_;
    std::atomic<HistoryStore*> history_store_{nullptr};
    IProcessEventSource* event_source_ = nullptr;  // Set before start(); collection thread only

    // Background thread
    std::thread collection_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> force_refresh_{false};  // For refresh_now() to wake thread
    std::atomic<bool> refresh_pending_{false};  // Queue refresh while paused
    std::atomic<int> refresh_interval_ms_{1000};
    bool interval_changed_ = false;  // Guarded by cv_mutex_; set by set_refresh_interval()
    std::condition_variable cv_;
    std::mutex cv_mutex_;

    // Data storage with mutex protection
    mutable std::mutex data_mutex_;
    std::shared_ptr<DataSnapshot> current_snapshot_;

    // For CPU/IO delta calculations (pre-allocated, reused each tick)
    CpuTimes previous_system_cpu_times_;
    std::vector<CpuTimes> previous_per_cpu_times_;
    std::vector<CpuTimes> current_per_cpu_times_;  // Reused buffer
    std::vector<double> per_cpu_usage_buffer_;     // Reused buffer
    std::vector<double> per_cpu_user_buffer_;      // Reused buffer
    std::vector<double> per_cpu_system_buffer_;    // Reused buffer

    // Per-process cumulative counters from the previous tick
    struct ProcCounters {
        uint64_t start_token = 0;  // Instance the counters belong to (#118)
        uint64_t user_time = 0;
        uint64_t kernel_time = 0;
        uint64_t io_read_bytes = 0;
        uint64_t io_write_bytes = 0;
    };
    std::unordered_map<int, ProcCounters> previous_proc_counters_;
    std::chrono::steady_clock::time_point previous_snapshot_time_{};

    // PIDs seen fork via the event feed that have not yet appeared in a
    // snapshot; an exit for one of these is a genuinely short-lived process
    // (issue #60). Collection thread only.
    std::unordered_set<int> forked_unseen_pids_;

    // Callback
    std::function<void()> on_data_updated_;
};

} // namespace pex
