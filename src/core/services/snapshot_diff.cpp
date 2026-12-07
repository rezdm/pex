#include "snapshot_diff.hpp"
#include "data_store.hpp"

#include <algorithm>
#include <utility>

namespace pex {

SnapshotDiff compute_snapshot_diff(std::shared_ptr<const DataSnapshot> previous,
                                   const DataSnapshot* current) {
    SnapshotDiff diff;
    if (!previous || !current) return diff;

    // DataStore publishes a non-null but empty snapshot from its constructor,
    // before the first /proc scan. Diffing the first populated snapshot
    // against it would mark every process "new" and flash the whole table
    // green on launch; an empty baseline is treated as "no baseline".
    if (previous->process_map.empty()) return diff;

    // A PID held by a different process instance than a tick ago (the PID was
    // reused in between) is an exit plus an arrival, not "unchanged" (#118).
    const auto same_instance = [](const auto& map, const int pid, const ProcessInfo& info) {
        const auto it = map.find(pid);
        return it != map.end() && same_start_token(it->second->info.start_token, info.start_token);
    };
    for (const auto& [pid, node] : current->process_map) {
        if (!same_instance(previous->process_map, pid, node->info)) {
            diff.new_pids.insert(pid);
        }
    }

    for (const auto& [pid, node] : previous->process_map) {
        if (!same_instance(current->process_map, pid, node->info)) {
            diff.exited_processes.push_back(&node->info);
        }
    }
    // process_map iteration order is unstable; keep ghost rows deterministic
    std::ranges::sort(diff.exited_processes,
                      [](const ProcessInfo* a, const ProcessInfo* b) { return a->pid < b->pid; });

    diff.previous_snapshot = std::move(previous);
    return diff;
}

} // namespace pex
