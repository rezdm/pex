#include "windows_process_killer.hpp"

#include <windows.h>
#include <tlhelp32.h>

#include <cstdint>
#include <format>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace pex {

namespace {

uint64_t creation_time_of_handle(HANDLE h) {
    FILETIME create{}, exit_t{}, kernel{}, user{};
    if (!GetProcessTimes(h, &create, &exit_t, &kernel, &user)) return 0;
    ULARGE_INTEGER v;
    v.LowPart = create.dwLowDateTime;
    v.HighPart = create.dwHighDateTime;
    return v.QuadPart;
}

uint64_t creation_time_of(const DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    const uint64_t result = creation_time_of_handle(h);
    CloseHandle(h);
    return result;
}

enum class Outcome { Terminated, Gone, Recycled, Failed };

struct TerminateOutcome {
    Outcome outcome = Outcome::Failed;
    std::string message;
};

// Terminate 'pid' only if it is still the instance created at
// 'expected_created'. The creation time is read from the same handle that
// TerminateProcess uses: with a separate OpenProcess for each step the PID
// could be recycled in between (issue #113).
TerminateOutcome terminate_instance(const DWORD pid, const uint64_t expected_created) {
    HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        const DWORD err = GetLastError();
        if (err == ERROR_INVALID_PARAMETER) {
            return {Outcome::Gone, "Process not found. It may have already terminated."};
        }
        return {Outcome::Failed, err == ERROR_ACCESS_DENIED
            ? "Access denied. Run elevated (Administrator) to terminate this process."
            : std::format("OpenProcess failed (error {})", err)};
    }
    TerminateOutcome result;
    if (creation_time_of_handle(h) != expected_created) {
        result = {Outcome::Recycled,
                  "PID was reused by a different process since it was displayed. Kill aborted."};
    } else if (TerminateProcess(h, 1)) {
        result = {Outcome::Terminated, {}};
    } else if (const DWORD err = GetLastError(); err == ERROR_ACCESS_DENIED) {
        // Also what TerminateProcess reports for a process that is already exiting
        DWORD code = 0;
        result = (GetExitCodeProcess(h, &code) && code != STILL_ACTIVE)
            ? TerminateOutcome{Outcome::Gone, {}}
            : TerminateOutcome{Outcome::Failed,
                               "Access denied. Run elevated (Administrator) to terminate this process."};
    } else {
        result = {Outcome::Failed, std::format("TerminateProcess failed (error {})", err)};
    }
    CloseHandle(h);
    return result;
}

} // namespace

std::optional<uint64_t> WindowsProcessKiller::process_start_token(const int pid) {
    if (pid <= 0) return std::nullopt;
    const uint64_t t = creation_time_of(static_cast<DWORD>(pid));
    if (t == 0) return std::nullopt;
    return t;
}

KillResult WindowsProcessKiller::kill_process(const int pid, bool /*force*/,
                                              const std::optional<uint64_t> expected_token) {
    if (pid <= 4) {  // Idle/System are not killable
        return {false, true, "This system process cannot be terminated.", {}};
    }
    // Without a token, verify against the creation time as of now (this still
    // closes the gap between the check and TerminateProcess).
    const uint64_t expected = expected_token ? *expected_token : creation_time_of(static_cast<DWORD>(pid));
    if (expected == 0) {
        return {false, false, "Process not found. It may have already terminated.", {}};
    }
    const TerminateOutcome r = terminate_instance(static_cast<DWORD>(pid), expected);
    switch (r.outcome) {
        case Outcome::Terminated: return {true, false, {}, {}};
        case Outcome::Failed:     return {false, true, r.message, {}};
        case Outcome::Gone:
        case Outcome::Recycled:   return {false, false, r.message, {}};
    }
    return {false, false, r.message, {}};
}

KillResult WindowsProcessKiller::kill_process_tree(const int pid, bool /*force*/,
                                                   const std::optional<uint64_t> expected_token,
                                                   const std::vector<KillTarget>& also_kill) {
    if (pid <= 4) {
        return {false, true, "This system process cannot be terminated.", {}};
    }
    const auto root = static_cast<DWORD>(pid);

    // Snapshot parent->children plus creation times for PID-reuse guarding:
    // a child is only genuine if it was created after its recorded parent.
    std::map<DWORD, std::vector<DWORD>> children;
    std::map<DWORD, uint64_t> created;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return {false, true, "CreateToolhelp32Snapshot failed", {}};
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        children[entry.th32ParentProcessID].push_back(entry.th32ProcessID);
        created[entry.th32ProcessID] = creation_time_of(entry.th32ProcessID);
    }
    CloseHandle(snapshot);

    // Validate the root against the caller's token on this snapshot, not only
    // before it: if the root exited and its PID was reused in between, the
    // snapshot shows the replacement and its tree (issue #113).
    std::string root_problem;
    if (!created.contains(root) || created[root] == 0) {
        root_problem = "Process not found. It may have already terminated.";
    } else if (expected_token && created[root] != *expected_token) {
        root_problem = "PID was reused by a different process since it was displayed. Kill aborted.";
    }

    // Victims with the creation time each must still have; parents first
    std::vector<KillTarget> order;
    std::set<DWORD> visited;
    if (root_problem.empty()) {
        std::vector<DWORD> stack{root};
        // The creation-time guard below does not break a parent cycle between
        // two processes with equal times (e.g. both 0 = unreadable).
        while (!stack.empty()) {
            const DWORD p = stack.back();
            stack.pop_back();
            if (!visited.insert(p).second) continue;
            order.push_back({static_cast<int>(p), created[p]});
            if (const auto it = children.find(p); it != children.end()) {
                for (const DWORD child : it->second) {
                    // PID-reuse guard: a real child was created after its parent
                    if (child != p && created[child] >= created[p]) {
                        stack.push_back(child);
                    }
                }
            }
        }
    }
    // Processes from an earlier attempt that are no longer under the root
    for (const KillTarget& t : also_kill) {
        if (t.pid > 4 && visited.insert(static_cast<DWORD>(t.pid)).second) {
            order.insert(order.begin(), t);
        }
    }
    if (order.empty()) {
        return {false, false, root_problem, {}};
    }

    int failed = 0;
    int terminated = 0;
    std::string first_error;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {  // Leaves first
        if (it->token == 0) {  // Creation time unreadable: can't verify, don't guess
            failed++;
            continue;
        }
        const TerminateOutcome r = terminate_instance(static_cast<DWORD>(it->pid), it->token);
        if (r.outcome == Outcome::Terminated) {
            terminated++;
        } else if (r.outcome == Outcome::Failed) {
            failed++;
            if (first_error.empty()) first_error = r.message;
        }
    }

    KillResult result;
    if (failed > 0) {
        result.process_still_running = true;
        result.error_message = std::format("Failed to terminate {} process(es) in the tree{}", failed,
                                           first_error.empty() ? std::string(" (may need Administrator).")
                                                               : ": " + first_error);
    } else if (terminated == 0) {
        result.error_message = root_problem.empty()
            ? "Process not found. It may have already terminated." : root_problem;
    } else {
        result.success = true;
    }
    return result;
}

} // namespace pex
