#include "imgui_app.hpp"
#include "../common/kill_dialog_controller.hpp"
#include "imgui.h"

namespace pex {

void ImGuiApp::request_kill_process(const ProcessInfo& info, const bool is_tree) {
    kill_dialog::open(view_model_.kill_dialog, *killer_, info, is_tree);
}

void ImGuiApp::execute_kill(const bool force) {
    kill_dialog::execute(view_model_.kill_dialog, *killer_, force);
}

void ImGuiApp::render_kill_confirmation_dialog() {
    auto& kd = view_model_.kill_dialog;
    bool& is_visible = kd.is_visible;
    const int target_pid = kd.target_pid;
    const std::string& target_name = kd.target_name;
    const std::string& error_message = kd.error_message;
    if (!is_visible) return;

    ImGui::OpenPopup("Kill Confirmation");

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(620, 0), ImGuiCond_Always);

    if (ImGui::BeginPopupModal("Kill Confirmation", &is_visible, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            is_visible = false;
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }

        if (kd.is_tree_kill) {
            ImGui::TextWrapped("Are you sure you want to terminate the process tree?");
            ImGui::Spacing();
            ImGui::Text("Root process: %s (PID %d)", target_name.c_str(), target_pid);
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                "Warning: This will terminate all child processes!");
        } else {
            ImGui::TextWrapped("Are you sure you want to terminate this process?");
            ImGui::Spacing();
            ImGui::Text("Process: %s (PID %d)", target_name.c_str(), target_pid);
        }

        if (!error_message.empty()) {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
            ImGui::TextWrapped("%s", error_message.c_str());
            ImGui::PopStyleColor();
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        if (!kd.graceful_available) {
            // Windows: no SIGTERM stage, TerminateProcess ends it at once (#114)
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                "The process is ended immediately and cannot save its work.");
            ImGui::Spacing();
            if (ImGui::Button("Terminate Now", ImVec2(140, 0))) {
                execute_kill(true);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("TerminateProcess - immediate, no cleanup");
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0))) {
                is_visible = false;
            }
        } else if (kd.show_force_option) {
            if (ImGui::Button("Force Kill", ImVec2(120, 0))) {
                execute_kill(true);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("SIGKILL - immediate termination");
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0))) {
                is_visible = false;
            }
        } else {
            if (ImGui::Button("Terminate", ImVec2(120, 0))) {
                execute_kill(false);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("SIGTERM - allows process to clean up gracefully");
            }
            ImGui::SameLine();
            if (ImGui::Button("Force Kill", ImVec2(120, 0))) {
                execute_kill(true);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("SIGKILL - immediate termination, no cleanup");
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0))) {
                is_visible = false;
            }
        }

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("Note: Killing other users' processes requires elevated privileges.");
        ImGui::PopStyleColor();

        ImGui::EndPopup();
    }
}

} // namespace pex
