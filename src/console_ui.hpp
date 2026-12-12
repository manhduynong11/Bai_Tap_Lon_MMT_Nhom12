#pragma once

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <conio.h>
#include <io.h>
#include <windows.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <unistd.h>
#endif

namespace console_ui {

enum class ArgKind {
    None,
    Room,
    User,
    RoomThenUser,
    Custom
};

struct CommandSpec {
    std::string name;      // e.g. "/switch"
    std::string usage;     // e.g. "/switch <room>"
    std::string desc;      // short description
    ArgKind arg_kind = ArgKind::None;
    bool has_args = false;
};

inline const std::vector<CommandSpec>& default_commands() {
    static const std::vector<CommandSpec> cmds = {
        {"/register",       "/register <user> <pass>",          "Dang ky tai khoan moi",        ArgKind::Custom,       true},
        {"/login",          "/login <user> <pass>",             "Dang nhap tai khoan",          ArgKind::Custom,       true},
        {"/logout",         "/logout",                          "Dang xuat sach se",            ArgKind::None,         false},
        {"/rooms",          "/rooms",                           "Xem danh sach phong",          ArgKind::None,         false},
        {"/create",         "/create <room> [private|public]",  "Tao phong moi (lam OWNER)",    ArgKind::Custom,       true},
        {"/join",           "/join <room>",                     "Vao phong va chuyen phong",    ArgKind::Room,         true},
        {"/leave",          "/leave <room>",                    "Roi khoi phong",               ArgKind::Room,         true},
        {"/switch",         "/switch <room>",                   "Doi phong chat hien tai",      ArgKind::Room,         true},
        {"/users",          "/users [room]",                    "Xem thanh vien online/phong",  ArgKind::Room,         true},
        {"/dm",             "/dm <user> <message>",             "Nhan rieng 1-1",               ArgKind::User,         true},
        {"/invite",         "/invite <room> <user>",            "Moi vao phong kin (ADMIN+)",   ArgKind::RoomThenUser, true},
        {"/kick",           "/kick <room> <user>",              "Da khoi phong (ADMIN+)",       ArgKind::RoomThenUser, true},
        {"/mute",           "/mute <room> <user> [sec]",        "Khoa chat tam thoi (ADMIN+)",  ArgKind::RoomThenUser, true},
        {"/unmute",         "/unmute <room> <user>",            "Mo khoa chat (ADMIN+)",        ArgKind::RoomThenUser, true},
        {"/promote",        "/promote <room> <user>",           "Thang len ADMIN (OWNER)",      ArgKind::RoomThenUser, true},
        {"/demote",         "/demote <room> <user>",            "Ha xuong MEMBER (OWNER)",      ArgKind::RoomThenUser, true},
        {"/ping",           "/ping",                            "Do do tre RTT toi Server",     ArgKind::None,         false},
        {"/disconnect_sim", "/disconnect_sim [sec]",            "Gia lap dut mang & khoi phuc", ArgKind::Custom,       true},
        {"/status",         "/status",                          "Xem trang thai & chi so",      ArgKind::None,         false},
        {"/help",           "/help",                            "Hien huong dan lenh",          ArgKind::None,         false},
        {"/quit",           "/quit",                            "Thoat chuong trinh",           ArgKind::None,         false}
    };
    return cmds;
}

inline int edit_distance(const std::string& a, const std::string& b) {
    const std::size_t m = a.size();
    const std::size_t n = b.size();
    std::vector<int> prev(n + 1), curr(n + 1);
    for (std::size_t j = 0; j <= n; ++j) prev[j] = static_cast<int>(j);
    for (std::size_t i = 1; i <= m; ++i) {
        curr[0] = static_cast<int>(i);
        for (std::size_t j = 1; j <= n; ++j) {
            const int cost = (std::tolower(static_cast<unsigned char>(a[i - 1])) ==
                              std::tolower(static_cast<unsigned char>(b[j - 1])))
                                 ? 0
                                 : 1;
            curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
        }
        prev.swap(curr);
    }
    return prev[n];
}

inline std::vector<const CommandSpec*> suggest_commands_for_typo(const std::string& typed) {
    std::vector<std::pair<int, const CommandSpec*>> scored;
    for (const auto& cmd : default_commands()) {
        if (cmd.name.rfind(typed, 0) == 0) {
            scored.push_back({0, &cmd});
        } else {
            const int d = edit_distance(typed, cmd.name);
            if (d <= 2) {
                scored.push_back({d, &cmd});
            }
        }
    }
    std::sort(scored.begin(), scored.end(), [](const auto& x, const auto& y) {
        if (x.first != y.first) return x.first < y.first;
        return x.second->name < y.second->name;
    });
    std::vector<const CommandSpec*> out;
    for (std::size_t i = 0; i < scored.size() && i < 4; ++i) {
        out.push_back(scored[i].second);
    }
    return out;
}

class InteractiveConsole {
public:
    InteractiveConsole() {
        known_rooms_.insert("general");
#ifdef _WIN32
        interactive_ = (_isatty(_fileno(stdin)) != 0) && (_isatty(_fileno(stdout)) != 0);
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut != INVALID_HANDLE_VALUE) {
            DWORD mode = 0;
            if (GetConsoleMode(hOut, &mode)) {
                if (SetConsoleMode(hOut, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                    ansi_enabled_ = true;
                }
            }
        }
#else
        interactive_ = (isatty(STDIN_FILENO) != 0) && (isatty(STDOUT_FILENO) != 0);
        ansi_enabled_ = interactive_;
#endif
    }

    void set_prompt_context(const std::string& user, const std::string& room) {
        std::lock_guard<std::mutex> lock(mu_);
        prompt_user_ = user;
        prompt_room_ = room;
        if (!room.empty()) known_rooms_.insert(room);
        if (!user.empty()) known_users_.insert(user);
        if (reading_active_) {
            redraw_prompt_locked();
        }
    }

    void add_known_room(const std::string& room) {
        if (room.empty()) return;
        std::lock_guard<std::mutex> lock(mu_);
        known_rooms_.insert(room);
    }

    void add_known_user(const std::string& user) {
        if (user.empty() || user == "SERVER") return;
        std::lock_guard<std::mutex> lock(mu_);
        known_users_.insert(user);
    }

    void print_line(const std::string& text) {
        std::lock_guard<std::mutex> lock(mu_);
        if (interactive_ && reading_active_) {
            clear_current_line_locked();
            std::cout << text << '\n';
            redraw_prompt_locked();
            std::cout << std::flush;
        } else {
            std::cout << text << '\n' << std::flush;
        }
    }

    bool read_line(std::string& out_line) {
#ifdef _WIN32
        if (!interactive_) {
            return static_cast<bool>(std::getline(std::cin, out_line));
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            buffer_.clear();
            cursor_ = 0;
            history_idx_ = history_.size();
            reset_tab_cycle_locked();
            reading_active_ = true;
            redraw_prompt_locked();
            std::cout << std::flush;
        }

        while (true) {
            const int ch = _getch();

            if (ch == 3) {  // Ctrl+C
                std::lock_guard<std::mutex> lock(mu_);
                clear_current_line_locked();
                reading_active_ = false;
                std::cout << "\n" << std::flush;
                return false;
            }

            if (ch == 13) {  // Enter
                std::lock_guard<std::mutex> lock(mu_);
                clear_current_line_locked();
                std::cout << format_prompt_plain_locked() << buffer_ << '\n' << std::flush;
                out_line = buffer_;
                if (!out_line.empty() &&
                    (history_.empty() || history_.back() != out_line)) {
                    history_.push_back(out_line);
                    if (history_.size() > 100) history_.erase(history_.begin());
                }
                buffer_.clear();
                cursor_ = 0;
                reset_tab_cycle_locked();
                reading_active_ = false;
                return true;
            }

            if (ch == 27) {  // Esc: clear input
                std::lock_guard<std::mutex> lock(mu_);
                buffer_.clear();
                cursor_ = 0;
                reset_tab_cycle_locked();
                redraw_prompt_locked();
                std::cout << std::flush;
                continue;
            }

            if (ch == 8) {  // Backspace
                std::lock_guard<std::mutex> lock(mu_);
                if (cursor_ > 0) {
                    buffer_.erase(cursor_ - 1, 1);
                    --cursor_;
                    reset_tab_cycle_locked();
                    redraw_prompt_locked();
                    std::cout << std::flush;
                }
                continue;
            }

            if (ch == 9) {  // Tab autocomplete
                std::lock_guard<std::mutex> lock(mu_);
                handle_tab_locked();
                redraw_prompt_locked();
                std::cout << std::flush;
                continue;
            }

            if (ch == 0 || ch == 224) {  // Extended key (arrows, Home, End, Delete)
                const int ext = _getch();
                std::lock_guard<std::mutex> lock(mu_);
                if (ext == 75) {  // Left arrow
                    if (cursor_ > 0) --cursor_;
                } else if (ext == 77) {  // Right arrow
                    if (cursor_ < buffer_.size()) {
                        ++cursor_;
                    } else {
                        // Accept first suggestion on Right Arrow at end of line
                        accept_inline_ghost_locked();
                    }
                } else if (ext == 71) {  // Home
                    cursor_ = 0;
                } else if (ext == 79) {  // End
                    cursor_ = buffer_.size();
                } else if (ext == 83) {  // Delete
                    if (cursor_ < buffer_.size()) {
                        buffer_.erase(cursor_, 1);
                        reset_tab_cycle_locked();
                    }
                } else if (ext == 72) {  // Up arrow (older history)
                    if (!history_.empty() && history_idx_ > 0) {
                        --history_idx_;
                        buffer_ = history_[history_idx_];
                        cursor_ = buffer_.size();
                        reset_tab_cycle_locked();
                    }
                } else if (ext == 80) {  // Down arrow (newer history)
                    if (history_idx_ < history_.size()) {
                        ++history_idx_;
                        buffer_ = (history_idx_ < history_.size()) ? history_[history_idx_] : "";
                        cursor_ = buffer_.size();
                        reset_tab_cycle_locked();
                    }
                }
                redraw_prompt_locked();
                std::cout << std::flush;
                continue;
            }

            if (ch >= 32 && ch <= 126) {
                std::lock_guard<std::mutex> lock(mu_);
                buffer_.insert(cursor_, 1, static_cast<char>(ch));
                ++cursor_;
                reset_tab_cycle_locked();
                redraw_prompt_locked();
                std::cout << std::flush;
            }
        }
#else
        {
            std::lock_guard<std::mutex> lock(mu_);
            std::cout << format_prompt_plain_locked() << std::flush;
        }
        return static_cast<bool>(std::getline(std::cin, out_line));
#endif
    }

private:
    int console_width_locked() const {
#ifdef _WIN32
        CONSOLE_SCREEN_BUFFER_INFO csbi{};
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(hOut, &csbi)) {
            const int w = static_cast<int>(csbi.srWindow.Right - csbi.srWindow.Left + 1);
            if (w >= 40) return w;
        }
#endif
        return 100;
    }

    std::string format_prompt_plain_locked() const {
        if (prompt_user_.empty()) {
            return "[guest] > ";
        }
        return "[" + prompt_user_ + "@" + prompt_room_ + "] > ";
    }

    void clear_current_line_locked() const {
        if (ansi_enabled_) {
            std::cout << "\r\x1b[2K";
        } else {
            const int w = console_width_locked();
            std::cout << '\r' << std::string(static_cast<std::size_t>(std::max(1, w - 1)), ' ') << '\r';
        }
    }

    void reset_tab_cycle_locked() {
        tab_active_ = false;
        tab_candidates_.clear();
        tab_index_ = 0;
        tab_prefix_len_ = 0;
    }

    struct CompletionContext {
        std::string ghost_suffix;  // Remaining characters to append immediately
        std::string hint_bar;      // Dim hint shown after cursor
        std::vector<std::string> full_candidates;
        std::size_t replace_from = 0;
    };

    CompletionContext compute_completions_locked(const std::string& text) const {
        CompletionContext ctx;
        if (text.empty() || text[0] != '/') {
            return ctx;
        }

        const std::size_t first_space = text.find(' ');
        if (first_space == std::string::npos) {
            // Completing command name (e.g. "/", "/s", "/sw")
            ctx.replace_from = 0;
            std::vector<const CommandSpec*> matched;
            for (const auto& cmd : default_commands()) {
                if (cmd.name.rfind(text, 0) == 0) {
                    matched.push_back(&cmd);
                    ctx.full_candidates.push_back(cmd.name + (cmd.has_args ? " " : ""));
                }
            }
            if (matched.empty()) {
                ctx.hint_bar = "  [Khong co lenh khop - go /help]";
                return ctx;
            }
            if (matched.size() == 1) {
                const auto* c = matched[0];
                if (c->name.size() > text.size()) {
                    ctx.ghost_suffix = c->name.substr(text.size());
                }
                const std::string rest_usage =
                    c->usage.size() > c->name.size() ? c->usage.substr(c->name.size()) : "";
                ctx.hint_bar = rest_usage + "  (" + c->desc + ") [Tab]";
            } else {
                // Show ghost suffix of first match + list of matches
                const auto* first = matched[0];
                if (first->name.size() > text.size()) {
                    ctx.ghost_suffix = first->name.substr(text.size());
                }
                std::ostringstream oss;
                oss << "  [Tab: ";
                for (std::size_t i = 0; i < matched.size() && i < 5; ++i) {
                    if (i > 0) oss << " | ";
                    oss << matched[i]->name;
                }
                if (matched.size() > 5) {
                    oss << " | +" << (matched.size() - 5) << " lenh";
                }
                oss << "]";
                ctx.hint_bar = oss.str();
            }
            return ctx;
        }

        // Command already typed followed by space(s): check arguments
        const std::string cmd_name = text.substr(0, first_space);
        const CommandSpec* spec = nullptr;
        for (const auto& c : default_commands()) {
            if (c.name == cmd_name) {
                spec = &c;
                break;
            }
        }
        if (spec == nullptr) {
            return ctx;
        }

        // Parse argument tokens after command name
        std::size_t pos = first_space;
        while (pos < text.size() && text[pos] == ' ') ++pos;
        const std::size_t arg1_start = pos;
        const std::size_t second_space = text.find(' ', arg1_start);

        if (second_space == std::string::npos) {
            // Currently typing Arg 1
            const std::string arg1_prefix = text.substr(arg1_start);
            ctx.replace_from = arg1_start;

            const std::set<std::string>* pool = nullptr;
            if (spec->arg_kind == ArgKind::Room || spec->arg_kind == ArgKind::RoomThenUser) {
                pool = &known_rooms_;
            } else if (spec->arg_kind == ArgKind::User) {
                pool = &known_users_;
            }

            if (pool != nullptr) {
                std::vector<std::string> matches;
                for (const auto& item : *pool) {
                    if (item.rfind(arg1_prefix, 0) == 0) {
                        matches.push_back(item);
                        const bool need_space = (spec->arg_kind == ArgKind::RoomThenUser ||
                                                 spec->arg_kind == ArgKind::User);
                        ctx.full_candidates.push_back(item + (need_space ? " " : ""));
                    }
                }
                if (!matches.empty()) {
                    if (matches[0].size() > arg1_prefix.size()) {
                        ctx.ghost_suffix = matches[0].substr(arg1_prefix.size());
                    }
                    std::ostringstream oss;
                    oss << "  [Tab: ";
                    for (std::size_t i = 0; i < matches.size() && i < 5; ++i) {
                        if (i > 0) oss << " | ";
                        oss << matches[i];
                    }
                    oss << "]";
                    ctx.hint_bar = oss.str();
                    return ctx;
                }
            }

            if (arg1_prefix.empty()) {
                ctx.hint_bar = "  [" + spec->usage + " - " + spec->desc + "]";
            }
            return ctx;
        }

        // Currently typing Arg 2 (for /kick <room> <user>, /mute <room> <user>, etc.)
        if (spec->arg_kind == ArgKind::RoomThenUser) {
            std::size_t p2 = second_space;
            while (p2 < text.size() && text[p2] == ' ') ++p2;
            const std::size_t third_space = text.find(' ', p2);
            if (third_space == std::string::npos) {
                const std::string arg2_prefix = text.substr(p2);
                ctx.replace_from = p2;
                std::vector<std::string> matches;
                for (const auto& u : known_users_) {
                    if (u.rfind(arg2_prefix, 0) == 0) {
                        matches.push_back(u);
                        ctx.full_candidates.push_back(u);
                    }
                }
                if (!matches.empty()) {
                    if (matches[0].size() > arg2_prefix.size()) {
                        ctx.ghost_suffix = matches[0].substr(arg2_prefix.size());
                    }
                    std::ostringstream oss;
                    oss << "  [Tab user: ";
                    for (std::size_t i = 0; i < matches.size() && i < 5; ++i) {
                        if (i > 0) oss << " | ";
                        oss << matches[i];
                    }
                    oss << "]";
                    ctx.hint_bar = oss.str();
                } else if (arg2_prefix.empty()) {
                    ctx.hint_bar = "  [" + spec->usage + "]";
                }
            }
        }
        return ctx;
    }

    void accept_inline_ghost_locked() {
        const auto ctx = compute_completions_locked(buffer_);
        if (!ctx.full_candidates.empty()) {
            buffer_ = buffer_.substr(0, ctx.replace_from) + ctx.full_candidates[0];
            cursor_ = buffer_.size();
            reset_tab_cycle_locked();
        }
    }

    void handle_tab_locked() {
        if (!tab_active_) {
            const auto ctx = compute_completions_locked(buffer_);
            if (ctx.full_candidates.empty()) {
                return;
            }
            tab_active_ = true;
            tab_candidates_ = ctx.full_candidates;
            tab_prefix_len_ = ctx.replace_from;
            tab_index_ = 0;
        } else {
            tab_index_ = (tab_index_ + 1) % tab_candidates_.size();
        }
        buffer_ = buffer_.substr(0, tab_prefix_len_) + tab_candidates_[tab_index_];
        cursor_ = buffer_.size();
    }

    void redraw_prompt_locked() const {
        clear_current_line_locked();
        const std::string prompt = format_prompt_plain_locked();
        const int max_cols = std::max(40, console_width_locked() - 1);

        std::string hint_full;
        if (cursor_ == buffer_.size() && !buffer_.empty() && buffer_[0] == '/') {
            const auto ctx = compute_completions_locked(buffer_);
            hint_full = ctx.ghost_suffix + ctx.hint_bar;
        }

        const std::size_t used = prompt.size() + buffer_.size();
        std::string clipped_hint;
        if (used < static_cast<std::size_t>(max_cols) && !hint_full.empty()) {
            const std::size_t avail = static_cast<std::size_t>(max_cols) - used;
            clipped_hint = hint_full.substr(0, avail);
        }

        if (ansi_enabled_) {
            std::cout << "\x1b[36m" << prompt << "\x1b[0m" << buffer_;
            if (!clipped_hint.empty()) {
                std::cout << "\x1b[90m" << clipped_hint << "\x1b[0m";
            }
            // Place cursor accurately at prompt + cursor_
            const std::size_t target_col = prompt.size() + cursor_;
            std::cout << "\r";
            if (target_col > 0) {
                std::cout << "\x1b[" << target_col << "C";
            }
        } else {
            std::cout << prompt << buffer_;
        }
    }

    mutable std::mutex mu_;
    bool interactive_ = false;
    bool ansi_enabled_ = false;
    bool reading_active_ = false;

    std::string prompt_user_;
    std::string prompt_room_ = "general";
    std::string buffer_;
    std::size_t cursor_ = 0;

    std::vector<std::string> history_;
    std::size_t history_idx_ = 0;

    bool tab_active_ = false;
    std::vector<std::string> tab_candidates_;
    std::size_t tab_index_ = 0;
    std::size_t tab_prefix_len_ = 0;

    std::set<std::string> known_rooms_;
    std::set<std::string> known_users_;
};

}  // namespace console_ui
