#pragma once

#include "auth_rbac.hpp"
#include "chat_router.hpp"
#include "net_compat.hpp"
#include "protocol.hpp"
#include "storage.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace server_engine {

struct ServerConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 9000;
    bool tcp_nodelay = true;
    std::size_t max_outbound_queue = 1024;
    std::int64_t auth_timeout_ms = 15000;
    std::int64_t heartbeat_interval_ms = 5000;
    std::int64_t heartbeat_timeout_ms = 15000;
    std::int64_t reconnect_grace_ms = 60000;
    std::size_t history_limit_per_scope = 5000;
    std::size_t dedup_cache_per_user = 2048;
    int password_hash_iterations = 10000;
    std::string data_dir = "data";
    bool persist_to_disk = true;
    bool verbose = true;

    static ServerConfig from_json_file(const std::string& path) {
        ServerConfig cfg;
        std::ifstream in(path);
        if (!in.is_open()) return cfg;
        nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
        if (!j.is_object()) return cfg;
        cfg.host = j.value("host", cfg.host);
        cfg.port = static_cast<std::uint16_t>(j.value("port", static_cast<int>(cfg.port)));
        cfg.tcp_nodelay = j.value("tcp_nodelay", cfg.tcp_nodelay);
        cfg.max_outbound_queue = j.value("max_outbound_queue", cfg.max_outbound_queue);
        cfg.auth_timeout_ms = j.value("auth_timeout_ms", cfg.auth_timeout_ms);
        cfg.heartbeat_interval_ms = j.value("heartbeat_interval_ms", cfg.heartbeat_interval_ms);
        cfg.heartbeat_timeout_ms = j.value("heartbeat_timeout_ms", cfg.heartbeat_timeout_ms);
        cfg.reconnect_grace_ms = j.value("reconnect_grace_ms", cfg.reconnect_grace_ms);
        cfg.history_limit_per_scope = j.value("history_limit_per_scope", cfg.history_limit_per_scope);
        cfg.dedup_cache_per_user = j.value("dedup_cache_per_user", cfg.dedup_cache_per_user);
        cfg.password_hash_iterations = j.value("password_hash_iterations", cfg.password_hash_iterations);
        cfg.data_dir = j.value("data_dir", cfg.data_dir);
        cfg.persist_to_disk = j.value("persist_to_disk", cfg.persist_to_disk);
        return cfg;
    }
};

struct ServerStatsSnapshot {
    std::uint64_t accepted_connections = 0;
    std::uint64_t active_connections = 0;
    std::uint64_t frames_in = 0;
    std::uint64_t frames_out = 0;
    std::uint64_t pings_sent = 0;
    std::uint64_t half_open_timeouts = 0;
    std::uint64_t slow_consumer_drops = 0;
    std::uint64_t resumed_sessions = 0;
    std::uint64_t deduplicated_retries = 0;
};

class ClientConnection {
public:
    ClientConnection(std::uint64_t id, net_compat::Socket sock, std::string peer,
                     std::size_t max_queue)
        : conn_id(id),
          socket_fd(sock),
          peer_addr(std::move(peer)),
          max_outbound_queue(max_queue),
          connected_steady_ms(protocol::steady_now_ms()),
          last_recv_steady_ms(connected_steady_ms),
          last_ping_steady_ms(connected_steady_ms) {}

    ~ClientConnection() {
        close_socket_final();
    }

    bool is_closing() const {
        return closing_atomic_.load(std::memory_order_acquire);
    }

    bool enqueue_serialized(std::string frame_json, bool& overflow_out) {
        overflow_out = false;
        {
            std::lock_guard<std::mutex> lock(out_mu_);
            if (closing_) {
                return false;
            }
            if (out_queue_.size() >= max_outbound_queue) {
                closing_ = true;
                closing_atomic_.store(true, std::memory_order_release);
                overflow_out = true;
                out_cv_.notify_all();
            } else {
                out_queue_.push_back(std::move(frame_json));
                out_cv_.notify_one();
                return true;
            }
        }
        // Slow consumer backpressure triggered: force socket shutdown outside lock
        force_shutdown_socket();
        return false;
    }

    bool enqueue_envelope(const protocol::Envelope& env, bool& overflow_out) {
        return enqueue_serialized(env.serialize(true), overflow_out);
    }

    void force_shutdown_socket() {
        {
            std::lock_guard<std::mutex> lock(out_mu_);
            closing_ = true;
            closing_atomic_.store(true, std::memory_order_release);
            out_cv_.notify_all();
        }
        bool expected = false;
        if (socket_shutdown_called_.compare_exchange_strong(expected, true)) {
            net_compat::shutdown_both(socket_fd);
        }
    }

    void close_socket_final() {
        bool expected = false;
        if (socket_closed_.compare_exchange_strong(expected, true)) {
            net_compat::close_socket(socket_fd);
        }
    }

    void writer_loop(std::atomic<std::uint64_t>& frames_out_counter) {
        std::vector<std::string> batch;
        batch.reserve(32);
        while (true) {
            batch.clear();
            {
                std::unique_lock<std::mutex> lock(out_mu_);
                out_cv_.wait(lock, [&]() { return closing_ || !out_queue_.empty(); });
                if (out_queue_.empty() && closing_) {
                    break;
                }
                while (!out_queue_.empty() && batch.size() < 64) {
                    batch.push_back(std::move(out_queue_.front()));
                    out_queue_.pop_front();
                }
            }

            for (const auto& payload : batch) {
                if (socket_shutdown_called_.load()) {
                    return;
                }
                if (!protocol::send_frame(socket_fd, payload, nullptr)) {
                    force_shutdown_socket();
                    return;
                }
                frames_out_counter.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    void set_authenticated_user(const std::string& user) {
        std::lock_guard<std::mutex> lock(user_mu_);
        username_ = user;
        authenticated_.store(true, std::memory_order_release);
    }

    void clear_authenticated_user() {
        std::lock_guard<std::mutex> lock(user_mu_);
        authenticated_.store(false, std::memory_order_release);
        username_.clear();
    }

    std::string username() const {
        std::lock_guard<std::mutex> lock(user_mu_);
        return username_;
    }

    bool is_authenticated() const {
        return authenticated_.load(std::memory_order_acquire);
    }

    const std::uint64_t conn_id;
    const net_compat::Socket socket_fd;
    const std::string peer_addr;
    const std::size_t max_outbound_queue;
    const std::int64_t connected_steady_ms;

    std::atomic<std::int64_t> last_recv_steady_ms;
    std::atomic<std::int64_t> last_ping_steady_ms;
    std::atomic<bool> timed_out_by_watchdog{false};
    std::atomic<bool> graceful_logout{false};

private:
    mutable std::mutex user_mu_;
    std::string username_;
    std::atomic<bool> authenticated_{false};

    std::mutex out_mu_;
    std::condition_variable out_cv_;
    std::deque<std::string> out_queue_;
    bool closing_ = false;
    std::atomic<bool> closing_atomic_{false};
    std::atomic<bool> socket_shutdown_called_{false};
    std::atomic<bool> socket_closed_{false};
};

class ChatServerEngine {
public:
    explicit ChatServerEngine(ServerConfig cfg)
        : cfg_(std::move(cfg)),
          storage_(cfg_.data_dir, cfg_.persist_to_disk, cfg_.history_limit_per_scope),
          auth_(storage_, cfg_.password_hash_iterations),
          router_(storage_, auth_, cfg_.dedup_cache_per_user) {}

    ~ChatServerEngine() {
        stop();
    }

    bool start(std::string* error = nullptr) {
        if (running_.load()) {
            return true;
        }
        if (!storage_.initialize(error)) {
            return false;
        }
        auth_.load_from_storage();

        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == net_compat::invalid_socket) {
            if (error != nullptr) {
                *error = net_compat::socket_error_message("socket", net_compat::last_socket_error());
            }
            return false;
        }
        net_compat::set_reuse_addr(listener_, true);

        sockaddr_in bind_addr{};
        if (!net_compat::resolve_ipv4(cfg_.host, cfg_.port, bind_addr, error)) {
            net_compat::close_socket(listener_);
            listener_ = net_compat::invalid_socket;
            return false;
        }

        if (bind(listener_, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0 ||
            listen(listener_, SOMAXCONN) != 0) {
            if (error != nullptr) {
                *error = net_compat::socket_error_message("bind/listen", net_compat::last_socket_error());
            }
            net_compat::close_socket(listener_);
            listener_ = net_compat::invalid_socket;
            return false;
        }

        bound_port_ = net_compat::local_port(listener_);
        running_.store(true);

        log_info("Server listening on " + cfg_.host + ":" + std::to_string(bound_port_) +
                 " (TCP_NODELAY=" + (cfg_.tcp_nodelay ? "1" : "0") +
                 ", HB=" + std::to_string(cfg_.heartbeat_interval_ms) + "ms/" +
                 std::to_string(cfg_.heartbeat_timeout_ms) + "ms)");

        accept_thread_ = std::thread(&ChatServerEngine::accept_loop, this);
        watchdog_thread_ = std::thread(&ChatServerEngine::watchdog_loop, this);
        return true;
    }

    void stop() {
        bool expected = true;
        if (!running_.compare_exchange_strong(expected, false)) {
            return;
        }

        if (listener_ != net_compat::invalid_socket) {
            net_compat::shutdown_both(listener_);
            net_compat::close_socket(listener_);
            listener_ = net_compat::invalid_socket;
        }

        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
        if (watchdog_thread_.joinable()) {
            watchdog_thread_.join();
        }

        std::vector<std::shared_ptr<ClientConnection>> active;
        {
            std::lock_guard<std::mutex> lock(conns_mu_);
            for (auto& kv : connections_) {
                active.push_back(kv.second);
            }
        }
        for (auto& c : active) {
            c->force_shutdown_socket();
        }

        std::unordered_map<std::uint64_t, std::thread> workers;
        {
            std::lock_guard<std::mutex> lock(workers_mu_);
            workers.swap(worker_threads_);
            finished_conn_ids_.clear();
        }
        for (auto& kv : workers) {
            if (kv.second.joinable()) {
                kv.second.join();
            }
        }
    }

    std::uint16_t bound_port() const { return bound_port_; }

    ServerStatsSnapshot stats() const {
        ServerStatsSnapshot s;
        s.accepted_connections = accepted_conns_.load();
        {
            std::lock_guard<std::mutex> lock(conns_mu_);
            s.active_connections = connections_.size();
        }
        s.frames_in = frames_in_.load();
        s.frames_out = frames_out_.load();
        s.pings_sent = pings_sent_.load();
        s.half_open_timeouts = half_open_timeouts_.load();
        s.slow_consumer_drops = slow_consumer_drops_.load();
        s.resumed_sessions = resumed_sessions_.load();
        s.deduplicated_retries = deduplicated_retries_.load();
        return s;
    }

private:
    void log_info(const std::string& msg) const {
        if (!cfg_.verbose) return;
        std::lock_guard<std::mutex> lock(log_mu_);
        std::cout << "[SERVER " << protocol::now_epoch_ms() << "] " << msg << '\n';
    }

    void accept_loop() {
        while (running_.load()) {
            net_compat::Socket client_sock = accept(listener_, nullptr, nullptr);
            if (client_sock == net_compat::invalid_socket) {
                if (!running_.load()) break;
                continue;
            }

            net_compat::set_tcp_nodelay(client_sock, cfg_.tcp_nodelay);
            net_compat::set_keepalive(client_sock, true);
            // Short recv timeout so reader thread periodically checks socket state cleanly
            net_compat::set_recv_timeout_ms(client_sock, 100);
            net_compat::set_send_timeout_ms(client_sock, 5000);

            const std::uint64_t cid = next_conn_id_.fetch_add(1);
            const std::string peer = net_compat::peer_address_string(client_sock);
            auto conn = std::make_shared<ClientConnection>(
                cid, client_sock, peer, cfg_.max_outbound_queue);

            {
                std::lock_guard<std::mutex> lock(conns_mu_);
                connections_[cid] = conn;
            }
            accepted_conns_.fetch_add(1);
            log_info("Accepted conn#" + std::to_string(cid) + " from " + peer);

            std::lock_guard<std::mutex> wlock(workers_mu_);
            worker_threads_.emplace(
                cid, std::thread(&ChatServerEngine::connection_lifecycle, this, conn));
        }
    }

    void reap_finished_workers() {
        std::vector<std::thread> done_threads;
        {
            std::lock_guard<std::mutex> lock(workers_mu_);
            if (finished_conn_ids_.empty()) {
                return;
            }
            done_threads.reserve(finished_conn_ids_.size());
            for (const auto cid : finished_conn_ids_) {
                auto it = worker_threads_.find(cid);
                if (it != worker_threads_.end()) {
                    done_threads.push_back(std::move(it->second));
                    worker_threads_.erase(it);
                }
            }
            finished_conn_ids_.clear();
        }
        for (auto& t : done_threads) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    void connection_lifecycle(std::shared_ptr<ClientConnection> conn) {
        std::thread writer([this, conn]() {
            conn->writer_loop(frames_out_);
        });

        while (running_.load() && !conn->is_closing()) {
            std::string raw_frame;
            std::string err;
            const protocol::ReceiveStatus st =
                protocol::recv_frame(conn->socket_fd, raw_frame, &err);
            if (st == protocol::ReceiveStatus::Timeout) {
                if (!running_.load() || conn->is_closing()) {
                    break;
                }
                continue;
            }
            if (st != protocol::ReceiveStatus::Ok) {
                break;
            }

            conn->last_recv_steady_ms.store(protocol::steady_now_ms(), std::memory_order_relaxed);
            frames_in_.fetch_add(1, std::memory_order_relaxed);

            protocol::Envelope env;
            std::string parse_err;
            if (!protocol::Envelope::from_string(raw_frame, env, &parse_err, true)) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    protocol::err_code::BAD_REQUEST, parse_err));
                conn->force_shutdown_socket();
                break;
            }

            if (!handle_envelope(conn, env)) {
                break;
            }
        }

        conn->force_shutdown_socket();
        if (writer.joinable()) {
            writer.join();
        }
        conn->close_socket_final();

        // Remove from active connections map
        const std::string user = conn->username();
        {
            std::lock_guard<std::mutex> lock(conns_mu_);
            connections_.erase(conn->conn_id);
            if (!user.empty()) {
                auto uit = user_conn_.find(user);
                if (uit != user_conn_.end() && uit->second == conn->conn_id) {
                    user_conn_.erase(uit);
                }
            }
        }

        if (!user.empty() && !conn->graceful_logout.load()) {
            auth_rbac::PresenceState new_state = auth_rbac::PresenceState::Offline;
            if (auth_.on_unexpected_disconnect(user, conn->conn_id,
                                               cfg_.reconnect_grace_ms, new_state)) {
                const std::string reason = conn->timed_out_by_watchdog.load()
                    ? "HEARTBEAT_TIMEOUT"
                    : "SOCKET_CLOSED";
                log_info("User '" + user + "' (conn#" + std::to_string(conn->conn_id) +
                         ") -> " + auth_rbac::presence_to_string(new_state) +
                         " (" + reason + ")");
                broadcast_presence(user, auth_rbac::presence_to_string(new_state), reason);
            }
        }

        {
            std::lock_guard<std::mutex> lock(workers_mu_);
            finished_conn_ids_.push_back(conn->conn_id);
        }
    }

    bool handle_envelope(const std::shared_ptr<ClientConnection>& conn,
                         const protocol::Envelope& env) {
        using namespace protocol::msg_type;

        if (env.type == PING) {
            protocol::Envelope pong;
            pong.type = PONG;
            pong.msg_id = env.msg_id;
            pong.sender = "SERVER";
            pong.target = conn->username();
            pong.payload = "PONG";
            pong.meta = env.meta;
            enqueue_to_conn(conn, pong);
            return true;
        }
        if (env.type == PONG) {
            return true;
        }

        if (env.type == REGISTER) {
            const auto res = auth_.register_user(env.sender, env.payload);
            if (!res.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    res.error_code, res.message, env.msg_id));
                return true;
            }
            protocol::Envelope ok;
            ok.type = AUTH_OK;
            ok.msg_id = env.msg_id;
            ok.sender = "SERVER";
            ok.target = env.sender;
            ok.payload = res.message;
            ok.meta = nlohmann::json{
                {"action", "REGISTER"},
                {"global_role", res.global_role}
            };
            enqueue_to_conn(conn, ok);
            log_info("Registered user '" + env.sender + "' (role=" + res.global_role + ")");
            return true;
        }

        if (env.type == LOGIN) {
            const auto res = auth_.login_user(env.sender, env.payload, conn->conn_id);
            if (!res.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    res.error_code, res.message, env.msg_id));
                return true;
            }
            bind_user_connection(env.sender, conn, res.replaced_conn_id);

            protocol::Envelope ok;
            ok.type = AUTH_OK;
            ok.msg_id = env.msg_id;
            ok.sender = "SERVER";
            ok.target = env.sender;
            ok.payload = res.message;
            ok.meta = nlohmann::json{
                {"action", "LOGIN"},
                {"session_token", res.session_token},
                {"global_role", res.global_role},
                {"joined_rooms", res.joined_rooms},
                {"latest_seq", router_.build_latest_seq_map(env.sender, res.joined_rooms)}
            };
            enqueue_to_conn(conn, ok);
            log_info("User '" + env.sender + "' logged in on conn#" +
                     std::to_string(conn->conn_id) + " (" + conn->peer_addr + ")");
            broadcast_presence(env.sender, "ONLINE", "LOGIN");
            return true;
        }

        if (env.type == SESSION_RESUME) {
            const std::string token = env.meta.value("session_token", "");
            const auto res = auth_.resume_session(env.sender, token, conn->conn_id);
            if (!res.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    res.error_code, res.message, env.msg_id));
                return true;
            }
            conn->set_authenticated_user(env.sender);
            resumed_sessions_.fetch_add(1, std::memory_order_relaxed);

            const nlohmann::json last_seq =
                env.meta.contains("last_seq") ? env.meta["last_seq"] : nlohmann::json::object();
            const auto sync_batches =
                router_.build_sync_batches(env.sender, res.joined_rooms, last_seq);

            std::size_t missed_total = 0;
            if (!sync_batches.empty()) {
                missed_total = sync_batches.front().meta.value("total_missed", std::size_t{0});
            }

            protocol::Envelope ok;
            ok.type = RESUME_OK;
            ok.msg_id = env.msg_id;
            ok.sender = "SERVER";
            ok.target = env.sender;
            ok.payload = "Session resumed";
            ok.meta = nlohmann::json{
                {"session_token", res.session_token},
                {"global_role", res.global_role},
                {"joined_rooms", res.joined_rooms},
                {"missed_messages", missed_total},
                {"sync_batches", sync_batches.size()}
            };
            // Enqueue RESUME_OK and SYNC_BATCH before publishing conn into user_conn_
            // so live broadcasts never jump ahead of delta synchronization.
            enqueue_to_conn(conn, ok);
            for (const auto& batch : sync_batches) {
                enqueue_to_conn(conn, batch);
            }
            bind_user_connection(env.sender, conn, res.replaced_conn_id);

            log_info("User '" + env.sender + "' resumed session on conn#" +
                     std::to_string(conn->conn_id) + " (synced " +
                     std::to_string(missed_total) + " missed msgs)");
            broadcast_presence(env.sender, "ONLINE", "SESSION_RESUME");
            return true;
        }

        // Enforce authentication for all subsequent operations
        if (!conn->is_authenticated()) {
            enqueue_to_conn(conn, protocol::make_error_envelope(
                protocol::err_code::UNAUTHORIZED,
                "Authentication required (LOGIN or SESSION_RESUME first)", env.msg_id));
            return true;
        }

        const std::string actor = conn->username();

        if (env.type == LOGOUT) {
            conn->graceful_logout.store(true);
            auth_.logout_user(actor, conn->conn_id);
            conn->clear_authenticated_user();
            protocol::Envelope notice;
            notice.type = SYSTEM_NOTICE;
            notice.msg_id = env.msg_id;
            notice.sender = "SERVER";
            notice.target = actor;
            notice.payload = "Logged out cleanly";
            enqueue_to_conn(conn, notice);
            broadcast_presence(actor, "OFFLINE", "LOGOUT");
            log_info("User '" + actor + "' logged out cleanly");
            return false;  // Close socket after writer drains
        }

        if (env.type == GROUP_MSG) {
            const auto decision = router_.route_group_message(actor, env);
            if (!decision.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    decision.error_code, decision.error_message, env.msg_id));
                return true;
            }
            if (decision.is_duplicate) {
                deduplicated_retries_.fetch_add(1, std::memory_order_relaxed);
            }
            enqueue_to_conn(conn, decision.ack_envelope);
            if (!decision.is_duplicate && !decision.recipients.empty()) {
                multicast_to_users(decision.recipients, decision.broadcast_envelope);
            }
            return true;
        }

        if (env.type == DM_MSG) {
            const auto decision = router_.route_direct_message(actor, env);
            if (!decision.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    decision.error_code, decision.error_message, env.msg_id));
                return true;
            }
            if (decision.is_duplicate) {
                deduplicated_retries_.fetch_add(1, std::memory_order_relaxed);
            }
            enqueue_to_conn(conn, decision.ack_envelope);
            if (!decision.is_duplicate && !decision.recipients.empty()) {
                multicast_to_users(decision.recipients, decision.broadcast_envelope);
            }
            return true;
        }

        if (env.type == ROOM_CREATE) {
            const bool is_priv = env.meta.value("is_private", false);
            const auto res = auth_.create_room(actor, env.target, is_priv);
            if (!res.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    res.error_code, res.message, env.msg_id));
                return true;
            }
            protocol::Envelope notice;
            notice.type = SYSTEM_NOTICE;
            notice.msg_id = env.msg_id;
            notice.sender = "SERVER";
            notice.target = env.target;
            notice.payload = res.message;
            notice.meta = nlohmann::json{
                {"event", "ROOM_CREATED"},
                {"room_id", env.target},
                {"is_private", is_priv},
                {"role", "OWNER"}
            };
            enqueue_to_conn(conn, notice);
            return true;
        }

        if (env.type == ROOM_JOIN) {
            const auto res = auth_.join_room(actor, env.target);
            if (!res.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    res.error_code, res.message, env.msg_id));
                return true;
            }
            protocol::Envelope ev;
            ev.type = PRESENCE_EVENT;
            ev.msg_id = env.msg_id;
            ev.sender = "SERVER";
            ev.target = env.target;
            ev.payload = actor + " joined room '" + env.target + "'";
            ev.meta = nlohmann::json{
                {"event", "ROOM_JOIN"},
                {"room_id", env.target},
                {"user", actor},
                {"latest_seq", storage_.latest_seq(auth_rbac::room_scope(env.target))}
            };
            multicast_to_users(res.notify_users, ev);
            return true;
        }

        if (env.type == ROOM_LEAVE) {
            const auto res = auth_.leave_room(actor, env.target);
            if (!res.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    res.error_code, res.message, env.msg_id));
                return true;
            }
            protocol::Envelope ev;
            ev.type = PRESENCE_EVENT;
            ev.msg_id = env.msg_id;
            ev.sender = "SERVER";
            ev.target = env.target;
            ev.payload = actor + " left room '" + env.target + "'";
            ev.meta = nlohmann::json{
                {"event", "ROOM_LEAVE"},
                {"room_id", env.target},
                {"user", actor}
            };
            multicast_to_users(res.notify_users, ev);
            return true;
        }

        if (env.type == ROOM_LIST) {
            protocol::Envelope resp;
            resp.type = ROOM_LIST;
            resp.msg_id = env.msg_id;
            resp.sender = "SERVER";
            resp.target = actor;
            resp.payload = "Room directory";
            resp.meta = nlohmann::json{{"rooms", auth_.build_room_list_json(actor)}};
            enqueue_to_conn(conn, resp);
            return true;
        }

        if (env.type == USER_LIST) {
            nlohmann::json users_arr;
            int err_code = 0;
            std::string err_msg;
            if (!auth_.build_user_list_json(actor, env.target, users_arr, err_code, err_msg)) {
                enqueue_to_conn(conn, protocol::make_error_envelope(err_code, err_msg, env.msg_id));
                return true;
            }
            protocol::Envelope resp;
            resp.type = USER_LIST;
            resp.msg_id = env.msg_id;
            resp.sender = "SERVER";
            resp.target = env.target;
            resp.payload = env.target.empty()
                ? "Global user directory"
                : ("Members of room '" + env.target + "'");
            resp.meta = nlohmann::json{
                {"room_id", env.target},
                {"users", std::move(users_arr)}
            };
            enqueue_to_conn(conn, resp);
            return true;
        }

        if (env.type == ROOM_ADMIN) {
            const std::string action = env.meta.value("action", "");
            const std::string member = env.meta.value("member", "");
            const int duration_sec = env.meta.value("duration_sec", 60);
            const auto res = auth_.execute_room_admin(
                actor, env.target, action, member, duration_sec);
            if (!res.ok) {
                enqueue_to_conn(conn, protocol::make_error_envelope(
                    res.error_code, res.message, env.msg_id));
                return true;
            }
            protocol::Envelope ev;
            ev.type = PRESENCE_EVENT;
            ev.msg_id = env.msg_id;
            ev.sender = "SERVER";
            ev.target = env.target;
            ev.payload = res.message;
            ev.meta = nlohmann::json{
                {"event", "ROOM_ADMIN"},
                {"action", action},
                {"room_id", env.target},
                {"actor", actor},
                {"member", member}
            };
            multicast_to_users(res.notify_users, ev);
            return true;
        }

        enqueue_to_conn(conn, protocol::make_error_envelope(
            protocol::err_code::BAD_REQUEST,
            "Unsupported message type '" + env.type + "'", env.msg_id));
        return true;
    }

    void bind_user_connection(const std::string& username,
                              const std::shared_ptr<ClientConnection>& conn,
                              std::uint64_t replaced_conn_id) {
        std::shared_ptr<ClientConnection> old_conn;
        conn->set_authenticated_user(username);
        {
            std::lock_guard<std::mutex> lock(conns_mu_);
            if (replaced_conn_id != 0 && replaced_conn_id != conn->conn_id) {
                auto it = connections_.find(replaced_conn_id);
                if (it != connections_.end()) {
                    old_conn = it->second;
                }
            }
            user_conn_[username] = conn->conn_id;
        }
        if (old_conn) {
            old_conn->force_shutdown_socket();
        }
    }

    void enqueue_to_conn(const std::shared_ptr<ClientConnection>& conn,
                         const protocol::Envelope& env) {
        bool overflow = false;
        if (!conn->enqueue_envelope(env, overflow) && overflow) {
            slow_consumer_drops_.fetch_add(1, std::memory_order_relaxed);
            log_info("Backpressure drop on slow consumer conn#" +
                     std::to_string(conn->conn_id) + " (" + conn->username() + ")");
        }
    }

    void multicast_to_users(const std::vector<std::string>& usernames,
                            const protocol::Envelope& env) {
        const std::string serialized = env.serialize(true);
        std::vector<std::shared_ptr<ClientConnection>> targets;
        targets.reserve(usernames.size());
        {
            std::lock_guard<std::mutex> lock(conns_mu_);
            for (const auto& u : usernames) {
                auto uit = user_conn_.find(u);
                if (uit == user_conn_.end()) continue;
                auto cit = connections_.find(uit->second);
                if (cit != connections_.end()) {
                    targets.push_back(cit->second);
                }
            }
        }
        for (const auto& c : targets) {
            bool overflow = false;
            if (!c->enqueue_serialized(serialized, overflow) && overflow) {
                slow_consumer_drops_.fetch_add(1, std::memory_order_relaxed);
                log_info("Backpressure drop on slow consumer conn#" +
                         std::to_string(c->conn_id) + " (" + c->username() + ")");
            }
        }
    }

    void broadcast_presence(const std::string& subject_user,
                            const std::string& status_str,
                            const std::string& reason) {
        const auto recipients = auth_.online_users();
        if (recipients.empty()) return;
        protocol::Envelope ev;
        ev.type = protocol::msg_type::PRESENCE_EVENT;
        ev.sender = "SERVER";
        ev.target = "*";
        ev.payload = subject_user + " is now " + status_str;
        ev.meta = nlohmann::json{
            {"event", "USER_STATUS"},
            {"user", subject_user},
            {"status", status_str},
            {"reason", reason},
            {"steady_ms", protocol::steady_now_ms()}
        };
        multicast_to_users(recipients, ev);
    }

    void watchdog_loop() {
        while (running_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!running_.load()) break;

            const std::int64_t now_ms = protocol::steady_now_ms();
            std::vector<std::shared_ptr<ClientConnection>> snapshot;
            {
                std::lock_guard<std::mutex> lock(conns_mu_);
                snapshot.reserve(connections_.size());
                for (const auto& kv : connections_) {
                    snapshot.push_back(kv.second);
                }
            }

            for (const auto& conn : snapshot) {
                if (!conn->is_authenticated()) {
                    if (cfg_.auth_timeout_ms > 0 &&
                        (now_ms - conn->connected_steady_ms) > cfg_.auth_timeout_ms) {
                        log_info("Closing unauthenticated idle conn#" +
                                 std::to_string(conn->conn_id));
                        conn->force_shutdown_socket();
                    }
                    continue;
                }

                const std::int64_t idle_ms =
                    now_ms - conn->last_recv_steady_ms.load(std::memory_order_relaxed);
                if (cfg_.heartbeat_timeout_ms > 0 && idle_ms >= cfg_.heartbeat_timeout_ms) {
                    conn->timed_out_by_watchdog.store(true);
                    half_open_timeouts_.fetch_add(1, std::memory_order_relaxed);
                    conn->force_shutdown_socket();
                    continue;
                }

                const std::int64_t since_ping =
                    now_ms - conn->last_ping_steady_ms.load(std::memory_order_relaxed);
                if (cfg_.heartbeat_interval_ms > 0 && since_ping >= cfg_.heartbeat_interval_ms) {
                    conn->last_ping_steady_ms.store(now_ms, std::memory_order_relaxed);
                    protocol::Envelope ping;
                    ping.type = protocol::msg_type::PING;
                    ping.msg_id = "hb-" + std::to_string(now_ms);
                    ping.sender = "SERVER";
                    ping.target = conn->username();
                    ping.payload = "PING";
                    ping.meta = nlohmann::json{{"server_send_us", protocol::steady_now_us()}};
                    enqueue_to_conn(conn, ping);
                    pings_sent_.fetch_add(1, std::memory_order_relaxed);
                }
            }

            const auto expired_users = auth_.expire_grace_sessions(now_ms);
            for (const auto& u : expired_users) {
                log_info("Reconnect grace expired for '" + u + "' -> OFFLINE");
                broadcast_presence(u, "OFFLINE", "GRACE_EXPIRED");
            }

            reap_finished_workers();
        }
    }

    ServerConfig cfg_;
    storage::StorageEngine storage_;
    auth_rbac::AuthRbacManager auth_;
    chat_router::ChatRouter router_;

    net_compat::Socket listener_ = net_compat::invalid_socket;
    std::uint16_t bound_port_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> next_conn_id_{1};

    mutable std::mutex conns_mu_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ClientConnection>> connections_;
    std::unordered_map<std::string, std::uint64_t> user_conn_;

    std::mutex workers_mu_;
    std::unordered_map<std::uint64_t, std::thread> worker_threads_;
    std::vector<std::uint64_t> finished_conn_ids_;
    std::thread accept_thread_;
    std::thread watchdog_thread_;

    mutable std::mutex log_mu_;

    std::atomic<std::uint64_t> accepted_conns_{0};
    std::atomic<std::uint64_t> frames_in_{0};
    std::atomic<std::uint64_t> frames_out_{0};
    std::atomic<std::uint64_t> pings_sent_{0};
    std::atomic<std::uint64_t> half_open_timeouts_{0};
    std::atomic<std::uint64_t> slow_consumer_drops_{0};
    std::atomic<std::uint64_t> resumed_sessions_{0};
    std::atomic<std::uint64_t> deduplicated_retries_{0};
};

}  // namespace server_engine
