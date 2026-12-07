#include "macos_process_event_source.hpp"

#include <sys/event.h>
#include <sys/types.h>
#include <sys/proc_info.h>
#include <libproc.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <vector>

namespace pex {

namespace {

constexpr uint32_t kProcNotes = NOTE_FORK | NOTE_EXEC | NOTE_EXIT;

std::vector<int> list_pids() {
    std::vector<int> result;
    const int needed = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (needed <= 0) return result;
    std::vector<pid_t> pids(static_cast<size_t>(needed) / sizeof(pid_t) + 16);
    const int got = proc_listpids(PROC_ALL_PIDS, 0, pids.data(),
                                  static_cast<int>(pids.size() * sizeof(pid_t)));
    const int count = got > 0 ? got / static_cast<int>(sizeof(pid_t)) : 0;
    result.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        if (pids[static_cast<size_t>(i)] > 0) result.push_back(static_cast<int>(pids[static_cast<size_t>(i)]));
    }
    return result;
}

int parent_of(const int pid) {
    struct proc_bsdinfo bi;
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) != static_cast<int>(sizeof(bi))) {
        return 0;
    }
    return static_cast<int>(bi.pbi_ppid);
}

} // namespace

MacosProcessEventSource::~MacosProcessEventSource() {
    stop();
}

int MacosProcessEventSource::attach(const std::vector<int>& pids) {
    // EV_RECEIPT makes the kernel answer every change with an EV_ERROR entry
    // whose data is 0 (accepted) or the errno for that PID, instead of
    // stopping at the first failure.
    constexpr size_t kChunk = 256;
    std::vector<struct kevent> changes;
    std::vector<struct kevent> receipts;
    int accepted = 0;
    for (size_t first = 0; first < pids.size(); first += kChunk) {
        const size_t n = std::min(kChunk, pids.size() - first);
        changes.resize(n);
        receipts.resize(n);
        for (size_t i = 0; i < n; ++i) {
            EV_SET(&changes[i], static_cast<uintptr_t>(pids[first + i]), EVFILT_PROC,
                   EV_ADD | EV_RECEIPT, kProcNotes, 0, nullptr);
        }
        const struct timespec no_wait{0, 0};
        const int got = kevent(kq_, changes.data(), static_cast<int>(n),
                               receipts.data(), static_cast<int>(n), &no_wait);
        for (int i = 0; i < got; ++i) {
            const struct kevent& r = receipts[static_cast<size_t>(i)];
            if ((r.flags & EV_ERROR) && r.data == 0) accepted++;
        }
    }
    return accepted;
}

bool MacosProcessEventSource::start() {
    if (running_) return true;

    kq_ = kqueue();
    if (kq_ < 0) return false;

    // Wake-up event for stop()
    struct kevent wake;
    EV_SET(&wake, kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (kevent(kq_, &wake, 1, nullptr, 0, nullptr) < 0) {
        close(kq_);
        kq_ = -1;
        return false;
    }

    // Attach to every existing process (NOTE_TRACK is not supported on
    // Darwin, issue #122). Per-PID failures (EPERM for foreign processes
    // without root, ESRCH for races) are expected; only a feed that can't
    // attach to anything at all (not even this process) is unavailable.
    const std::vector<int> pids = list_pids();
    known_pids_ = std::unordered_set<int>(pids.begin(), pids.end());
    if (attach(pids) == 0) {
        close(kq_);
        kq_ = -1;
        known_pids_.clear();
        return false;
    }

    running_ = true;
    active_ = true;
    event_thread_ = std::thread(&MacosProcessEventSource::event_thread_func, this);
    return true;
}

void MacosProcessEventSource::stop() {
    if (!running_.exchange(false)) return;

    struct kevent trigger;
    EV_SET(&trigger, kWakeIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    (void)kevent(kq_, &trigger, 1, nullptr, 0, nullptr);

    if (event_thread_.joinable()) {
        event_thread_.join();
    }

    close(kq_);
    kq_ = -1;
    known_pids_.clear();
}

bool MacosProcessEventSource::is_active() const {
    // Health, not lifecycle: false once the thread has exited (including an
    // abnormal kevent() failure), so DataStore stops advertising the feed.
    return active_;
}

std::vector<ProcessEvent> MacosProcessEventSource::drain() {
    std::vector<ProcessEvent> result;
    std::lock_guard lock(events_mutex_);
    result.swap(events_);
    return result;
}

void MacosProcessEventSource::rescan(std::unordered_set<int>& forked_parents,
                                     std::vector<ProcessEvent>& batch,
                                     const std::chrono::steady_clock::time_point now) {
    const std::vector<int> pids = list_pids();
    if (pids.empty()) return;  // Listing failed: keep the previous view

    std::vector<int> fresh;
    for (const int pid : pids) {
        if (!known_pids_.contains(pid)) fresh.push_back(pid);
    }
    known_pids_ = std::unordered_set<int>(pids.begin(), pids.end());

    // Every new PID was forked since the last scan. Report it with its real
    // parent, which also accounts for that parent's NOTE_FORK (several forks
    // can coalesce into one NOTE_FORK, so match by parent, not by count).
    for (const int pid : fresh) {
        const int parent = parent_of(pid);
        ProcessEvent ev;
        ev.type = ProcessEventType::Fork;
        ev.pid = pid;
        ev.parent_pid = parent;
        ev.timestamp = now;
        batch.push_back(ev);
        forked_parents.erase(parent);
    }
    (void)attach(fresh);

    // A NOTE_FORK whose child is already gone: the fork happened, but the
    // child's PID can't be known any more.
    for (const int parent : forked_parents) {
        ProcessEvent ev;
        ev.type = ProcessEventType::Fork;
        ev.pid = 0;
        ev.parent_pid = parent;
        ev.timestamp = now;
        batch.push_back(ev);
    }
    forked_parents.clear();
}

void MacosProcessEventSource::event_thread_func() {
    struct ClearActiveOnExit {
        std::atomic<bool>& flag;
        ~ClearActiveOnExit() { flag = false; }
    } clear_active{active_};

    struct kevent kevs[64];
    std::unordered_set<int> forked_parents;  // Sent NOTE_FORK since the last rescan
    auto last_rescan = std::chrono::steady_clock::now();

    while (running_) {
        // Wake at least once per rescan interval to attach new processes
        const struct timespec timeout{static_cast<time_t>(kRescanInterval.count()), 0};
        const int n = kevent(kq_, nullptr, 0, kevs, 64, &timeout);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        const auto now = std::chrono::steady_clock::now();

        // Accumulate this wakeup's edges locally and publish under one lock.
        std::vector<ProcessEvent> batch;
        auto emit = [&](const ProcessEventType type, const int pid, const int code) {
            ProcessEvent out;
            out.type = type;
            out.pid = pid;
            out.exit_code = code;
            out.timestamp = now;
            batch.push_back(out);
        };

        for (int i = 0; i < n; ++i) {
            const struct kevent& kev = kevs[i];
            if (kev.filter == EVFILT_USER) {
                if (!running_) return;
                continue;
            }
            if (kev.filter != EVFILT_PROC || (kev.flags & EV_ERROR)) continue;

            const int pid = static_cast<int>(kev.ident);
            if (kev.fflags & NOTE_FORK) {
                forked_parents.insert(pid);  // Child identified by the rescan below
            }
            if (kev.fflags & NOTE_EXEC) {
                emit(ProcessEventType::Exec, pid, 0);
            }
            if (kev.fflags & NOTE_EXIT) {
                emit(ProcessEventType::Exit, pid, static_cast<int>(kev.data));
                // The knote is gone with the process; forget the PID so a
                // process that reuses it is attached as new.
                known_pids_.erase(pid);
            }
        }

        // Rescan at once after a fork (the child is most likely still alive)
        // and otherwise once per interval.
        if (!forked_parents.empty() || now - last_rescan >= kRescanInterval) {
            rescan(forked_parents, batch, now);
            last_rescan = now;
        }

        if (!batch.empty()) {
            std::lock_guard lock(events_mutex_);
            if (events_.size() + batch.size() > kMaxBufferedEvents) {
                const size_t overflow = events_.size() + batch.size() - kMaxBufferedEvents;
                events_.erase(events_.begin(),
                              events_.begin() + static_cast<long>(std::min(overflow, events_.size())));
            }
            events_.insert(events_.end(), batch.begin(), batch.end());
        }
    }
}

} // namespace pex
