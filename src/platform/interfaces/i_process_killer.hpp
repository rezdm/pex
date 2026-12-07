#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pex {

// One process instance: a PID plus the start token that was current when the
// PID was observed (see IProcessKiller::process_start_token()).
struct KillTarget {
    int pid = 0;
    uint64_t token = 0;
};

struct KillResult {
    bool success = false;
    bool process_still_running = false;
    std::string error_message;
    // Tree kills: processes that were signalled but were still running when
    // the killer stopped waiting. Pass them back as 'also_kill' to escalate:
    // once their parent exits they are reparented, so a fresh walk of the
    // root's tree no longer finds them (issue #116).
    std::vector<KillTarget> survivors;
};

class IProcessKiller {
public:
    virtual ~IProcessKiller() = default;

    // Opaque token identifying a live process *instance* (platform-packed
    // start time). Capture it when a kill is requested (e.g. when the
    // confirmation dialog opens); the kill methods use it to refuse signaling
    // a PID that has since been recycled by an unrelated process.
    // Returns nullopt if the process does not exist or is not readable.
    [[nodiscard]] virtual std::optional<uint64_t> process_start_token(int pid) = 0;

    // expected_token: when set, the PID is verified to still refer to the
    // same process instance immediately before signaling; on mismatch the
    // kill is aborted with an explanatory error.
    virtual KillResult kill_process(int pid, bool force,
                                    std::optional<uint64_t> expected_token = std::nullopt) = 0;
    // also_kill: survivors of an earlier attempt on this tree (KillResult::
    // survivors); each is signalled too if it is still the same instance,
    // even when the root itself is already gone.
    virtual KillResult kill_process_tree(int pid, bool force,
                                         std::optional<uint64_t> expected_token = std::nullopt,
                                         const std::vector<KillTarget>& also_kill = {}) = 0;

    // False when a non-forced kill is not a request the process can handle
    // (Windows: TerminateProcess ends it at once, there is no SIGTERM stage).
    // UIs use it to label the action honestly (issue #114).
    [[nodiscard]] virtual bool supports_graceful_kill() const { return true; }
};

// Shared PID-recycle guard for every killer implementation: returns a failure
// KillResult if 'pid' no longer refers to the process instance identified by
// 'token' (gone or recycled), or nullopt when it is safe to signal. Keeping
// this in one place stops the per-platform copies (and their user-facing
// messages) from drifting apart.
[[nodiscard]] inline std::optional<KillResult> check_kill_token(
    IProcessKiller& killer, const int pid, const std::optional<uint64_t>& token) {
    if (!token) return std::nullopt;
    KillResult result;
    const auto current = killer.process_start_token(pid);
    if (!current) {
        result.error_message = "Process not found. It may have already terminated.";
        return result;
    }
    if (*current != *token) {
        result.error_message =
            "PID was reused by a different process since it was displayed. Kill aborted.";
        return result;
    }
    return std::nullopt;
}

} // namespace pex
