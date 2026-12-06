#pragma once

#include "../../core/model/process_info.hpp"
#include "../../core/model/errors.hpp"
#include <vector>
#include <map>
#include <optional>
#include <string>
#include <chrono>
#include <mutex>

namespace pex {

class ProcfsReader {
public:
    std::vector<ProcessInfo> get_all_processes(int64_t total_memory = -1);
    std::optional<ProcessInfo> get_process_info(int pid);
    std::optional<ProcessInfo> get_process_info(int pid, int64_t total_memory);

    static std::vector<ThreadInfo> get_threads(int pid);
    static std::string get_thread_stack(int pid, int64_t tid);

    static std::vector<FileHandleInfo> get_file_handles(int pid);

    static std::vector<NetworkConnectionInfo> get_network_connections(int pid);

    std::vector<MemoryMapInfo> get_memory_maps(int pid);

    static std::vector<EnvironmentVariable> get_environment_variables(int pid);

    // with_resident_size=false reads /proc/<pid>/maps instead of smaps: much
    // cheaper (no page-table walk), but LibraryInfo::resident_size stays 0.
    static std::vector<LibraryInfo> get_libraries(int pid, bool with_resident_size = true);

    // Error reporting
    std::vector<ParseError> get_recent_errors() const;
    void clear_errors();

private:
    static std::string read_file(const std::string& path);

    static std::string read_symlink(const std::string& path);
    std::string get_username(int uid);
    std::map<int, std::string> uid_cache_;

    static std::map<uint64_t, NetworkConnectionInfo> parse_net_file(const std::string& path, const std::string& protocol);

    // Error tracking
    void add_error(const std::string& message);
    mutable std::mutex errors_mutex_;
    std::vector<ParseError> recent_errors_;
    static constexpr size_t kMaxErrors = 10;
};

} // namespace pex
