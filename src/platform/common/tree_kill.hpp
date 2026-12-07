#pragma once

// Platform-neutral core of a Unix-style process tree kill (issue #116):
// walk the tree from a fresh process scan, signal leaves first with a PID-reuse
// check on every victim, wait briefly, and report the processes that are still
// running so the caller can escalate against exactly those instances. Each
// backend supplies the scan and three small primitives (Ops); the logic and
// its messages live here once, and the unit tests drive it with fakes.

#include "../interfaces/i_process_killer.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pex::tree_kill {

// One row of the fresh process scan.
struct ProcEntry {
    int pid = 0;
    int ppid = 0;
    uint64_t token = 0;  // Same units as IProcessKiller::process_start_token()
};

struct Ops {
    // Current start token of 'pid'; nullopt if it is gone or unreadable.
    std::function<std::optional<uint64_t>(int pid)> token_of;
    // True if 'pid' has exited but not been reaped yet.
    std::function<bool(int pid)> is_zombie;
    // Send SIGKILL (force) or SIGTERM: 0 on success, else the errno value.
    std::function<int(int pid, bool force)> send;
    // Message for a signal refused with EPERM.
    std::string permission_denied_message = "Permission denied. You may need root to signal this process.";
    // How long to wait for signalled processes to exit before reporting them
    // as survivors. kill() only queues a signal: right after it returns the
    // target is usually still alive, even under SIGKILL.
    std::chrono::milliseconds term_wait{100};
    std::chrono::milliseconds kill_wait{500};
    std::chrono::milliseconds poll_interval{5};
};

// Victims in signal order: every process before its parent (leaves first).
// A breadth-first walk lists parents before children, so its reverse does the
// opposite. PIDs say nothing about depth once they wrap, so sorting them does
// not work. 'seen' guards against the parent cycles a non-atomic scan can
// produce when a PID is recycled mid-scan.
[[nodiscard]] inline std::vector<KillTarget> leaves_first_order(const int root, const uint64_t root_token,
                                                                const std::vector<ProcEntry>& procs) {
    std::unordered_map<int, std::vector<const ProcEntry*>> children;
    for (const ProcEntry& e : procs) {
        if (e.ppid != e.pid) children[e.ppid].push_back(&e);
    }
    std::vector<KillTarget> order{{root, root_token}};
    std::unordered_set<int> seen{root};
    for (size_t i = 0; i < order.size(); ++i) {
        const auto it = children.find(order[i].pid);
        if (it == children.end()) continue;
        for (const ProcEntry* child : it->second) {
            if (seen.insert(child->pid).second) order.push_back({child->pid, child->token});
        }
    }
    return {order.rbegin(), order.rend()};
}

[[nodiscard]] inline KillResult run(const int root, const std::optional<uint64_t> expected_root_token,
                                    const std::vector<ProcEntry>& procs,
                                    const std::vector<KillTarget>& also_kill,
                                    const bool force, const Ops& ops) {
    // Validate the root against the caller's token on the *fresh* scan: if the
    // root exited and its PID was reused since it was displayed, its current
    // tree belongs to an unrelated process (issue #81).
    std::string root_problem;
    const ProcEntry* root_entry = nullptr;
    for (const ProcEntry& e : procs) {
        if (e.pid == root) {
            root_entry = &e;
            break;
        }
    }
    if (!root_entry) {
        root_problem = "Process not found. It may have already terminated.";
    } else if (expected_root_token && root_entry->token != *expected_root_token) {
        root_problem = "PID was reused by a different process since it was displayed. Kill aborted.";
    }

    std::vector<KillTarget> victims;
    std::unordered_set<int> listed;
    if (root_problem.empty()) {
        victims = leaves_first_order(root, root_entry->token, procs);
        for (const KillTarget& t : victims) listed.insert(t.pid);
    }
    // Survivors of an earlier attempt: no longer under the root once their
    // parent exited (reparented), but still the processes the user meant.
    // Put them first: they are leaves of the original tree.
    std::vector<KillTarget> extra;
    for (const KillTarget& t : also_kill) {
        if (listed.insert(t.pid).second) extra.push_back(t);
    }
    victims.insert(victims.begin(), extra.begin(), extra.end());

    KillResult result;
    if (victims.empty()) {
        result.error_message = root_problem;
        return result;
    }

    int skipped = 0;  // Gone or recycled since the scan: correctly left alone
    int denied = 0;
    int failed = 0;
    std::vector<KillTarget> signalled;
    for (const KillTarget& t : victims) {
        if (const auto current = ops.token_of(t.pid); !current || *current != t.token) {
            skipped++;
            continue;
        }
        if (const int err = ops.send(t.pid, force); err == 0) {
            signalled.push_back(t);
        } else if (err == EPERM) {
            denied++;
        } else if (err != ESRCH) {  // ESRCH: exited in the meantime
            failed++;
        }
    }

    const int not_signalled = denied + failed;
    if (signalled.empty()) {
        result.process_still_running = not_signalled > 0;
        if (denied > 0) {
            result.error_message = ops.permission_denied_message;
        } else if (failed > 0) {
            result.error_message = "Failed to send signal.";
        } else {
            result.error_message = root_problem.empty()
                ? "Process not found. It may have already terminated." : root_problem;
        }
        return result;
    }

    // Wait for the signalled processes (all of them, not just the root: a
    // child can ignore SIGTERM while its parent exits).
    auto still_running = [&ops](const KillTarget& t) {
        const auto current = ops.token_of(t.pid);
        return current && *current == t.token && !ops.is_zombie(t.pid);
    };
    std::vector<KillTarget> alive = signalled;
    const auto deadline = std::chrono::steady_clock::now() + (force ? ops.kill_wait : ops.term_wait);
    while (true) {
        std::erase_if(alive, [&](const KillTarget& t) { return !still_running(t); });
        if (alive.empty() || std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(ops.poll_interval);
    }

    const std::string not_signalled_note = not_signalled == 0 ? std::string{}
        : std::format(" {} process(es) could not be signalled{}.", not_signalled,
                      denied > 0 ? " (permission denied)" : "");
    if (!alive.empty()) {
        result.process_still_running = true;
        result.survivors = alive;
        if (!force) {
            result.success = true;  // Delivered; the UI offers Force Kill
            result.error_message = std::format(
                "SIGTERM sent. {} of {} process(es) still running. Use Force Kill (SIGKILL) if they don't terminate.",
                alive.size(), signalled.size());
        } else {
            result.error_message = std::format("{} process(es) still running after SIGKILL.", alive.size());
        }
        result.error_message += not_signalled_note;
        return result;
    }

    if (not_signalled > 0) {
        result.error_message = "Tree kill partially failed:" + not_signalled_note;
        return result;
    }
    result.success = true;
    if (skipped > 0) {
        result.error_message = std::format(
            "Tree kill completed; {} process(es) skipped (exited or PID reused since the scan).", skipped);
    }
    return result;
}

} // namespace pex::tree_kill
