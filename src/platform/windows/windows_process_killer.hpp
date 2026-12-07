#pragma once

#include "../interfaces/i_process_killer.hpp"

#include <vector>

namespace pex {

// Windows process killer (issue #43). Windows has no SIGTERM equivalent;
// "graceful" and "force" both use TerminateProcess, and the UI says so
// (supports_graceful_kill). Every termination is guarded against PID reuse by
// comparing creation times on the handle that terminates (issue #113).
class WindowsProcessKiller final : public IProcessKiller {
public:
    [[nodiscard]] std::optional<uint64_t> process_start_token(int pid) override;
    KillResult kill_process(int pid, bool force,
                            std::optional<uint64_t> expected_token) override;
    KillResult kill_process_tree(int pid, bool force,
                                 std::optional<uint64_t> expected_token,
                                 const std::vector<KillTarget>& also_kill) override;
    [[nodiscard]] bool supports_graceful_kill() const override { return false; }
};

} // namespace pex
