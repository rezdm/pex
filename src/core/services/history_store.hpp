#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pex {

struct DataSnapshot;

// One process instance: a PID plus its start token (ProcessInfo::start_token),
// so a later process that reuses the PID is kept apart (issue #118).
// start_token 0 = unknown, which matches any instance of the PID.
struct ProcessInstance {
    int pid = 0;
    uint64_t start_token = 0;
    bool operator==(const ProcessInstance&) const = default;
};

struct ProcessInstanceHash {
    size_t operator()(const ProcessInstance& p) const noexcept {
        return std::hash<uint64_t>{}((p.start_token * 0x9E3779B97F4A7C15ULL) ^ static_cast<uint32_t>(p.pid));
    }
};

// Compact per-process sample recorded every collection tick.
struct ProcessSample {
    int pid = 0;
    uint64_t start_token = 0;
    float cpu_user_percent = 0.0f;    // Share of all cores (0-100)
    float cpu_kernel_percent = 0.0f;  // Share of all cores (0-100)
    float memory_percent = 0.0f;
    int64_t resident_memory = 0;
    float io_read_rate = 0.0f;        // bytes/sec
    float io_write_rate = 0.0f;       // bytes/sec
};

// One tick of recorded history: system aggregates + all process samples.
struct HistorySample {
    std::chrono::system_clock::time_point wall_time;
    std::chrono::steady_clock::time_point snapshot_time;  // DataSnapshot::timestamp
    float cpu_usage = 0.0f;
    int64_t memory_used = 0;
    int64_t memory_total = 0;
    int process_count = 0;
    int thread_count = 0;
    std::vector<float> per_cpu_user;
    std::vector<float> per_cpu_system;
    std::vector<ProcessSample> processes;
};

// Aligned series for charting a set of PIDs (values summed across the set).
// Vectors run oldest -> newest and all have the same length.
struct ProcessHistorySeries {
    std::vector<float> cpu_user;       // % of all cores
    std::vector<float> cpu_kernel;     // % of all cores
    std::vector<float> memory_percent;
    std::vector<std::vector<float>> per_cpu_user;    // [cpu][tick] system-wide
    std::vector<std::vector<float>> per_cpu_kernel;  // [cpu][tick] system-wide
    // DataSnapshot::timestamp of the newest sample included; a live view
    // appending to the series continues after it (issue #127).
    std::chrono::steady_clock::time_point last_snapshot_time{};
};

// Metric selector for aggregation/series queries
enum class HistoryMetric {
    Cpu,      // user+kernel, % of all cores
    Memory,   // % of total memory
    IoRead,   // bytes/sec
    IoWrite   // bytes/sec
};

// Per-process aggregate over a window of ticks ("top consumers", issue #9)
struct ProcessAggregate {
    int pid = 0;
    uint64_t start_token = 0;  // Aggregates are per process instance (#118)
    std::string name;       // Last-known name of this instance
    float avg_cpu = 0.0f;   // Averaged over the whole window (absent ticks = 0)
    float peak_cpu = 0.0f;
    float avg_mem = 0.0f;
    float peak_mem = 0.0f;
    float avg_io_read = 0.0f;
    float peak_io_read = 0.0f;
    float avg_io_write = 0.0f;
    float peak_io_write = 0.0f;
    size_t present_ticks = 0;  // Ticks in the window where the PID existed
};

// Ring buffer of system + per-process samples (issue #9).
// record() is called from the DataStore collection thread; all query and
// export methods are safe to call concurrently from the UI thread.
class HistoryStore {
public:
    explicit HistoryStore(size_t max_samples = kDefaultMaxSamples);

    // Record one tick. Called by DataStore after a snapshot is built.
    void record(const DataSnapshot& snapshot);

    [[nodiscard]] size_t sample_count() const;

    // How many of the most-recent samples have wall_time >= oldest. Lets the UI
    // express "last N minutes" as a real time window instead of a tick count
    // tied to the current refresh interval, which is wrong for history recorded
    // at a since-changed interval (issue #86).
    [[nodiscard]] size_t count_since(std::chrono::system_clock::time_point oldest) const;

    // Summed series for a set of processes (e.g. a subtree), most recent
    // max_points ticks. Ticks where none of them existed contribute 0; samples
    // of an earlier process that held one of the PIDs are not counted.
    [[nodiscard]] ProcessHistorySeries get_series(const std::vector<ProcessInstance>& processes,
                                                  size_t max_points) const;

    // Per-process aggregates over the most recent max_samples ticks.
    // Averages divide by the window tick count (a process alive for half the
    // window with 100% CPU averages 50%) - the "who ate my CPU" semantics.
    [[nodiscard]] std::vector<ProcessAggregate> aggregate(size_t max_samples) const;

    // Single-metric series for one process over the most recent max_points
    // ticks (oldest -> newest, 0 where it did not exist). For sparklines.
    [[nodiscard]] std::vector<float> get_metric_series(ProcessInstance process, HistoryMetric metric,
                                                       size_t max_points) const;

    // Export everything to two CSV files next to each other:
    //   <base>-system.csv    one row per tick (system aggregates)
    //   <base>-processes.csv one row per process per tick
    // Returns true on success; on failure fills 'error'.
    bool export_csv(const std::string& base_path, std::string& error) const;

    static constexpr size_t kDefaultMaxSamples = 600;

private:
    mutable std::mutex mutex_;
    std::deque<HistorySample> samples_;
    size_t max_samples_;
    // Last-known name per process instance
    std::unordered_map<ProcessInstance, std::string, ProcessInstanceHash> process_names_;
};

} // namespace pex
