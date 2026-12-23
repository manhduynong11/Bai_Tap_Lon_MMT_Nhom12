#include "client_core.hpp"
#include "console_ui.hpp"
#include "net_compat.hpp"
#include "protocol.hpp"

#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

void print_help(console_ui::InteractiveConsole& ui) {
    std::ostringstream oss;
    oss << "================ ETChat/1.0 Interactive Commands ================\n";
    for (const auto& c : console_ui::default_commands()) {
        oss << "  " << std::left << std::setw(34) << c.usage << c.desc << '\n';
    }
    oss << "  " << std::left << std::setw(34) << "<noi dung bat ky>"
        << "Gui tin nhan vao phong hien tai\n"
        << "  [Meo] Go '/' de hien goi y, nhan [Tab] / [->] de tu dien lenh/phong/user, [Up/Down] xem lich su.\n"
        << "=================================================================";
    ui.print_line(oss.str());
}

}  // namespace

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

    client_core::ClientConfig cfg;
    std::string auto_user;
    std::string auto_pass;
    bool auto_register = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            cfg.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            cfg.port = static_cast<std::uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--nodelay" && i + 1 < argc) {
            cfg.tcp_nodelay = (std::stoi(argv[++i]) != 0);
        } else if (arg == "--user" && i + 1 < argc) {
            auto_user = argv[++i];
        } else if (arg == "--pass" && i + 1 < argc) {
            auto_pass = argv[++i];
        } else if (arg == "--register") {
            auto_register = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: client.exe [--host 127.0.0.1] [--port 9000] "
                      << "[--nodelay 1] [--user alice --pass 1234 [--register]]\n";
            return 0;
        }
    }

    std::string net_err;
    if (!net_compat::initialize(net_err)) {
        std::cerr << "WSAStartup error: " << net_err << '\n';
        return 1;
    }

    console_ui::InteractiveConsole ui;
    client_core::ChatClientCore client(cfg);
    std::mutex active_room_mu;
    std::string active_room = "general";
    auto get_active_room = [&]() {
        std::lock_guard<std::mutex> lock(active_room_mu);
        return active_room;
    };
    auto set_active_room = [&](const std::string& room) {
        std::lock_guard<std::mutex> lock(active_room_mu);
        active_room = room;
    };

    client.set_event_callback([&](const protocol::Envelope& env) {
        using namespace protocol::msg_type;
        const bool synced = env.meta.value("synced", false);
        const std::string tag = synced ? "[SYNCED] " : "";

        if (!env.sender.empty() && env.sender != "SERVER") {
            ui.add_known_user(env.sender);
        }

        if (env.type == GROUP_MSG) {
            ui.add_known_room(env.target);
            ui.print_line(tag + "[Room:" + env.target + " #" + std::to_string(env.seq) + "] " +
                          env.sender + ": " + env.payload);
        } else if (env.type == DM_MSG) {
            ui.add_known_user(env.target);
            ui.print_line(tag + "[DM #" + std::to_string(env.seq) + "] " +
                          env.sender + " -> " + env.target + ": " + env.payload);
        } else if (env.type == PRESENCE_EVENT) {
            if (env.meta.contains("user") && env.meta["user"].is_string()) {
                ui.add_known_user(env.meta["user"].get<std::string>());
            }
            if (env.meta.contains("room_id") && env.meta["room_id"].is_string()) {
                ui.add_known_room(env.meta["room_id"].get<std::string>());
            }
            ui.print_line("[EVENT] " + env.payload);
            if (env.meta.value("event", "") == "ROOM_ADMIN" &&
                env.meta.value("action", "") == "KICK" &&
                env.meta.value("member", "") == client.username()) {
                const std::string kicked_room = env.meta.value("room_id", env.target);
                if (get_active_room() == kicked_room) {
                    set_active_room("general");
                    ui.set_prompt_context(client.username(), "general");
                    ui.print_line("[INFO] You were kicked from '" + kicked_room +
                                  "'. Active room switched to 'general'.");
                }
            }
        } else if (env.type == RESUME_OK) {
            const auto missed = env.meta.value("missed_messages", 0);
            ui.print_line("[RECOVERY] Session resumed automatically! Syncing " +
                          std::to_string(missed) + " missed message(s) (T_recover=" +
                          std::to_string(client.last_recovery_duration_ms()) + " ms)");
        } else if (env.type == ERROR_MSG) {
            const int code = env.meta.value("code", 400);
            ui.print_line("[ERROR " + std::to_string(code) + "] " + env.payload);
            if (code == 401 && env.meta.value("session_expired", false)) {
                set_active_room("general");
                ui.set_prompt_context("", "general");
                ui.print_line("[INFO] Session expired (Grace Period ended). Please /login <user> <pass> again.");
            }
        }
    });

    std::string conn_err;
    if (!client.connect_socket(&conn_err)) {
        std::cerr << "Failed to connect to " << cfg.host << ":" << cfg.port
                  << " -> " << conn_err << '\n';
        net_compat::cleanup();
        return 1;
    }

    ui.print_line("Connected to Chat Server at " + cfg.host + ":" + std::to_string(cfg.port) +
                  ". Go '/' + [Tab] de xem goi y lenh, hoac /help.");

    if (!auto_user.empty() && !auto_pass.empty()) {
        std::string msg;
        if (auto_register) {
            client.register_account(auto_user, auto_pass, &msg);
            ui.print_line("[AUTO-REGISTER] " + msg);
        }
        if (client.login(auto_user, auto_pass, &msg)) {
            ui.set_prompt_context(auto_user, get_active_room());
            ui.print_line("[AUTO-LOGIN] Logged in as '" + auto_user +
                          "' (role=" + client.global_role() + ")");
        } else {
            ui.print_line("[AUTO-LOGIN FAILED] " + msg);
        }
    }

    std::string line;
    while (ui.read_line(line)) {
        if (line.empty()) continue;

        if (line[0] != '/') {
            if (!client.is_authenticated() && client.session_token().empty()) {
                ui.print_line("Please /login <user> <pass> first.");
                continue;
            }
            bool immediate = false;
            const std::string mid =
                client.send_group_message(get_active_room(), line, true, &immediate);
            if (!immediate) {
                ui.print_line("[OUTBOX] Offline/reconnecting: queued msg_id=" + mid +
                              " for automatic delivery upon resume.");
            }
            continue;
        }

        std::istringstream iss(line);
        std::string cmd;
        iss >> cmd;

        if (cmd == "/" || cmd == "/help") {
            print_help(ui);
        } else if (cmd == "/quit" || cmd == "/exit") {
            client.logout();
            break;
        } else if (cmd == "/register") {
            std::string u, p;
            iss >> u >> p;
            if (u.empty() || p.empty()) {
                ui.print_line("Usage: /register <username> <password>");
                continue;
            }
            if (!client.is_connected()) {
                client.connect_socket(nullptr);
            }
            std::string msg;
            bool ok = client.register_account(u, p, &msg);
            if (!ok && !client.is_connected() && client.connect_socket(nullptr)) {
                ok = client.register_account(u, p, &msg);
            }
            if (ok) {
                ui.add_known_user(u);
                ui.print_line("[OK] " + msg);
            } else {
                ui.print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/login") {
            std::string u, p;
            iss >> u >> p;
            if (u.empty() || p.empty()) {
                ui.print_line("Usage: /login <username> <password>");
                continue;
            }
            if (!client.is_connected()) {
                client.connect_socket(nullptr);
            }
            std::string msg;
            bool ok = client.login(u, p, &msg);
            if (!ok && !client.is_connected() && client.connect_socket(nullptr)) {
                ok = client.login(u, p, &msg);
            }
            if (ok) {
                const std::string cur_room = get_active_room();
                ui.set_prompt_context(u, cur_room);
                ui.print_line("[OK] Logged in as '" + u + "' (role=" +
                              client.global_role() + ", active_room=" + cur_room + ")");
            } else {
                ui.print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/logout") {
            client.logout();
            set_active_room("general");
            ui.set_prompt_context("", "general");
            ui.print_line("[OK] Logged out.");
        } else if (cmd == "/rooms") {
            nlohmann::json rooms;
            if (client.request_room_list(rooms)) {
                std::ostringstream out;
                out << "--- Rooms (" << rooms.size() << ") ---";
                for (const auto& r : rooms) {
                    const std::string rid = r.value("room_id", "");
                    ui.add_known_room(rid);
                    out << "\n  * " << rid
                        << " [" << (r.value("is_private", false) ? "PRIVATE" : "PUBLIC") << "]"
                        << " members=" << r.value("member_count", 0)
                        << " owner=" << r.value("owner", "")
                        << (r.value("joined", false) ? " (JOINED)" : "");
                }
                ui.print_line(out.str());
            } else {
                ui.print_line("[FAIL] Cannot fetch room list (please /login first).");
            }
        } else if (cmd == "/create") {
            std::string room, mode;
            iss >> room >> mode;
            if (room.empty()) {
                ui.print_line("Usage: /create <room> [private|public]");
                continue;
            }
            const bool is_priv = (mode == "private");
            std::string msg;
            if (client.create_room(room, is_priv, &msg)) {
                set_active_room(room);
                ui.add_known_room(room);
                ui.set_prompt_context(client.username(), room);
                ui.print_line("[OK] " + msg + " (active_room=" + room + ")");
            } else {
                ui.print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/join") {
            std::string room;
            iss >> room;
            if (room.empty()) {
                ui.print_line("Usage: /join <room>");
                continue;
            }
            std::string msg;
            if (client.join_room(room, &msg)) {
                set_active_room(room);
                ui.add_known_room(room);
                ui.set_prompt_context(client.username(), room);
                ui.print_line("[OK] Active room switched to '" + room + "'");
            } else {
                ui.print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/leave") {
            std::string room;
            iss >> room;
            if (room.empty()) {
                ui.print_line("Usage: /leave <room>");
                continue;
            }
            std::string msg;
            if (client.leave_room(room, &msg)) {
                if (get_active_room() == room) {
                    set_active_room("general");
                    ui.set_prompt_context(client.username(), "general");
                }
                ui.print_line("[OK] Left '" + room + "', active_room=" + get_active_room());
            } else {
                ui.print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/switch") {
            std::string room;
            iss >> room;
            if (room.empty()) {
                ui.print_line("Usage: /switch <room>  (Go /rooms de xem danh sach phong)");
                continue;
            }
            set_active_room(room);
            ui.add_known_room(room);
            ui.set_prompt_context(client.username(), room);
            ui.print_line("[OK] Active room set to '" + room + "'");
        } else if (cmd == "/users") {
            std::string room;
            iss >> room;
            nlohmann::json users;
            std::string err;
            if (client.request_user_list(room, users, &err)) {
                std::ostringstream out;
                out << "--- Users " << (room.empty() ? "(Global)" : ("in room '" + room + "'"))
                    << " [" << users.size() << "] ---";
                for (const auto& u : users) {
                    const std::string uname = u.value("username", "");
                    ui.add_known_user(uname);
                    out << "\n  * " << uname
                        << " | status=" << u.value("status", "OFFLINE");
                    if (u.contains("role")) {
                        out << " | room_role=" << u.value("role", "MEMBER");
                    }
                    if (u.contains("global_role")) {
                        out << " | global=" << u.value("global_role", "USER");
                    }
                    if (u.value("muted", false)) {
                        out << " [MUTED]";
                    }
                }
                ui.print_line(out.str());
            } else {
                ui.print_line("[FAIL] " + err);
            }
        } else if (cmd == "/dm") {
            std::string target;
            iss >> target;
            std::string text;
            std::getline(iss >> std::ws, text);
            if (target.empty() || text.empty()) {
                ui.print_line("Usage: /dm <username> <message>");
                continue;
            }
            bool immediate = false;
            client.send_direct_message(target, text, true, &immediate);
            if (!immediate) {
                ui.print_line("[OUTBOX] Queued DM to '" + target + "' while reconnecting.");
            }
        } else if (cmd == "/kick" || cmd == "/unmute" || cmd == "/invite" ||
                   cmd == "/promote" || cmd == "/demote" || cmd == "/mute") {
            std::string room, member;
            int sec = 60;
            iss >> room >> member;
            if (room.empty() || member.empty()) {
                ui.print_line("Usage: " + cmd + " <room> <user>" +
                              (cmd == "/mute" ? " [seconds]" : ""));
                continue;
            }
            if (cmd == "/mute" && !(iss >> sec)) {
                sec = 60;
            }
            std::string action = "KICK";
            if (cmd == "/mute") action = "MUTE";
            else if (cmd == "/unmute") action = "UNMUTE";
            else if (cmd == "/invite") action = "INVITE";
            else if (cmd == "/promote") action = "SET_ADMIN";
            else if (cmd == "/demote") action = "REVOKE_ADMIN";

            std::string msg;
            if (client.room_admin_cmd(room, action, member, sec, &msg)) {
                ui.print_line("[RBAC OK] " + msg);
            } else {
                ui.print_line("[RBAC DENIED] " + msg);
            }
        } else if (cmd == "/ping") {
            std::int64_t rtt_us = 0;
            if (client.send_ping(&rtt_us)) {
                std::ostringstream out;
                out << "[PONG] Application RTT = " << std::fixed << std::setprecision(2)
                    << (static_cast<double>(rtt_us) / 1000.0) << " ms";
                ui.print_line(out.str());
            } else {
                ui.print_line("[PING FAIL] Timeout or disconnected.");
            }
        } else if (cmd == "/disconnect_sim") {
            int sec = 5;
            if (!(iss >> sec) || sec < 1) sec = 5;
            ui.print_line("[CHAOS] Forcing abrupt TCP RST drop for " + std::to_string(sec) +
                          "s (you can still type messages to queue in outbox)...");
            client.simulate_abrupt_disconnect(sec * 1000);
        } else if (cmd == "/status") {
            std::ostringstream out;
            out << "[STATUS] connected=" << (client.is_connected() ? "YES" : "NO")
                << " | user=" << client.username()
                << " | active_room=" << get_active_room()
                << " | pending_acks=" << client.pending_ack_count()
                << " | reconnects=" << client.reconnect_count()
                << " | last_ack_rtt=" << std::fixed << std::setprecision(2)
                << (static_cast<double>(client.last_ack_rtt_us()) / 1000.0) << " ms"
                << " | last_recovery=" << client.last_recovery_duration_ms() << " ms";
            ui.print_line(out.str());
        } else {
            const auto suggestions = console_ui::suggest_commands_for_typo(cmd);
            if (!suggestions.empty()) {
                std::ostringstream out;
                out << "Unknown command '" << cmd << "'. Goi y: ";
                for (std::size_t i = 0; i < suggestions.size(); ++i) {
                    if (i > 0) out << " | ";
                    out << suggestions[i]->usage;
                }
                ui.print_line(out.str());
            } else {
                ui.print_line("Unknown command '" + cmd + "'. Go /help hoac / + [Tab] de xem lenh.");
            }
        }
    }

    client.stop();
    net_compat::cleanup();
    return 0;
}
