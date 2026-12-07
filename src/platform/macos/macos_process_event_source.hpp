#pragma once

#include "../interfaces/i_process_event_source.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace pex {

// Process lifecycle events via kqueue EVFILT_PROC (issue #122). Unlike the
// BSDs, Darwin rejects NOTE_TRACK (ENOTSUP), so the kernel won't follow
// children for us: every PID is attached individually with
// NOTE_FORK|NOTE_EXEC|NOTE_EXIT, and the PID list is rescanned right after
// any NOTE_FORK and at least once a second to attach processes that appeared
// since. NOTE_FORK doesn't name the child, so a rescan pairs new PIDs with
// their parent; a fork whose child already exited by then is reported with
// pid 0 (child unknown). Limits: a process that starts and exits between two
// rescans is never attached, so its exec and exit are missed, and only its
// parent's fork is counted (if that parent is attached). Without root only
// processes the user may observe can be attached. Best-effort: poll-based
// collection stays the source of truth.
class MacosProcessEventSource : public IProcessEventSource {
public:
    MacosProcessEventSource() = default;
    ~MacosProcessEventSource() override;

    MacosProcessEventSource(const MacosProcessEventSource&) = delete;
    MacosProcessEventSource& operator=(const MacosProcessEventSource&) = delete;

    bool start() override;
    void stop() override;
    [[nodiscard]] bool is_active() const override;
    std::vector<ProcessEvent> drain() override;

private:
    void event_thread_func();
    // Register EVFILT_PROC for each PID; returns how many registrations the
    // kernel accepted (EPERM/ESRCH per PID are expected and skipped).
    int attach(const std::vector<int>& pids);
    // Attach PIDs not seen by the previous scan and report each as a Fork;
    // 'forked_parents' (PIDs that sent NOTE_FORK since the last rescan) whose
    // child was not found are reported as a Fork with pid 0.
    void rescan(std::unordered_set<int>& forked_parents, std::vector<ProcessEvent>& batch,
                std::chrono::steady_clock::time_point now);

    int kq_ = -1;
    std::thread event_thread_;
    std::atomic<bool> running_{false};  // Lifecycle: gates the loop and stop()'s join
    std::atomic<bool> active_{false};   // Health: false once the thread leaves its loop

    // PIDs present at the last scan (minus those that exited since). Written
    // by start() before the event thread exists, then only by that thread.
    std::unordered_set<int> known_pids_;

    std::mutex events_mutex_;
    std::vector<ProcessEvent> events_;
    static constexpr size_t kMaxBufferedEvents = 100000;
    static constexpr uintptr_t kWakeIdent = 1;  // EVFILT_USER ident for stop()
    static constexpr std::chrono::seconds kRescanInterval{1};
};

} // namespace pex
