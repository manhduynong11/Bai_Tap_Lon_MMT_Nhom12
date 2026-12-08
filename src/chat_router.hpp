#pragma once

#include "auth_rbac.hpp"
#include "protocol.hpp"
#include "storage.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace chat_router {

struct RouteDecision {
    bool ok = false;
    bool is_duplicate = false;
    int error_code = 0;
    std::string error_message;
    protocol::Envelope ack_envelope;
    protocol::Envelope broadcast_envelope;
    std::vector<std::string> recipients;
};

class ChatRouter {
public:
    ChatRouter(storage::StorageEngine& store,
               auth_rbac::AuthRbacManager& auth,
               std::size_t dedup_cache_per_user = 2048)
        : store_(store),
          auth_(auth),
          dedup_limit_(dedup_cache_per_user) {}

    RouteDecision route_group_message(const std::string& sender,
                                      const protocol::Envelope& incoming) {
        RouteDecision out;
        if (incoming.target.empty()) {
            out.error_code = protocol::err_code::BAD_REQUEST;
            out.error_message = "GROUP_MSG missing target room";
            return out;
        }
        if (incoming.payload.empty()) {
            out.error_code = protocol::err_code::BAD_REQUEST;
            out.error_message = "GROUP_MSG payload cannot be empty";
            return out;
        }

        // Check RBAC membership & mute status first
        if (!auth_.authorize_room_message(sender, incoming.target,
                                          out.recipients,
                                          out.error_code, out.error_message)) {
            return out;
        }

        const std::string scope = auth_rbac::room_scope(incoming.target);

        // Idempotency check by (sender, msg_id)
        DedupRecord cached{};
        if (!incoming.msg_id.empty() && lookup_dedup(sender, incoming.msg_id, cached)) {
            out.ok = true;
            out.is_duplicate = true;
            out.ack_envelope = build_ack(incoming, cached.seq, cached.scope, true);
            out.recipients.clear();
            return out;
        }

        protocol::Envelope deliver = incoming;
        deliver.type = protocol::msg_type::GROUP_MSG;
        deliver.sender = sender;
        deliver.timestamp_ms = protocol::now_epoch_ms();
        const std::uint64_t seq = store_.append_message(scope, deliver);

        if (!incoming.msg_id.empty()) {
            record_dedup(sender, incoming.msg_id, {seq, scope});
        }

        out.ok = true;
        out.is_duplicate = false;
        out.broadcast_envelope = std::move(deliver);
        out.ack_envelope = build_ack(incoming, seq, scope, false);
        return out;
    }

    RouteDecision route_direct_message(const std::string& sender,
                                       const protocol::Envelope& incoming) {
        RouteDecision out;
        if (incoming.target.empty()) {
            out.error_code = protocol::err_code::BAD_REQUEST;
            out.error_message = "DM_MSG missing target username";
            return out;
        }
        if (incoming.payload.empty()) {
            out.error_code = protocol::err_code::BAD_REQUEST;
            out.error_message = "DM_MSG payload cannot be empty";
            return out;
        }
        if (!auth_.user_exists(incoming.target)) {
            out.error_code = protocol::err_code::NOT_FOUND;
            out.error_message = "Recipient '" + incoming.target + "' does not exist";
            return out;
        }

        const std::string scope = auth_rbac::dm_scope(sender, incoming.target);

        DedupRecord cached{};
        if (!incoming.msg_id.empty() && lookup_dedup(sender, incoming.msg_id, cached)) {
            out.ok = true;
            out.is_duplicate = true;
            out.ack_envelope = build_ack(incoming, cached.seq, cached.scope, true);
            return out;
        }

        protocol::Envelope deliver = incoming;
        deliver.type = protocol::msg_type::DM_MSG;
        deliver.sender = sender;
        deliver.timestamp_ms = protocol::now_epoch_ms();
        const std::uint64_t seq = store_.append_message(scope, deliver);

        if (!incoming.msg_id.empty()) {
            record_dedup(sender, incoming.msg_id, {seq, scope});
        }

        out.ok = true;
        out.is_duplicate = false;
        out.broadcast_envelope = std::move(deliver);
        out.ack_envelope = build_ack(incoming, seq, scope, false);
        out.recipients.push_back(incoming.target);
        if (incoming.target != sender) {
            out.recipients.push_back(sender);
        }
        return out;
    }

    nlohmann::json build_latest_seq_map(const std::string& username,
                                        const std::vector<std::string>& rooms) const {
        std::vector<std::string> scopes;
        scopes.reserve(rooms.size() + 4);
        for (const auto& r : rooms) {
            scopes.push_back(auth_rbac::room_scope(r));
        }
        for (const auto& dm_s : store_.dm_scopes_for_user(username)) {
            scopes.push_back(dm_s);
        }
        const auto map = store_.latest_seqs_for_scopes(scopes);
        nlohmann::json j = nlohmann::json::object();
        for (const auto& kv : map) {
            j[kv.first] = kv.second;
        }
        return j;
    }

    std::vector<protocol::Envelope> build_sync_batches(
        const std::string& username,
        const std::vector<std::string>& joined_rooms,
        const nlohmann::json& last_seq_json,
        std::size_t chunk_size = 64) const {
        std::set<std::string> scopes_to_check;
        for (const auto& r : joined_rooms) {
            scopes_to_check.insert(auth_rbac::room_scope(r));
        }
        for (const auto& dm_s : store_.dm_scopes_for_user(username)) {
            scopes_to_check.insert(dm_s);
        }
        if (last_seq_json.is_object()) {
            for (auto it = last_seq_json.begin(); it != last_seq_json.end(); ++it) {
                const std::string& key = it.key();
                if (key.rfind("dm:", 0) == 0) {
                    // Ensure user is part of this DM scope
                    const std::size_t c2 = key.find(':', 3);
                    if (c2 != std::string::npos) {
                        const std::string u1 = key.substr(3, c2 - 3);
                        const std::string u2 = key.substr(c2 + 1);
                        if (u1 == username || u2 == username) {
                            scopes_to_check.insert(key);
                        }
                    }
                }
            }
        }

        std::vector<protocol::Envelope> missed;
        for (const auto& scope : scopes_to_check) {
            std::uint64_t last_seen = 0;
            if (last_seq_json.is_object() && last_seq_json.contains(scope) &&
                last_seq_json[scope].is_number_unsigned()) {
                last_seen = last_seq_json[scope].get<std::uint64_t>();
            } else if (last_seq_json.is_object() && last_seq_json.contains(scope) &&
                       last_seq_json[scope].is_number_integer()) {
                const auto v = last_seq_json[scope].get<std::int64_t>();
                last_seen = v > 0 ? static_cast<std::uint64_t>(v) : 0ULL;
            }
            auto items = store_.get_messages_since(scope, last_seen, 1000);
            for (auto& item : items) {
                missed.push_back(std::move(item));
            }
        }

        std::sort(missed.begin(), missed.end(),
                  [](const protocol::Envelope& a, const protocol::Envelope& b) {
                      if (a.timestamp_ms != b.timestamp_ms) {
                          return a.timestamp_ms < b.timestamp_ms;
                      }
                      return a.seq < b.seq;
                  });

        std::vector<protocol::Envelope> batches;
        if (missed.empty()) {
            return batches;
        }

        for (std::size_t idx = 0; idx < missed.size(); idx += chunk_size) {
            const std::size_t end = std::min(missed.size(), idx + chunk_size);
            nlohmann::json arr = nlohmann::json::array();
            for (std::size_t k = idx; k < end; ++k) {
                arr.push_back(missed[k].to_json(true));
            }
            protocol::Envelope batch;
            batch.type = protocol::msg_type::SYNC_BATCH;
            batch.sender = "SERVER";
            batch.target = username;
            batch.timestamp_ms = protocol::now_epoch_ms();
            batch.payload = "Missed messages delta sync";
            batch.meta = nlohmann::json{
                {"count", end - idx},
                {"total_missed", missed.size()},
                {"messages", std::move(arr)}
            };
            batches.push_back(std::move(batch));
        }
        return batches;
    }

private:
    struct DedupRecord {
        std::uint64_t seq = 0;
        std::string scope;
    };

    struct UserDedupCache {
        std::deque<std::string> order;
        std::unordered_map<std::string, DedupRecord> entries;
    };

    bool lookup_dedup(const std::string& user, const std::string& msg_id,
                      DedupRecord& out) const {
        std::lock_guard<std::mutex> lock(dedup_mu_);
        auto uit = dedup_.find(user);
        if (uit == dedup_.end()) return false;
        auto eit = uit->second.entries.find(msg_id);
        if (eit == uit->second.entries.end()) return false;
        out = eit->second;
        return true;
    }

    void record_dedup(const std::string& user, const std::string& msg_id,
                      const DedupRecord& rec) {
        std::lock_guard<std::mutex> lock(dedup_mu_);
        auto& cache = dedup_[user];
        if (cache.entries.find(msg_id) != cache.entries.end()) {
            return;
        }
        cache.entries[msg_id] = rec;
        cache.order.push_back(msg_id);
        while (cache.order.size() > dedup_limit_) {
            cache.entries.erase(cache.order.front());
            cache.order.pop_front();
        }
    }

    static protocol::Envelope build_ack(const protocol::Envelope& req,
                                        std::uint64_t seq,
                                        const std::string& scope,
                                        bool duplicate) {
        protocol::Envelope ack;
        ack.type = protocol::msg_type::SERVER_ACK;
        ack.msg_id = req.msg_id;
        ack.seq = seq;
        ack.sender = "SERVER";
        ack.target = req.sender;
        ack.timestamp_ms = protocol::now_epoch_ms();
        ack.payload = duplicate ? "ACK_DUPLICATE" : "ACK_OK";
        ack.meta = nlohmann::json{
            {"ack_msg_id", req.msg_id},
            {"scope", scope},
            {"duplicate", duplicate}
        };
        if (req.meta.contains("client_send_us")) {
            ack.meta["client_send_us"] = req.meta["client_send_us"];
        }
        return ack;
    }

    storage::StorageEngine& store_;
    auth_rbac::AuthRbacManager& auth_;
    std::size_t dedup_limit_ = 2048;

    mutable std::mutex dedup_mu_;
    std::unordered_map<std::string, UserDedupCache> dedup_;
};

}  // namespace chat_router
