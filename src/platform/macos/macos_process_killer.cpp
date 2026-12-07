#include "macos_process_killer.hpp"
#include "../common/tree_kill.hpp"

#include <sys/types.h>
#include <libproc.h>
#include <signal.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <thread>
#include <vector>

namespace pex {

namespace {

// libproc process status values (from <sys/proc.h>, inlined to avoid the
// header clashing with other includes): zombie is SZOMB == 5.
constexpr uint32_t kProcZombie = 5;

bool read_bsdinfo(int pid, proc_bsdinfo& bi) {
    return proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) == static_cast<int>(sizeof(bi));
}

uint64_t pack_start_time(const proc_bsdinfo& bi) {
    return static_cast<uint64_t>(bi.pbi_start_tvsec) * 1000000ULL +
           static_cast<uint64_t>(bi.pbi_start_tvusec);
}

bool is_zombie(int pid) {
    proc_bsdinfo bi;
    if (!read_bsdinfo(pid, bi)) return false;
    return bi.pbi_status == kProcZombie;
}

} // namespace

std::optional<uint64_t> MacosProcessKiller::process_start_token(int pid) {
    if (pid <= 0) return std::nullopt;
    proc_bsdinfo bi;
    if (!read_bsdinfo(pid, bi)) return std::nullopt;
    return pack_start_time(bi);
}

KillResult MacosProcessKiller::kill_process(int pid, bool force,
                                            std::optional<uint64_t> expected_token) {
    KillResult result;
    if (pid <= 0) {
        result.error_message = "Invalid PID";
        return result;
    }
    if (auto refusal = check_kill_token(*this, pid, expected_token)) {
        return *refusal;
    }

    const int sig = force ? SIGKILL : SIGTERM;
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
        return result;
    }

    switch (errno) {
        case ESRCH:
            result.error_message = "Process not found. It may have already terminated.";
            break;
        case EPERM:
            result.error_message = "Permission denied. You may need root to signal this process.";
            break;
        default:
            result.error_message = "Failed to send signal.";
            break;
    }
    return result;
}

KillResult MacosProcessKiller::kill_process_tree(const int pid, const bool force,
                                                 const std::optional<uint64_t> expected_token,
                                                 const std::vector<KillTarget>& also_kill) {
    if (pid <= 0) {
        return {false, false, "Invalid PID", {}};
    }

    // Fresh (pid, ppid, start time) snapshot; the root's identity is checked
    // against it, so a recycled root PID can't hand us another tree (#81).
    std::vector<tree_kill::ProcEntry> procs;
    if (const int needed = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0); needed > 0) {
        std::vector<pid_t> pids(needed / sizeof(pid_t) + 16);
        const int got = proc_listpids(PROC_ALL_PIDS, 0, pids.data(),
                                      static_cast<int>(pids.size() * sizeof(pid_t)));
        const int count = got > 0 ? got / static_cast<int>(sizeof(pid_t)) : 0;
        for (int i = 0; i < count; ++i) {
            const int p = pids[i];
            if (p <= 0) continue;
            proc_bsdinfo bi;
            if (!read_bsdinfo(p, bi)) continue;
            procs.push_back({p, static_cast<int>(bi.pbi_ppid), pack_start_time(bi)});
        }
    }

    tree_kill::Ops ops;
    ops.token_of = [](const int p) -> std::optional<uint64_t> {
        proc_bsdinfo bi;
        if (!read_bsdinfo(p, bi)) return std::nullopt;
        return pack_start_time(bi);
    };
    ops.is_zombie = is_zombie;
    ops.send = [](const int p, const bool f) { return ::kill(p, f ? SIGKILL : SIGTERM) == 0 ? 0 : errno; };
    ops.permission_denied_message = "Permission denied. You may need root to signal this process.";
    return tree_kill::run(pid, expected_token, procs, also_kill, force, ops);
}

} // namespace pex
