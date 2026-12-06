// Dependency-free unit tests for the platform-neutral core (issue #56).
// Run directly (exit code != 0 on failure) or via ctest.

#include "../src/core/format_utils.hpp"
#include "../src/core/services/data_store.hpp"
#include "../src/core/services/history_store.hpp"
#include "../src/core/services/settings.hpp"
#include "../src/core/services/snapshot_diff.hpp"
#ifdef __linux__
#include "../src/platform/linux/procfs/procfs_stat_parse.hpp"
#include "../src/platform/linux/procfs/procfs_net_parse.hpp"
#include <arpa/inet.h>
#endif

#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

namespace {

int g_failures = 0;
int g_checks = 0;

// Portable environment set (setenv is POSIX-only; _putenv_s on Windows).
void set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void check(const bool ok, const char* expr, const char* file, const int line) {
    g_checks++;
    if (!ok) {
        g_failures++;
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expr);
    }
}

#define CHECK(expr) check((expr), #expr, __FILE__, __LINE__)
#define CHECK_EQ(a, b) check((a) == (b), #a " == " #b, __FILE__, __LINE__)

std::string read_whole_file(const std::string& path) {
    std::ifstream f(path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// ---------------------------------------------------------------------------

void test_format_bytes() {
    using pex::format_bytes;

    CHECK_EQ(format_bytes(0), "0B");
    CHECK_EQ(format_bytes(1023), "1023B");
    CHECK_EQ(format_bytes(1024), "1.00K");
    CHECK_EQ(format_bytes(10 * 1024), "10.0K");
    CHECK_EQ(format_bytes(100 * 1024), "100K");
    CHECK_EQ(format_bytes(1536, false), "1.50 KB");
    CHECK_EQ(format_bytes(int64_t{1} << 30), "1.00G");
    CHECK_EQ(format_bytes(int64_t{1} << 40, false), "1.00 TB");
    // Negative values must not underflow into unit scaling
    CHECK_EQ(format_bytes(-5), "-5B");
}

void test_settings_roundtrip(const std::string& tmpdir) {
    // Point Settings at tmpdir via the config-dir env var it reads per
    // platform (APPDATA on Windows, XDG_CONFIG_HOME elsewhere).
#ifdef _WIN32
    set_env("APPDATA", tmpdir.c_str());
#else
    set_env("XDG_CONFIG_HOME", tmpdir.c_str());
#endif

    {
        pex::Settings s;
        s.set_int("test.int", 42);
        s.set_int("test.negative", -7);
        s.set_bool("test.on", true);
        s.set_bool("test.off", false);
        CHECK(s.save());
    }
    {
        pex::Settings s;
        s.load();
        CHECK_EQ(s.get_int("test.int", 0), 42);
        CHECK_EQ(s.get_int("test.negative", 0), -7);
        CHECK_EQ(s.get_bool("test.on", false), true);
        CHECK_EQ(s.get_bool("test.off", true), false);
        // Missing keys fall back to defaults
        CHECK_EQ(s.get_int("test.missing", 123), 123);
        CHECK_EQ(s.get_bool("test.missing", true), true);
    }
}

// Build a single-process snapshot for HistoryStore tests
pex::DataSnapshot make_snapshot(const int pid, const std::string& name,
                                const double cpu_user, const double mem_pct) {
    pex::DataSnapshot snap;
    auto node = std::make_unique<pex::ProcessNode>();
    node->info.pid = pid;
    node->info.name = name;
    node->info.cpu_user_percent = cpu_user;
    node->info.cpu_kernel_percent = cpu_user / 2.0;
    node->info.memory_percent = mem_pct;
    node->info.resident_memory = 1024;
    snap.process_map[pid] = node.get();
    snap.process_tree.push_back(std::move(node));
    snap.cpu_usage = cpu_user;
    snap.memory_used = 512;
    snap.memory_total = 2048;
    snap.process_count = 1;
    snap.thread_count = 2;
    return snap;
}

void test_history_store() {
    pex::HistoryStore hs(3);  // Ring buffer of 3

    hs.record(make_snapshot(1, "proc-a", 10.0, 1.0));
    hs.record(make_snapshot(1, "proc-a", 20.0, 2.0));
    CHECK_EQ(hs.sample_count(), size_t{2});

    hs.record(make_snapshot(1, "proc-a", 30.0, 3.0));
    hs.record(make_snapshot(1, "proc-a", 40.0, 4.0));
    // Ring buffer bounded at 3; oldest sample dropped
    CHECK_EQ(hs.sample_count(), size_t{3});

    // Metric series: oldest -> newest, cpu = user + kernel
    const auto series = hs.get_metric_series(1, pex::HistoryMetric::Cpu, 10);
    CHECK_EQ(series.size(), size_t{3});
    if (series.size() == 3) {
        CHECK_EQ(series.front(), 30.0f);  // 20 + 10
        CHECK_EQ(series.back(), 60.0f);   // 40 + 20
    }
    // Absent PID yields zeros, not gaps
    const auto absent = hs.get_metric_series(999, pex::HistoryMetric::Cpu, 10);
    CHECK_EQ(absent.size(), size_t{3});
    if (!absent.empty()) CHECK_EQ(absent.back(), 0.0f);

    // Aggregation over the window
    const auto aggs = hs.aggregate(10);
    CHECK_EQ(aggs.size(), size_t{1});
    if (!aggs.empty()) {
        CHECK_EQ(aggs[0].pid, 1);
        CHECK_EQ(aggs[0].name, "proc-a");
        CHECK_EQ(aggs[0].present_ticks, size_t{3});
        CHECK_EQ(aggs[0].peak_cpu, 60.0f);
    }

    // Summed series for a PID set
    const auto ps = hs.get_series({1}, 10);
    CHECK_EQ(ps.cpu_user.size(), size_t{3});
    if (!ps.cpu_user.empty()) CHECK_EQ(ps.cpu_user.back(), 40.0f);

    // count_since: all 3 samples are recent (recorded ~now); none in the
    // future. This backs the real-time history windows (issue #86).
    const auto now = std::chrono::system_clock::now();
    CHECK_EQ(hs.count_since(now - std::chrono::hours(1)), size_t{3});
    CHECK_EQ(hs.count_since(now + std::chrono::hours(1)), size_t{0});
}

void test_csv_export_formula_injection(const std::string& tmpdir) {
    pex::HistoryStore hs(4);
    hs.record(make_snapshot(7, "=HYPERLINK(\"http://x\")", 5.0, 1.0));
    hs.record(make_snapshot(7, "=HYPERLINK(\"http://x\")", 5.0, 1.0));

    const std::string base = tmpdir + "/export-test";
    std::string error;
    CHECK(hs.export_csv(base, error));
    if (!error.empty()) std::fprintf(stderr, "export error: %s\n", error.c_str());

    const std::string proc_csv = read_whole_file(base + "-processes.csv");
    CHECK(!proc_csv.empty());
    // Name must be quoted, with inner quotes doubled and the leading '='
    // neutralized so spreadsheets do not evaluate it
    CHECK(proc_csv.find("\"'=HYPERLINK(\"\"http://x\"\")\"") != std::string::npos);
    CHECK(proc_csv.find(",=HYPERLINK") == std::string::npos);

    const std::string sys_csv = read_whole_file(base + "-system.csv");
    CHECK(sys_csv.find("cpu_usage_pct") != std::string::npos);
}

// Snapshot with an arbitrary set of PIDs (flat tree) for diff tests
std::shared_ptr<pex::DataSnapshot> make_pid_snapshot(const std::vector<int>& pids) {
    auto snap = std::make_shared<pex::DataSnapshot>();
    for (const int pid : pids) {
        auto node = std::make_unique<pex::ProcessNode>();
        node->info.pid = pid;
        node->info.name = "proc-" + std::to_string(pid);
        snap->process_map[pid] = node.get();
        snap->process_tree.push_back(std::move(node));
    }
    return snap;
}

// Minimal providers for driving DataStore's tree building from a fixed list.
struct FakeProcessProvider : pex::IProcessDataProvider {
    std::vector<pex::ProcessInfo> processes;
    std::vector<pex::ProcessInfo> get_all_processes(int64_t) override { return processes; }
    std::optional<pex::ProcessInfo> get_process_info(int, int64_t) override { return {}; }
    std::vector<pex::ThreadInfo> get_threads(int) override { return {}; }
    std::string get_thread_stack(int, int64_t) override { return {}; }
    std::vector<pex::FileHandleInfo> get_file_handles(int) override { return {}; }
    std::vector<pex::NetworkConnectionInfo> get_network_connections(int) override { return {}; }
    std::vector<pex::MemoryMapInfo> get_memory_maps(int) override { return {}; }
    std::vector<pex::EnvironmentVariable> get_environment_variables(int) override { return {}; }
    std::vector<pex::LibraryInfo> get_libraries(int) override { return {}; }
    std::vector<pex::ParseError> get_recent_errors() override { return {}; }
    void clear_errors() override {}
};

struct FakeSystemProvider : pex::ISystemDataProvider {
    pex::CpuTimes get_cpu_times() override { return {}; }
    std::vector<pex::CpuTimes> get_per_cpu_times() override { return {}; }
    void get_per_cpu_times(std::vector<pex::CpuTimes>& out) override { out.clear(); }
    pex::MemoryInfo get_memory_info() override { return {}; }
    pex::SwapInfo get_swap_info() override { return {}; }
    pex::LoadAverage get_load_average() override { return {}; }
    pex::UptimeInfo get_uptime() override { return {}; }
    [[nodiscard]] unsigned int get_processor_count() const override { return 1; }
    [[nodiscard]] long get_clock_ticks_per_second() const override { return 100; }
    [[nodiscard]] uint64_t get_boot_time_seconds() const override { return 0; }
    [[nodiscard]] std::string get_system_info_string() const override { return "fake"; }
};

// One collection tick over 'processes'; returns the published snapshot.
std::shared_ptr<pex::DataSnapshot> collect_once(std::vector<pex::ProcessInfo> processes) {
    FakeProcessProvider procs;
    procs.processes = std::move(processes);
    FakeSystemProvider sys;
    pex::DataStore store(&procs, &sys);
    store.start();
    std::shared_ptr<pex::DataSnapshot> snap;
    for (int i = 0; i < 500; i++) {  // up to ~5 s for the first tick
        snap = store.get_snapshot();
        if (snap && !snap->process_map.empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    store.stop();
    return snap;
}

bool is_tree_child(const pex::DataSnapshot& snap, const int child, const int parent) {
    const auto it = snap.process_map.find(parent);
    if (it == snap.process_map.end()) return false;
    for (const auto& c : it->second->children) {
        if (c->info.pid == child) return true;
    }
    return false;
}

// parent_pid as published, or INT_MIN when the process is missing from the map
// (so a regression fails the check instead of throwing out of process_map.at).
int published_parent(const pex::DataSnapshot& snap, const int pid) {
    const auto it = snap.process_map.find(pid);
    return it == snap.process_map.end() ? std::numeric_limits<int>::min()
                                        : it->second->info.parent_pid;
}

bool is_tree_root(const pex::DataSnapshot& snap, const int pid) {
    for (const auto& r : snap.process_tree) {
        if (r->info.pid == pid) return true;
    }
    return false;
}

void test_tree_recycled_parent_pids() {
    using namespace std::chrono_literals;
    const auto t0 = std::chrono::system_clock::time_point{} + 1'000'000s;
    auto proc = [](const int pid, const int ppid, const std::chrono::system_clock::time_point start) {
        pex::ProcessInfo p;
        p.pid = pid;
        p.parent_pid = ppid;
        p.start_time = start;
        p.thread_count = 1;
        return p;
    };

    const auto snap = collect_once({
        proc(1, 0, t0),
        // Windows-style parent cycle: Y (1000) still reports its dead parent's
        // PID 500, which Y's own younger child Z now holds. Before the fix
        // neither was a root and both vanished, with Y's other child 1100.
        proc(1000, 500, t0 + 10s),   // Y
        proc(500, 1000, t0 + 20s),   // Z, Y's child
        proc(1100, 1000, t0 + 30s),  // Y's other child
        // Stale parent without a cycle: P's reported parent Q is younger than
        // P, so Q is not P's real parent.
        proc(600, 700, t0 + 5s),     // P
        proc(700, 1, t0 + 50s),      // Q
        // Legit links: an older parent, an equal (coarse) start time, and an
        // unknown start time on either side all keep the link.
        proc(800, 1, t0 + 5s),
        proc(900, 800, t0 + 5s),
        proc(950, 1, std::chrono::system_clock::time_point{}),
        proc(960, 950, t0 + 1s),
    });
    CHECK(snap != nullptr);
    if (!snap) return;

    // Nothing is dropped: every process is in the map and counted once.
    CHECK_EQ(snap->process_count, 10);
    CHECK_EQ(snap->process_map.size(), size_t{10});
    CHECK_EQ(snap->thread_count, 10);

    // The cycle is broken at the stale link: Y becomes a root, Z stays its child.
    CHECK(is_tree_root(*snap, 1000));
    CHECK(is_tree_child(*snap, 500, 1000));
    CHECK(is_tree_child(*snap, 1100, 1000));
    CHECK_EQ(published_parent(*snap, 1000), -1);
    CHECK_EQ(published_parent(*snap, 500), 1000);

    CHECK(is_tree_root(*snap, 600));
    CHECK_EQ(published_parent(*snap, 600), -1);
    CHECK(is_tree_child(*snap, 700, 1));

    CHECK(is_tree_child(*snap, 800, 1));
    CHECK(is_tree_child(*snap, 900, 800));
    CHECK(is_tree_child(*snap, 950, 1));
    CHECK(is_tree_child(*snap, 960, 950));
    CHECK_EQ(published_parent(*snap, 900), 800);

    CHECK_EQ(snap->process_tree.size(), size_t{3});  // 1, 600, 1000
}

void test_snapshot_diff() {
    const auto older = make_pid_snapshot({1, 2, 5});
    const auto newer = make_pid_snapshot({2, 3, 5, 7});

    const auto diff = pex::compute_snapshot_diff(older, newer.get());
    CHECK_EQ(diff.new_pids.size(), size_t{2});
    CHECK(diff.new_pids.contains(3));
    CHECK(diff.new_pids.contains(7));
    CHECK_EQ(diff.exited_processes.size(), size_t{1});
    if (!diff.exited_processes.empty()) {
        CHECK_EQ(diff.exited_processes[0]->pid, 1);
        CHECK_EQ(diff.exited_processes[0]->name, "proc-1");
    }

    // Identical snapshots: empty diff
    const auto same = pex::compute_snapshot_diff(newer, newer.get());
    CHECK(same.new_pids.empty());
    CHECK(same.exited_processes.empty());

    // No previous snapshot: the first tick must not flash everything green
    const auto first = pex::compute_snapshot_diff(nullptr, newer.get());
    CHECK(first.new_pids.empty());
    CHECK(first.exited_processes.empty());

    // Empty (but non-null) previous snapshot: the DataStore ctor publishes
    // one before the first scan; diffing against it must not flag everything
    // as new (launch green-flash guard).
    const auto empty_prev = make_pid_snapshot({});
    const auto vs_empty = pex::compute_snapshot_diff(empty_prev, newer.get());
    CHECK(vs_empty.new_pids.empty());
    CHECK(vs_empty.exited_processes.empty());

    // Exited ghosts are sorted by PID for deterministic rendering
    const auto empty_now = make_pid_snapshot({});
    const auto all_gone = pex::compute_snapshot_diff(newer, empty_now.get());
    CHECK_EQ(all_gone.exited_processes.size(), size_t{4});
    if (all_gone.exited_processes.size() == 4) {
        CHECK(all_gone.exited_processes[0]->pid < all_gone.exited_processes[1]->pid);
        CHECK(all_gone.exited_processes[2]->pid < all_gone.exited_processes[3]->pid);
    }

    // Exited-process pointers stay valid after the previous snapshot handle is
    // released, because the diff holds its own shared_ptr to it.
    {
        auto prev = make_pid_snapshot({100, 200});
        const auto now = make_pid_snapshot({200});
        auto lifetime_diff = pex::compute_snapshot_diff(prev, now.get());
        prev.reset();  // Drop the caller's handle; diff must keep it alive
        CHECK_EQ(lifetime_diff.exited_processes.size(), size_t{1});
        if (!lifetime_diff.exited_processes.empty()) {
            CHECK_EQ(lifetime_diff.exited_processes[0]->pid, 100);
        }
    }
}

#ifdef __linux__
void test_procfs_thread_stat() {
    using pex::procfs::parse_thread_stat;

    // Synthetic /proc/<tid>/stat. processor is field 39 (=7 here); the adjacent
    // fields are distinct decoys — exit_signal(38)=17, rt_priority(40)=88 — so
    // an off-by-one in the field skip is caught (issue #87). rss(24) is 678,
    // then exactly 14 fields (25..38) precede processor.
    const std::string line =
        "4242 (test proc) R 1 1 1 0 -1 4194560 120 0 1 0 55 22 0 0 20 0 3 0 "
        "987654 123456789 678 18446744073709551615 4194304 4210000 140730000000 "
        "0 0 0 0 0 0 0 0 0 17 7 88 0 0";
    const auto f = parse_thread_stat(line);
    CHECK(f.ok);
    CHECK_EQ(f.state, 'R');
    CHECK_EQ(f.priority, 20);
    CHECK_EQ(f.processor, 7);  // field 39, NOT 88 (field 40) or 17 (field 38)

    // comm containing ')' must not break the last-')' split.
    const auto g = parse_thread_stat(
        "10 (a) b) S 1 1 1 0 -1 0 0 0 0 0 1 2 0 0 19 0 1 0 5 100 20 "
        "0 0 0 0 0 0 0 0 0 0 0 0 0 0 3 0 0");
    CHECK(g.ok);
    CHECK_EQ(g.state, 'S');
    CHECK_EQ(g.processor, 3);

    // Truncated / malformed line: processor stays -1, not garbage.
    const auto h = parse_thread_stat("1 (x) R 1 2 3");
    CHECK_EQ(h.processor, -1);
}

// Encode an address the way the kernel prints it in /proc/net/tcp{,6}:
// every 32-bit word of the address, read straight from memory (host byte
// order), as %08X. Lets the decode test run on any endianness.
std::string kernel_net_hex(const int family, const char* text, const unsigned port) {
    unsigned char bytes[16] = {};
    inet_pton(family, text, bytes);
    const int words = family == AF_INET6 ? 4 : 1;
    std::string out;
    for (int i = 0; i < words; i++) {
        uint32_t word = 0;
        std::memcpy(&word, bytes + i * 4, sizeof(word));
        out += std::format("{:08X}", word);
    }
    return out + std::format(":{:04X}", port);
}

void test_procfs_net_address() {
    using pex::procfs::format_net_address;

    // Round trip through the kernel's encoding, on any host byte order.
    CHECK_EQ(format_net_address(kernel_net_hex(AF_INET6, "::1", 631), true), "[::1]:631");
    CHECK_EQ(format_net_address(kernel_net_hex(AF_INET6, "2001:db8::1", 443), true),
             "[2001:db8::1]:443");
    CHECK_EQ(format_net_address(kernel_net_hex(AF_INET6, "fe80::1c2b:3cff:fe4d:5e6f", 22), true),
             "[fe80::1c2b:3cff:fe4d:5e6f]:22");
    CHECK_EQ(format_net_address(kernel_net_hex(AF_INET6, "::ffff:192.168.1.20", 8080), true),
             "[::ffff:192.168.1.20]:8080");
    CHECK_EQ(format_net_address(kernel_net_hex(AF_INET, "127.0.0.1", 53), false), "127.0.0.1:53");
    CHECK_EQ(format_net_address(kernel_net_hex(AF_INET, "192.168.1.20", 443), false),
             "192.168.1.20:443");

    // Literal lines from a little-endian (x86_64) /proc/net/tcp{,6}. The old
    // decoder byte-swapped each word and showed ::1 as "::1.0.0.0".
    if constexpr (std::endian::native == std::endian::little) {
        CHECK_EQ(format_net_address("00000000000000000000000001000000:0277", true), "[::1]:631");
        CHECK_EQ(format_net_address("B80D0120000000000000000001000000:01BB", true),
                 "[2001:db8::1]:443");
        CHECK_EQ(format_net_address("0100007F:0035", false), "127.0.0.1:53");
    }

    // Wildcards and malformed input.
    CHECK_EQ(format_net_address("00000000000000000000000000000000:0016", true), "[::]:22");
    CHECK_EQ(format_net_address("00000000:0000", false), "0.0.0.0:0");
    CHECK_EQ(format_net_address("1234:0050", true), "[::]:80");          // short address
    CHECK_EQ(format_net_address("0000000000000000000000000000000G:0050", true), "[::]:80");
    CHECK_EQ(format_net_address("no-colon", false), "no-colon");
}
#endif

} // namespace

int main() {
    // Private scratch area for files the tests create (portable: no mkdtemp,
    // which is POSIX-only and rooted at /tmp).
    namespace fs = std::filesystem;
    const auto unique =
        std::chrono::high_resolution_clock::now().time_since_epoch().count();
    const std::string tmpdir =
        (fs::temp_directory_path() / ("pex-tests-" + std::to_string(unique))).string();
    std::error_code ec;
    fs::create_directories(tmpdir, ec);
    if (ec) {
        std::fprintf(stderr, "FATAL: cannot create temp dir %s\n", tmpdir.c_str());
        return 2;
    }

    test_format_bytes();
    test_settings_roundtrip(tmpdir);
    test_history_store();
    test_csv_export_formula_injection(tmpdir);
    test_snapshot_diff();
    test_tree_recycled_parent_pids();
#ifdef __linux__
    test_procfs_thread_stat();
    test_procfs_net_address();
#endif

    std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
