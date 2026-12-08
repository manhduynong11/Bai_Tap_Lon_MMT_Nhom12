#include "client_core.hpp"
#include "fault_proxy.hpp"
#include "json.hpp"
#include "net_compat.hpp"
#include "protocol.hpp"
#include "server_engine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

struct DistStats {
    double mean = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
};

DistStats compute_percentiles(std::vector<double> samples_ms) {
    DistStats st{};
    if (samples_ms.empty()) return st;
    std::sort(samples_ms.begin(), samples_ms.end());
    const double sum = std::accumulate(samples_ms.begin(), samples_ms.end(), 0.0);
    st.mean = sum / static_cast<double>(samples_ms.size());
    auto at_pct = [&](double q) {
        const std::size_t idx = std::min(
            samples_ms.size() - 1,
            static_cast<std::size_t>(std::floor(q * static_cast<double>(samples_ms.size() - 1))));
        return samples_ms[idx];
    };
    st.p50 = at_pct(0.50);
    st.p95 = at_pct(0.95);
    st.p99 = at_pct(0.99);
    return st;
}

std::string make_payload_exact(std::size_t target_bytes, unsigned int seed, int idx) {
    static constexpr char alphabet[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ";
    std::string prefix = "m" + std::to_string(seed) + "_" + std::to_string(idx) + ":";
    if (prefix.size() >= target_bytes) {
        return prefix.substr(0, target_bytes);
    }
    std::string out = prefix;
    out.resize(target_bytes);
    std::uint32_t state = seed * 2654435761U + static_cast<std::uint32_t>(idx * 97);
    for (std::size_t i = prefix.size(); i < target_bytes; ++i) {
        state = state * 1664525U + 1013904223U;
        out[i] = alphabet[(state >> 16) % (sizeof(alphabet) - 1)];
    }
    return out;
}

// ============================================================================
// KB1: Concurrent Clients (10, 50, 100, 200) x Room Fan-out Size (10, 25)
// ============================================================================
void run_kb1(const std::vector<unsigned int>& seeds, const std::string& out_csv) {
    std::cout << "\n[KB1] Running Scalability & Room Fan-out Benchmark...\n";
    std::ofstream csv(out_csv, std::ios::out | std::ios::trunc);
    csv << "scenario,seed,clients,room_size,payload_bytes,sent_msgs,expected_deliveries,"
           "actual_deliveries,delivery_ratio_pct,duration_sec,inbound_throughput_mps,"
           "outbound_throughput_mps,goodput_kbps,ack_rtt_mean_ms,ack_rtt_p95_ms,"
           "e2e_lat_mean_ms,e2e_lat_p50_ms,e2e_lat_p95_ms,e2e_lat_p99_ms\n";

    const std::vector<int> client_counts = {10, 50, 100, 200};
    const std::vector<int> room_sizes = {10, 25};
    constexpr std::size_t payload_bytes = 256;
    constexpr int msgs_per_client = 6;

    for (int room_sz : room_sizes) {
        for (int n_clients : client_counts) {
            if (n_clients < room_sz) continue;

            for (unsigned int seed : seeds) {
                server_engine::ServerConfig scfg;
                scfg.host = "127.0.0.1";
                scfg.port = 0;
                scfg.tcp_nodelay = true;
                scfg.persist_to_disk = false;
                scfg.verbose = false;
                scfg.max_outbound_queue = 4096;
                scfg.heartbeat_interval_ms = 30000;
                scfg.heartbeat_timeout_ms = 90000;
                scfg.password_hash_iterations = 80;

                server_engine::ChatServerEngine server(scfg);
                server.start();

                const int num_rooms = (n_clients + room_sz - 1) / room_sz;
                std::vector<std::unique_ptr<client_core::ChatClientCore>> bots(n_clients);
                std::vector<std::string> bot_room(n_clients);

                std::atomic<std::uint64_t> delivered_count{0};
                std::mutex lat_mu;
                std::vector<double> e2e_samples_ms;
                std::vector<double> ack_samples_ms;
                e2e_samples_ms.reserve(static_cast<std::size_t>(n_clients * msgs_per_client * 2));
                ack_samples_ms.reserve(static_cast<std::size_t>(n_clients * msgs_per_client));

                client_core::ClientConfig ccfg;
                ccfg.host = "127.0.0.1";
                ccfg.port = server.bound_port();
                ccfg.tcp_nodelay = true;
                ccfg.auto_reconnect = false;
                ccfg.client_ping_interval_ms = 0;

                for (int i = 0; i < n_clients; ++i) {
                    const int r_idx = i / room_sz;
                    bot_room[i] = "r_" + std::to_string(r_idx);
                    bots[i] = std::make_unique<client_core::ChatClientCore>(ccfg);

                    // Sample E2E latency on every delivery (bounded lock contention via sampling when huge)
                    const bool sample_this_bot = (n_clients <= 50) || (i % 4 == 0);
                    bots[i]->set_event_callback([&, sample_this_bot](const protocol::Envelope& env) {
                        if (env.type == protocol::msg_type::GROUP_MSG) {
                            delivered_count.fetch_add(1, std::memory_order_relaxed);
                            if (sample_this_bot && env.meta.contains("client_send_us")) {
                                const std::int64_t t0 = env.meta["client_send_us"].get<std::int64_t>();
                                const double dt_ms =
                                    static_cast<double>(protocol::steady_now_us() - t0) / 1000.0;
                                if (dt_ms >= 0.0) {
                                    std::lock_guard<std::mutex> lock(lat_mu);
                                    e2e_samples_ms.push_back(dt_ms);
                                }
                            }
                        } else if (env.type == protocol::msg_type::SERVER_ACK) {
                            if (env.meta.contains("client_send_us")) {
                                const std::int64_t t0 = env.meta["client_send_us"].get<std::int64_t>();
                                const double rtt_ms =
                                    static_cast<double>(protocol::steady_now_us() - t0) / 1000.0;
                                if (rtt_ms >= 0.0) {
                                    std::lock_guard<std::mutex> lock(lat_mu);
                                    ack_samples_ms.push_back(rtt_ms);
                                }
                            }
                        }
                    });

                    bots[i]->connect_socket();
                    const std::string uname = "u" + std::to_string(i);
                    bots[i]->register_account(uname, "pw123");
                    bots[i]->login(uname, "pw123");
                    if (i % room_sz == 0) {
                        bots[i]->create_room(bot_room[i], false);
                    } else {
                        bots[i]->join_room(bot_room[i]);
                    }
                }

                // Compute exact expected deliveries across rooms
                std::uint64_t expected_deliveries = 0;
                for (int r = 0; r < num_rooms; ++r) {
                    const int members_in_r = std::min(room_sz, n_clients - r * room_sz);
                    expected_deliveries += static_cast<std::uint64_t>(members_in_r) *
                                           static_cast<std::uint64_t>(members_in_r) *
                                           static_cast<std::uint64_t>(msgs_per_client);
                }

                const std::int64_t t_start_us = protocol::steady_now_us();
                std::vector<std::thread> senders;
                senders.reserve(n_clients);
                for (int i = 0; i < n_clients; ++i) {
                    senders.emplace_back([&, i]() {
                        std::mt19937 rng(seed + static_cast<unsigned int>(i * 131));
                        std::uniform_int_distribution<int> pause_dist(15, 45);
                        std::vector<std::string> mids;
                        mids.reserve(msgs_per_client);
                        for (int m = 0; m < msgs_per_client; ++m) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(pause_dist(rng)));
                            const std::string text = make_payload_exact(payload_bytes, seed + i, m);
                            mids.push_back(bots[i]->send_group_message(bot_room[i], text));
                        }
                        for (const auto& mid : mids) {
                            bots[i]->wait_for_ack(mid, 5000);
                        }
                    });
                }
                for (auto& th : senders) th.join();

                // Wait until all broadcast frames drain (up to 4s)
                for (int w = 0; w < 200 && delivered_count.load() < expected_deliveries; ++w) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                const double duration_sec =
                    std::max(0.001, static_cast<double>(protocol::steady_now_us() - t_start_us) / 1e6);

                const std::uint64_t total_sent =
                    static_cast<std::uint64_t>(n_clients * msgs_per_client);
                const std::uint64_t actual_deliv = delivered_count.load();
                const double mdr_pct =
                    100.0 * static_cast<double>(actual_deliv) / static_cast<double>(expected_deliveries);
                const double in_mps = static_cast<double>(total_sent) / duration_sec;
                const double out_mps = static_cast<double>(actual_deliv) / duration_sec;
                const double goodput_kbps =
                    (static_cast<double>(actual_deliv) * static_cast<double>(payload_bytes)) /
                    (1024.0 * duration_sec);

                const DistStats ack_st = compute_percentiles(ack_samples_ms);
                const DistStats e2e_st = compute_percentiles(e2e_samples_ms);

                csv << "KB1," << seed << "," << n_clients << "," << room_sz << "," << payload_bytes
                    << "," << total_sent << "," << expected_deliveries << "," << actual_deliv
                    << "," << std::fixed << std::setprecision(3) << mdr_pct << "," << duration_sec
                    << "," << in_mps << "," << out_mps << "," << goodput_kbps
                    << "," << ack_st.mean << "," << ack_st.p95
                    << "," << e2e_st.mean << "," << e2e_st.p50 << "," << e2e_st.p95 << "," << e2e_st.p99 << "\n";
                csv.flush();

                for (auto& b : bots) b->stop();
                server.stop();
            }
            std::cout << "  -> KB1 completed N=" << n_clients << ", room_size=" << room_sz << '\n';
        }
    }
}

// ============================================================================
// KB2: Payload Size (64B..16KB) x TCP_NODELAY (ON/OFF - Nagle's Algorithm)
// ============================================================================
void run_kb2(const std::vector<unsigned int>& seeds, const std::string& out_csv) {
    std::cout << "\n[KB2] Running Payload Size, TCP Segmentation & Nagle Benchmark...\n";
    std::ofstream csv(out_csv, std::ios::out | std::ios::trunc);
    csv << "scenario,seed,payload_bytes,tcp_nodelay,clients,room_size,sent_msgs,"
           "expected_deliveries,actual_deliveries,delivery_ratio_pct,framing_efficiency_pct,"
           "outbound_throughput_mps,goodput_mbps,ack_rtt_mean_ms,e2e_lat_mean_ms,"
           "e2e_lat_p50_ms,e2e_lat_p95_ms,e2e_lat_p99_ms\n";

    const std::vector<std::size_t> payload_sizes = {64, 512, 2048, 8192, 16384};
    const std::vector<bool> nodelay_opts = {true, false};
    constexpr int n_clients = 20;
    constexpr int room_sz = 10;
    constexpr int msgs_per_client = 8;

    for (bool nodelay : nodelay_opts) {
        for (std::size_t psize : payload_sizes) {
            for (unsigned int seed : seeds) {
                server_engine::ServerConfig scfg;
                scfg.host = "127.0.0.1";
                scfg.port = 0;
                scfg.tcp_nodelay = nodelay;
                scfg.persist_to_disk = false;
                scfg.verbose = false;
                scfg.max_outbound_queue = 2048;
                scfg.heartbeat_interval_ms = 30000;
                scfg.heartbeat_timeout_ms = 90000;
                scfg.password_hash_iterations = 80;

                server_engine::ChatServerEngine server(scfg);
                server.start();

                // Route through 2ms LAN-like TCP proxy so TCP Nagle buffering on split header+payload
                // interacts realistically with in-flight unacknowledged TCP segments
                fault_proxy::ProxyConfig pcfg;
                pcfg.listen_host = "127.0.0.1";
                pcfg.listen_port = 0;
                pcfg.target_host = "127.0.0.1";
                pcfg.target_port = server.bound_port();
                pcfg.one_way_delay_ms = 2;
                pcfg.jitter_ms = 0;
                pcfg.seed = seed;
                fault_proxy::TcpFaultProxy lan_link(pcfg);
                lan_link.start();

                std::vector<std::unique_ptr<client_core::ChatClientCore>> bots(n_clients);
                std::vector<std::string> bot_room(n_clients);
                std::atomic<std::uint64_t> delivered_count{0};
                std::mutex lat_mu;
                std::vector<double> e2e_samples_ms;
                std::vector<double> ack_samples_ms;

                client_core::ClientConfig ccfg;
                ccfg.host = "127.0.0.1";
                ccfg.port = lan_link.bound_port();
                ccfg.tcp_nodelay = nodelay;
                ccfg.auto_reconnect = false;
                ccfg.client_ping_interval_ms = 0;

                for (int i = 0; i < n_clients; ++i) {
                    bot_room[i] = "room_" + std::to_string(i / room_sz);
                    bots[i] = std::make_unique<client_core::ChatClientCore>(ccfg);
                    bots[i]->set_event_callback([&](const protocol::Envelope& env) {
                        if (env.type == protocol::msg_type::GROUP_MSG) {
                            delivered_count.fetch_add(1, std::memory_order_relaxed);
                            if (env.meta.contains("client_send_us")) {
                                const double dt = static_cast<double>(
                                    protocol::steady_now_us() - env.meta["client_send_us"].get<std::int64_t>()) / 1000.0;
                                if (dt >= 0.0) {
                                    std::lock_guard<std::mutex> lock(lat_mu);
                                    e2e_samples_ms.push_back(dt);
                                }
                            }
                        } else if (env.type == protocol::msg_type::SERVER_ACK &&
                                   env.meta.contains("client_send_us")) {
                            const double rtt = static_cast<double>(
                                protocol::steady_now_us() - env.meta["client_send_us"].get<std::int64_t>()) / 1000.0;
                            if (rtt >= 0.0) {
                                std::lock_guard<std::mutex> lock(lat_mu);
                                ack_samples_ms.push_back(rtt);
                            }
                        }
                    });
                    bots[i]->connect_socket();
                    const std::string u = "p" + std::to_string(i);
                    bots[i]->register_account(u, "pw123");
                    bots[i]->login(u, "pw123");
                    if (i % room_sz == 0) bots[i]->create_room(bot_room[i], false);
                    else bots[i]->join_room(bot_room[i]);
                }

                // Measure exact serialized wire frame size for framing efficiency
                protocol::Envelope sample_env;
                sample_env.type = protocol::msg_type::GROUP_MSG;
                sample_env.msg_id = "p0-12345-1";
                sample_env.seq = 100;
                sample_env.sender = "p0";
                sample_env.target = "room_0";
                sample_env.payload = make_payload_exact(psize, seed, 0);
                sample_env.meta = nlohmann::json{{"client_send_us", 12345678}, {"retry", false}, {"scope", "room:room_0"}};
                const std::size_t wire_bytes = 4 + sample_env.serialize(true).size();
                const double framing_eff_pct =
                    100.0 * static_cast<double>(psize) / static_cast<double>(wire_bytes);

                const std::uint64_t expected_deliveries =
                    static_cast<std::uint64_t>(n_clients / room_sz) * room_sz * room_sz * msgs_per_client;

                const std::int64_t t_start_us = protocol::steady_now_us();
                std::vector<std::thread> senders;
                for (int i = 0; i < n_clients; ++i) {
                    senders.emplace_back([&, i]() {
                        std::mt19937 rng(seed + static_cast<unsigned int>(i * 73));
                        std::uniform_int_distribution<int> pause_dist(15, 35);
                        std::vector<std::string> mids;
                        for (int m = 0; m < msgs_per_client; ++m) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(pause_dist(rng)));
                            mids.push_back(bots[i]->send_group_message(
                                bot_room[i], make_payload_exact(psize, seed + i, m)));
                        }
                        for (const auto& mid : mids) bots[i]->wait_for_ack(mid, 6000);
                    });
                }
                for (auto& th : senders) th.join();

                for (int w = 0; w < 250 && delivered_count.load() < expected_deliveries; ++w) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                const double duration_sec =
                    std::max(0.001, static_cast<double>(protocol::steady_now_us() - t_start_us) / 1e6);

                const std::uint64_t total_sent = n_clients * msgs_per_client;
                const std::uint64_t actual = delivered_count.load();
                const double mdr_pct = 100.0 * static_cast<double>(actual) / static_cast<double>(expected_deliveries);
                const double out_mps = static_cast<double>(actual) / duration_sec;
                const double goodput_mbps =
                    (8.0 * static_cast<double>(actual) * static_cast<double>(psize)) / (1e6 * duration_sec);

                const DistStats ack_st = compute_percentiles(ack_samples_ms);
                const DistStats e2e_st = compute_percentiles(e2e_samples_ms);

                csv << "KB2," << seed << "," << psize << "," << (nodelay ? 1 : 0) << ","
                    << n_clients << "," << room_sz << "," << total_sent << ","
                    << expected_deliveries << "," << actual << ","
                    << std::fixed << std::setprecision(3) << mdr_pct << "," << framing_eff_pct
                    << "," << out_mps << "," << goodput_mbps << "," << ack_st.mean
                    << "," << e2e_st.mean << "," << e2e_st.p50 << "," << e2e_st.p95 << "," << e2e_st.p99 << "\n";
                csv.flush();

                for (auto& b : bots) b->stop();
                lan_link.stop();
                server.stop();
            }
            std::cout << "  -> KB2 completed payload=" << psize << "B, TCP_NODELAY=" << (nodelay ? 1 : 0) << '\n';
        }
    }
}

// ============================================================================
// KB3: Network Impairment (One-way Delay 0..150ms x Abrupt Drop Rate 0%..15%)
// ============================================================================
void run_kb3(const std::vector<unsigned int>& seeds, const std::string& out_csv) {
    std::cout << "\n[KB3] Running Network Delay & Abrupt Disconnect Recovery Benchmark...\n";
    std::ofstream csv(out_csv, std::ios::out | std::ios::trunc);
    csv << "scenario,seed,one_way_delay_ms,drop_rate,clients,sent_msgs,expected_deliveries,"
           "first_try_deliveries,final_deliveries,mdr_raw_pct,mdr_final_pct,duplicate_rate_pct,"
           "reconnect_events,outbound_throughput_mps,e2e_lat_mean_ms,e2e_lat_p95_ms\n";

    const std::vector<int> delays_ms = {0, 25, 75, 150};
    const std::vector<double> drop_rates = {0.0, 0.05, 0.15};
    constexpr int n_clients = 16;
    constexpr int room_sz = 8;
    constexpr int msgs_per_client = 8;
    constexpr std::size_t payload_bytes = 512;

    for (double drop_rate : drop_rates) {
        for (int delay_ms : delays_ms) {
            for (unsigned int seed : seeds) {
                server_engine::ServerConfig scfg;
                scfg.host = "127.0.0.1";
                scfg.port = 0;
                scfg.tcp_nodelay = true;
                scfg.persist_to_disk = false;
                scfg.verbose = false;
                scfg.heartbeat_interval_ms = 2000;
                scfg.heartbeat_timeout_ms = 6000;
                scfg.reconnect_grace_ms = 30000;
                scfg.password_hash_iterations = 80;

                server_engine::ChatServerEngine server(scfg);
                server.start();

                fault_proxy::ProxyConfig pcfg;
                pcfg.listen_host = "127.0.0.1";
                pcfg.listen_port = 0;
                pcfg.target_host = "127.0.0.1";
                pcfg.target_port = server.bound_port();
                pcfg.one_way_delay_ms = 0;  // Zero delay during account setup; enabled right before traffic
                pcfg.jitter_ms = 0;
                pcfg.chunk_drop_conn_prob = 0.0;
                pcfg.seed = seed;

                fault_proxy::TcpFaultProxy proxy(pcfg);
                proxy.start();

                std::vector<std::unique_ptr<client_core::ChatClientCore>> bots(n_clients);
                std::vector<std::string> bot_room(n_clients);
                std::atomic<std::uint64_t> first_try_deliv{0};
                std::atomic<std::uint64_t> final_deliv{0};
                std::mutex lat_mu;
                std::vector<double> e2e_samples_ms;

                client_core::ClientConfig ccfg;
                ccfg.host = "127.0.0.1";
                ccfg.port = proxy.bound_port();
                ccfg.tcp_nodelay = true;
                ccfg.auto_reconnect = true;
                ccfg.initial_backoff_ms = 80;
                ccfg.max_backoff_ms = 500;
                ccfg.client_ping_interval_ms = 1500;

                for (int i = 0; i < n_clients; ++i) {
                    bot_room[i] = "imp_" + std::to_string(i / room_sz);
                    bots[i] = std::make_unique<client_core::ChatClientCore>(ccfg);
                    bots[i]->set_event_callback([&](const protocol::Envelope& env) {
                        if (env.type == protocol::msg_type::GROUP_MSG) {
                            final_deliv.fetch_add(1, std::memory_order_relaxed);
                            const bool is_synced = env.meta.value("synced", false);
                            const bool is_retry = env.meta.value("retry", false);
                            if (!is_synced && !is_retry) {
                                first_try_deliv.fetch_add(1, std::memory_order_relaxed);
                            }
                            if (env.meta.contains("client_send_us")) {
                                const double dt = static_cast<double>(
                                    protocol::steady_now_us() - env.meta["client_send_us"].get<std::int64_t>()) / 1000.0;
                                if (dt >= 0.0) {
                                    std::lock_guard<std::mutex> lock(lat_mu);
                                    e2e_samples_ms.push_back(dt);
                                }
                            }
                        }
                    });
                    bots[i]->connect_socket();
                    const std::string u = "k" + std::to_string(i);
                    bots[i]->register_account(u, "pw123", nullptr, 6000);
                    bots[i]->login(u, "pw123", nullptr, 6000);
                    if (i % room_sz == 0) bots[i]->create_room(bot_room[i], false, nullptr, 6000);
                    else bots[i]->join_room(bot_room[i], nullptr, 6000);
                }

                const std::uint64_t expected_deliveries =
                    static_cast<std::uint64_t>(n_clients / room_sz) * room_sz * room_sz * msgs_per_client;

                // Enable target network delay, jitter, and probabilistic drops for the active messaging phase
                proxy.set_delay_and_jitter(delay_ms, delay_ms / 5);
                proxy.set_drop_conn_prob(drop_rate);
                const std::int64_t t_start_us = protocol::steady_now_us();

                std::vector<std::thread> senders;
                for (int i = 0; i < n_clients; ++i) {
                    senders.emplace_back([&, i]() {
                        std::mt19937 rng(seed + static_cast<unsigned int>(i * 97));
                        std::uniform_int_distribution<int> pause_dist(35, 65);
                        std::vector<std::string> mids;
                        for (int m = 0; m < msgs_per_client; ++m) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(pause_dist(rng)));
                            mids.push_back(bots[i]->send_group_message(
                                bot_room[i], make_payload_exact(payload_bytes, seed + i, m)));
                        }
                        // Wait up to a shared 3.5s deadline for all pending ACKs of this bot
                        const std::int64_t deadline_ms = protocol::steady_now_ms() + 3500;
                        for (const auto& mid : mids) {
                            const int rem = static_cast<int>(
                                std::max<std::int64_t>(20, deadline_ms - protocol::steady_now_ms()));
                            bots[i]->wait_for_ack(mid, rem);
                        }
                    });
                }

                // After burst transmission (~450ms), stabilize link so reconnecting sessions finish delta sync
                std::this_thread::sleep_for(std::chrono::milliseconds(450 + delay_ms * 2));
                proxy.set_drop_conn_prob(0.0);

                for (auto& th : senders) th.join();

                for (int w = 0; w < 200 && final_deliv.load() < expected_deliveries; ++w) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                }

                const double duration_sec =
                    std::max(0.001, static_cast<double>(protocol::steady_now_us() - t_start_us) / 1e6);

                std::uint64_t total_reconnects = 0;
                std::uint64_t filtered_dups = 0;
                for (const auto& b : bots) {
                    total_reconnects += b->reconnect_count();
                    filtered_dups += b->duplicate_deliveries_filtered();
                }

                const std::uint64_t sent_msgs = n_clients * msgs_per_client;
                const std::uint64_t f_try = std::min(first_try_deliv.load(), final_deliv.load());
                const std::uint64_t fin = final_deliv.load();
                const double mdr_raw_pct =
                    100.0 * static_cast<double>(f_try) / static_cast<double>(expected_deliveries);
                const double mdr_final_pct =
                    100.0 * static_cast<double>(fin) / static_cast<double>(expected_deliveries);
                const double dup_pct = (fin > expected_deliveries)
                    ? (100.0 * static_cast<double>(fin - expected_deliveries) / static_cast<double>(expected_deliveries))
                    : 0.0;
                (void)filtered_dups;

                const double out_mps = static_cast<double>(fin) / duration_sec;
                const DistStats e2e_st = compute_percentiles(e2e_samples_ms);

                csv << "KB3," << seed << "," << delay_ms << "," << std::fixed << std::setprecision(2)
                    << drop_rate << "," << n_clients << "," << sent_msgs << ","
                    << expected_deliveries << "," << f_try << "," << fin << ","
                    << std::setprecision(3) << mdr_raw_pct << "," << mdr_final_pct << ","
                    << dup_pct << "," << total_reconnects << "," << out_mps << ","
                    << e2e_st.mean << "," << e2e_st.p95 << "\n";
                csv.flush();

                for (auto& b : bots) b->stop();
                proxy.stop();
                server.stop();
            }
            std::cout << "  -> KB3 completed delay=" << delay_ms << "ms, drop_rate=" << drop_rate << '\n';
        }
    }
}

// ============================================================================
// KB4: Heartbeat Period (T_hb, T_to) x Fault Mode (Abrupt RST vs Half-Open Blackhole)
// ============================================================================
void run_kb4(const std::vector<unsigned int>& seeds, const std::string& out_csv) {
    std::cout << "\n[KB4] Running Heartbeat & Half-Open Recovery Benchmark...\n";
    std::ofstream csv(out_csv, std::ios::out | std::ios::trunc);
    csv << "scenario,seed,hb_interval_ms,hb_timeout_ms,fault_mode,affected_clients,"
           "detect_time_mean_ms,detect_time_max_ms,recover_time_mean_ms,"
           "mdr_final_pct,duplicate_rate_pct,control_pings_per_sec\n";

    struct HbPair { int interval_ms; int timeout_ms; };
    const std::vector<HbPair> hb_configs = {
        {300, 900},
        {600, 1800},
        {1200, 3600}
    };
    const std::vector<std::string> fault_modes = {"abrupt_rst", "half_open_blackhole"};
    constexpr int total_clients = 10;
    constexpr int affected_clients = 3;

    for (const auto& mode : fault_modes) {
        for (const auto& hb : hb_configs) {
            for (unsigned int seed : seeds) {
                server_engine::ServerConfig scfg;
                scfg.host = "127.0.0.1";
                scfg.port = 0;
                scfg.tcp_nodelay = true;
                scfg.persist_to_disk = false;
                scfg.verbose = false;
                scfg.heartbeat_interval_ms = hb.interval_ms;
                scfg.heartbeat_timeout_ms = hb.timeout_ms;
                scfg.reconnect_grace_ms = 30000;
                scfg.password_hash_iterations = 80;

                server_engine::ChatServerEngine server(scfg);
                server.start();

                fault_proxy::ProxyConfig pcfg;
                pcfg.listen_host = "127.0.0.1";
                pcfg.listen_port = 0;
                pcfg.target_host = "127.0.0.1";
                pcfg.target_port = server.bound_port();
                pcfg.seed = seed;
                fault_proxy::TcpFaultProxy victim_proxy(pcfg);
                victim_proxy.start();

                std::vector<std::unique_ptr<client_core::ChatClientCore>> bots(total_clients);
                std::atomic<std::uint64_t> delivered_to_victims{0};

                std::mutex det_mu;
                std::int64_t fault_injected_ms = 0;
                std::vector<double> detect_times_ms;
                std::set<std::string> detected_victims;

                for (int i = 0; i < total_clients; ++i) {
                    const bool is_victim = (i < affected_clients);
                    client_core::ClientConfig ccfg;
                    ccfg.host = "127.0.0.1";
                    ccfg.port = is_victim ? victim_proxy.bound_port() : server.bound_port();
                    ccfg.tcp_nodelay = true;
                    ccfg.auto_reconnect = true;
                    ccfg.initial_backoff_ms = 70;
                    ccfg.max_backoff_ms = 300;
                    ccfg.client_ping_interval_ms = 0;

                    bots[i] = std::make_unique<client_core::ChatClientCore>(ccfg);
                    if (is_victim) {
                        bots[i]->set_event_callback([&](const protocol::Envelope& env) {
                            if (env.type == protocol::msg_type::GROUP_MSG) {
                                delivered_to_victims.fetch_add(1, std::memory_order_relaxed);
                            }
                        });
                    } else if (i == affected_clients) {
                        // Healthy observer records exact moment Server broadcasts RECONNECTING event
                        bots[i]->set_event_callback([&](const protocol::Envelope& env) {
                            if (env.type == protocol::msg_type::PRESENCE_EVENT &&
                                env.meta.value("status", "") == "RECONNECTING") {
                                const std::string who = env.meta.value("user", "");
                                std::lock_guard<std::mutex> lock(det_mu);
                                if (fault_injected_ms > 0 &&
                                    detected_victims.find(who) == detected_victims.end()) {
                                    detected_victims.insert(who);
                                    const double dt = static_cast<double>(
                                        protocol::steady_now_ms() - fault_injected_ms);
                                    detect_times_ms.push_back(std::max(1.0, dt));
                                }
                            }
                        });
                    }

                    bots[i]->connect_socket();
                    const std::string u = (is_victim ? "v" : "h") + std::to_string(i);
                    bots[i]->register_account(u, "pw123");
                    bots[i]->login(u, "pw123");
                }

                const std::int64_t bench_start_ms = protocol::steady_now_ms();
                const std::uint64_t pings_before = server.stats().pings_sent;

                // Healthy clients continuously chat into 'general' before, during, and after fault
                constexpr int total_healthy = total_clients - affected_clients;
                constexpr int msgs_per_healthy = 6;
                std::atomic<bool> stop_traffic{false};
                std::thread traffic_gen([&]() {
                    std::mt19937 rng(seed);
                    std::uniform_int_distribution<int> pdist(30, 60);
                    for (int m = 0; m < msgs_per_healthy; ++m) {
                        for (int h = affected_clients; h < total_clients; ++h) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(pdist(rng)));
                            const std::string mid = bots[h]->send_group_message(
                                "general", make_payload_exact(256, seed + h, m));
                            bots[h]->wait_for_ack(mid, 3000);
                        }
                    }
                });

                std::this_thread::sleep_for(std::chrono::milliseconds(150));

                // Inject fault on the 3 victim connections!
                {
                    std::lock_guard<std::mutex> lock(det_mu);
                    fault_injected_ms = protocol::steady_now_ms();
                }

                if (mode == "abrupt_rst") {
                    // Pause victims briefly so they stay offline for 500ms while messages accumulate
                    for (int v = 0; v < affected_clients; ++v) {
                        bots[v]->simulate_abrupt_disconnect(500);
                    }
                } else {
                    // Half-open blackhole: freeze proxy packets without closing sockets!
                    victim_proxy.set_blackhole(true);
                }

                // Wait until server detects all 3 victims
                const int max_wait_steps = (hb.timeout_ms + hb.interval_ms + 1500) / 50;
                for (int w = 0; w < max_wait_steps; ++w) {
                    {
                        std::lock_guard<std::mutex> lock(det_mu);
                        if (static_cast<int>(detected_victims.size()) >= affected_clients) {
                            break;
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }

                if (mode == "half_open_blackhole") {
                    // Restore network & release dead client-side proxy sockets so victims auto-resume
                    victim_proxy.set_blackhole(false);
                    for (int v = 0; v < affected_clients; ++v) {
                        bots[v]->simulate_abrupt_disconnect(20);
                    }
                }

                for (int v = 0; v < affected_clients; ++v) {
                    bots[v]->wait_until_resumed(6000);
                }
                traffic_gen.join();

                const std::uint64_t expected_victim_msgs =
                    static_cast<std::uint64_t>(affected_clients * total_healthy * msgs_per_healthy);

                for (int w = 0; w < 100 && delivered_to_victims.load() < expected_victim_msgs; ++w) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                }

                const double elapsed_sec = std::max(
                    0.05, static_cast<double>(protocol::steady_now_ms() - bench_start_ms) / 1000.0);
                const std::uint64_t pings_delta = server.stats().pings_sent - pings_before;
                const double pings_per_sec = static_cast<double>(pings_delta) / elapsed_sec;

                double det_mean = 0.0;
                double det_max = 0.0;
                {
                    std::lock_guard<std::mutex> lock(det_mu);
                    if (!detect_times_ms.empty()) {
                        det_mean = std::accumulate(detect_times_ms.begin(), detect_times_ms.end(), 0.0) /
                                   static_cast<double>(detect_times_ms.size());
                        det_max = *std::max_element(detect_times_ms.begin(), detect_times_ms.end());
                    }
                }

                double rec_sum = 0.0;
                for (int v = 0; v < affected_clients; ++v) {
                    rec_sum += static_cast<double>(bots[v]->last_recovery_duration_ms());
                }
                const double rec_mean = rec_sum / static_cast<double>(affected_clients);

                const std::uint64_t got = delivered_to_victims.load();
                const double mdr_final =
                    100.0 * static_cast<double>(got) / static_cast<double>(expected_victim_msgs);
                const double dup_pct = (got > expected_victim_msgs)
                    ? (100.0 * static_cast<double>(got - expected_victim_msgs) / static_cast<double>(expected_victim_msgs))
                    : 0.0;

                csv << "KB4," << seed << "," << hb.interval_ms << "," << hb.timeout_ms << ","
                    << mode << "," << affected_clients << ","
                    << std::fixed << std::setprecision(2) << det_mean << "," << det_max << ","
                    << rec_mean << "," << std::setprecision(3) << mdr_final << "," << dup_pct
                    << "," << pings_per_sec << "\n";
                csv.flush();

                for (auto& b : bots) b->stop();
                victim_proxy.stop();
                server.stop();
            }
            std::cout << "  -> KB4 completed mode=" << mode << ", HB="
                      << hb.interval_ms << "/" << hb.timeout_ms << "ms\n";
        }
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string only_kb = "ALL";
    std::string results_dir = "results";
    int num_seeds = 5;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--kb" && i + 1 < argc) only_kb = argv[++i];
        else if (a == "--results-dir" && i + 1 < argc) results_dir = argv[++i];
        else if (a == "--seeds" && i + 1 < argc) num_seeds = std::max(1, std::stoi(argv[++i]));
    }

    std::vector<unsigned int> seeds;
    for (int i = 0; i < num_seeds; ++i) {
        seeds.push_back(101U + static_cast<unsigned int>(i));
    }

    std::error_code ec;
    std::filesystem::create_directories(results_dir, ec);

    std::string err;
    if (!net_compat::initialize(err)) {
        std::cerr << "WSAStartup error: " << err << '\n';
        return 1;
    }

    std::cout << "==========================================================\n"
              << " ET4230 - De 12 Automated Socket Benchmark (" << seeds.size() << " seeds)\n"
              << " Output folder: " << results_dir << "\n"
              << "==========================================================\n";

    const auto t0 = protocol::steady_now_ms();
    if (only_kb == "ALL" || only_kb == "1" || only_kb == "KB1") {
        run_kb1(seeds, results_dir + "/kb1_scalability.csv");
    }
    if (only_kb == "ALL" || only_kb == "2" || only_kb == "KB2") {
        run_kb2(seeds, results_dir + "/kb2_payload_nagle.csv");
    }
    if (only_kb == "ALL" || only_kb == "3" || only_kb == "KB3") {
        run_kb3(seeds, results_dir + "/kb3_network_impairment.csv");
    }
    if (only_kb == "ALL" || only_kb == "4" || only_kb == "KB4") {
        run_kb4(seeds, results_dir + "/kb4_heartbeat_recovery.csv");
    }

    const double total_sec = static_cast<double>(protocol::steady_now_ms() - t0) / 1000.0;
    std::cout << "\nBenchmark finished in " << std::fixed << std::setprecision(1)
              << total_sec << " seconds. Raw CSV files written to '" << results_dir << "/'.\n";

    net_compat::cleanup();
    return 0;
}
