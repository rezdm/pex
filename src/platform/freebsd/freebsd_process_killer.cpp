#include "freebsd_process_killer.hpp"
#include "../common/tree_kill.hpp"

#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/proc.h>
#include <signal.h>
#include <cerrno>
#include <cstring>
#include <vector>
#include <thread>
#include <chrono>

namespace pex {

namespace {

// Pack a start time into the opaque token used by IProcessKiller
uint64_t pack_start_time(const struct timeval& start) {
    return static_cast<uint64_t>(start.tv_sec) * 1000000ULL +
           static_cast<uint64_t>(start.tv_usec);
}

bool read_kinfo(const int pid, struct kinfo_proc& kp) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
    size_t len = sizeof(kp);
    return sysctl(mib, 4, &kp, &len, nullptr, 0) == 0 && len == sizeof(kp);
}

// A zombie answers kill(pid, 0) but is already dead — without this check the
// UI reports "may still be running" for processes that terminated but have
// not been reaped yet.
bool is_zombie(const int pid) {
    struct kinfo_proc kp;
    return read_kinfo(pid, kp) && kp.ki_stat == SZOMB;
}

std::optional<uint64_t> current_token(const int pid) {
    struct kinfo_proc kp;
    if (pid <= 0 || !read_kinfo(pid, kp)) return std::nullopt;
    return pack_start_time(kp.ki_start);
}

} // anonymous namespace

std::optional<uint64_t> FreeBSDProcessKiller::process_start_token(const int pid) {
    return current_token(pid);
}

KillResult FreeBSDProcessKiller::kill_process(int pid, bool force,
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

    int sig = force ? SIGKILL : SIGTERM;

    if (::kill(pid, sig) == 0) {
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
            result.error_message = "Permission denied. You may need root privileges or CAP_KILL capability to signal this process.";
            break;
        default:
            result.success = false;
            result.error_message = "Failed to send signal.";
            break;
    }
    return result;
}

KillResult FreeBSDProcessKiller::kill_process_tree(const int pid, const bool force,
                                                   const std::optional<uint64_t> expected_token,
                                                   const std::vector<KillTarget>& also_kill) {
    if (pid <= 0) {
        return {false, false, "Invalid PID", {}};
    }

    // Fresh (pid, ppid, start time) snapshot; the root's identity is checked
    // against it, so a recycled root PID can't hand us another tree (#81).
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t len = 0;
    if (sysctl(mib, 3, nullptr, &len, nullptr, 0) < 0) {
        return {false, false, "Failed to enumerate processes.", {}};
    }
    len = len * 5 / 4;  // Room for processes started since the size query
    std::vector<char> buf(len);
    if (sysctl(mib, 3, buf.data(), &len, nullptr, 0) < 0) {
        return {false, false, "Failed to enumerate processes.", {}};
    }
    const size_t count = len / sizeof(struct kinfo_proc);
    const auto* kp = reinterpret_cast<const struct kinfo_proc*>(buf.data());

    std::vector<tree_kill::ProcEntry> procs;
    procs.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        procs.push_back({kp[i].ki_pid, kp[i].ki_ppid, pack_start_time(kp[i].ki_start)});
    }

    tree_kill::Ops ops;
    ops.token_of = [](const int p) { return current_token(p); };
    ops.is_zombie = is_zombie;
    ops.send = [](const int p, const bool f) { return ::kill(p, f ? SIGKILL : SIGTERM) == 0 ? 0 : errno; };
    ops.permission_denied_message =
        "Permission denied. You may need root privileges to signal this process.";
    return tree_kill::run(pid, expected_token, procs, also_kill, force, ops);
}

} // namespace pex
