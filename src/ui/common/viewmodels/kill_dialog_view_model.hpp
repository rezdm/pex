#pragma once

#include "../../../platform/interfaces/i_process_killer.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pex {

struct KillDialogViewModel {
    // Visibility
    bool is_visible = false;

    // Target process
    int target_pid = -1;
    std::string target_name;
    // Start token of the process as displayed (from the same snapshot as the
    // name); the killer refuses to signal the PID if it now belongs to a
    // different process (see IProcessKiller, issue #112).
    std::optional<uint64_t> target_token;

    // Kill mode
    bool is_tree_kill = false;
    // False when the platform has no graceful stage (Windows): the first
    // confirmation already ends the process at once (issue #114).
    bool graceful_available = true;

    // Error state
    std::string error_message;
    bool show_force_option = false;  // SIGTERM delivered but something survived
    // Tree kill: processes still running after the last attempt. Force Kill
    // escalates against exactly these, even once reparented (issue #116).
    std::vector<KillTarget> survivors;
};

} // namespace pex
