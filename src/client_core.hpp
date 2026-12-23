#pragma once

#include "net_compat.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace client_core {

struct ClientConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 9000;
    bool tcp_nodelay = true;
    bool auto_reconnect = true;
    int initial_backoff_ms = 150;
    int max_backoff_ms = 2500;
    int client_ping_interval_ms = 4000;
    int client_heartbeat_timeout_ms = 0;  // 0 = auto 3x client_ping_interval_ms when ping enabled
};

struct PendingMessage {
    protocol::Envelope env;
    std::int64_t first_queued_us = 0;
    std::int64_t last_sent_ms = 0;
    int attempts = 0;
};

class ChatClientCore {
public:
    using EventCallback = std::function<void(const protocol::Envelope&)>;

    explicit ChatClientCore(ClientConfig cfg = {})
        : cfg_(std::move(cfg)) {}

    ~ChatClientCore() {
        stop();
    }

    void set_event_callback(EventCallback cb) {
        std::lock_guard<std::mutex> lock(cb_mu_);
        on_event_ = std::move(cb);
    }

    bool connect_socket(std::string* error = nullptr) {
        stop_workers_only();

        net_compat::Socket sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == net_compat::invalid_socket) {
            if (error != nullptr) {
                *error = net_compat::socket_error_message("socket", net_compat::last_socket_error());
            }
            return false;
        }

        sockaddr_in addr{};
        if (!net_compat::resolve_ipv4(cfg_.host, cfg_.port, addr, error)) {
            net_compat::close_socket(sock);
            return false;
        }

        if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            if (error != nullptr) {
                *error = net_compat::socket_error_message("connect", net_compat::last_socket_error());
            }
            net_compat::close_socket(sock);
            return false;
        }

        net_compat::set_tcp_nodelay(sock, cfg_.tcp_nodelay);
        net_compat::set_keepalive(sock, true);
        net_compat::set_recv_timeout_ms(sock, 250);
        net_compat::set_send_timeout_ms(sock, 4000);

        {
            std::lock_guard<std::mutex> lock(sock_mu_);
            sock_ = sock;
            last_recv_steady_ms_.store(protocol::steady_now_ms(), std::memory_order_relaxed);
            connected_.store(true);
        }

        stopped_.store(false);
        reader_thread_ = std::thread(&ChatClientCore::reader_loop, this);
        if (cfg_.auto_reconnect || cfg_.client_ping_interval_ms > 0 ||
            cfg_.client_heartbeat_timeout_ms > 0) {
            supervisor_thread_ = std::thread(&ChatClientCore::supervisor_loop, this);
        }
        return true;
    }

    void stop() {
        stopped_.store(true);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            session_token_.clear();
        }
        state_cv_.notify_all();
        stop_workers_only();
    }

    bool is_connected() const {
        return connected_.load();
    }

    bool is_authenticated() const {
        std::lock_guard<std::mutex> lock(state_mu_);
        return authenticated_ && connected_.load();
    }

    std::string username() const {
        std::lock_guard<std::mutex> lock(state_mu_);
        return username_;
    }

    std::string session_token() const {
        std::lock_guard<std::mutex> lock(state_mu_);
        return session_token_;
    }

    std::string global_role() const {
        std::lock_guard<std::mutex> lock(state_mu_);
        return global_role_;
    }

    std::int64_t last_ping_rtt_us() const {
        return last_ping_rtt_us_.load();
    }

    std::int64_t last_ack_rtt_us() const {
        return last_ack_rtt_us_.load();
    }

    std::int64_t last_recovery_duration_ms() const {
        return last_recovery_ms_.load();
    }

    std::uint64_t reconnect_count() const {
        return reconnect_count_.load();
    }

    std::uint64_t duplicate_deliveries_filtered() const {
        return filtered_duplicates_.load();
    }

    bool register_account(const std::string& user, const std::string& pass,
                          std::string* server_msg = nullptr, int timeout_ms = 4000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::REGISTER;
        env.msg_id = next_msg_id(user);
        env.sender = user;
        env.payload = pass;

        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, server_msg)) {
            return false;
        }
        if (reply.type == protocol::msg_type::AUTH_OK) {
            if (server_msg != nullptr) *server_msg = reply.payload;
            return true;
        }
        if (server_msg != nullptr) *server_msg = reply.payload;
        return false;
    }

    bool login(const std::string& user, const std::string& pass,
               std::string* server_msg = nullptr, int timeout_ms = 4000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::LOGIN;
        env.msg_id = next_msg_id(user);
        env.sender = user;
        env.payload = pass;

        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, server_msg)) {
            return false;
        }
        if (reply.type == protocol::msg_type::AUTH_OK) {
            if (server_msg != nullptr) *server_msg = reply.payload;
            return true;
        }
        if (server_msg != nullptr) *server_msg = reply.payload;
        return false;
    }

    bool logout(int timeout_ms = 2000) {
        std::string user;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            user = username_;
            session_token_.clear();
            authenticated_ = false;
        }
        {
            std::lock_guard<std::mutex> lock(outbox_mu_);
            pending_outbox_.clear();
        }
        outbox_cv_.notify_all();
        if (user.empty() || !connected_.load()) {
            return true;
        }
        protocol::Envelope env;
        env.type = protocol::msg_type::LOGOUT;
        env.msg_id = next_msg_id(user);
        env.sender = user;
        env.payload = "LOGOUT";
        protocol::Envelope reply;
        send_and_wait_reply(env, reply, timeout_ms, nullptr);
        force_abort_current_socket(false);
        return true;
    }

    // Sends GROUP_MSG; if currently reconnecting and queue_if_offline=true, queues in outbox
    std::string send_group_message(const std::string& room_id,
                                   const std::string& content,
                                   bool queue_if_offline = true,
                                   bool* sent_immediately = nullptr) {
        const std::string user = username();
        protocol::Envelope env;
        env.type = protocol::msg_type::GROUP_MSG;
        env.msg_id = next_msg_id(user.empty() ? "c" : user);
        env.sender = user;
        env.target = room_id;
        env.payload = content;
        env.timestamp_ms = protocol::now_epoch_ms();
        env.meta = nlohmann::json{
            {"client_send_us", protocol::steady_now_us()},
            {"retry", false}
        };

        enqueue_or_transmit_reliable(env, queue_if_offline, sent_immediately);
        return env.msg_id;
    }

    std::string send_direct_message(const std::string& target_user,
                                    const std::string& content,
                                    bool queue_if_offline = true,
                                    bool* sent_immediately = nullptr) {
        const std::string user = username();
        protocol::Envelope env;
        env.type = protocol::msg_type::DM_MSG;
        env.msg_id = next_msg_id(user.empty() ? "c" : user);
        env.sender = user;
        env.target = target_user;
        env.payload = content;
        env.timestamp_ms = protocol::now_epoch_ms();
        env.meta = nlohmann::json{
            {"client_send_us", protocol::steady_now_us()},
            {"retry", false}
        };

        enqueue_or_transmit_reliable(env, queue_if_offline, sent_immediately);
        return env.msg_id;
    }

    // Explicitly re-send a specific msg_id (useful for testing server deduplication)
    bool raw_send_envelope(const protocol::Envelope& env, std::string* error = nullptr) {
        std::lock_guard<std::mutex> lock(send_mu_);
        net_compat::Socket s = net_compat::invalid_socket;
        {
            std::lock_guard<std::mutex> slock(sock_mu_);
            if (sock_ == net_compat::invalid_socket || !connected_.load()) {
                if (error != nullptr) *error = "not connected";
                return false;
            }
            s = sock_;
            ++active_sends_;
        }

        const bool ok = protocol::send_frame(s, env.serialize(true), error);

        std::vector<net_compat::Socket> to_close;
        {
            std::lock_guard<std::mutex> slock(sock_mu_);
            --active_sends_;
            drain_retired_sockets_locked(to_close);
        }
        for (auto rs : to_close) {
            net_compat::close_socket(rs);
        }
        return ok;
    }

    bool wait_for_ack(const std::string& msg_id, int timeout_ms = 5000) {
        std::unique_lock<std::mutex> lock(outbox_mu_);
        return outbox_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
            return acked_ids_.find(msg_id) != acked_ids_.end() || stopped_.load();
        }) && (acked_ids_.find(msg_id) != acked_ids_.end());
    }

    bool wait_until_resumed(int timeout_ms = 10000) {
        std::unique_lock<std::mutex> lock(state_mu_);
        return state_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
            return (authenticated_ && connected_.load() && !outage_paused_.load()) || stopped_.load();
        }) && authenticated_ && connected_.load();
    }

    std::size_t pending_ack_count() const {
        std::lock_guard<std::mutex> lock(outbox_mu_);
        return pending_outbox_.size();
    }

    bool send_ping(std::int64_t* rtt_us_out = nullptr, int timeout_ms = 3000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::PING;
        env.msg_id = next_msg_id("ping");
        env.sender = username();
        env.payload = "PING";
        const std::int64_t t0 = protocol::steady_now_us();
        env.meta = nlohmann::json{{"client_send_us", t0}};

        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, nullptr)) {
            return false;
        }
        if (reply.type == protocol::msg_type::PONG) {
            const std::int64_t rtt = protocol::steady_now_us() - t0;
            last_ping_rtt_us_.store(rtt);
            if (rtt_us_out != nullptr) *rtt_us_out = rtt;
            return true;
        }
        return false;
    }

    bool create_room(const std::string& room_id, bool is_private,
                     std::string* msg_out = nullptr, int timeout_ms = 3000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::ROOM_CREATE;
        env.msg_id = next_msg_id(username());
        env.sender = username();
        env.target = room_id;
        env.payload = "CREATE";
        env.meta = nlohmann::json{{"is_private", is_private}};
        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, msg_out)) return false;
        if (msg_out != nullptr) *msg_out = reply.payload;
        return reply.type != protocol::msg_type::ERROR_MSG;
    }

    bool join_room(const std::string& room_id, std::string* msg_out = nullptr,
                   int timeout_ms = 3000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::ROOM_JOIN;
        env.msg_id = next_msg_id(username());
        env.sender = username();
        env.target = room_id;
        env.payload = "JOIN";
        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, msg_out)) return false;
        if (msg_out != nullptr) *msg_out = reply.payload;
        return reply.type != protocol::msg_type::ERROR_MSG;
    }

    bool leave_room(const std::string& room_id, std::string* msg_out = nullptr,
                    int timeout_ms = 3000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::ROOM_LEAVE;
        env.msg_id = next_msg_id(username());
        env.sender = username();
        env.target = room_id;
        env.payload = "LEAVE";
        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, msg_out)) return false;
        if (msg_out != nullptr) *msg_out = reply.payload;
        return reply.type != protocol::msg_type::ERROR_MSG;
    }

    bool room_admin_cmd(const std::string& room_id, const std::string& action,
                        const std::string& member, int duration_sec = 60,
                        std::string* msg_out = nullptr, int timeout_ms = 3000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::ROOM_ADMIN;
        env.msg_id = next_msg_id(username());
        env.sender = username();
        env.target = room_id;
        env.payload = action;
        env.meta = nlohmann::json{
            {"action", action},
            {"member", member},
            {"duration_sec", duration_sec}
        };
        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, msg_out)) return false;
        if (msg_out != nullptr) *msg_out = reply.payload;
        return reply.type != protocol::msg_type::ERROR_MSG;
    }

    bool request_room_list(nlohmann::json& rooms_out, int timeout_ms = 3000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::ROOM_LIST;
        env.msg_id = next_msg_id(username());
        env.sender = username();
        env.payload = "LIST";
        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, nullptr)) return false;
        if (reply.type == protocol::msg_type::ROOM_LIST && reply.meta.contains("rooms")) {
            rooms_out = reply.meta["rooms"];
            return true;
        }
        return false;
    }

    bool request_user_list(const std::string& room_id, nlohmann::json& users_out,
                           std::string* err_out = nullptr, int timeout_ms = 3000) {
        protocol::Envelope env;
        env.type = protocol::msg_type::USER_LIST;
        env.msg_id = next_msg_id(username());
        env.sender = username();
        env.target = room_id;
        env.payload = "USERS";
        protocol::Envelope reply;
        if (!send_and_wait_reply(env, reply, timeout_ms, err_out)) return false;
        if (reply.type == protocol::msg_type::USER_LIST && reply.meta.contains("users")) {
            users_out = reply.meta["users"];
            return true;
        }
        if (err_out != nullptr) *err_out = reply.payload;
        return false;
    }

    // Abruptly drops TCP socket (sending TCP RST) for outage_ms, then lets auto-reconnect resume
    void simulate_abrupt_disconnect(int outage_ms) {
        const std::int64_t now_ms = protocol::steady_now_ms();
        outage_until_steady_ms_.store(now_ms + std::max(0, outage_ms));
        outage_resume_start_ms_.store(0);
        outage_paused_.store(true);
        force_abort_current_socket(true);
    }

    void force_abort_current_socket(bool abortive_rst = true) {
        net_compat::Socket s = net_compat::invalid_socket;
        {
            std::lock_guard<std::mutex> lock(sock_mu_);
            s = sock_;
            sock_ = net_compat::invalid_socket;
            connected_.store(false);
        }
        if (s != net_compat::invalid_socket) {
            if (abortive_rst) {
                net_compat::set_abortive_close(s);
            }
            net_compat::shutdown_both(s);

            std::vector<net_compat::Socket> to_close;
            {
                std::lock_guard<std::mutex> lock(sock_mu_);
                retired_sockets_.push_back(s);
                drain_retired_sockets_locked(to_close);
            }
            for (auto rs : to_close) {
                net_compat::close_socket(rs);
            }
        }
        state_cv_.notify_all();
        wait_cv_.notify_all();
    }

private:
    void drain_retired_sockets_locked(std::vector<net_compat::Socket>& out) {
        if (!reader_in_recv_ && active_sends_ == 0 && !retired_sockets_.empty()) {
            out.swap(retired_sockets_);
        }
    }

    void stop_workers_only() {
        stopped_.store(true);
        outage_paused_.store(false);
        state_cv_.notify_all();
        wait_cv_.notify_all();
        force_abort_current_socket(true);
        if (reader_thread_.joinable()) {
            reader_thread_.join();
        }
        if (supervisor_thread_.joinable()) {
            supervisor_thread_.join();
        }
        std::vector<net_compat::Socket> leftover;
        {
            std::lock_guard<std::mutex> lock(sock_mu_);
            leftover.swap(retired_sockets_);
        }
        for (auto rs : leftover) {
            net_compat::close_socket(rs);
        }
    }

    std::string next_msg_id(const std::string& prefix) {
        const std::uint64_t n = msg_counter_.fetch_add(1);
        return prefix + "-" + std::to_string(instance_tag_) + "-" + std::to_string(n);
    }

    void enqueue_or_transmit_reliable(const protocol::Envelope& env,
                                      bool queue_if_offline,
                                      bool* sent_immediately) {
        const bool try_send_now = connected_.load() && !outage_paused_.load();
        const std::int64_t now_ms = protocol::steady_now_ms();
        {
            std::lock_guard<std::mutex> lock(outbox_mu_);
            PendingMessage pm;
            pm.env = env;
            pm.first_queued_us = protocol::steady_now_us();
            // Pre-stamp last_sent_ms when transmitting immediately so supervisor_loop
            // cannot double-send while raw_send_envelope() is in flight.
            pm.last_sent_ms = try_send_now ? now_ms : 0;
            pm.attempts = try_send_now ? 1 : 0;
            pending_outbox_.push_back(std::move(pm));
        }

        bool ok = false;
        if (try_send_now) {
            ok = raw_send_envelope(env, nullptr);
            if (!ok) {
                std::lock_guard<std::mutex> lock(outbox_mu_);
                if (queue_if_offline) {
                    for (auto& pm : pending_outbox_) {
                        if (pm.env.msg_id == env.msg_id) {
                            pm.attempts = 0;
                            pm.last_sent_ms = 0;
                            break;
                        }
                    }
                } else {
                    pending_outbox_.erase(
                        std::remove_if(pending_outbox_.begin(), pending_outbox_.end(),
                                       [&](const PendingMessage& p) { return p.env.msg_id == env.msg_id; }),
                        pending_outbox_.end());
                }
            }
        }
        if (sent_immediately != nullptr) {
            *sent_immediately = ok;
        }
    }

    void flush_pending_outbox(std::int64_t min_age_ms = 0) {
        const std::int64_t now_ms = protocol::steady_now_ms();
        std::vector<protocol::Envelope> to_retry;
        {
            std::lock_guard<std::mutex> lock(outbox_mu_);
            for (auto& pm : pending_outbox_) {
                if (min_age_ms > 0 && pm.last_sent_ms > 0 &&
                    (now_ms - pm.last_sent_ms) < min_age_ms) {
                    continue;
                }
                protocol::Envelope copy = pm.env;
                copy.meta["retry"] = (pm.attempts > 0);
                if (!copy.meta.contains("client_send_us")) {
                    copy.meta["client_send_us"] = protocol::steady_now_us();
                }
                ++pm.attempts;
                pm.last_sent_ms = now_ms;
                to_retry.push_back(std::move(copy));
            }
        }
        for (const auto& env : to_retry) {
            if (!raw_send_envelope(env, nullptr)) {
                break;
            }
        }
    }

    bool send_and_wait_reply(const protocol::Envelope& req,
                             protocol::Envelope& reply_out,
                             int timeout_ms,
                             std::string* err_out) {
        {
            std::lock_guard<std::mutex> lock(wait_mu_);
            waiting_ids_.insert(req.msg_id);
            wait_replies_.erase(req.msg_id);
        }

        std::string send_err;
        if (!raw_send_envelope(req, &send_err)) {
            std::lock_guard<std::mutex> lock(wait_mu_);
            waiting_ids_.erase(req.msg_id);
            wait_replies_.erase(req.msg_id);
            if (err_out != nullptr) *err_out = send_err;
            return false;
        }

        std::unique_lock<std::mutex> lock(wait_mu_);
        const bool got = wait_cv_.wait_for(
            lock, std::chrono::milliseconds(timeout_ms),
            [&]() {
                return wait_replies_.find(req.msg_id) != wait_replies_.end() ||
                       stopped_.load() || !connected_.load();
            });
        waiting_ids_.erase(req.msg_id);
        auto it = wait_replies_.find(req.msg_id);
        if (!got || it == wait_replies_.end()) {
            wait_replies_.erase(req.msg_id);
            if (err_out != nullptr) *err_out = "timed out or disconnected waiting for server reply";
            return false;
        }
        reply_out = std::move(it->second);
        wait_replies_.erase(it);
        return true;
    }

    void reader_loop() {
        while (!stopped_.load()) {
            net_compat::Socket s = net_compat::invalid_socket;
            {
                std::lock_guard<std::mutex> lock(sock_mu_);
                if (sock_ == net_compat::invalid_socket || !connected_.load()) {
                    s = net_compat::invalid_socket;
                } else {
                    s = sock_;
                    reader_in_recv_ = true;
                }
            }
            if (s == net_compat::invalid_socket) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                continue;
            }

            std::string raw;
            std::string err;
            const protocol::ReceiveStatus st = protocol::recv_frame(s, raw, &err);

            bool disconnected_now = false;
            std::vector<net_compat::Socket> to_close;
            {
                std::lock_guard<std::mutex> lock(sock_mu_);
                reader_in_recv_ = false;
                if (st != protocol::ReceiveStatus::Ok && st != protocol::ReceiveStatus::Timeout) {
                    if (sock_ == s) {
                        sock_ = net_compat::invalid_socket;
                        connected_.store(false);
                        retired_sockets_.push_back(s);
                        disconnected_now = true;
                    }
                }
                drain_retired_sockets_locked(to_close);
            }
            for (auto rs : to_close) {
                net_compat::close_socket(rs);
            }

            if (st == protocol::ReceiveStatus::Timeout) {
                continue;
            }
            if (st != protocol::ReceiveStatus::Ok) {
                if (disconnected_now) {
                    state_cv_.notify_all();
                    wait_cv_.notify_all();
                }
                continue;
            }

            last_recv_steady_ms_.store(protocol::steady_now_ms(), std::memory_order_relaxed);

            protocol::Envelope env;
            if (!protocol::Envelope::from_string(raw, env, nullptr, true)) {
                continue;
            }
            process_incoming(env);
        }
    }

    void process_incoming(const protocol::Envelope& env) {
        using namespace protocol::msg_type;

        if (env.type == PING) {
            protocol::Envelope pong;
            pong.type = PONG;
            pong.msg_id = env.msg_id;
            pong.sender = username();
            pong.payload = "PONG";
            pong.meta = env.meta;
            raw_send_envelope(pong, nullptr);
            return;
        }

        if (env.type == AUTH_OK && env.meta.value("action", "") == "LOGIN") {
            std::lock_guard<std::mutex> lock(state_mu_);
            username_ = env.target;
            session_token_ = env.meta.value("session_token", "");
            global_role_ = env.meta.value("global_role", "USER");
            authenticated_ = true;
            if (env.meta.contains("latest_seq") && env.meta["latest_seq"].is_object()) {
                for (auto it = env.meta["latest_seq"].begin();
                     it != env.meta["latest_seq"].end(); ++it) {
                    if (it.value().is_number_unsigned() || it.value().is_number_integer()) {
                        const auto seq_val = it.value().get<std::uint64_t>();
                        if (seq_val > last_seen_seq_[it.key()]) {
                            last_seen_seq_[it.key()] = seq_val;
                        }
                    }
                }
            }
            state_cv_.notify_all();
        } else if (env.type == RESUME_OK) {
            const std::int64_t t0 = resume_attempt_start_ms_.exchange(0);
            if (t0 > 0) {
                const std::int64_t rec_ms = protocol::steady_now_ms() - t0;
                last_recovery_ms_.store(std::max<std::int64_t>(1, rec_ms));
                outage_resume_start_ms_.store(0);
            }
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                authenticated_ = true;
                pending_resume_msg_id_.clear();
            }
            state_cv_.notify_all();
        } else if (env.type == PRESENCE_EVENT && env.meta.value("event", "") == "ROOM_JOIN") {
            if (env.meta.value("user", "") == username() && env.meta.contains("latest_seq")) {
                std::lock_guard<std::mutex> lock(state_mu_);
                const std::string scope = "room:" + env.target;
                const std::uint64_t lseq = env.meta.value("latest_seq", std::uint64_t{0});
                if (lseq > last_seen_seq_[scope]) {
                    last_seen_seq_[scope] = lseq;
                }
            }
        }

        // Wake synchronous request-reply waiter if msg_id matches
        {
            std::lock_guard<std::mutex> lock(wait_mu_);
            if (!env.msg_id.empty() && waiting_ids_.find(env.msg_id) != waiting_ids_.end()) {
                wait_replies_[env.msg_id] = env;
                wait_cv_.notify_all();
            }
        }

        if (env.type == SERVER_ACK) {
            const std::string ack_id = env.meta.value("ack_msg_id", env.msg_id);
            if (env.meta.contains("client_send_us") && env.meta["client_send_us"].is_number_integer()) {
                const std::int64_t t0 = env.meta["client_send_us"].get<std::int64_t>();
                const std::int64_t rtt = protocol::steady_now_us() - t0;
                if (rtt >= 0) {
                    last_ack_rtt_us_.store(rtt);
                }
            }
            {
                std::lock_guard<std::mutex> lock(outbox_mu_);
                if (acked_ids_.insert(ack_id).second) {
                    acked_order_.push_back(ack_id);
                    while (acked_ids_.size() > 8192 && !acked_order_.empty()) {
                        acked_ids_.erase(acked_order_.front());
                        acked_order_.pop_front();
                    }
                }
                pending_outbox_.erase(
                    std::remove_if(pending_outbox_.begin(), pending_outbox_.end(),
                                   [&](const PendingMessage& pm) { return pm.env.msg_id == ack_id; }),
                    pending_outbox_.end());
            }
            outbox_cv_.notify_all();
            emit_event(env);
            return;
        }

        if (env.type == GROUP_MSG || env.type == DM_MSG) {
            if (record_and_check_unique_message(env)) {
                emit_event(env);
            }
            return;
        }

        if (env.type == SYNC_BATCH) {
            if (env.meta.contains("messages") && env.meta["messages"].is_array()) {
                for (const auto& item_j : env.meta["messages"]) {
                    protocol::Envelope sub;
                    if (protocol::Envelope::from_json(item_j, sub, nullptr, true)) {
                        if (record_and_check_unique_message(sub)) {
                            sub.meta["synced"] = true;
                            emit_event(sub);
                        }
                    }
                }
            }
            emit_event(env);
            return;
        }

        if (env.type == ERROR_MSG) {
            const int code = env.meta.value("code", protocol::err_code::BAD_REQUEST);
            if (!env.msg_id.empty() &&
                code != protocol::err_code::QUEUE_FULL &&
                code != protocol::err_code::INTERNAL_ERR) {
                std::lock_guard<std::mutex> lock(outbox_mu_);
                pending_outbox_.erase(
                    std::remove_if(pending_outbox_.begin(), pending_outbox_.end(),
                                   [&](const PendingMessage& pm) { return pm.env.msg_id == env.msg_id; }),
                    pending_outbox_.end());
                outbox_cv_.notify_all();
            }
            protocol::Envelope out_env = env;
            if (code == protocol::err_code::UNAUTHORIZED && !env.msg_id.empty()) {
                bool was_resume = false;
                {
                    std::lock_guard<std::mutex> lock(state_mu_);
                    if (!pending_resume_msg_id_.empty() && env.msg_id == pending_resume_msg_id_) {
                        pending_resume_msg_id_.clear();
                        session_token_.clear();
                        authenticated_ = false;
                        was_resume = true;
                    }
                }
                if (was_resume) {
                    resume_attempt_start_ms_.store(0);
                    outage_resume_start_ms_.store(0);
                    state_cv_.notify_all();
                    out_env.meta["session_expired"] = true;
                }
            }
            emit_event(out_env);
            return;
        }

        emit_event(env);
    }

    bool record_and_check_unique_message(const protocol::Envelope& env) {
        std::string scope = env.meta.value("scope", "");
        if (scope.empty()) {
            if (env.type == protocol::msg_type::GROUP_MSG) {
                scope = "room:" + env.target;
            } else if (env.type == protocol::msg_type::DM_MSG) {
                const std::string u1 = std::min(env.sender, env.target);
                const std::string u2 = std::max(env.sender, env.target);
                scope = "dm:" + u1 + ":" + u2;
            }
        }
        if (scope.empty() || env.seq == 0) {
            return true;
        }

        std::lock_guard<std::mutex> lock(state_mu_);
        auto& seen_set = delivered_seqs_[scope];
        if (seen_set.find(env.seq) != seen_set.end()) {
            filtered_duplicates_.fetch_add(1);
            return false;
        }
        seen_set.insert(env.seq);
        if (seen_set.size() > 4096) {
            seen_set.erase(seen_set.begin());
        }
        if (env.seq > last_seen_seq_[scope]) {
            last_seen_seq_[scope] = env.seq;
        }
        return true;
    }

    void emit_event(const protocol::Envelope& env) {
        EventCallback cb;
        {
            std::lock_guard<std::mutex> lock(cb_mu_);
            cb = on_event_;
        }
        if (cb) {
            cb(env);
        }
    }

    void supervisor_loop() {
        std::mt19937 rng(static_cast<unsigned int>(
            protocol::steady_now_us() ^ reinterpret_cast<std::uintptr_t>(this)));
        int backoff_ms = cfg_.initial_backoff_ms;
        std::int64_t last_client_ping_ms = protocol::steady_now_ms();

        while (!stopped_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            if (stopped_.load()) break;

            if (outage_paused_.load()) {
                if (protocol::steady_now_ms() >= outage_until_steady_ms_.load()) {
                    outage_resume_start_ms_.store(protocol::steady_now_ms());
                    outage_paused_.store(false);
                    state_cv_.notify_all();
                } else {
                    continue;
                }
            }

            if (connected_.load()) {
                backoff_ms = cfg_.initial_backoff_ms;
                const std::int64_t now_ms = protocol::steady_now_ms();
                const int effective_hb_timeout_ms = (cfg_.client_heartbeat_timeout_ms > 0)
                    ? cfg_.client_heartbeat_timeout_ms
                    : (cfg_.client_ping_interval_ms > 0 ? cfg_.client_ping_interval_ms * 3 : 0);
                if (effective_hb_timeout_ms > 0 && is_authenticated()) {
                    const std::int64_t idle_ms =
                        now_ms - last_recv_steady_ms_.load(std::memory_order_relaxed);
                    if (idle_ms >= effective_hb_timeout_ms) {
                        force_abort_current_socket(true);
                        continue;
                    }
                }
                if (is_authenticated()) {
                    flush_pending_outbox(900);
                }
                if (cfg_.client_ping_interval_ms > 0 &&
                    (now_ms - last_client_ping_ms) >= cfg_.client_ping_interval_ms &&
                    is_authenticated()) {
                    last_client_ping_ms = now_ms;
                    protocol::Envelope ping;
                    ping.type = protocol::msg_type::PING;
                    ping.msg_id = next_msg_id("cping");
                    ping.sender = username();
                    ping.payload = "PING";
                    ping.meta = nlohmann::json{{"client_send_us", protocol::steady_now_us()}};
                    raw_send_envelope(ping, nullptr);
                }
                continue;
            }

            // Disconnected: check if auto_reconnect with valid session_token is possible
            std::string user;
            std::string token;
            nlohmann::json last_seq_obj = nlohmann::json::object();
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                user = username_;
                token = session_token_;
                for (const auto& kv : last_seen_seq_) {
                    last_seq_obj[kv.first] = kv.second;
                }
            }

            if (!cfg_.auto_reconnect || user.empty() || token.empty()) {
                continue;
            }

            // Exponential backoff with +/-20% jitter
            std::uniform_real_distribution<double> jitter_dist(0.8, 1.2);
            const int sleep_ms = std::max(20, static_cast<int>(backoff_ms * jitter_dist(rng)));
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
            if (stopped_.load() || outage_paused_.load() || connected_.load()) {
                continue;
            }

            const std::int64_t t_start_ms = outage_resume_start_ms_.load() > 0
                ? outage_resume_start_ms_.load()
                : protocol::steady_now_ms();
            resume_attempt_start_ms_.store(t_start_ms, std::memory_order_relaxed);

            net_compat::Socket new_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (new_sock == net_compat::invalid_socket) {
                backoff_ms = std::min(cfg_.max_backoff_ms, backoff_ms * 2);
                continue;
            }

            sockaddr_in addr{};
            if (!net_compat::resolve_ipv4(cfg_.host, cfg_.port, addr, nullptr) ||
                connect(new_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                net_compat::close_socket(new_sock);
                backoff_ms = std::min(cfg_.max_backoff_ms, backoff_ms * 2);
                continue;
            }

            net_compat::set_tcp_nodelay(new_sock, cfg_.tcp_nodelay);
            net_compat::set_keepalive(new_sock, true);
            net_compat::set_recv_timeout_ms(new_sock, 250);
            net_compat::set_send_timeout_ms(new_sock, 4000);

            {
                std::lock_guard<std::mutex> lock(sock_mu_);
                sock_ = new_sock;
                last_recv_steady_ms_.store(protocol::steady_now_ms(), std::memory_order_relaxed);
                connected_.store(true);
            }
            last_client_ping_ms = protocol::steady_now_ms();

            protocol::Envelope resume_req;
            resume_req.type = protocol::msg_type::SESSION_RESUME;
            resume_req.msg_id = next_msg_id(user);
            resume_req.sender = user;
            resume_req.payload = "RESUME";
            resume_req.meta = nlohmann::json{
                {"session_token", token},
                {"last_seq", last_seq_obj}
            };

            {
                std::lock_guard<std::mutex> lock(state_mu_);
                pending_resume_msg_id_ = resume_req.msg_id;
            }

            protocol::Envelope resume_rep;
            const bool got_rep = send_and_wait_reply(resume_req, resume_rep, 4000, nullptr);
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                if (pending_resume_msg_id_ == resume_req.msg_id) {
                    pending_resume_msg_id_.clear();
                }
            }

            if (got_rep && resume_rep.type == protocol::msg_type::RESUME_OK) {
                const std::int64_t leftover_t0 = resume_attempt_start_ms_.exchange(0);
                if (leftover_t0 > 0) {
                    const std::int64_t rec_ms = protocol::steady_now_ms() - leftover_t0;
                    last_recovery_ms_.store(std::max<std::int64_t>(1, rec_ms));
                    outage_resume_start_ms_.store(0);
                }
                reconnect_count_.fetch_add(1);
                backoff_ms = cfg_.initial_backoff_ms;
                flush_pending_outbox();
                state_cv_.notify_all();
            } else if (got_rep &&
                       resume_rep.type == protocol::msg_type::ERROR_MSG &&
                       resume_rep.meta.value("code", 0) == protocol::err_code::UNAUTHORIZED) {
                {
                    std::lock_guard<std::mutex> lock(state_mu_);
                    session_token_.clear();
                    authenticated_ = false;
                }
                resume_attempt_start_ms_.store(0);
                outage_resume_start_ms_.store(0);
                backoff_ms = cfg_.initial_backoff_ms;
                state_cv_.notify_all();
            } else {
                force_abort_current_socket();
                backoff_ms = std::min(cfg_.max_backoff_ms, backoff_ms * 2);
            }
        }
    }

    ClientConfig cfg_;
    const std::uint64_t instance_tag_ =
        static_cast<std::uint64_t>(protocol::steady_now_us() & 0xFFFFFULL);

    mutable std::mutex sock_mu_;
    net_compat::Socket sock_ = net_compat::invalid_socket;
    bool reader_in_recv_ = false;
    int active_sends_ = 0;
    std::vector<net_compat::Socket> retired_sockets_;
    std::atomic<bool> connected_{false};
    std::atomic<bool> stopped_{false};
    std::atomic<bool> outage_paused_{false};
    std::atomic<std::int64_t> outage_until_steady_ms_{0};
    std::atomic<std::int64_t> outage_resume_start_ms_{0};
    std::atomic<std::int64_t> resume_attempt_start_ms_{0};
    std::atomic<std::int64_t> last_recv_steady_ms_{0};

    std::mutex send_mu_;
    std::thread reader_thread_;
    std::thread supervisor_thread_;

    mutable std::mutex state_mu_;
    std::condition_variable state_cv_;
    bool authenticated_ = false;
    std::string username_;
    std::string session_token_;
    std::string pending_resume_msg_id_;
    std::string global_role_ = "USER";
    std::unordered_map<std::string, std::uint64_t> last_seen_seq_;
    std::unordered_map<std::string, std::set<std::uint64_t>> delivered_seqs_;

    mutable std::mutex outbox_mu_;
    std::condition_variable outbox_cv_;
    std::deque<PendingMessage> pending_outbox_;
    std::unordered_set<std::string> acked_ids_;
    std::deque<std::string> acked_order_;

    std::mutex wait_mu_;
    std::condition_variable wait_cv_;
    std::unordered_set<std::string> waiting_ids_;
    std::unordered_map<std::string, protocol::Envelope> wait_replies_;

    std::mutex cb_mu_;
    EventCallback on_event_;

    std::atomic<std::uint64_t> msg_counter_{1};
    std::atomic<std::int64_t> last_ping_rtt_us_{0};
    std::atomic<std::int64_t> last_ack_rtt_us_{0};
    std::atomic<std::int64_t> last_recovery_ms_{0};
    std::atomic<std::uint64_t> reconnect_count_{0};
    std::atomic<std::uint64_t> filtered_duplicates_{0};
};

}  // namespace client_core
