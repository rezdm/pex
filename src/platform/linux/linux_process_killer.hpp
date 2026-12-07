#pragma once

#include "../interfaces/i_process_killer.hpp"
#include <vector>
#include <cstdint>

namespace pex {

class LinuxProcessKiller : public IProcessKiller {
public:
    LinuxProcessKiller() = default;
    ~LinuxProcessKiller() override = default;

    [[nodiscard]] std::optional<uint64_t> process_start_token(int pid) override;
    KillResult kill_process(int pid, bool force,
                            std::optional<uint64_t> expected_token) override;
    KillResult kill_process_tree(int pid, bool force,
                                 std::optional<uint64_t> expected_token,
                                 const std::vector<KillTarget>& also_kill) override;

private:
    struct ProcMeta {
        int ppid = -1;
        uint64_t starttime = 0;
    };

    static std::string get_kill_error_message(int err);
    static bool read_proc_meta(int pid, ProcMeta& out);
};

} // namespace pex
