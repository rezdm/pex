#include "imgui_app.hpp"
#include <string_view>
#include "imgui.h"
#include <charconv>
#include <algorithm>
#include <numeric>
#include <unistd.h>  // geteuid/getpid for the privilege note

namespace pex {

namespace {

// Start of a memory map's address range ("7f12a000-7f12b000",
// "0x00007ff6a0000000", ...) as a number, for sorting.
uint64_t map_start_address(const std::string& address) {
    std::string_view v = address;
    if (v.starts_with("0x") || v.starts_with("0X")) v.remove_prefix(2);
    uint64_t value = 0;
    std::from_chars(v.data(), v.data() + v.size(), value, 16);  // Stops at '-'
    return value;
}

} // namespace

void ImGuiApp::render_details_access_note(bool list_empty) {
    // Only nudge when a tab is empty, we are unprivileged, and the target is
    // another process: our own process is always fully readable, and a
    // privileged run that shows nothing genuinely has nothing. The wording
    // stays conditional so it is still honest for a genuinely-empty list.
    if (!list_empty || geteuid() == 0) return;
    const int pid = view_model_.details_panel.details_pid;
    if (pid <= 0 || pid == getpid()) return;
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.2f, 1.0f));
    ImGui::TextWrapped(
        "Nothing to show. Inspecting another process's files, sockets, threads or "
        "memory may require elevated privileges — run pex with sudo, or see "
        "PRIVILEGES.md.");
    ImGui::PopStyleColor();
}

void ImGuiApp::render_file_handles_tab() {
    auto& dp = view_model_.details_panel;
    render_details_access_note(dp.file_handles.empty());

    if (ImGui::BeginTable("FileHandles", 3,
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter |
            ImGuiTableFlags_Sortable)) {

        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("FD", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 100);
        ImGui::TableSetupColumn("Path", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        bool needs_sort = dp.details_dirty;
        if (ImGuiTableSortSpecs* sort_specs = ImGui::TableGetSortSpecs()) {
            if (sort_specs->SpecsDirty && sort_specs->SpecsCount > 0) {
                const auto& spec = sort_specs->Specs[0];
                dp.file_handles_sort.column = spec.ColumnIndex;
                dp.file_handles_sort.ascending = (spec.SortDirection == ImGuiSortDirection_Ascending);
                sort_specs->SpecsDirty = false;
                needs_sort = true;
            }
        }

        if (needs_sort && !dp.file_handles.empty()) {
            const int col = dp.file_handles_sort.column;
            const bool asc = dp.file_handles_sort.ascending;
            std::ranges::sort(dp.file_handles, [col, asc](const FileHandleInfo& a, const FileHandleInfo& b) {
                int result = 0;
                switch (col) {
                    case 0: result = a.fd - b.fd; break;
                    case 1: result = a.type.compare(b.type); break;
                    case 2: result = a.path.compare(b.path); break;
                    default: result = 0;
                }
                return asc ? (result < 0) : (result > 0);
            });
            dp.details_dirty = false;
        }

        for (const auto&[fd, type, path] : dp.file_handles) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%d", fd);
            ImGui::TableNextColumn();
            ImGui::Text("%s", type.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s", path.c_str());
        }

        ImGui::EndTable();
    }
}

void ImGuiApp::render_network_tab() {
    auto& dp = view_model_.details_panel;
    render_details_access_note(dp.network_connections.empty());

    auto normalize_ip = [](std::string ip) -> std::string {
        if (ip.size() >= 2 && ip.front() == '[' && ip.back() == ']') {
            ip = ip.substr(1, ip.size() - 2);
        }
        return ip;
    };

    auto parse_endpoint = [&normalize_ip](const std::string& endpoint) -> std::pair<std::string, uint16_t> {
        const size_t colon_pos = endpoint.rfind(':');
        if (colon_pos == std::string::npos) return {endpoint, 0};

        std::string ip = normalize_ip(endpoint.substr(0, colon_pos));
        uint16_t port = 0;
        std::from_chars(endpoint.data() + colon_pos + 1,
                       endpoint.data() + endpoint.size(), port);
        return {ip, port};
    };

    auto get_port = [](const std::string& endpoint) -> uint16_t {
        const size_t colon_pos = endpoint.rfind(':');
        if (colon_pos == std::string::npos) return 0;
        uint16_t port = 0;
        std::from_chars(endpoint.data() + colon_pos + 1,
                       endpoint.data() + endpoint.size(), port);
        return port;
    };

    if (ImGui::BeginTable("Network", 8,
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter |
            ImGuiTableFlags_Sortable)) {

        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Protocol", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableSetupColumn("Local Address", ImGuiTableColumnFlags_WidthFixed, 160);
        ImGui::TableSetupColumn("Local Host", ImGuiTableColumnFlags_WidthFixed, 140);
        ImGui::TableSetupColumn("Local Port", ImGuiTableColumnFlags_WidthFixed, 80);
        ImGui::TableSetupColumn("Remote Address", ImGuiTableColumnFlags_WidthFixed, 160);
        ImGui::TableSetupColumn("Remote Host", ImGuiTableColumnFlags_WidthFixed, 140);
        ImGui::TableSetupColumn("Remote Port", ImGuiTableColumnFlags_WidthFixed, 80);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        bool needs_sort = dp.details_dirty;
        if (ImGuiTableSortSpecs* sort_specs = ImGui::TableGetSortSpecs()) {
            if (sort_specs->SpecsDirty && sort_specs->SpecsCount > 0) {
                const auto& spec = sort_specs->Specs[0];
                dp.network_sort.column = spec.ColumnIndex;
                dp.network_sort.ascending = (spec.SortDirection == ImGuiSortDirection_Ascending);
                sort_specs->SpecsDirty = false;
                needs_sort = true;
            }
        }

        if (needs_sort && !dp.network_connections.empty()) {
            const int col = dp.network_sort.column;
            const bool asc = dp.network_sort.ascending;

            // Pre-resolve hostnames before sorting to avoid DNS lookups in comparator
            std::vector<std::string> local_hosts, remote_hosts;
            if (col == 2 || col == 5) {
                local_hosts.reserve(dp.network_connections.size());
                remote_hosts.reserve(dp.network_connections.size());
                for (const auto& conn : dp.network_connections) {
                    auto [lip, _lp] = parse_endpoint(conn.local_endpoint);
                    auto [rip, _rp] = parse_endpoint(conn.remote_endpoint);
                    std::string lh = name_resolver_.get_hostname(lip);
                    std::string rh = name_resolver_.get_hostname(rip);
                    local_hosts.push_back(lh.empty() ? conn.local_endpoint : lh);
                    remote_hosts.push_back(rh.empty() ? conn.remote_endpoint : rh);
                }
            }

            // Build index array and sort indices
            std::vector<size_t> indices(dp.network_connections.size());
            std::iota(indices.begin(), indices.end(), 0);

            std::ranges::sort(indices, [&](size_t ai, size_t bi) {
                const auto& a = dp.network_connections[ai];
                const auto& b = dp.network_connections[bi];
                int result = 0;
                switch (col) {
                    case 0: result = a.protocol.compare(b.protocol); break;
                    case 1: result = a.local_endpoint.compare(b.local_endpoint); break;
                    case 2: result = local_hosts[ai].compare(local_hosts[bi]); break;
                    case 3: result = static_cast<int>(get_port(a.local_endpoint)) - static_cast<int>(get_port(b.local_endpoint)); break;
                    case 4: result = a.remote_endpoint.compare(b.remote_endpoint); break;
                    case 5: result = remote_hosts[ai].compare(remote_hosts[bi]); break;
                    case 6: result = static_cast<int>(get_port(a.remote_endpoint)) - static_cast<int>(get_port(b.remote_endpoint)); break;
                    case 7: result = a.state.compare(b.state); break;
                    default: result = 0;
                }
                return asc ? (result < 0) : (result > 0);
            });

            // Reorder connections according to sorted indices
            std::vector<NetworkConnectionInfo> sorted;
            sorted.reserve(dp.network_connections.size());
            for (size_t idx : indices) {
                sorted.push_back(std::move(dp.network_connections[idx]));
            }
            dp.network_connections = std::move(sorted);

            dp.details_dirty = false;
        }

        auto base_protocol = [](const std::string& proto) -> std::string {
            if (proto.starts_with("tcp")) return "tcp";
            if (proto.starts_with("udp")) return "udp";
            return proto;
        };

        for (const auto& conn : dp.network_connections) {
            auto [local_ip, local_port] = parse_endpoint(conn.local_endpoint);
            auto [remote_ip, remote_port] = parse_endpoint(conn.remote_endpoint);

            std::string local_host = name_resolver_.get_hostname(local_ip);
            std::string remote_host = name_resolver_.get_hostname(remote_ip);

            std::string proto_base = base_protocol(conn.protocol);
            std::string local_service = name_resolver_.get_service_name(local_port, proto_base);
            std::string remote_service = name_resolver_.get_service_name(remote_port, proto_base);

            ImGui::TableNextRow();

            ImGui::TableNextColumn();
            ImGui::Text("%s", conn.protocol.c_str());

            ImGui::TableNextColumn();
            ImGui::Text("%s", conn.local_endpoint.c_str());

            ImGui::TableNextColumn();
            if (!local_host.empty()) {
                ImGui::TextColored(ImVec4(0.5f, 0.8f, 0.5f, 1.0f), "%s", local_host.c_str());
            } else {
                ImGui::TextDisabled("-");
            }

            ImGui::TableNextColumn();
            if (!local_service.empty()) {
                ImGui::Text("%s", local_service.c_str());
            } else {
                ImGui::Text("%d", local_port);
            }

            ImGui::TableNextColumn();
            ImGui::Text("%s", conn.remote_endpoint.c_str());

            ImGui::TableNextColumn();
            if (!remote_host.empty()) {
                ImGui::TextColored(ImVec4(0.5f, 0.8f, 0.5f, 1.0f), "%s", remote_host.c_str());
            } else {
                ImGui::TextDisabled("-");
            }

            ImGui::TableNextColumn();
            if (!remote_service.empty()) {
                ImGui::Text("%s", remote_service.c_str());
            } else {
                ImGui::Text("%d", remote_port);
            }

            ImGui::TableNextColumn();
            ImGui::Text("%s", conn.state.c_str());
        }

        ImGui::EndTable();
    }
}

void ImGuiApp::render_threads_tab() {
    auto& dp = view_model_.details_panel;
    render_details_access_note(dp.threads.empty());
    const float width = ImGui::GetContentRegionAvail().x;

    ImGui::BeginChild("ThreadsList", ImVec2(width * 0.5f, 0), true);
    if (ImGui::BeginTable("Threads", 6,
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter |
            ImGuiTableFlags_Sortable)) {

        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("TID", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_WidthFixed, 70);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, 100);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, 50);
        ImGui::TableSetupColumn("Pri", ImGuiTableColumnFlags_WidthFixed, 40);
        ImGui::TableSetupColumn("CPU", ImGuiTableColumnFlags_WidthFixed, 40);
        ImGui::TableSetupColumn("Current Library", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        bool needs_sort = dp.details_dirty;
        if (ImGuiTableSortSpecs* sort_specs = ImGui::TableGetSortSpecs()) {
            if (sort_specs->SpecsDirty && sort_specs->SpecsCount > 0) {
                const auto& spec = sort_specs->Specs[0];
                dp.threads_sort.column = spec.ColumnIndex;
                dp.threads_sort.ascending = (spec.SortDirection == ImGuiSortDirection_Ascending);
                sort_specs->SpecsDirty = false;
                needs_sort = true;
            }
        }

        if (needs_sort && !dp.threads.empty()) {
            const int col = dp.threads_sort.column;
            const bool asc = dp.threads_sort.ascending;
            std::ranges::sort(dp.threads, [col, asc](const ThreadInfo& a, const ThreadInfo& b) {
                int result = 0;
                switch (col) {
                    case 0: result = (a.tid < b.tid) ? -1 : (a.tid > b.tid) ? 1 : 0; break;  // 3-way: tid is int64_t (issue #95)
                    case 1: result = a.name.compare(b.name); break;
                    case 2: result = a.state - b.state; break;
                    case 3: result = a.priority - b.priority; break;
                    case 4: result = a.processor - b.processor; break;
                    case 5: result = a.current_library.compare(b.current_library); break;
                    default: result = 0;
                }
                return asc ? (result < 0) : (result > 0);
            });
            dp.details_dirty = false;
        }

        if (dp.selected_thread_tid != -1) {
            dp.selected_thread_idx = -1;
            for (int i = 0; i < static_cast<int>(dp.threads.size()); i++) {
                if (dp.threads[i].tid == dp.selected_thread_tid) {
                    dp.selected_thread_idx = i;
                    break;
                }
            }
        }

        for (int i = 0; i < static_cast<int>(dp.threads.size()); i++) {
            const auto& thread = dp.threads[i];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();

            const bool is_selected = (i == dp.selected_thread_idx);
            if (ImGui::Selectable("##row", is_selected,
                    ImGuiSelectableFlags_SpanAllColumns)) {
                dp.selected_thread_idx = i;
                dp.selected_thread_tid = thread.tid;
                dp.cached_stack_tid = -1;
                dp.cached_stack.clear();
            }
            ImGui::SameLine();
            ImGui::Text("%lld", static_cast<long long>(thread.tid));

            ImGui::TableNextColumn();
            ImGui::Text("%s", thread.name.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%c", thread.state);
            ImGui::TableNextColumn();
            ImGui::Text("%d", thread.priority);
            ImGui::TableNextColumn();
            ImGui::Text("%d", thread.processor);
            ImGui::TableNextColumn();
            ImGui::Text("%s", thread.current_library.c_str());
            ImGui::PopID();
        }

        ImGui::EndTable();
    }
    ImGui::EndChild();

    ImGui::SameLine();

    // Stack trace panel
    ImGui::BeginChild("StackTrace", ImVec2(0, 0), true);

    if (dp.selected_thread_idx >= 0 && dp.selected_thread_idx < static_cast<int>(dp.threads.size()) && dp.details_pid > 0) {
        const int64_t tid = dp.threads[dp.selected_thread_idx].tid;
        dp.selected_thread_tid = tid;

        ImGui::Text("Stack for TID %lld", static_cast<long long>(tid));
        ImGui::SameLine();
        if (ImGui::SmallButton("Refresh")) {
            dp.cached_stack_tid = -1;
        }
        ImGui::Separator();

        if (dp.cached_stack_tid != tid) {
            dp.cached_stack = details_provider_->get_thread_stack(dp.details_pid, tid);
            dp.cached_stack_tid = tid;
        }

        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.1f, 0.1f, 0.1f, 1.0f));
        ImGui::InputTextMultiline("##stack", dp.cached_stack.data(), dp.cached_stack.size() + 1,
            ImGui::GetContentRegionAvail(), ImGuiInputTextFlags_ReadOnly);
        ImGui::PopStyleColor();
    } else {
        ImGui::TextDisabled("Select a thread to view its kernel stack trace");
        if (dp.cached_stack_tid != -1) {
            dp.cached_stack.clear();
            dp.cached_stack_tid = -1;
        }
        dp.selected_thread_tid = -1;
    }

    ImGui::EndChild();
}

void ImGuiApp::render_memory_tab() {
    auto& dp = view_model_.details_panel;
    render_details_access_note(dp.memory_maps.empty());

    if (ImGui::BeginTable("Memory", 4,
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter |
            ImGuiTableFlags_Sortable)) {

        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Address Range", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_WidthFixed, 280);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 100);
        ImGui::TableSetupColumn("Perms", ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableSetupColumn("Pathname", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        bool needs_sort = dp.details_dirty;
        if (ImGuiTableSortSpecs* sort_specs = ImGui::TableGetSortSpecs()) {
            if (sort_specs->SpecsDirty && sort_specs->SpecsCount > 0) {
                const auto& spec = sort_specs->Specs[0];
                dp.memory_sort.column = spec.ColumnIndex;
                dp.memory_sort.ascending = (spec.SortDirection == ImGuiSortDirection_Ascending);
                sort_specs->SpecsDirty = false;
                needs_sort = true;
            }
        }

        if (needs_sort && !dp.memory_maps.empty()) {
            const int col = dp.memory_sort.column;
            const bool asc = dp.memory_sort.ascending;
            std::ranges::sort(dp.memory_maps, [col, asc](const MemoryMapInfo& a, const MemoryMapInfo& b) {
                int result = 0;
                switch (col) {
                    case 0: {
                        // Numeric: Linux prints addresses in varying widths, so
                        // text order put e.g. c000000000 after 7f... (#127)
                        const uint64_t sa = map_start_address(a.address);
                        const uint64_t sb = map_start_address(b.address);
                        result = sa < sb ? -1 : sa > sb ? 1 : a.address.compare(b.address);
                        break;
                    }
                    // Sort by the numeric byte count, not the formatted string
                    // ("100 KB" would otherwise sort before "2 MB") — issue #88.
                    case 1: result = (a.size_bytes < b.size_bytes) ? -1 : (a.size_bytes > b.size_bytes) ? 1 : 0; break;
                    case 2: result = a.permissions.compare(b.permissions); break;
                    case 3: result = a.pathname.compare(b.pathname); break;
                    default: result = 0;
                }
                return asc ? (result < 0) : (result > 0);
            });
            dp.details_dirty = false;
        }

        for (const auto& map : dp.memory_maps) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%s", map.address.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s", map.size.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s", map.permissions.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s", map.pathname.c_str());
        }

        ImGui::EndTable();
    }
}

void ImGuiApp::render_environment_tab() {
    auto& dp = view_model_.details_panel;
    render_details_access_note(dp.environment_vars.empty());

    if (ImGui::BeginTable("Environment", 2,
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter |
            ImGuiTableFlags_Sortable)) {

        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_WidthFixed, 250);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        bool needs_sort = dp.details_dirty;
        if (ImGuiTableSortSpecs* sort_specs = ImGui::TableGetSortSpecs()) {
            if (sort_specs->SpecsDirty && sort_specs->SpecsCount > 0) {
                const auto& spec = sort_specs->Specs[0];
                dp.environment_sort.column = spec.ColumnIndex;
                dp.environment_sort.ascending = (spec.SortDirection == ImGuiSortDirection_Ascending);
                sort_specs->SpecsDirty = false;
                needs_sort = true;
            }
        }

        if (needs_sort && !dp.environment_vars.empty()) {
            const int col = dp.environment_sort.column;
            const bool asc = dp.environment_sort.ascending;
            std::ranges::sort(dp.environment_vars, [col, asc](const EnvironmentVariable& a, const EnvironmentVariable& b) {
                int result = 0;
                switch (col) {
                    case 0: result = a.name.compare(b.name); break;
                    case 1: result = a.value.compare(b.value); break;
                    default: result = 0;
                }
                return asc ? (result < 0) : (result > 0);
            });
            dp.details_dirty = false;
        }

        for (const auto& var : dp.environment_vars) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%s", var.name.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s", var.value.c_str());
        }

        ImGui::EndTable();
    }
}

void ImGuiApp::render_libraries_tab() {
    auto& dp = view_model_.details_panel;
    render_details_access_note(dp.libraries.empty());

    if (ImGui::BeginTable("Libraries", 4,
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter |
            ImGuiTableFlags_Sortable)) {

        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_WidthFixed, 250);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 100);
        ImGui::TableSetupColumn("Base Address", ImGuiTableColumnFlags_WidthFixed, 150);
        ImGui::TableSetupColumn("Path", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        bool needs_sort = dp.details_dirty;
        if (ImGuiTableSortSpecs* sort_specs = ImGui::TableGetSortSpecs()) {
            if (sort_specs->SpecsDirty && sort_specs->SpecsCount > 0) {
                const auto& spec = sort_specs->Specs[0];
                dp.libraries_sort.column = spec.ColumnIndex;
                dp.libraries_sort.ascending = (spec.SortDirection == ImGuiSortDirection_Ascending);
                sort_specs->SpecsDirty = false;
                needs_sort = true;
            }
        }

        if (needs_sort && !dp.libraries.empty()) {
            const int col = dp.libraries_sort.column;
            const bool asc = dp.libraries_sort.ascending;
            std::ranges::sort(dp.libraries, [col, asc](const LibraryInfo& a, const LibraryInfo& b) {
                int result = 0;
                switch (col) {
                    case 0: result = a.name.compare(b.name); break;
                    case 1: result = (a.total_size < b.total_size) ? -1 : (a.total_size > b.total_size) ? 1 : 0; break;
                    // Sort by the numeric base address, not the hex string (issue #88).
                    case 2: result = (a.base_addr < b.base_addr) ? -1 : (a.base_addr > b.base_addr) ? 1 : 0; break;
                    case 3: result = a.path.compare(b.path); break;
                    default: result = 0;
                }
                return asc ? (result < 0) : (result > 0);
            });
            dp.details_dirty = false;
        }

        for (const auto& lib : dp.libraries) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();

            if (lib.is_executable) {
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", lib.name.c_str());
            } else {
                ImGui::Text("%s", lib.name.c_str());
            }

            ImGui::TableNextColumn();
            ImGui::Text("%s", format_bytes(lib.total_size).c_str());

            ImGui::TableNextColumn();
            ImGui::Text("0x%s", lib.base_address.c_str());

            ImGui::TableNextColumn();
            ImGui::Text("%s", lib.path.c_str());
        }

        ImGui::EndTable();
    }
}

} // namespace pex
