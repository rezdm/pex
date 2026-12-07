#include "linux_process_killer.hpp"
#include "../common/tree_kill.hpp"
#include <format>
#include <chrono>
#include <csignal>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <thread>
#include <charconv>
#include <sstream>

namespace fs = std::filesystem;

namespace pex {

bool LinuxProcessKiller::read_proc_meta(const int pid, ProcMeta& out) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
    if (!file) return false;

    std::string content;
    std::getline(file, content);

    // Format: pid (comm) state ppid ...
    // comm can contain spaces/parens, so find last ')'
    size_t comm_end = content.rfind(')');
    if (comm_end == std::string::npos) return false;

    std::istringstream iss(content.substr(comm_end + 2));
    std::string state;
    int ppid = 0, pgrp = 0, session = 0, tty_nr = 0, tpgid = 0;
    unsigned int flags = 0;
    uint64_t minflt = 0, cminflt = 0, majflt = 0, cmajflt = 0, utime = 0, stime = 0;
    int64_t cutime = 0, cstime = 0, priority = 0, nice = 0;
    int64_t num_threads = 0, itrealvalue = 0;
    uint64_t starttime = 0;

    iss >> state >> ppid >> pgrp >> session >> tty_nr >> tpgid >> flags
        >> minflt >> cminflt >> majflt >> cmajflt >> utime >> stime
        >> cutime >> cstime >> priority >> nice >> num_threads >> itrealvalue >> starttime;

    if (iss.fail()) {
        return false;
    }

    out.ppid = ppid;
    out.starttime = starttime;
    return true;
}

std::string LinuxProcessKiller::get_kill_error_message(int err) {
    switch (err) {
        case EPERM:
            return "Permission denied. You may need root privileges or CAP_KILL capability to signal this process.";
        case ESRCH:
            return "Process not found. It may have already terminated.";
        case EINVAL:
            return "Invalid signal.";
        default:
            return std::format("Failed to send signal: {} (errno {})", strerror(err), err);
    }
}

// A zombie answers kill(pid, 0) but is already dead — without this check the
// UI reports "may still be running" for processes that terminated but have
// not been reaped yet.
static bool is_zombie(const int pid) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
    if (!file) return false;
    std::string content;
    std::getline(file, content);
    const size_t comm_end = content.rfind(')');
    if (comm_end == std::string::npos || comm_end + 2 >= content.size()) return false;
    return content[comm_end + 2] == 'Z';
}

std::optional<uint64_t> LinuxProcessKiller::process_start_token(const int pid) {
    ProcMeta meta;
    if (pid <= 0 || !read_proc_meta(pid, meta)) return std::nullopt;
    return meta.starttime;
}

KillResult LinuxProcessKiller::kill_process(int pid, bool force,
                                            std::optional<uint64_t> expected_token) {
    KillResult result;

    if (pid <= 0) {
        result.success = false;
        result.error_message = "Invalid PID";
        return result;
    }

    if (auto refusal = check_kill_token(*this, pid, expected_token)) {
        return *refusal;
    }

    const int signal = force ? SIGKILL : SIGTERM;
    const int ret = kill(pid, signal);

    if (ret == -1) {
        result.success = false;
        result.error_message = get_kill_error_message(errno);
        if (errno != ESRCH) {
            result.process_still_running = true;
        }
        return result;
    }

    // Give process a moment to terminate, then check if still alive
    if (!force) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (kill(pid, 0) == 0 && !is_zombie(pid)) {
            // Still running
            result.success = true;
            result.process_still_running = true;
            result.error_message = "SIGTERM sent. Process may still be running. Use Force Kill (SIGKILL) if it doesn't terminate.";
            return result;
        }
    }

    result.success = true;
    result.process_still_running = false;
    return result;
}

KillResult LinuxProcessKiller::kill_process_tree(const int pid, const bool force,
                                                 const std::optional<uint64_t> expected_token,
                                                 const std::vector<KillTarget>& also_kill) {
    if (pid <= 0) {
        return {false, false, "Invalid PID", {}};
    }

    // Fresh (pid, ppid, start time) scan of /proc. The root's identity is
    // checked against this scan, not against an earlier lookup, so a root PID
    // recycled in between can't hand us an unrelated process's tree (#81).
    std::vector<tree_kill::ProcEntry> procs;
    try {
        for (const auto& entry : fs::directory_iterator("/proc")) {
            const auto& name = entry.path().filename().string();
            int p = 0;
            auto [ptr, ec] = std::from_chars(name.data(), name.data() + name.size(), p);
            if (ec != std::errc{} || ptr != name.data() + name.size()) continue;
            if (ProcMeta meta; read_proc_meta(p, meta)) {
                procs.push_back({p, meta.ppid, meta.starttime});
            }
        }
    } catch (const std::exception&) {
        // Iteration failed part-way: work with what was read
    }

    tree_kill::Ops ops;
    ops.token_of = [](const int p) -> std::optional<uint64_t> {
        ProcMeta meta;
        if (!read_proc_meta(p, meta)) return std::nullopt;
        return meta.starttime;
    };
    ops.is_zombie = is_zombie;
    ops.send = [](const int p, const bool f) { return kill(p, f ? SIGKILL : SIGTERM) == 0 ? 0 : errno; };
    ops.permission_denied_message = get_kill_error_message(EPERM);
    return tree_kill::run(pid, expected_token, procs, also_kill, force, ops);
}

} // namespace pex
