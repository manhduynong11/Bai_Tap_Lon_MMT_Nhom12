#pragma once

#include "json.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace storage {

struct UserRecord {
    std::string username;
    std::string salt_hex;
    std::string password_hash;
    std::string global_role = "USER";  // "SYS_ADMIN" or "USER"
    int hash_iterations = 10000;
    std::int64_t created_ms = 0;
};

struct RoomRecord {
    std::string room_id;
    bool is_private = false;
    std::string owner;
    // username -> "OWNER" | "ADMIN" | "MEMBER"
    std::unordered_map<std::string, std::string> members;
    std::set<std::string> invited;
    std::int64_t created_ms = 0;
};

class StorageEngine {
public:
    StorageEngine(std::string data_dir = "data",
                  bool persist_to_disk = true,
                  std::size_t history_limit_per_scope = 5000)
        : data_dir_(std::move(data_dir)),
          persist_(persist_to_disk),
          history_limit_(history_limit_per_scope) {}

    bool initialize(std::string* error = nullptr) {
        std::lock_guard<std::mutex> lock(mu_);
        if (persist_) {
            std::error_code ec;
            std::filesystem::create_directories(data_dir_, ec);
            if (ec) {
                if (error != nullptr) {
                    *error = "failed to create data directory '" + data_dir_ + "': " + ec.message();
                }
                return false;
            }
            load_users_locked();
            load_rooms_locked();
            load_wal_locked();
        }

        // Ensure default public room "general" always exists
        if (rooms_.find("general") == rooms_.end()) {
            RoomRecord general;
            general.room_id = "general";
            general.is_private = false;
            general.owner = "SERVER";
            general.created_ms = protocol::now_epoch_ms();
            rooms_["general"] = std::move(general);
            if (persist_) {
                save_rooms_locked();
            }
        }

        if (persist_) {
            wal_stream_.open(wal_path(), std::ios::out | std::ios::app);
        }
        return true;
    }

    std::unordered_map<std::string, UserRecord> load_all_users() const {
        std::lock_guard<std::mutex> lock(mu_);
        return users_;
    }

    std::unordered_map<std::string, RoomRecord> load_all_rooms() const {
        std::lock_guard<std::mutex> lock(mu_);
        return rooms_;
    }

    void save_user(const UserRecord& user) {
        std::lock_guard<std::mutex> lock(mu_);
        users_[user.username] = user;
        if (persist_) {
            save_users_locked();
        }
    }

    void save_room(const RoomRecord& room) {
        std::lock_guard<std::mutex> lock(mu_);
        rooms_[room.room_id] = room;
        if (persist_) {
            save_rooms_locked();
        }
    }

    std::uint64_t append_message(const std::string& scope, protocol::Envelope& env) {
        std::lock_guard<std::mutex> lock(mu_);
        std::uint64_t next_seq = ++scope_seq_[scope];
        env.seq = next_seq;
        env.meta["scope"] = scope;

        auto& ring = history_[scope];
        ring.push_back(env);
        if (ring.size() > history_limit_) {
            ring.pop_front();
        }

        if (persist_ && wal_stream_.is_open()) {
            wal_stream_ << env.serialize(true) << '\n';
            wal_stream_.flush();
        }
        return next_seq;
    }

    std::uint64_t latest_seq(const std::string& scope) const {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = scope_seq_.find(scope);
        return it == scope_seq_.end() ? 0ULL : it->second;
    }

    std::unordered_map<std::string, std::uint64_t> latest_seqs_for_scopes(
        const std::vector<std::string>& scopes) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::unordered_map<std::string, std::uint64_t> out;
        for (const auto& s : scopes) {
            auto it = scope_seq_.find(s);
            out[s] = (it == scope_seq_.end()) ? 0ULL : it->second;
        }
        return out;
    }

    std::vector<protocol::Envelope> get_messages_since(
        const std::string& scope, std::uint64_t last_seen_seq,
        std::size_t max_items = 500) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<protocol::Envelope> out;
        auto it = history_.find(scope);
        if (it == history_.end()) {
            return out;
        }
        for (const auto& env : it->second) {
            if (env.seq > last_seen_seq) {
                out.push_back(env);
                if (out.size() >= max_items) {
                    break;
                }
            }
        }
        return out;
    }

    std::vector<std::string> dm_scopes_for_user(const std::string& username) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<std::string> scopes;
        const std::string prefix = "dm:";
        for (const auto& kv : history_) {
            if (kv.first.rfind(prefix, 0) == 0) {
                // format dm:<u1>:<u2>
                const std::size_t second_colon = kv.first.find(':', 3);
                if (second_colon != std::string::npos) {
                    const std::string u1 = kv.first.substr(3, second_colon - 3);
                    const std::string u2 = kv.first.substr(second_colon + 1);
                    if (u1 == username || u2 == username) {
                        scopes.push_back(kv.first);
                    }
                }
            }
        }
        return scopes;
    }

private:
    std::string users_path() const { return data_dir_ + "/users.json"; }
    std::string rooms_path() const { return data_dir_ + "/rooms.json"; }
    std::string wal_path() const { return data_dir_ + "/messages.jsonl"; }

    void load_users_locked() {
        std::ifstream in(users_path());
        if (!in.is_open()) return;
        nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
        if (!j.is_array()) return;
        for (const auto& item : j) {
            if (!item.is_object() || !item.contains("username")) continue;
            UserRecord u;
            u.username = item.value("username", "");
            u.salt_hex = item.value("salt_hex", "");
            u.password_hash = item.value("password_hash", "");
            u.global_role = item.value("global_role", "USER");
            u.hash_iterations = item.value("hash_iterations", 10000);
            u.created_ms = item.value("created_ms", static_cast<std::int64_t>(0));
            if (!u.username.empty()) {
                users_[u.username] = std::move(u);
            }
        }
    }

    void save_users_locked() const {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& kv : users_) {
            arr.push_back(nlohmann::json{
                {"username", kv.second.username},
                {"salt_hex", kv.second.salt_hex},
                {"password_hash", kv.second.password_hash},
                {"global_role", kv.second.global_role},
                {"hash_iterations", kv.second.hash_iterations},
                {"created_ms", kv.second.created_ms}
            });
        }
        std::ofstream out(users_path(), std::ios::out | std::ios::trunc);
        if (out.is_open()) {
            out << arr.dump(2);
        }
    }

    void load_rooms_locked() {
        std::ifstream in(rooms_path());
        if (!in.is_open()) return;
        nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
        if (!j.is_array()) return;
        for (const auto& item : j) {
            if (!item.is_object() || !item.contains("room_id")) continue;
            RoomRecord r;
            r.room_id = item.value("room_id", "");
            r.is_private = item.value("is_private", false);
            r.owner = item.value("owner", "SERVER");
            r.created_ms = item.value("created_ms", static_cast<std::int64_t>(0));
            if (item.contains("members") && item["members"].is_object()) {
                for (auto it = item["members"].begin(); it != item["members"].end(); ++it) {
                    if (it.value().is_string()) {
                        r.members[it.key()] = it.value().get<std::string>();
                    }
                }
            }
            if (item.contains("invited") && item["invited"].is_array()) {
                for (const auto& inv : item["invited"]) {
                    if (inv.is_string()) {
                        r.invited.insert(inv.get<std::string>());
                    }
                }
            }
            if (!r.room_id.empty()) {
                rooms_[r.room_id] = std::move(r);
            }
        }
    }

    void save_rooms_locked() const {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& kv : rooms_) {
            nlohmann::json members_obj = nlohmann::json::object();
            for (const auto& m : kv.second.members) {
                members_obj[m.first] = m.second;
            }
            nlohmann::json inv_arr = nlohmann::json::array();
            for (const auto& inv : kv.second.invited) {
                inv_arr.push_back(inv);
            }
            arr.push_back(nlohmann::json{
                {"room_id", kv.second.room_id},
                {"is_private", kv.second.is_private},
                {"owner", kv.second.owner},
                {"created_ms", kv.second.created_ms},
                {"members", std::move(members_obj)},
                {"invited", std::move(inv_arr)}
            });
        }
        std::ofstream out(rooms_path(), std::ios::out | std::ios::trunc);
        if (out.is_open()) {
            out << arr.dump(2);
        }
    }

    void load_wal_locked() {
        std::ifstream in(wal_path());
        if (!in.is_open()) return;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            protocol::Envelope env;
            if (!protocol::Envelope::from_string(line, env, nullptr, false)) {
                continue;
            }
            const std::string scope = env.meta.value("scope", "");
            if (scope.empty()) continue;
            if (env.seq > scope_seq_[scope]) {
                scope_seq_[scope] = env.seq;
            }
            auto& ring = history_[scope];
            ring.push_back(std::move(env));
            if (ring.size() > history_limit_) {
                ring.pop_front();
            }
        }
    }

    std::string data_dir_;
    bool persist_ = true;
    std::size_t history_limit_ = 5000;

    mutable std::mutex mu_;
    std::unordered_map<std::string, UserRecord> users_;
    std::unordered_map<std::string, RoomRecord> rooms_;
    std::unordered_map<std::string, std::uint64_t> scope_seq_;
    std::unordered_map<std::string, std::deque<protocol::Envelope>> history_;
    std::ofstream wal_stream_;
};

}  // namespace storage
