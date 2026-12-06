#include "../procfs_reader.hpp"
#include "procfs_net_parse.hpp"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <set>
#include <charconv>

namespace fs = std::filesystem;

namespace pex {

std::map<uint64_t, NetworkConnectionInfo> ProcfsReader::parse_net_file(const std::string& path, const std::string& protocol) {
    std::map<uint64_t, NetworkConnectionInfo> connections;

    std::ifstream file(path);
    if (!file) return connections;

    std::string line;
    std::getline(file, line); // Skip header

    static const char* tcp_states[] = {
        "", "ESTABLISHED", "SYN_SENT", "SYN_RECV", "FIN_WAIT1", "FIN_WAIT2",
        "TIME_WAIT", "CLOSE", "CLOSE_WAIT", "LAST_ACK", "LISTEN", "CLOSING"
    };

    bool is_ipv6 = protocol.find('6') != std::string::npos;

    while (std::getline(file, line)) {
        std::istringstream iss(line);
        std::string sl_str;
        std::string local_addr, remote_addr;
        std::string state_hex;
        std::string tx_rx, tr_tm, retrnsmt;
        int uid = 0;
        int timeout = 0;
        uint64_t inode = 0;  // Socket inodes are unsigned long; can exceed INT_MAX

        iss >> sl_str >> local_addr >> remote_addr >> state_hex
            >> tx_rx >> tr_tm >> retrnsmt >> uid >> timeout >> inode;

        if (inode == 0) continue;

        int state = 0;
        std::from_chars(state_hex.data(), state_hex.data() + state_hex.size(), state, 16);

        NetworkConnectionInfo conn;
        conn.protocol = protocol;
        conn.local_endpoint = procfs::format_net_address(local_addr, is_ipv6);
        conn.remote_endpoint = procfs::format_net_address(remote_addr, is_ipv6);
        conn.inode = inode;

        if (protocol.starts_with("tcp")) {
            conn.state = (state < 12) ? tcp_states[state] : "UNKNOWN";
        } else {
            conn.state = "-";
        }

        connections[inode] = std::move(conn);
    }

    return connections;
}

std::vector<NetworkConnectionInfo> ProcfsReader::get_network_connections(const int pid) {
    std::vector<NetworkConnectionInfo> result;

    std::set<uint64_t> socket_inodes;
    const std::string proc_path = "/proc/" + std::to_string(pid);
    const std::string fd_path = proc_path + "/fd";

    try {
        for (const auto& entry : fs::directory_iterator(fd_path)) {
            try {
                std::string link = read_symlink(entry.path().string());
                if (link.starts_with("socket:[")) {
                    uint64_t inode = 0;
                    const auto start = link.data() + 8;
                    const auto end = link.data() + link.size() - 1;
                    std::from_chars(start, end, inode);
                    if (inode > 0) socket_inodes.insert(inode);
                }
            } catch (const std::exception&) {
                continue;
            }
        }
    } catch (const std::exception&) {
        return result;
    }

    if (socket_inodes.empty()) return result;

    // Read the net tables through /proc/<pid>/net/ so we see the *target
    // process's* network namespace (containers, systemd PrivateNetwork, ...).
    // /proc/net/ would only show pex's own namespace.
    auto tcp = parse_net_file(proc_path + "/net/tcp", "tcp");
    auto tcp6 = parse_net_file(proc_path + "/net/tcp6", "tcp6");
    auto udp = parse_net_file(proc_path + "/net/udp", "udp");
    auto udp6 = parse_net_file(proc_path + "/net/udp6", "udp6");

    for (uint64_t inode : socket_inodes) {
        if (auto itTcp4 = tcp.find(inode); itTcp4 != tcp.end()) {
            result.push_back(itTcp4->second);
        } else if (auto itTcp6 = tcp6.find(inode); itTcp6 != tcp6.end()) {
            result.push_back(itTcp6->second);
        } else if (auto itUdp4 = udp.find(inode); itUdp4 != udp.end()) {
            result.push_back(itUdp4->second);
        } else if (auto itUdp6 = udp6.find(inode); itUdp6 != udp6.end()) {
            result.push_back(itUdp6->second);
        }
    }

    return result;
}

} // namespace pex
