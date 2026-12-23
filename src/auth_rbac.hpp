#pragma once

#include "crypto_utils.hpp"
#include "json.hpp"
#include "protocol.hpp"
#include "storage.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace auth_rbac {

enum class PresenceState {
    Offline,
    Online,
    Reconnecting
};

inline std::string presence_to_string(PresenceState s) {
    switch (s) {
        case PresenceState::Online:       return "ONLINE";
        case PresenceState::Reconnecting: return "RECONNECTING";
        case PresenceState::Offline:      return "OFFLINE";
    }
    return "OFFLINE";
}

inline int role_rank(const std::string& role) {
    if (role == "OWNER") return 3;
    if (role == "ADMIN") return 2;
    if (role == "MEMBER") return 1;
    return 0;
}

inline std::string room_scope(const std::string& room_id) {
    return "room:" + room_id;
}

inline std::string dm_scope(const std::string& u1, const std::string& u2) {
    if (u1 <= u2) {
        return "dm:" + u1 + ":" + u2;
    }
    return "dm:" + u2 + ":" + u1;
}

inline bool is_valid_identifier(const std::string& s, std::size_t min_len = 2,
                                std::size_t max_len = 32) {
    if (s.size() < min_len || s.size() > max_len) {
        return false;
    }
    for (unsigned char ch : s) {
        if (!(std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.')) {
            return false;
        }
    }
    return true;
}

struct SessionState {
    std::string username;
    std::string session_token;
    PresenceState presence = PresenceState::Offline;
    std::uint64_t active_conn_id = 0;
    std::int64_t disconnected_steady_ms = 0;
    std::int64_t grace_deadline_steady_ms = 0;
};

struct AuthResult {
    bool ok = false;
    int error_code = protocol::err_code::BAD_REQUEST;
    std::string message;
    std::string session_token;
    std::string global_role;
    std::vector<std::string> joined_rooms;
    std::uint64_t replaced_conn_id = 0;
};

struct AdminCmdResult {
    bool ok = false;
    int error_code = protocol::err_code::BAD_REQUEST;
    std::string message;
    std::vector<std::string> notify_users;
};

class AuthRbacManager {
public:
    explicit AuthRbacManager(storage::StorageEngine& store,
                             int password_hash_iterations = 10000)
        : store_(store), hash_iterations_(password_hash_iterations) {}

    void load_from_storage() {
        std::lock_guard<std::mutex> lock(mu_);
        users_ = store_.load_all_users();
        rooms_ = store_.load_all_rooms();
        if (rooms_.find("general") == rooms_.end()) {
            storage::RoomRecord general;
            general.room_id = "general";
            general.is_private = false;
            general.owner = "SERVER";
            general.created_ms = protocol::now_epoch_ms();
            rooms_["general"] = general;
            store_.save_room(general);
        }
    }

    AuthResult register_user(const std::string& username, const std::string& password) {
        if (!is_valid_identifier(username, 2, 32)) {
            return {false, protocol::err_code::BAD_REQUEST,
                    "Username must be 2..32 chars [a-zA-Z0-9_.-]", "", "", {}, 0};
        }
        if (password.size() < 3 || password.size() > 128) {
            return {false, protocol::err_code::BAD_REQUEST,
                    "Password must be 3..128 chars", "", "", {}, 0};
        }

        storage::UserRecord user;
        storage::RoomRecord general_copy;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (users_.find(username) != users_.end()) {
                return {false, protocol::err_code::CONFLICT,
                        "Username '" + username + "' already exists", "", "", {}, 0};
            }
            user.username = username;
            user.salt_hex = crypto_utils::random_hex(16);
            user.hash_iterations = hash_iterations_;
            user.password_hash =
                crypto_utils::hash_password(password, user.salt_hex, user.hash_iterations);
            user.global_role = (users_.empty() || username == "admin") ? "SYS_ADMIN" : "USER";
            user.created_ms = protocol::now_epoch_ms();
            users_[username] = user;

            auto& general = rooms_["general"];
            if (general.members.find(username) == general.members.end()) {
                general.members[username] =
                    (user.global_role == "SYS_ADMIN") ? "ADMIN" : "MEMBER";
            }
            general_copy = general;
        }

        store_.save_user(user);
        store_.save_room(general_copy);

        AuthResult res;
        res.ok = true;
        res.error_code = 0;
        res.message = "Registered successfully";
        res.global_role = user.global_role;
        return res;
    }

    AuthResult login_user(const std::string& username, const std::string& password,
                          std::uint64_t conn_id) {
        storage::UserRecord user;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = users_.find(username);
            if (it == users_.end()) {
                return {false, protocol::err_code::UNAUTHORIZED,
                        "Invalid username or password", "", "", {}, 0};
            }
            user = it->second;
        }

        // Compute iterated SHA-256 outside lock for high concurrency
        const std::string computed =
            crypto_utils::hash_password(password, user.salt_hex, user.hash_iterations);
        if (!crypto_utils::constant_time_equals(computed, user.password_hash)) {
            return {false, protocol::err_code::UNAUTHORIZED,
                    "Invalid username or password", "", "", {}, 0};
        }

        AuthResult res;
        storage::RoomRecord general_to_save;
        bool save_general = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto& general = rooms_["general"];
            if (general.members.find(username) == general.members.end()) {
                general.members[username] =
                    (user.global_role == "SYS_ADMIN") ? "ADMIN" : "MEMBER";
                general_to_save = general;
                save_general = true;
            }

            auto& sess = sessions_[username];
            if (!sess.session_token.empty()) {
                token_to_user_.erase(sess.session_token);
            }
            if (sess.active_conn_id != 0 && sess.active_conn_id != conn_id) {
                res.replaced_conn_id = sess.active_conn_id;
            }

            sess.username = username;
            sess.session_token = crypto_utils::random_hex(16);
            sess.presence = PresenceState::Online;
            sess.active_conn_id = conn_id;
            sess.disconnected_steady_ms = 0;
            sess.grace_deadline_steady_ms = 0;
            token_to_user_[sess.session_token] = username;

            res.ok = true;
            res.error_code = 0;
            res.message = "Login successful";
            res.session_token = sess.session_token;
            res.global_role = user.global_role;
            res.joined_rooms = rooms_for_user_locked(username);
        }

        if (save_general) {
            store_.save_room(general_to_save);
        }
        return res;
    }

    AuthResult resume_session(const std::string& username,
                              const std::string& token,
                              std::uint64_t new_conn_id) {
        std::lock_guard<std::mutex> lock(mu_);
        if (username.empty() || token.empty()) {
            return {false, protocol::err_code::UNAUTHORIZED,
                    "Missing username or session_token", "", "", {}, 0};
        }

        auto sit = sessions_.find(username);
        if (sit == sessions_.end() || sit->second.session_token.empty() ||
            !crypto_utils::constant_time_equals(sit->second.session_token, token)) {
            return {false, protocol::err_code::UNAUTHORIZED,
                    "Invalid or expired session_token", "", "", {}, 0};
        }

        auto& sess = sit->second;
        const std::int64_t now_ms = protocol::steady_now_ms();
        if (sess.presence == PresenceState::Offline) {
            return {false, protocol::err_code::UNAUTHORIZED,
                    "Session already expired or logged out", "", "", {}, 0};
        }
        if (sess.presence == PresenceState::Reconnecting &&
            sess.grace_deadline_steady_ms > 0 &&
            now_ms > sess.grace_deadline_steady_ms) {
            token_to_user_.erase(sess.session_token);
            sess.session_token.clear();
            sess.presence = PresenceState::Offline;
            sess.active_conn_id = 0;
            return {false, protocol::err_code::UNAUTHORIZED,
                    "Reconnect grace period expired", "", "", {}, 0};
        }

        AuthResult res;
        if (sess.active_conn_id != 0 && sess.active_conn_id != new_conn_id) {
            res.replaced_conn_id = sess.active_conn_id;
        }
        sess.active_conn_id = new_conn_id;
        sess.presence = PresenceState::Online;
        sess.disconnected_steady_ms = 0;
        sess.grace_deadline_steady_ms = 0;

        res.ok = true;
        res.error_code = 0;
        res.message = "Session resumed";
        res.session_token = sess.session_token;
        auto uit = users_.find(username);
        res.global_role = (uit != users_.end()) ? uit->second.global_role : "USER";
        res.joined_rooms = rooms_for_user_locked(username);
        return res;
    }

    bool logout_user(const std::string& username, std::uint64_t conn_id) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = sessions_.find(username);
        if (it == sessions_.end()) return false;
        if (it->second.active_conn_id != 0 && it->second.active_conn_id != conn_id) {
            return false;
        }
        if (!it->second.session_token.empty()) {
            token_to_user_.erase(it->second.session_token);
        }
        it->second.session_token.clear();
        it->second.active_conn_id = 0;
        it->second.presence = PresenceState::Offline;
        it->second.grace_deadline_steady_ms = 0;
        return true;
    }

    // Returns true if user transitioned to RECONNECTING (or OFFLINE if grace_ms == 0)
    bool on_unexpected_disconnect(const std::string& username,
                                  std::uint64_t closed_conn_id,
                                  std::int64_t reconnect_grace_ms,
                                  PresenceState& new_state_out) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = sessions_.find(username);
        if (it == sessions_.end()) return false;
        auto& sess = it->second;
        if (sess.active_conn_id != closed_conn_id) {
            // Stale connection closed after user already reconnected on a newer socket
            return false;
        }
        sess.active_conn_id = 0;
        const std::int64_t now_ms = protocol::steady_now_ms();
        sess.disconnected_steady_ms = now_ms;
        if (reconnect_grace_ms > 0 && !sess.session_token.empty()) {
            sess.presence = PresenceState::Reconnecting;
            sess.grace_deadline_steady_ms = now_ms + reconnect_grace_ms;
        } else {
            if (!sess.session_token.empty()) {
                token_to_user_.erase(sess.session_token);
            }
            sess.session_token.clear();
            sess.presence = PresenceState::Offline;
            sess.grace_deadline_steady_ms = 0;
        }
        new_state_out = sess.presence;
        return true;
    }

    std::vector<std::string> expire_grace_sessions(std::int64_t now_steady_ms) {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<std::string> expired;
        for (auto& kv : sessions_) {
            auto& sess = kv.second;
            if (sess.presence == PresenceState::Reconnecting &&
                sess.grace_deadline_steady_ms > 0 &&
                now_steady_ms > sess.grace_deadline_steady_ms) {
                if (!sess.session_token.empty()) {
                    token_to_user_.erase(sess.session_token);
                }
                sess.session_token.clear();
                sess.presence = PresenceState::Offline;
                sess.active_conn_id = 0;
                sess.grace_deadline_steady_ms = 0;
                expired.push_back(sess.username);
            }
        }
        return expired;
    }

    bool user_exists(const std::string& username) const {
        std::lock_guard<std::mutex> lock(mu_);
        return users_.find(username) != users_.end();
    }

    std::vector<std::string> get_user_rooms(const std::string& username) const {
        std::lock_guard<std::mutex> lock(mu_);
        return rooms_for_user_locked(username);
    }

    AdminCmdResult create_room(const std::string& creator, const std::string& room_id,
                               bool is_private) {
        if (!is_valid_identifier(room_id, 1, 32)) {
            return {false, protocol::err_code::BAD_REQUEST,
                    "Room name must be 1..32 chars [a-zA-Z0-9_.-]", {}};
        }
        storage::RoomRecord record;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (rooms_.find(room_id) != rooms_.end()) {
                return {false, protocol::err_code::CONFLICT,
                        "Room '" + room_id + "' already exists", {}};
            }
            record.room_id = room_id;
            record.is_private = is_private;
            record.owner = creator;
            record.created_ms = protocol::now_epoch_ms();
            record.members[creator] = "OWNER";
            rooms_[room_id] = record;
        }
        store_.save_room(record);
        return {true, 0, "Room '" + room_id + "' created", {creator}};
    }

    AdminCmdResult join_room(const std::string& username, const std::string& room_id) {
        storage::RoomRecord to_save;
        std::vector<std::string> members;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto rit = rooms_.find(room_id);
            if (rit == rooms_.end()) {
                return {false, protocol::err_code::NOT_FOUND,
                        "Room '" + room_id + "' does not exist", {}};
            }
            auto& room = rit->second;
            const bool is_sys_admin = is_sys_admin_locked(username);
            if (room.members.find(username) == room.members.end()) {
                if (room.is_private && !is_sys_admin &&
                    room.invited.find(username) == room.invited.end()) {
                    return {false, protocol::err_code::FORBIDDEN,
                            "Room '" + room_id + "' is private (invite required)", {}};
                }
                room.members[username] = is_sys_admin ? "ADMIN" : "MEMBER";
                room.invited.erase(username);
                to_save = room;
            } else {
                to_save = room;
            }
            for (const auto& kv : room.members) {
                members.push_back(kv.first);
            }
        }
        store_.save_room(to_save);
        return {true, 0, "Joined room '" + room_id + "'", std::move(members)};
    }

    AdminCmdResult leave_room(const std::string& username, const std::string& room_id) {
        if (room_id == "general") {
            return {false, protocol::err_code::BAD_REQUEST,
                    "Cannot leave default room 'general'", {}};
        }
        storage::RoomRecord to_save;
        std::vector<std::string> notify;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto rit = rooms_.find(room_id);
            if (rit == rooms_.end()) {
                return {false, protocol::err_code::NOT_FOUND,
                        "Room '" + room_id + "' not found", {}};
            }
            auto& room = rit->second;
            auto mit = room.members.find(username);
            if (mit == room.members.end()) {
                return {false, protocol::err_code::BAD_REQUEST,
                        "Not a member of room '" + room_id + "'", {}};
            }
            for (const auto& kv : room.members) {
                notify.push_back(kv.first);
            }
            const bool was_owner = (mit->second == "OWNER");
            room.members.erase(mit);
            if (was_owner && !room.members.empty()) {
                // Promote an existing ADMIN or first MEMBER to OWNER
                auto next_it = room.members.begin();
                for (auto it = room.members.begin(); it != room.members.end(); ++it) {
                    if (it->second == "ADMIN") {
                        next_it = it;
                        break;
                    }
                }
                next_it->second = "OWNER";
                room.owner = next_it->first;
            }
            to_save = room;
        }
        store_.save_room(to_save);
        return {true, 0, "Left room '" + room_id + "'", std::move(notify)};
    }

    AdminCmdResult execute_room_admin(const std::string& actor,
                                      const std::string& room_id,
                                      const std::string& action,
                                      const std::string& target_user,
                                      int duration_sec = 60) {
        storage::RoomRecord to_save;
        bool need_save = false;
        std::vector<std::string> notify;
        std::string summary;

        {
            std::lock_guard<std::mutex> lock(mu_);
            auto rit = rooms_.find(room_id);
            if (rit == rooms_.end()) {
                return {false, protocol::err_code::NOT_FOUND,
                        "Room '" + room_id + "' not found", {}};
            }
            if (users_.find(target_user) == users_.end()) {
                return {false, protocol::err_code::NOT_FOUND,
                        "Target user '" + target_user + "' does not exist", {}};
            }

            auto& room = rit->second;
            const bool sys_admin = is_sys_admin_locked(actor);
            int actor_rank = sys_admin ? 3 : 0;
            auto actor_it = room.members.find(actor);
            if (actor_it != room.members.end()) {
                actor_rank = std::max(actor_rank, role_rank(actor_it->second));
            }

            if (actor_rank < 2) {
                return {false, protocol::err_code::FORBIDDEN,
                        "Insufficient RBAC permission (ADMIN or OWNER required)", {}};
            }

            int target_rank = is_sys_admin_locked(target_user) ? 3 : 0;
            auto target_it = room.members.find(target_user);
            if (target_it != room.members.end()) {
                target_rank = std::max(target_rank, role_rank(target_it->second));
            }

            for (const auto& kv : room.members) {
                notify.push_back(kv.first);
            }
            if (std::find(notify.begin(), notify.end(), target_user) == notify.end()) {
                notify.push_back(target_user);
            }

            if (action == "INVITE") {
                room.invited.insert(target_user);
                need_save = true;
                to_save = room;
                summary = actor + " invited " + target_user + " to room '" + room_id + "'";
            } else if (action == "KICK") {
                if (target_it == room.members.end()) {
                    return {false, protocol::err_code::BAD_REQUEST,
                            "User '" + target_user + "' is not in room", {}};
                }
                if (actor == target_user || actor_rank <= target_rank) {
                    return {false, protocol::err_code::FORBIDDEN,
                            "Cannot KICK a member with equal or higher role", {}};
                }
                room.members.erase(target_it);
                room.invited.erase(target_user);
                mute_deadlines_[room_id].erase(target_user);
                need_save = true;
                to_save = room;
                summary = actor + " kicked " + target_user + " from room '" + room_id + "'";
            } else if (action == "MUTE") {
                if (target_it == room.members.end()) {
                    return {false, protocol::err_code::BAD_REQUEST,
                            "User '" + target_user + "' is not in room", {}};
                }
                if (actor == target_user || actor_rank <= target_rank) {
                    return {false, protocol::err_code::FORBIDDEN,
                            "Cannot MUTE a member with equal or higher role", {}};
                }
                if (duration_sec <= 0) duration_sec = 60;
                mute_deadlines_[room_id][target_user] =
                    protocol::steady_now_ms() + static_cast<std::int64_t>(duration_sec) * 1000LL;
                summary = actor + " muted " + target_user + " in '" + room_id + "' for " +
                          std::to_string(duration_sec) + "s";
            } else if (action == "UNMUTE") {
                mute_deadlines_[room_id].erase(target_user);
                summary = actor + " unmuted " + target_user + " in '" + room_id + "'";
            } else if (action == "SET_ADMIN") {
                if (actor_rank < 3) {
                    return {false, protocol::err_code::FORBIDDEN,
                            "Only room OWNER or SYS_ADMIN can SET_ADMIN", {}};
                }
                if (target_it == room.members.end()) {
                    return {false, protocol::err_code::BAD_REQUEST,
                            "User must join room before SET_ADMIN", {}};
                }
                if (target_it->second != "OWNER") {
                    target_it->second = "ADMIN";
                    need_save = true;
                    to_save = room;
                }
                summary = actor + " promoted " + target_user + " to ADMIN in '" + room_id + "'";
            } else if (action == "REVOKE_ADMIN") {
                if (actor_rank < 3) {
                    return {false, protocol::err_code::FORBIDDEN,
                            "Only room OWNER or SYS_ADMIN can REVOKE_ADMIN", {}};
                }
                if (target_it == room.members.end() || target_it->second == "OWNER") {
                    return {false, protocol::err_code::FORBIDDEN,
                            "Cannot revoke OWNER role", {}};
                }
                target_it->second = "MEMBER";
                need_save = true;
                to_save = room;
                summary = actor + " changed " + target_user + " to MEMBER in '" + room_id + "'";
            } else {
                return {false, protocol::err_code::BAD_REQUEST,
                        "Unknown ROOM_ADMIN action '" + action + "'", {}};
            }
        }

        if (need_save) {
            store_.save_room(to_save);
        }
        return {true, 0, summary, std::move(notify)};
    }

    bool authorize_room_message(const std::string& sender, const std::string& room_id,
                                std::vector<std::string>& recipients_out,
                                int& err_code_out, std::string& err_msg_out) {
        std::lock_guard<std::mutex> lock(mu_);
        auto rit = rooms_.find(room_id);
        if (rit == rooms_.end()) {
            err_code_out = protocol::err_code::NOT_FOUND;
            err_msg_out = "Room '" + room_id + "' does not exist";
            return false;
        }
        const auto& room = rit->second;
        if (room.members.find(sender) == room.members.end()) {
            err_code_out = protocol::err_code::FORBIDDEN;
            err_msg_out = "You are not a member of room '" + room_id + "'";
            return false;
        }

        auto mit = mute_deadlines_.find(room_id);
        if (mit != mute_deadlines_.end()) {
            auto uit = mit->second.find(sender);
            if (uit != mit->second.end()) {
                const std::int64_t now_ms = protocol::steady_now_ms();
                if (now_ms < uit->second) {
                    const std::int64_t remain_s = (uit->second - now_ms + 999) / 1000;
                    err_code_out = protocol::err_code::FORBIDDEN;
                    err_msg_out = "You are muted in '" + room_id + "' (" +
                                  std::to_string(remain_s) + "s remaining)";
                    return false;
                }
                mit->second.erase(uit);
            }
        }

        recipients_out.clear();
        recipients_out.reserve(room.members.size());
        for (const auto& kv : room.members) {
            recipients_out.push_back(kv.first);
        }
        return true;
    }

    nlohmann::json build_room_list_json(const std::string& requester) const {
        std::lock_guard<std::mutex> lock(mu_);
        nlohmann::json arr = nlohmann::json::array();
        const bool sys_admin = is_sys_admin_locked(requester);
        for (const auto& kv : rooms_) {
            const auto& r = kv.second;
            const bool is_member = r.members.find(requester) != r.members.end();
            const bool is_invited = r.invited.find(requester) != r.invited.end();
            if (r.is_private && !is_member && !is_invited && !sys_admin) {
                continue;
            }
            arr.push_back(nlohmann::json{
                {"room_id", r.room_id},
                {"is_private", r.is_private},
                {"owner", r.owner},
                {"member_count", r.members.size()},
                {"joined", is_member}
            });
        }
        return arr;
    }

    bool build_user_list_json(const std::string& requester,
                              const std::string& room_id,
                              nlohmann::json& users_arr_out,
                              int& err_code_out,
                              std::string& err_msg_out) const {
        std::lock_guard<std::mutex> lock(mu_);
        users_arr_out = nlohmann::json::array();
        const std::int64_t now_ms = protocol::steady_now_ms();

        if (room_id.empty()) {
            for (const auto& kv : users_) {
                PresenceState st = PresenceState::Offline;
                auto sit = sessions_.find(kv.first);
                if (sit != sessions_.end()) {
                    st = sit->second.presence;
                }
                users_arr_out.push_back(nlohmann::json{
                    {"username", kv.first},
                    {"global_role", kv.second.global_role},
                    {"status", presence_to_string(st)}
                });
            }
            return true;
        }

        auto rit = rooms_.find(room_id);
        if (rit == rooms_.end()) {
            err_code_out = protocol::err_code::NOT_FOUND;
            err_msg_out = "Room '" + room_id + "' not found";
            return false;
        }
        const auto& room = rit->second;
        if (room.is_private && room.members.find(requester) == room.members.end() &&
            !is_sys_admin_locked(requester)) {
            err_code_out = protocol::err_code::FORBIDDEN;
            err_msg_out = "Cannot inspect members of private room '" + room_id + "'";
            return false;
        }

        for (const auto& mkv : room.members) {
            PresenceState st = PresenceState::Offline;
            auto sit = sessions_.find(mkv.first);
            if (sit != sessions_.end()) {
                st = sit->second.presence;
            }
            bool muted = false;
            auto mit = mute_deadlines_.find(room_id);
            if (mit != mute_deadlines_.end()) {
                auto uit = mit->second.find(mkv.first);
                if (uit != mit->second.end() && now_ms < uit->second) {
                    muted = true;
                }
            }
            users_arr_out.push_back(nlohmann::json{
                {"username", mkv.first},
                {"role", mkv.second},
                {"status", presence_to_string(st)},
                {"muted", muted}
            });
        }
        return true;
    }

    std::vector<std::string> online_users() const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<std::string> list;
        for (const auto& kv : sessions_) {
            if (kv.second.presence == PresenceState::Online) {
                list.push_back(kv.first);
            }
        }
        return list;
    }

private:
    bool is_sys_admin_locked(const std::string& username) const {
        auto it = users_.find(username);
        return it != users_.end() && it->second.global_role == "SYS_ADMIN";
    }

    std::vector<std::string> rooms_for_user_locked(const std::string& username) const {
        std::vector<std::string> list;
        for (const auto& kv : rooms_) {
            if (kv.second.members.find(username) != kv.second.members.end()) {
                list.push_back(kv.first);
            }
        }
        std::sort(list.begin(), list.end());
        return list;
    }

    storage::StorageEngine& store_;
    int hash_iterations_ = 10000;

    mutable std::mutex mu_;
    std::unordered_map<std::string, storage::UserRecord> users_;
    std::unordered_map<std::string, storage::RoomRecord> rooms_;
    std::unordered_map<std::string, SessionState> sessions_;
    std::unordered_map<std::string, std::string> token_to_user_;
    // room_id -> (username -> steady_ms deadline)
    std::unordered_map<std::string, std::unordered_map<std::string, std::int64_t>> mute_deadlines_;
};

}  // namespace auth_rbac
