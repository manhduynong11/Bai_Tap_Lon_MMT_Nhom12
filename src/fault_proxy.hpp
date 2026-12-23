#pragma once

#include "net_compat.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace fault_proxy {

struct ProxyConfig {
    std::string listen_host = "127.0.0.1";
    std::uint16_t listen_port = 0;  // 0 = ephemeral port
    std::string target_host = "127.0.0.1";
    std::uint16_t target_port = 9000;
    int one_way_delay_ms = 0;
    int jitter_ms = 0;
    double chunk_drop_conn_prob = 0.0;  // Probability per forwarded burst of abrupt TCP RST
    bool tcp_nodelay = true;
    unsigned int seed = 101;
};

class TcpFaultProxy {
public:
    explicit TcpFaultProxy(ProxyConfig cfg)
        : cfg_(std::move(cfg)),
          one_way_delay_ms_(cfg_.one_way_delay_ms),
          jitter_ms_(cfg_.jitter_ms),
          drop_prob_(cfg_.chunk_drop_conn_prob) {}

    ~TcpFaultProxy() {
        stop();
    }

    bool start(std::string* error = nullptr) {
        if (running_.load()) return true;

        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == net_compat::invalid_socket) {
            if (error != nullptr) {
                *error = net_compat::socket_error_message("socket", net_compat::last_socket_error());
            }
            return false;
        }
        net_compat::set_reuse_addr(listener_, true);

        sockaddr_in addr{};
        if (!net_compat::resolve_ipv4(cfg_.listen_host, cfg_.listen_port, addr, error)) {
            net_compat::close_socket(listener_);
            listener_ = net_compat::invalid_socket;
            return false;
        }
        if (bind(listener_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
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
        accept_thread_ = std::thread(&TcpFaultProxy::accept_loop, this);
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

        std::vector<std::shared_ptr<TunnelSession>> active;
        {
            std::lock_guard<std::mutex> lock(mu_);
            active = tunnels_;
        }
        for (auto& t : active) {
            t->close_both(false);
        }

        std::vector<std::thread> workers;
        {
            std::lock_guard<std::mutex> lock(mu_);
            workers.swap(threads_);
        }
        for (auto& th : workers) {
            if (th.joinable()) th.join();
        }
    }

    std::uint16_t bound_port() const { return bound_port_; }

    void set_delay_and_jitter(int delay_ms, int jitter_ms) {
        one_way_delay_ms_.store(std::max(0, delay_ms));
        jitter_ms_.store(std::max(0, jitter_ms));
    }

    void set_drop_conn_prob(double p) {
        drop_prob_.store(std::max(0.0, p));
    }

    // Half-open blackhole: keeps TCP connections open (no FIN/RST) while dropping all bytes!
    void set_blackhole(bool enabled) {
        blackhole_.store(enabled);
    }

    // Abruptly sends TCP RST on up to max_count currently active proxied tunnels
    std::size_t abort_active_tunnels(std::size_t max_count) {
        std::vector<std::shared_ptr<TunnelSession>> targets;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto& t : tunnels_) {
                if (!t->closed.load() && targets.size() < max_count) {
                    targets.push_back(t);
                }
            }
        }
        for (auto& t : targets) {
            t->close_both(true);
            aborted_tunnels_.fetch_add(1);
        }
        return targets.size();
    }

    std::uint64_t aborted_tunnels_count() const {
        return aborted_tunnels_.load();
    }

private:
    struct DelayedChunk {
        std::int64_t release_steady_us = 0;
        std::string bytes;
    };

    struct TunnelSession {
        net_compat::Socket client_sock = net_compat::invalid_socket;
        net_compat::Socket server_sock = net_compat::invalid_socket;
        std::atomic<bool> closed{false};
        std::mutex close_mu;

        void close_both(bool abortive_rst) {
            bool expected = false;
            if (!closed.compare_exchange_strong(expected, true)) {
                return;
            }
            std::lock_guard<std::mutex> lock(close_mu);
            if (client_sock != net_compat::invalid_socket) {
                if (abortive_rst) net_compat::set_abortive_close(client_sock);
                net_compat::shutdown_both(client_sock);
                net_compat::close_socket(client_sock);
                client_sock = net_compat::invalid_socket;
            }
            if (server_sock != net_compat::invalid_socket) {
                if (abortive_rst) net_compat::set_abortive_close(server_sock);
                net_compat::shutdown_both(server_sock);
                net_compat::close_socket(server_sock);
                server_sock = net_compat::invalid_socket;
            }
        }
    };

    void accept_loop() {
        std::uint64_t tunnel_idx = 0;
        while (running_.load()) {
            net_compat::Socket c_sock = accept(listener_, nullptr, nullptr);
            if (c_sock == net_compat::invalid_socket) {
                if (!running_.load()) break;
                continue;
            }

            net_compat::Socket s_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in target_addr{};
            if (s_sock == net_compat::invalid_socket ||
                !net_compat::resolve_ipv4(cfg_.target_host, cfg_.target_port, target_addr, nullptr) ||
                connect(s_sock, reinterpret_cast<sockaddr*>(&target_addr), sizeof(target_addr)) != 0) {
                net_compat::close_socket(c_sock);
                if (s_sock != net_compat::invalid_socket) net_compat::close_socket(s_sock);
                continue;
            }

            net_compat::set_tcp_nodelay(c_sock, cfg_.tcp_nodelay);
            net_compat::set_tcp_nodelay(s_sock, cfg_.tcp_nodelay);
            net_compat::set_recv_timeout_ms(c_sock, 200);
            net_compat::set_recv_timeout_ms(s_sock, 200);

            auto sess = std::make_shared<TunnelSession>();
            sess->client_sock = c_sock;
            sess->server_sock = s_sock;

            const unsigned int seed_c2s = cfg_.seed + static_cast<unsigned int>((++tunnel_idx) * 17U);
            const unsigned int seed_s2c = cfg_.seed + static_cast<unsigned int>(tunnel_idx * 31U + 7U);

            std::lock_guard<std::mutex> lock(mu_);
            // Clean finished tunnel pointers periodically
            tunnels_.erase(
                std::remove_if(tunnels_.begin(), tunnels_.end(),
                               [](const std::shared_ptr<TunnelSession>& t) { return t->closed.load(); }),
                tunnels_.end());
            tunnels_.push_back(sess);

            threads_.emplace_back(&TcpFaultProxy::pump_direction, this, sess, true, seed_c2s);
            threads_.emplace_back(&TcpFaultProxy::pump_direction, this, sess, false, seed_s2c);
        }
    }

    void pump_direction(std::shared_ptr<TunnelSession> sess, bool client_to_server,
                        unsigned int rng_seed) {
        std::mt19937 rng(rng_seed);
        std::uniform_real_distribution<double> uni(0.0, 1.0);

        std::mutex q_mu;
        std::condition_variable q_cv;
        std::deque<DelayedChunk> delay_q;
        std::atomic<bool> pump_done{false};

        std::thread sender_worker([&]() {
            while (!pump_done.load() && !sess->closed.load() && running_.load()) {
                DelayedChunk item;
                {
                    std::unique_lock<std::mutex> lock(q_mu);
                    if (delay_q.empty()) {
                        q_cv.wait_for(lock, std::chrono::milliseconds(20));
                        continue;
                    }
                    const std::int64_t now_us = protocol::steady_now_us();
                    if (now_us < delay_q.front().release_steady_us) {
                        const auto wait_us = delay_q.front().release_steady_us - now_us;
                        q_cv.wait_for(lock, std::chrono::microseconds(
                            std::min<std::int64_t>(wait_us, 20000)));
                        continue;
                    }
                    item = std::move(delay_q.front());
                    delay_q.pop_front();
                }

                if (blackhole_.load()) {
                    continue;
                }
                const net_compat::Socket dst =
                    client_to_server ? sess->server_sock : sess->client_sock;
                if (dst == net_compat::invalid_socket ||
                    !protocol::send_all(dst, item.bytes.data(), item.bytes.size(), nullptr)) {
                    sess->close_both(false);
                    break;
                }
            }
        });

        char buf[8192];
        std::int64_t last_release_us = 0;
        while (running_.load() && !sess->closed.load()) {
            const net_compat::Socket src =
                client_to_server ? sess->client_sock : sess->server_sock;
            if (src == net_compat::invalid_socket) break;

            const std::int64_t n = net_compat::socket_recv(src, buf, sizeof(buf));
            if (n == 0) {
                sess->close_both(false);
                break;
            }
            if (n < 0) {
                const int err = net_compat::last_socket_error();
                if (net_compat::is_interrupted(err) || net_compat::is_timeout(err)) {
                    continue;
                }
                sess->close_both(false);
                break;
            }

            if (blackhole_.load()) {
                // Drop incoming bytes silently without closing TCP socket (half-open simulation)
                continue;
            }

            const double dp = drop_prob_.load();
            if (dp > 0.0 && client_to_server && uni(rng) < dp) {
                aborted_tunnels_.fetch_add(1);
                sess->close_both(true);  // Abrupt TCP RST
                break;
            }

            const std::int64_t base_d_us = static_cast<std::int64_t>(one_way_delay_ms_.load()) * 1000LL;
            const std::int64_t jit_us = static_cast<std::int64_t>(jitter_ms_.load()) * 1000LL;
            std::int64_t total_delay_us = base_d_us;
            if (jit_us > 0) {
                std::uniform_int_distribution<std::int64_t> jdist(-jit_us, jit_us);
                total_delay_us = std::max<std::int64_t>(0, base_d_us + jdist(rng));
            }
            // Preserve TCP byte-stream FIFO ordering even with jitter
            const std::int64_t target_release_us =
                std::max(last_release_us, protocol::steady_now_us() + total_delay_us);
            last_release_us = target_release_us;

            {
                std::lock_guard<std::mutex> lock(q_mu);
                delay_q.push_back(DelayedChunk{
                    target_release_us,
                    std::string(buf, static_cast<std::size_t>(n))
                });
            }
            q_cv.notify_one();
        }

        pump_done.store(true);
        q_cv.notify_all();
        if (sender_worker.joinable()) {
            sender_worker.join();
        }
        sess->close_both(false);
    }

    ProxyConfig cfg_;
    net_compat::Socket listener_ = net_compat::invalid_socket;
    std::uint16_t bound_port_ = 0;
    std::atomic<bool> running_{false};

    std::atomic<int> one_way_delay_ms_{0};
    std::atomic<int> jitter_ms_{0};
    std::atomic<double> drop_prob_{0.0};
    std::atomic<bool> blackhole_{false};
    std::atomic<std::uint64_t> aborted_tunnels_{0};

    std::mutex mu_;
    std::vector<std::shared_ptr<TunnelSession>> tunnels_;
    std::vector<std::thread> threads_;
    std::thread accept_thread_;
};

}  // namespace fault_proxy
