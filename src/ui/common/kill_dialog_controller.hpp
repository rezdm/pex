#pragma once

// Kill-dialog behaviour shared by the GUI and the TUI, so the two frontends
// can't drift apart again (issue #80) and the logic is unit-testable.

#include "viewmodels/kill_dialog_view_model.hpp"
#include "../../core/model/process_info.hpp"
#include "../../platform/interfaces/i_process_killer.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace pex::kill_dialog {

// Open the dialog for a process as it was displayed. The identity token comes
// from the same snapshot as the PID and name on screen: a live lookup here
// would authorize whatever process has reused the PID since the snapshot was
// taken, while the dialog still shows the old name (issue #112).
inline void open(KillDialogViewModel& kd, IProcessKiller& killer,
                 const ProcessInfo& info, const bool tree) {
    kd = KillDialogViewModel{};
    kd.is_visible = true;
    kd.target_pid = info.pid;
    kd.target_name = info.name;
    kd.target_token = info.start_token != 0 ? std::optional<uint64_t>(info.start_token)
                                            : killer.process_start_token(info.pid);
    kd.is_tree_kill = tree;
    kd.graceful_available = killer.supports_graceful_kill();
}

inline void close(KillDialogViewModel& kd) {
    kd = KillDialogViewModel{};
}

// Run the kill the user confirmed; closes the dialog on a clean result,
// otherwise leaves the error (and, if useful, a Force Kill offer) in it.
inline void execute(KillDialogViewModel& kd, IProcessKiller& killer, const bool force) {
    if (kd.target_pid <= 0) return;

    // No token means the process was already gone (or unreadable) when the
    // dialog opened. Signaling now would hit whatever has since recycled the
    // PID with no way to verify identity, so refuse.
    if (!kd.target_token) {
        kd.error_message = "Process no longer exists (its PID may have been reused). Kill aborted.";
        kd.show_force_option = false;
        return;
    }

    const KillResult result = kd.is_tree_kill
        ? killer.kill_process_tree(kd.target_pid, force, kd.target_token, kd.survivors)
        : killer.kill_process(kd.target_pid, force, kd.target_token);

    if (result.success && !result.process_still_running) {
        close(kd);
        return;
    }
    kd.survivors = result.survivors;
    kd.error_message = !result.error_message.empty() ? result.error_message
                     : result.success ? std::string{} : std::string("Kill failed.");
    // Offer SIGKILL only when SIGTERM was delivered and something is still
    // running: a signal refused with EPERM won't go through as SIGKILL either,
    // and the refusal message must stay visible (issue #128).
    kd.show_force_option = !force && result.success && result.process_still_running &&
                           kd.graceful_available;
}

} // namespace pex::kill_dialog
