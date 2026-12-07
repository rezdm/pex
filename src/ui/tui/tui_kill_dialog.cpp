#include "tui_app.hpp"
#include "tui_colors.hpp"
#include <algorithm>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace pex {

namespace {

// Greedy word wrap; words longer than the width are cut.
std::vector<std::string> wrap_text(const std::string& text, const size_t width) {
    std::vector<std::string> lines;
    if (width == 0) return lines;
    std::istringstream words(text);
    std::string word;
    std::string line;
    while (words >> word) {
        while (word.size() > width) {
            if (!line.empty()) {
                lines.push_back(line);
                line.clear();
            }
            lines.push_back(word.substr(0, width));
            word.erase(0, width);
        }
        if (line.empty()) {
            line = word;
        } else if (line.size() + 1 + word.size() <= width) {
            line += ' ';
            line += word;
        } else {
            lines.push_back(line);
            line = word;
        }
    }
    if (!line.empty()) lines.push_back(line);
    return lines;
}

// One-line notice at the top of the screen (in its own window: refreshing
// stdscr here would paint its blank background over the other panels).
void show_notice(const std::string& text, const int max_x) {
    if (max_x <= 0) return;
    WINDOW* w = newwin(1, max_x, 0, 0);
    if (!w) return;
    wbkgd(w, COLOR_PAIR(COLOR_PAIR_ERROR) | A_BOLD);
    mvwaddnstr(w, 0, 0, text.c_str(), max_x);
    wnoutrefresh(w);
    delwin(w);
}

} // namespace

void TuiApp::render_kill_dialog() const {
    const auto& kd = view_model_.kill_dialog;
    kill_dialog_on_screen_ = false;
    if (!kd.is_visible) return;

    int max_y, max_x;
    getmaxyx(stdscr, max_y, max_x);

    // Fit the terminal (issue #115): the process view works down to 40
    // columns, so a fixed 50-column window silently failed to appear while
    // 'y' still confirmed the kill.
    const int dialog_width = std::min(64, max_x - 2);
    const int inner = dialog_width - 4;

    const std::string pid_part = " (PID " + std::to_string(kd.target_pid) + ")";
    const std::string confirm_label = !kd.graceful_available ? " [Y] Terminate now "
                                    : kd.show_force_option ? " [Y] Force Kill (SIGKILL) "
                                                           : " [Y] Kill (SIGTERM) ";
    const std::string cancel_label = " [N] Cancel ";

    // Too narrow to show the PID or the action: draw nothing and accept no
    // confirmation (handle_kill_dialog_input checks kill_dialog_on_screen_).
    const int min_inner = static_cast<int>(std::max(pid_part.size() + 4, confirm_label.size()));
    if (inner < min_inner) {
        show_notice("Terminal too narrow to confirm a kill - Esc cancels", max_x);
        return;
    }

    // Name truncated so the PID always fits
    std::string target = kd.target_name;
    if (const size_t room = static_cast<size_t>(inner - 2) - pid_part.size(); target.size() > room) {
        target = target.substr(0, room > 3 ? room - 3 : 0) + "...";
    }
    target += pid_part;

    std::vector<std::pair<std::string, bool>> body;  // (text, is_error)
    body.emplace_back(kd.is_tree_kill ? "Kill process tree starting at:" : "Kill process:", false);
    body.emplace_back("  " + target, false);
    if (!kd.graceful_available) {
        for (auto& l : wrap_text("The process is ended immediately and cannot save its work.", inner)) {
            body.emplace_back(std::move(l), false);
        }
    }
    if (!kd.error_message.empty()) {
        body.emplace_back("", false);
        for (auto& l : wrap_text(kd.error_message, inner)) body.emplace_back(std::move(l), true);
    }
    if (kd.show_force_option) {
        body.emplace_back("", false);
        body.emplace_back("Force kill?", false);
    }

    const bool buttons_one_row = static_cast<int>(confirm_label.size() + 2 + cancel_label.size()) <= inner;
    const int button_rows = buttons_one_row ? 1 : 2;
    const int dialog_height = 1 + 1 + static_cast<int>(body.size()) + 1 + button_rows + 1;
    if (dialog_height > max_y) {
        show_notice("Terminal too short to confirm a kill - Esc cancels", max_x);
        return;
    }

    const int dialog_x = (max_x - dialog_width) / 2;
    const int dialog_y = (max_y - dialog_height) / 2;
    WINDOW* dialog_win = newwin(dialog_height, dialog_width, dialog_y, dialog_x);
    if (!dialog_win) return;

    wbkgd(dialog_win, COLOR_PAIR(COLOR_PAIR_DIALOG));
    box(dialog_win, 0, 0);

    const std::string title = kd.is_tree_kill ? " Kill Process Tree " : " Kill Process ";
    wattron(dialog_win, A_BOLD);
    mvwprintw(dialog_win, 0, std::max(1, (dialog_width - static_cast<int>(title.size())) / 2), "%s",
              title.substr(0, static_cast<size_t>(dialog_width - 2)).c_str());
    wattroff(dialog_win, A_BOLD);

    int row = 2;
    for (size_t i = 0; i < body.size(); ++i) {
        const auto& [text, is_error] = body[i];
        const attr_t attr = is_error ? (COLOR_PAIR(COLOR_PAIR_ERROR) | A_BOLD) : (i == 1 ? A_BOLD : A_NORMAL);
        if (attr != A_NORMAL) wattron(dialog_win, attr);
        mvwprintw(dialog_win, row++, 2, "%s", text.c_str());
        if (attr != A_NORMAL) wattroff(dialog_win, attr);
    }
    row++;

    wattron(dialog_win, COLOR_PAIR(COLOR_PAIR_DIALOG_BUTTON));
    mvwprintw(dialog_win, row, 2, "%s", confirm_label.c_str());
    wattroff(dialog_win, COLOR_PAIR(COLOR_PAIR_DIALOG_BUTTON));
    if (buttons_one_row) {
        mvwprintw(dialog_win, row, 2 + static_cast<int>(confirm_label.size()) + 2, "%s", cancel_label.c_str());
    } else {
        mvwprintw(dialog_win, row + 1, 2, "%s", cancel_label.c_str());
    }

    wnoutrefresh(dialog_win);
    delwin(dialog_win);  // Content stays on screen until the next render
    kill_dialog_on_screen_ = true;
}

void TuiApp::render_help_overlay() {
    int max_y, max_x;
    getmaxyx(stdscr, max_y, max_x);

    // Help dialog dimensions (shrink to fit small terminals; content clips)
    const int help_width = std::min(60, max_x - 2);
    const int help_height = std::min(39, max_y - 2);
    const int help_x = (max_x - help_width) / 2;
    const int help_y = (max_y - help_height) / 2;

    WINDOW* help_win = newwin(help_height, help_width, help_y, help_x);
    if (!help_win) return;

    wbkgd(help_win, COLOR_PAIR(COLOR_PAIR_DIALOG));
    box(help_win, 0, 0);

    // Title
    wattron(help_win, A_BOLD);
    mvwprintw(help_win, 0, (help_width - 6) / 2, " Help ");
    wattroff(help_win, A_BOLD);

    // Help content
    const char* help_lines[] = {
        "Navigation:",
        "  Up/k, Down/j    Move selection up/down",
        "  PgUp, PgDn      Page up/down",
        "  Home/g, End/G   Jump to first/last",
        "  Tab             Switch panel focus",
        "",
        "Process Tree:",
        "  Enter/Right     Expand node",
        "  Left            Collapse node or go to parent",
        "  </> or ,/.      Horizontal scroll",
        "  0               Reset horizontal scroll",
        "  s               Toggle system panel",
        "  c               Expand/collapse CPUs",
        "",
        "Details Panel:",
        "  1-6             Switch tab by number",
        "  f/w/h/m/e/l     Switch tab by letter",
        "  Left/Right      Previous/next tab",
        "",
        "Mouse:",
        "  Click           Select row / switch panel",
        "  Double-click    Expand/collapse tree node",
        "  Scroll wheel    Scroll up/down",
        "  Click on tab    Switch details tab",
        "",
        "Actions:",
        "  /               Search mode",
        "  n/N             Next/previous search match",
        "  o               Find open file/handle",
        "  d               Dump history to CSV (~/pex-history-*)",
        "  u               Show/hide kernel threads",
        "  x               Kill process",
        "  K               Kill process tree",
        "  r/F5            Force refresh",
        "  q               Quit",
        "  ?/F1            This help"
    };

    int row = 2;
    for (const char* line : help_lines) {
        if (row >= help_height - 1) break;

        if (line[0] == ' ' && line[1] == ' ') {
            // Key binding line
            std::string key(line, 2, 16);
            std::string desc(line + 18);

            wattron(help_win, COLOR_PAIR(COLOR_PAIR_HELP_KEY));
            mvwprintw(help_win, row, 2, "%s", key.c_str());
            wattroff(help_win, COLOR_PAIR(COLOR_PAIR_HELP_KEY));
            mvwprintw(help_win, row, 18, "%s", desc.c_str());
        } else {
            wattron(help_win, A_BOLD);
            mvwprintw(help_win, row, 2, "%s", line);
            wattroff(help_win, A_BOLD);
        }
        row++;
    }

    // Close instruction
    wattron(help_win, COLOR_PAIR(COLOR_PAIR_DIALOG_BUTTON));
    mvwprintw(help_win, help_height - 2, (help_width - 20) / 2, " Press any key to close ");
    wattroff(help_win, COLOR_PAIR(COLOR_PAIR_DIALOG_BUTTON));

    wnoutrefresh(help_win);
    delwin(help_win);
}

void TuiApp::render_status_bar() const {
    if (!status_win_) return;

    const int max_x = getmaxx(status_win_);

    wbkgd(status_win_, COLOR_PAIR(COLOR_PAIR_STATUS));
    werase(status_win_);

    // Transient status message (e.g. history export result) replaces hints
    if (!status_message_.empty() &&
        std::chrono::steady_clock::now() - status_message_time_ < kStatusMessageDuration) {
        wattron(status_win_, A_BOLD);
        mvwprintw(status_win_, 0, 1, "%.*s", max_x - 2, status_message_.c_str());
        wattroff(status_win_, A_BOLD);
        return;
    }

    // Left side: key hints
    const char* hints = "q:Quit  /:Search  o:FindFile  d:HistCSV  s:System  Tab:Panel  x:Kill  ?:Help";
    mvwprintw(status_win_, 0, 1, "%s", hints);

    // Right side: search text if active
    if (!view_model_.process_list.search_text.empty()) {
        std::string search_indicator = "Search: " + view_model_.process_list.search_text;
        if (search_indicator.length() > 30) {
            search_indicator = search_indicator.substr(0, 27) + "...";
        }
        const int search_x = max_x - search_indicator.length() - 2;
        if (search_x > 0) {
            mvwprintw(status_win_, 0, search_x, "%s", search_indicator.c_str());
        }
    }
}

void TuiApp::render_search_bar() const {
    int max_y, max_x;
    getmaxyx(stdscr, max_y, max_x);

    // Search bar at bottom
    const int search_y = max_y - 2;
    const int search_width = std::min(50, max_x - 4);
    const int search_x = (max_x - search_width) / 2;

    WINDOW* search_win = newwin(3, search_width, search_y, search_x);
    if (!search_win) return;

    wbkgd(search_win, COLOR_PAIR(COLOR_PAIR_DIALOG));
    box(search_win, 0, 0);

    mvwprintw(search_win, 0, 2, " Search ");
    mvwprintw(search_win, 1, 2, "/ %s", search_input_.c_str());

    // Show cursor
    curs_set(1);
    wmove(search_win, 1, 3 + search_input_.length());

    wnoutrefresh(search_win);
    delwin(search_win);
}

} // namespace pex
