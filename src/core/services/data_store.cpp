#include "data_store.hpp"
#include "history_store.hpp"
#include <algorithm>
#include <ranges>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace pex {

DataStore::DataStore(IProcessDataProvider* process_provider, ISystemDataProvider* system_provider)
    : process_provider_(process_provider)
    , system_provider_(system_provider) {
    previous_system_cpu_times_ = system_provider_->get_cpu_times();
    previous_per_cpu_times_ = system_provider_->get_per_cpu_times();

    // Create initial empty snapshot
    current_snapshot_ = std::make_shared<DataSnapshot>();
    current_snapshot_->timestamp = std::chrono::steady_clock::now();
}

DataStore::~DataStore() {
    stop();
}

void DataStore::start() {
    if (running_.exchange(true)) return;

    if (event_source_) {
        event_source_->start();  // May fail (no privileges); poll-only then
    }
    collection_thread_ = std::thread(&DataStore::collection_thread_func, this);
}

// NOTE: flags that participate in the cv_ wait predicate (running_,
// force_refresh_) must be written while holding cv_mutex_, otherwise the
// collection thread can evaluate the predicate, get preempted, miss the
// notify, and sleep a full refresh interval (lost wakeup).
void DataStore::stop() {
    {
        std::lock_guard lock(cv_mutex_);
        if (!running_.exchange(false)) return;
    }
    cv_.notify_all();

    if (collection_thread_.joinable()) {
        collection_thread_.join();
    }
    if (event_source_) {
        event_source_->stop();
    }
}

void DataStore::set_refresh_interval(const int ms) {
    {
        std::lock_guard lock(cv_mutex_);
        refresh_interval_ms_ = ms;
        interval_changed_ = true;
    }
    cv_.notify_all();  // Wake the collector so it recomputes its deadline
}

int DataStore::get_refresh_interval() const {
    return refresh_interval_ms_;
}

std::shared_ptr<DataSnapshot> DataStore::get_snapshot() const {
    std::lock_guard lock(data_mutex_);
    return current_snapshot_;
}

// paused_/refresh_pending_ are read-modify-written under cv_mutex_ in all
// three methods below so a refresh_now() racing resume() cannot strand a
// pending refresh (set-after-consume).
void DataStore::refresh_now() {
    {
        std::lock_guard lock(cv_mutex_);
        if (paused_) {
            refresh_pending_ = true;
            return;
        }
        force_refresh_ = true;
    }
    cv_.notify_all();
}

void DataStore::pause() {
    std::lock_guard lock(cv_mutex_);
    paused_ = true;
}

void DataStore::resume() {
    {
        std::lock_guard lock(cv_mutex_);
        paused_ = false;
        if (refresh_pending_.exchange(false)) {
            force_refresh_ = true;
        }
    }
    cv_.notify_all();  // Wake up to resume collection
}

bool DataStore::is_paused() const {
    return paused_;
}

void DataStore::set_on_data_updated(std::function<void()> callback) {
    std::lock_guard lock(data_mutex_);
    on_data_updated_ = std::move(callback);
}

void DataStore::set_history_store(HistoryStore* history) {
    history_store_ = history;
}

void DataStore::set_event_source(IProcessEventSource* source) {
    event_source_ = source;
}

std::vector<ParseError> DataStore::get_recent_errors() const {
    return process_provider_->get_recent_errors();
}

void DataStore::collection_thread_func() {
    // Initial collection
    collect_data();

    auto last_collection = std::chrono::steady_clock::now();
    while (running_) {
        {
            // Wait until one interval has passed since the last collection.
            // The deadline is recomputed when the interval changes: the wait
            // used to wake on the change but resume the old deadline, so
            // going from 5 s to 0.5 s still took up to 5 s (issue #124).
            std::unique_lock lock(cv_mutex_);
            while (running_ && !force_refresh_) {
                const auto deadline = last_collection + std::chrono::milliseconds(refresh_interval_ms_.load());
                if (std::chrono::steady_clock::now() >= deadline) break;
                interval_changed_ = false;
                cv_.wait_until(lock, deadline, [this] {
                    return !running_ || force_refresh_.load() || interval_changed_;
                });
            }
        }

        // Handle force_refresh_ - if paused, retain as pending
        if (force_refresh_.exchange(false) && paused_) {
            refresh_pending_ = true;
        }

        if (running_ && !paused_) {
            collect_data();
        }
        last_collection = std::chrono::steady_clock::now();
    }
}

void DataStore::collect_data() {
    auto new_snapshot = std::make_shared<DataSnapshot>();
    new_snapshot->timestamp = std::chrono::steady_clock::now();

    // Get CPU times for delta calculation (guard against counter regression,
    // e.g. CPU hotplug reordering — unsigned underflow would produce garbage)
    auto current_cpu_times = system_provider_->get_cpu_times();
    const bool system_counters_valid =
        current_cpu_times.total() >= previous_system_cpu_times_.total() &&
        current_cpu_times.active() >= previous_system_cpu_times_.active();
    uint64_t total_cpu_delta = system_counters_valid
        ? current_cpu_times.total() - previous_system_cpu_times_.total()
        : 0;

    // Read memory info once and reuse for processes and system stats
    const auto mem_info = system_provider_->get_memory_info();

    // Get all processes
    auto processes = process_provider_->get_all_processes(mem_info.total);

    // Wall-clock seconds since the previous tick (for I/O rate calculation)
    const double elapsed_sec = (previous_snapshot_time_.time_since_epoch().count() != 0)
        ? std::chrono::duration<double>(new_snapshot->timestamp - previous_snapshot_time_).count()
        : 0.0;
    previous_snapshot_time_ = new_snapshot->timestamp;

    // Calculate CPU percentages / I/O rates and collect current PIDs
    std::set<int> current_pids;
    unsigned int proc_count = system_provider_->get_processor_count();
    for (auto& proc : processes) {
        current_pids.insert(proc.pid);
        // Same PID but another process instance (PID reused since the last
        // tick): its counters are no baseline for this one (issue #118).
        if (auto it = previous_proc_counters_.find(proc.pid);
            it != previous_proc_counters_.end() && same_start_token(it->second.start_token, proc.start_token)) {
            const ProcCounters& prev = it->second;
            const bool counters_valid = proc.user_time >= prev.user_time && proc.kernel_time >= prev.kernel_time;
            if (counters_valid && total_cpu_delta > 0) {
                const uint64_t user_delta = proc.user_time - prev.user_time;
                const uint64_t kernel_delta = proc.kernel_time - prev.kernel_time;
                const uint64_t process_delta = user_delta + kernel_delta;
                proc.cpu_percent = static_cast<double>(process_delta) / total_cpu_delta * 100.0 * proc_count;
                proc.total_cpu_percent = static_cast<double>(process_delta) / total_cpu_delta * 100.0;
                proc.cpu_user_percent = static_cast<double>(user_delta) / total_cpu_delta * 100.0;
                proc.cpu_kernel_percent = static_cast<double>(kernel_delta) / total_cpu_delta * 100.0;
            } else {
                // PID reused or counters wrapped – reset baseline
                proc.cpu_percent = 0.0;
                proc.total_cpu_percent = 0.0;
            }
            // I/O rates: same PID-reuse guard (counters are monotonic per process)
            const bool io_valid = counters_valid &&
                proc.io_read_bytes >= prev.io_read_bytes &&
                proc.io_write_bytes >= prev.io_write_bytes;
            if (io_valid && elapsed_sec > 0.0) {
                proc.io_read_rate = static_cast<double>(proc.io_read_bytes - prev.io_read_bytes) / elapsed_sec;
                proc.io_write_rate = static_cast<double>(proc.io_write_bytes - prev.io_write_bytes) / elapsed_sec;
            }
        }
        previous_proc_counters_[proc.pid] = {proc.start_token, proc.user_time, proc.kernel_time,
                                             proc.io_read_bytes, proc.io_write_bytes};
    }

    // Process churn from the kernel event feed (issue #60). A "short-lived"
    // (unseen) exit is one we can prove lived entirely between polls: we saw
    // its Fork via the event stream and it was never observed in a snapshot.
    // Keying off a tracked fork set — rather than "PID absent from both
    // counter maps" — avoids miscounting the first tick (empty baseline) and
    // processes the poller filtered or failed to parse as short-lived.
    if (event_source_ && event_source_->is_active()) {
        new_snapshot->events_active = true;
        // A PID that polling has now observed in this snapshot is no longer
        // "unseen": drop those *before* draining events, so an exit arriving in
        // the same tick as a PID's first poll-observation is not miscounted as
        // short-lived (issue #84).
        std::erase_if(forked_unseen_pids_,
                      [&current_pids](int pid) { return current_pids.contains(pid); });
        for (const ProcessEvent& ev : event_source_->drain()) {
            switch (ev.type) {
                case ProcessEventType::Fork:
                    new_snapshot->fork_events++;
                    // Born since the last poll and not yet seen in a snapshot.
                    // pid 0 = child unknown (macOS: it exited before the
                    // event source could identify it), nothing to track.
                    if (ev.pid > 0 && !current_pids.contains(ev.pid) &&
                        !previous_proc_counters_.contains(ev.pid)) {
                        forked_unseen_pids_.insert(ev.pid);
                    }
                    break;
                case ProcessEventType::Exec:
                    new_snapshot->exec_events++;
                    break;
                case ProcessEventType::Exit:
                    new_snapshot->exit_events++;
                    if (const auto it = forked_unseen_pids_.find(ev.pid);
                        it != forked_unseen_pids_.end()) {
                        new_snapshot->short_lived_exits++;
                        forked_unseen_pids_.erase(it);
                    }
                    break;
            }
        }
        // Safety bound against leaked forks whose exit event was dropped.
        if (forked_unseen_pids_.size() > 100000) forked_unseen_pids_.clear();
    }

    // Prune stale entries for processes that no longer exist
    std::erase_if(previous_proc_counters_, [&current_pids](const auto& entry) {
        return !current_pids.contains(entry.first);
    });

    // Build process tree
    std::unordered_map<int, std::unique_ptr<ProcessNode>> nodes;
    for (auto& proc : processes) {
        auto node = std::make_unique<ProcessNode>();
        node->info = std::move(proc);
        node->is_expanded = true;
        nodes[node->info.pid] = std::move(node);
    }

    // Split into roots and parent -> children links. A link is kept only if the
    // parent is present and did not start AFTER the child: a parent younger
    // than its child means the reported parent PID was recycled. Windows never
    // re-parents orphans and keeps the dead parent's PID, and on any OS a PID
    // reused during a non-atomic scan can do the same. Kept, such a link hangs
    // the process under an unrelated newer process, and two stale links can
    // form a parent cycle (A -> B -> A) that no root reaches, silently dropping
    // both processes and their subtrees from the tree and process_map. Strict
    // '>' so coarse (e.g. whole-second) equal times keep the link; an unknown
    // (zero) start time never breaks one. A broken link also resets parent_pid
    // to -1, so UI code that walks parent_pid agrees with the tree.
    constexpr std::chrono::system_clock::time_point kUnknownStart{};
    std::set<int> root_pids;
    std::unordered_map<int, std::vector<int>> children_map;
    for (auto& [pid, node] : nodes) {
        ProcessInfo& info = node->info;
        const auto parent_it = info.parent_pid == pid ? nodes.end() : nodes.find(info.parent_pid);
        if (parent_it == nodes.end()) {
            root_pids.insert(pid);
            continue;
        }
        const auto parent_start = parent_it->second->info.start_time;
        if (info.start_time != kUnknownStart && parent_start != kUnknownStart &&
            parent_start > info.start_time) {
            info.parent_pid = -1;  // Recycled parent PID: not our real parent
            root_pids.insert(pid);
            continue;
        }
        children_map[info.parent_pid].push_back(pid);
    }

    // Deterministic sibling order: the unordered_map iteration above is
    // unstable, so sort each parent's children by pid to stop sibling rows
    // shuffling between otherwise-identical refreshes (issue #91).
    for (auto& [ppid, kids] : children_map) {
        std::ranges::sort(kids);
    }

    // Recursive function to attach children
    std::function<void(ProcessNode*, std::unordered_map<int, std::unique_ptr<ProcessNode>>&)> attach_children;
    attach_children = [&](ProcessNode* parent, std::unordered_map<int, std::unique_ptr<ProcessNode>>& all_nodes) {
        if (const auto it = children_map.find(parent->info.pid); it != children_map.end()) {
            for (int child_pid : it->second) {
                if (auto child_it = all_nodes.find(child_pid); child_it != all_nodes.end() && child_it->second) {
                    auto child = std::move(child_it->second);
                    attach_children(child.get(), all_nodes);
                    parent->children.push_back(std::move(child));
                }
            }
        }
    };

    // Build root nodes with their children
    for (int root_pid : root_pids) {
        if (auto it = nodes.find(root_pid); it != nodes.end()) {
            auto root = std::move(it->second);
            attach_children(root.get(), nodes);
            new_snapshot->process_tree.push_back(std::move(root));
        }
    }

    // Whatever is still in 'nodes' was reached from no root: a parent cycle
    // (A -> B -> A) whose links the start-time check above can't call stale
    // (equal or unknown times), plus everything below it. A non-atomic scan
    // and PID reuse can produce one. Without this those processes were
    // counted but missing from the tree and process_map (issue #117).
    // Break each cycle at its oldest member, which becomes a root; the rest
    // of the cycle and its subtree hang from it as reported.
    const auto older = [&](const ProcessInfo& a, const ProcessInfo& b) {
        const bool a_known = a.start_time != kUnknownStart;
        const bool b_known = b.start_time != kUnknownStart;
        if (a_known != b_known) return a_known;
        if (a.start_time != b.start_time) return a.start_time < b.start_time;
        return a.pid < b.pid;
    };
    for (;;) {
        const auto left = std::ranges::find_if(nodes, [](const auto& kv) { return kv.second != nullptr; });
        if (left == nodes.end()) break;
        // Walk up the parent links: every parent of an unreached process is
        // unreached too, so the walk ends by revisiting a cycle member.
        std::vector<int> path;
        std::unordered_set<int> on_path;
        int cur = left->first;
        while (on_path.insert(cur).second) {
            path.push_back(cur);
            const auto it = nodes.find(nodes.at(cur)->info.parent_pid);
            if (it == nodes.end() || !it->second) break;  // Defensive: not a cycle after all
            cur = it->first;
        }
        const auto cycle_start = std::ranges::find(path, cur);
        int cut = *cycle_start;
        for (auto it = cycle_start; it != path.end(); ++it) {
            if (older(nodes.at(*it)->info, nodes.at(cut)->info)) cut = *it;
        }
        auto root = std::move(nodes.at(cut));
        if (auto kids = children_map.find(root->info.parent_pid); kids != children_map.end()) {
            std::erase(kids->second, cut);
        }
        root->info.parent_pid = -1;  // Same convention as a recycled parent
        attach_children(root.get(), nodes);
        new_snapshot->process_tree.push_back(std::move(root));
    }

    // Sort tree by PID
    std::ranges::sort(new_snapshot->process_tree,
                      [](const auto& a, const auto& b) { return a->info.pid < b->info.pid; });

    // Build process map and calculate tree totals
    for (auto& root : new_snapshot->process_tree) {
        build_process_map(root.get(), new_snapshot->process_map);
        calculate_tree_totals(*root);
    }

    // Count threads and running processes
    new_snapshot->thread_count = 0;
    new_snapshot->running_count = 0;
    for (const auto& [_, node] : new_snapshot->process_map) {
        new_snapshot->thread_count += node->info.thread_count;
        if (node->info.state_char == 'R') {
            new_snapshot->running_count++;
        }
    }

    new_snapshot->memory_used = mem_info.used;
    new_snapshot->memory_total = mem_info.total;
    new_snapshot->process_count = static_cast<int>(processes.size());

    if (total_cpu_delta > 0) {
        uint64_t active_delta = current_cpu_times.active() - previous_system_cpu_times_.active();
        new_snapshot->cpu_usage = static_cast<double>(active_delta) / total_cpu_delta * 100.0;
    }

    // Per-CPU usage (reuse pre-allocated buffers)
    system_provider_->get_per_cpu_times(current_per_cpu_times_);
    const size_t cpu_count = current_per_cpu_times_.size();

    // Ensure buffers are sized correctly
    if (per_cpu_usage_buffer_.size() != cpu_count) {
        per_cpu_usage_buffer_.resize(cpu_count, 0.0);
        per_cpu_user_buffer_.resize(cpu_count, 0.0);
        per_cpu_system_buffer_.resize(cpu_count, 0.0);
    }

    if (cpu_count == previous_per_cpu_times_.size()) {
        for (size_t i = 0; i < cpu_count; i++) {
            const auto& cur = current_per_cpu_times_[i];
            const auto& prev = previous_per_cpu_times_[i];
            // Per-CPU counters can regress when CPUs go offline/online and the
            // cpuN index mapping shifts; skip the tick instead of underflowing.
            const bool monotonic =
                cur.total() >= prev.total() &&
                cur.active() >= prev.active() &&
                cur.user + cur.nice >= prev.user + prev.nice &&
                cur.system >= prev.system &&
                cur.irq >= prev.irq &&
                cur.softirq >= prev.softirq;
            if (uint64_t delta_total = monotonic ? cur.total() - prev.total() : 0; delta_total > 0) {
                const uint64_t delta_user = (cur.user + cur.nice) - (prev.user + prev.nice);
                const uint64_t delta_system = cur.system - prev.system;
                const uint64_t delta_irq = cur.irq - prev.irq;
                const uint64_t delta_softirq = cur.softirq - prev.softirq;
                const uint64_t delta_active = cur.active() - prev.active();
                const uint64_t delta_kernel = delta_system + delta_irq + delta_softirq;

                per_cpu_usage_buffer_[i] = static_cast<double>(delta_active) / delta_total * 100.0;
                per_cpu_user_buffer_[i] = static_cast<double>(delta_user) / delta_total * 100.0;
                per_cpu_system_buffer_[i] = static_cast<double>(delta_kernel) / delta_total * 100.0;
            } else {
                per_cpu_usage_buffer_[i] = 0.0;
                per_cpu_user_buffer_[i] = 0.0;
                per_cpu_system_buffer_[i] = 0.0;
            }
        }
    } else {
        std::ranges::fill(per_cpu_usage_buffer_, 0.0);
        std::ranges::fill(per_cpu_user_buffer_, 0.0);
        std::ranges::fill(per_cpu_system_buffer_, 0.0);
    }

    // Copy to snapshot (snapshot needs its own copy for thread safety)
    new_snapshot->per_cpu_usage = per_cpu_usage_buffer_;
    new_snapshot->per_cpu_user = per_cpu_user_buffer_;
    new_snapshot->per_cpu_system = per_cpu_system_buffer_;

    // Swap current to previous (reuses memory)
    std::swap(previous_per_cpu_times_, current_per_cpu_times_);

    // Additional system info
    new_snapshot->swap_info = system_provider_->get_swap_info();
    new_snapshot->load_average = system_provider_->get_load_average();
    new_snapshot->uptime_info = system_provider_->get_uptime();

    // Update previous values
    previous_system_cpu_times_ = current_cpu_times;

    // Record into history before publishing (snapshot is fully built here)
    if (HistoryStore* history = history_store_.load()) {
        history->record(*new_snapshot);
    }

    // Atomically swap the snapshot
    std::function<void()> callback;
    {
        std::lock_guard lock(data_mutex_);
        current_snapshot_ = new_snapshot;
        callback = on_data_updated_;
    }

    // Notify callback outside of lock
    if (callback) {
        callback();
    }
}

void DataStore::calculate_tree_totals(ProcessNode& node) {
    node.tree_working_set = node.info.resident_memory;
    node.tree_memory_percent = node.info.memory_percent;
    node.tree_cpu_percent = node.info.cpu_percent;
    node.tree_total_cpu_percent = node.info.total_cpu_percent;

    for (auto& child : node.children) {
        calculate_tree_totals(*child);
        node.tree_working_set += child->tree_working_set;
        node.tree_memory_percent += child->tree_memory_percent;
        node.tree_cpu_percent += child->tree_cpu_percent;
        node.tree_total_cpu_percent += child->tree_total_cpu_percent;
    }
}

void DataStore::build_process_map(ProcessNode* node, std::unordered_map<int, ProcessNode*>& map) {
    map[node->info.pid] = node;
    for (auto& child : node->children) {
        build_process_map(child.get(), map);
    }
}

} // namespace pex
