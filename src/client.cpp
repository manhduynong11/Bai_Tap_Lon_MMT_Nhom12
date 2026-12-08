#include "client_core.hpp"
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

std::mutex g_io_mu;

void print_line(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_io_mu);
    std::cout << text << '\n' << std::flush;
}

void print_help() {
    print_line(
        "================ ETChat/1.0 Interactive Commands ================\n"
        "  /register <user> <pass>          Register a new account\n"
        "  /login <user> <pass>             Login & obtain session token\n"
        "  /rooms                           List visible rooms\n"
        "  /create <room> [private|public]  Create a room (you become OWNER)\n"
        "  /join <room>                     Join a room & switch active room\n"
        "  /leave <room>                    Leave a room\n"
        "  /switch <room>                   Change current active room\n"
        "  /users [room]                    List all users or members of [room]\n"
        "  /dm <user> <message...>          Send a private direct message\n"
        "  /kick <room> <user>              Kick member (ADMIN/OWNER)\n"
        "  /mute <room> <user> [sec]        Mute member in room (ADMIN/OWNER)\n"
        "  /unmute <room> <user>            Unmute member (ADMIN/OWNER)\n"
        "  /invite <room> <user>            Invite user to private room\n"
        "  /promote <room> <user>           Grant room ADMIN (OWNER only)\n"
        "  /demote <room> <user>            Revoke room ADMIN (OWNER only)\n"
        "  /ping                            Measure live TCP/Application RTT\n"
        "  /disconnect_sim [sec]            Simulate abrupt drop & auto-resume\n"
        "  /status                          Show connection & session metrics\n"
        "  /logout                          Graceful logout\n"
        "  /quit                            Exit program\n"
        "  <any text>                       Send message to active room\n"
        "=================================================================");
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

    client_core::ChatClientCore client(cfg);
    std::string active_room = "general";

    client.set_event_callback([&](const protocol::Envelope& env) {
        using namespace protocol::msg_type;
        const bool synced = env.meta.value("synced", false);
        const std::string tag = synced ? "[SYNCED] " : "";

        if (env.type == GROUP_MSG) {
            print_line(tag + "[Room:" + env.target + " #" + std::to_string(env.seq) + "] " +
                       env.sender + ": " + env.payload);
        } else if (env.type == DM_MSG) {
            print_line(tag + "[DM #" + std::to_string(env.seq) + "] " +
                       env.sender + " -> " + env.target + ": " + env.payload);
        } else if (env.type == PRESENCE_EVENT) {
            print_line("[EVENT] " + env.payload);
        } else if (env.type == RESUME_OK) {
            const auto missed = env.meta.value("missed_messages", 0);
            print_line("[RECOVERY] Session resumed automatically! Syncing " +
                       std::to_string(missed) + " missed message(s) (T_recover=" +
                       std::to_string(client.last_recovery_duration_ms()) + " ms)");
        } else if (env.type == ERROR_MSG) {
            const int code = env.meta.value("code", 400);
            print_line("[ERROR " + std::to_string(code) + "] " + env.payload);
        }
    });

    std::string conn_err;
    if (!client.connect_socket(&conn_err)) {
        std::cerr << "Failed to connect to " << cfg.host << ":" << cfg.port
                  << " -> " << conn_err << '\n';
        net_compat::cleanup();
        return 1;
    }

    print_line("Connected to Chat Server at " + cfg.host + ":" + std::to_string(cfg.port) +
               ". Type /help for commands.");

    if (!auto_user.empty() && !auto_pass.empty()) {
        std::string msg;
        if (auto_register) {
            client.register_account(auto_user, auto_pass, &msg);
            print_line("[AUTO-REGISTER] " + msg);
        }
        if (client.login(auto_user, auto_pass, &msg)) {
            print_line("[AUTO-LOGIN] Logged in as '" + auto_user +
                       "' (role=" + client.global_role() + ")");
        } else {
            print_line("[AUTO-LOGIN FAILED] " + msg);
        }
    }

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;

        if (line[0] != '/') {
            if (!client.is_authenticated() && client.session_token().empty()) {
                print_line("Please /login <user> <pass> first.");
                continue;
            }
            bool immediate = false;
            const std::string mid =
                client.send_group_message(active_room, line, true, &immediate);
            if (!immediate) {
                print_line("[OUTBOX] Offline/reconnecting: queued msg_id=" + mid +
                           " for automatic delivery upon resume.");
            }
            continue;
        }

        std::istringstream iss(line);
        std::string cmd;
        iss >> cmd;

        if (cmd == "/help") {
            print_help();
        } else if (cmd == "/quit" || cmd == "/exit") {
            client.logout();
            break;
        } else if (cmd == "/register") {
            std::string u, p;
            iss >> u >> p;
            std::string msg;
            if (client.register_account(u, p, &msg)) {
                print_line("[OK] " + msg);
            } else {
                print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/login") {
            std::string u, p;
            iss >> u >> p;
            if (!client.is_connected()) {
                client.connect_socket(nullptr);
            }
            std::string msg;
            if (client.login(u, p, &msg)) {
                print_line("[OK] Logged in as '" + u + "' (role=" +
                           client.global_role() + ", active_room=" + active_room + ")");
            } else {
                print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/logout") {
            client.logout();
            print_line("[OK] Logged out.");
        } else if (cmd == "/rooms") {
            nlohmann::json rooms;
            if (client.request_room_list(rooms)) {
                std::ostringstream out;
                out << "--- Rooms (" << rooms.size() << ") ---";
                for (const auto& r : rooms) {
                    out << "\n  * " << r.value("room_id", "")
                        << " [" << (r.value("is_private", false) ? "PRIVATE" : "PUBLIC") << "]"
                        << " members=" << r.value("member_count", 0)
                        << " owner=" << r.value("owner", "")
                        << (r.value("joined", false) ? " (JOINED)" : "");
                }
                print_line(out.str());
            }
        } else if (cmd == "/create") {
            std::string room, mode;
            iss >> room >> mode;
            const bool is_priv = (mode == "private");
            std::string msg;
            if (client.create_room(room, is_priv, &msg)) {
                active_room = room;
                print_line("[OK] " + msg + " (active_room=" + active_room + ")");
            } else {
                print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/join") {
            std::string room;
            iss >> room;
            std::string msg;
            if (client.join_room(room, &msg)) {
                active_room = room;
                print_line("[OK] Active room switched to '" + active_room + "'");
            } else {
                print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/leave") {
            std::string room;
            iss >> room;
            std::string msg;
            if (client.leave_room(room, &msg)) {
                if (active_room == room) active_room = "general";
                print_line("[OK] Left '" + room + "', active_room=" + active_room);
            } else {
                print_line("[FAIL] " + msg);
            }
        } else if (cmd == "/switch") {
            std::string room;
            iss >> room;
            if (!room.empty()) {
                active_room = room;
                print_line("[OK] Active room set to '" + active_room + "'");
            }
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
                    out << "\n  * " << u.value("username", "")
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
                print_line(out.str());
            } else {
                print_line("[FAIL] " + err);
            }
        } else if (cmd == "/dm") {
            std::string target;
            iss >> target;
            std::string text;
            std::getline(iss >> std::ws, text);
            if (target.empty() || text.empty()) {
                print_line("Usage: /dm <username> <message>");
                continue;
            }
            bool immediate = false;
            client.send_direct_message(target, text, true, &immediate);
            if (!immediate) {
                print_line("[OUTBOX] Queued DM to '" + target + "' while reconnecting.");
            }
        } else if (cmd == "/kick" || cmd == "/unmute" || cmd == "/invite" ||
                   cmd == "/promote" || cmd == "/demote" || cmd == "/mute") {
            std::string room, member;
            int sec = 60;
            iss >> room >> member;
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
                print_line("[RBAC OK] " + msg);
            } else {
                print_line("[RBAC DENIED] " + msg);
            }
        } else if (cmd == "/ping") {
            std::int64_t rtt_us = 0;
            if (client.send_ping(&rtt_us)) {
                std::ostringstream out;
                out << "[PONG] Application RTT = " << std::fixed << std::setprecision(2)
                    << (static_cast<double>(rtt_us) / 1000.0) << " ms";
                print_line(out.str());
            } else {
                print_line("[PING FAIL] Timeout or disconnected.");
            }
        } else if (cmd == "/disconnect_sim") {
            int sec = 5;
            if (!(iss >> sec) || sec < 1) sec = 5;
            print_line("[CHAOS] Forcing abrupt TCP RST drop for " + std::to_string(sec) +
                       "s (you can still type messages to queue in outbox)...");
            client.simulate_abrupt_disconnect(sec * 1000);
        } else if (cmd == "/status") {
            std::ostringstream out;
            out << "[STATUS] connected=" << (client.is_connected() ? "YES" : "NO")
                << " | user=" << client.username()
                << " | active_room=" << active_room
                << " | pending_acks=" << client.pending_ack_count()
                << " | reconnects=" << client.reconnect_count()
                << " | last_ack_rtt=" << std::fixed << std::setprecision(2)
                << (static_cast<double>(client.last_ack_rtt_us()) / 1000.0) << " ms"
                << " | last_recovery=" << client.last_recovery_duration_ms() << " ms";
            print_line(out.str());
        } else {
            print_line("Unknown command '" + cmd + "'. Type /help.");
        }
    }

    client.stop();
    net_compat::cleanup();
    return 0;
}
