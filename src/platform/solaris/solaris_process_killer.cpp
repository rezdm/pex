#include "solaris_process_killer.hpp"
#include "../common/tree_kill.hpp"

#include <sys/types.h>
#include <procfs.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <charconv>
#include <vector>
#include <filesystem>
#include <thread>
#include <chrono>

namespace fs = std::filesystem;

namespace pex {

namespace {

// Pack a start time into the opaque token used by IProcessKiller
uint64_t pack_start_time(const timestruc_t& start) {
    return static_cast<uint64_t>(start.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(start.tv_nsec);
}

bool read_psinfo(const int pid, psinfo_t& out) {
    const std::string path = "/proc/" + std::to_string(pid) + "/psinfo";
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    const ssize_t n = read(fd, &out, sizeof(out));
    close(fd);
    return n == static_cast<ssize_t>(sizeof(out));
}

// A zombie answers kill(pid, 0) but is already dead — without this check the
// UI reports "may still be running" for processes that terminated but have
// not been reaped yet.
bool is_zombie(const int pid) {
    psinfo_t psinfo;
    return read_psinfo(pid, psinfo) && psinfo.pr_lwp.pr_sname == 'Z';
}

} // anonymous namespace

std::optional<uint64_t> SolarisProcessKiller::process_start_token(const int pid) {
    if (pid <= 0) return std::nullopt;
    psinfo_t psinfo;
    if (!read_psinfo(pid, psinfo)) return std::nullopt;
    return pack_start_time(psinfo.pr_start);
}

KillResult SolarisProcessKiller::kill_process(int pid, bool force,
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

    if (const int sig = force ? SIGKILL : SIGTERM; ::kill(pid, sig) == 0) {
        if (!force) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (::kill(pid, 0) == 0 && !is_zombie(pid)) {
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

    switch (errno) {
        case ESRCH:
            result.success = false;
            result.error_message = "Process not found. It may have already terminated.";
            break;
        case EPERM:
            result.success = false;
            result.error_message = "Permission denied. You may need root privileges or privileges to signal this process.";
            break;
        default:
            result.success = false;
            result.error_message = "Failed to send signal.";
            break;
    }
    return result;
}

KillResult SolarisProcessKiller::kill_process_tree(const int pid, const bool force,
                                                   const std::optional<uint64_t> expected_token,
                                                   const std::vector<KillTarget>& also_kill) {
    if (pid <= 0) {
        return {false, false, "Invalid PID", {}};
    }

    // Fresh (pid, ppid, start time) snapshot of /proc; the root's identity is
    // checked against it, so a recycled root PID can't hand us another tree.
    std::vector<tree_kill::ProcEntry> procs;
    try {
        for (const auto& entry : fs::directory_iterator("/proc")) {
            const std::string name = entry.path().filename().string();
            int proc_pid = 0;
            auto [ptr, ec] = std::from_chars(name.data(), name.data() + name.size(), proc_pid);
            if (ec != std::errc{} || ptr != name.data() + name.size()) continue;
            psinfo_t psinfo;
            if (read_psinfo(proc_pid, psinfo)) {
                procs.push_back({proc_pid, static_cast<int>(psinfo.pr_ppid), pack_start_time(psinfo.pr_start)});
            }
        }
    } catch (const std::exception&) {
        // Iteration failed part-way: work with what was read
    }

    tree_kill::Ops ops;
    ops.token_of = [](const int p) -> std::optional<uint64_t> {
        psinfo_t psinfo;
        if (!read_psinfo(p, psinfo)) return std::nullopt;
        return pack_start_time(psinfo.pr_start);
    };
    ops.is_zombie = is_zombie;
    ops.send = [](const int p, const bool f) { return ::kill(p, f ? SIGKILL : SIGTERM) == 0 ? 0 : errno; };
    ops.permission_denied_message =
        "Permission denied. You may need root privileges to signal this process.";
    return tree_kill::run(pid, expected_token, procs, also_kill, force, ops);
}

} // namespace pex
