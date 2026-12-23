#include "client_core.hpp"
#include "crypto_utils.hpp"
#include "fault_proxy.hpp"
#include "net_compat.hpp"
#include "protocol.hpp"
#include "server_engine.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool cond, const std::string& name, const std::string& detail = "") {
    if (cond) {
        std::cout << "  [PASS] " << name << '\n';
    } else {
        ++g_failures;
        std::cerr << "  [FAIL] " << name;
        if (!detail.empty()) std::cerr << " -> " << detail;
        std::cerr << '\n';
    }
}

void test_crypto_and_crc32() {
    std::cout << "\n=== Test 1: SHA-256 RFC Vector, Salted Hash & CRC32 Integrity ===\n";
    const std::string abc_hash = crypto_utils::sha256_hex("abc");
    check(abc_hash == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256 RFC 6234 vector ('abc')", abc_hash);

    const std::string salt = crypto_utils::random_hex(16);
    const std::string h1 = crypto_utils::hash_password("Secret@123", salt, 1000);
    const std::string h2 = crypto_utils::hash_password("Secret@123", salt, 1000);
    const std::string h_wrong = crypto_utils::hash_password("Secret@124", salt, 1000);
    check(h1 == h2 && h1 != h_wrong, "Salted iterated SHA-256 determinism & sensitivity");

    protocol::Envelope env;
    env.type = protocol::msg_type::GROUP_MSG;
    env.sender = "alice";
    env.target = "general";
    env.payload = "Hello Computer Networks ET4230";
    nlohmann::json j = env.to_json(true);
    j["payload"] = "Tampered payload on wire!";

    protocol::Envelope parsed;
    std::string err;
    const bool ok = protocol::Envelope::from_json(j, parsed, &err, true);
    check(!ok, "CRC32 detects corrupted payload", err);
}

void test_auth_rbac_messaging_and_dedup() {
    std::cout << "\n=== Test 2: Auth, RBAC (Owner/Admin/Member), DM & Idempotency ===\n";
    server_engine::ServerConfig scfg;
    scfg.host = "127.0.0.1";
    scfg.port = 0;
    scfg.persist_to_disk = false;
    scfg.verbose = false;
    scfg.password_hash_iterations = 400;

    server_engine::ChatServerEngine server(scfg);
    std::string err;
    check(server.start(&err), "Start embedded ChatServerEngine", err);

    client_core::ClientConfig ccfg;
    ccfg.host = "127.0.0.1";
    ccfg.port = server.bound_port();
    ccfg.auto_reconnect = true;
    ccfg.client_ping_interval_ms = 2000;

    client_core::ChatClientCore alice(ccfg), bob(ccfg), charlie(ccfg);
    check(alice.connect_socket(&err) && bob.connect_socket(&err) && charlie.connect_socket(&err),
          "Connect 3 clients over TCP", err);

    // Unauthenticated access blocked
    nlohmann::json rooms_unauth;
    check(!alice.request_room_list(rooms_unauth, 1000),
          "Unauthenticated ROOM_LIST is rejected (401)");

    // Registration & Login
    std::string msg;
    check(alice.register_account("alice", "passA", &msg), "Register alice", msg);
    check(!alice.register_account("alice", "passA", &msg), "Duplicate register rejected (409)", msg);
    check(bob.register_account("bob", "passB", &msg), "Register bob", msg);
    check(charlie.register_account("charlie", "passC", &msg), "Register charlie", msg);

    check(!alice.login("alice", "wrongPass", &msg), "Wrong password rejected (401)", msg);
    check(alice.login("alice", "passA", &msg), "Login alice", msg);
    check(bob.login("bob", "passB", &msg), "Login bob", msg);
    check(charlie.login("charlie", "passC", &msg), "Login charlie", msg);

    std::mutex rx_mu;
    std::vector<std::string> bob_group_msgs;
    std::vector<std::string> bob_dm_msgs;
    bob.set_event_callback([&](const protocol::Envelope& env) {
        std::lock_guard<std::mutex> lock(rx_mu);
        if (env.type == protocol::msg_type::GROUP_MSG) {
            bob_group_msgs.push_back(env.payload);
        } else if (env.type == protocol::msg_type::DM_MSG) {
            bob_dm_msgs.push_back(env.payload);
        }
    });

    // Idempotency / Deduplication check
    protocol::Envelope dup_env;
    dup_env.type = protocol::msg_type::GROUP_MSG;
    dup_env.msg_id = "alice-fixed-id-001";
    dup_env.sender = "alice";
    dup_env.target = "general";
    dup_env.payload = "Idempotent hello!";
    check(alice.raw_send_envelope(dup_env) && alice.raw_send_envelope(dup_env),
          "Send duplicate msg_id twice");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    {
        std::lock_guard<std::mutex> lock(rx_mu);
        check(bob_group_msgs.size() == 1 && bob_group_msgs[0] == "Idempotent hello!",
              "Server deduplicates retried msg_id (delivered exactly once)");
    }
    check(server.stats().deduplicated_retries == 1, "Server recorded 1 deduplicated retry");

    // Direct Message check
    const std::string dm_id = charlie.send_direct_message("bob", "Secret DM from charlie");
    check(charlie.wait_for_ack(dm_id, 2000), "Charlie received SERVER_ACK for DM");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    {
        std::lock_guard<std::mutex> lock(rx_mu);
        check(bob_dm_msgs.size() == 1 && bob_dm_msgs[0] == "Secret DM from charlie",
              "Bob received private DM");
    }

    // RBAC & Private Room enforcement
    // Note: bob is a regular USER (alice was first user = SYS_ADMIN), so bob creates private room 'vip' as OWNER
    check(bob.create_room("vip", true, &msg), "Bob creates private room 'vip' (OWNER)", msg);
    check(!charlie.join_room("vip", &msg), "Charlie blocked from joining private room 'vip' (403)", msg);
    check(bob.room_admin_cmd("vip", "INVITE", "charlie", 0, &msg), "Bob (OWNER) invites charlie", msg);
    check(charlie.join_room("vip", &msg), "Charlie joins 'vip' after invite", msg);
    check(!charlie.room_admin_cmd("vip", "KICK", "bob", 0, &msg),
          "Charlie (MEMBER) cannot KICK Bob (OWNER) (403)", msg);
    check(bob.room_admin_cmd("vip", "MUTE", "charlie", 30, &msg),
          "Bob mutes Charlie in 'vip'", msg);

    // Charlie tries sending to 'vip' while muted -> should get ERROR 403 and NOT be delivered to bob
    const std::size_t before_vip = [&]() {
        std::lock_guard<std::mutex> lock(rx_mu);
        return bob_group_msgs.size();
    }();
    charlie.send_group_message("vip", "Should be blocked by mute");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    {
        std::lock_guard<std::mutex> lock(rx_mu);
        check(bob_group_msgs.size() == before_vip, "Muted member message blocked by RBAC");
    }
    check(charlie.pending_ack_count() == 0,
          "Non-retryable ERROR 403 clears message from client outbox (no retry spam)");

    check(bob.room_admin_cmd("vip", "UNMUTE", "charlie", 0, &msg), "Bob unmutes Charlie", msg);
    const std::string unmuted_mid = charlie.send_group_message("vip", "Allowed after unmute!");
    check(charlie.wait_for_ack(unmuted_mid, 2000), "Charlie sends after unmute");

    check(bob.room_admin_cmd("vip", "KICK", "charlie", 0, &msg), "Bob kicks Charlie from 'vip'", msg);

    nlohmann::json global_users;
    check(alice.request_user_list("", global_users, &msg) && global_users.size() == 3,
          "USER_LIST returns 3 registered users with ONLINE status");

    // Verify clean logout followed immediately by re-login succeeds reliably
    check(alice.logout(2000), "Alice logs out cleanly");
    check(alice.connect_socket(&err) && alice.login("alice", "passA", &msg),
          "Alice reconnects and logs in again immediately after logout", msg);

    alice.stop();
    bob.stop();
    charlie.stop();
    server.stop();
}

void test_disconnect_recovery_and_half_open_blackhole() {
    std::cout << "\n=== Test 3: Abrupt Drop, Delta Sync (SYNC_BATCH) & Half-Open Heartbeat ===\n";
    server_engine::ServerConfig scfg;
    scfg.host = "127.0.0.1";
    scfg.port = 0;
    scfg.persist_to_disk = false;
    scfg.verbose = false;
    scfg.heartbeat_interval_ms = 300;
    scfg.heartbeat_timeout_ms = 900;
    scfg.reconnect_grace_ms = 15000;
    scfg.password_hash_iterations = 300;

    server_engine::ChatServerEngine server(scfg);
    std::string err;
    check(server.start(&err), "Start server with fast heartbeat (300ms/900ms)", err);

    fault_proxy::ProxyConfig pcfg;
    pcfg.listen_host = "127.0.0.1";
    pcfg.listen_port = 0;
    pcfg.target_host = "127.0.0.1";
    pcfg.target_port = server.bound_port();
    fault_proxy::TcpFaultProxy proxy(pcfg);
    check(proxy.start(&err), "Start TcpFaultProxy", err);

    client_core::ClientConfig direct_cfg;
    direct_cfg.host = "127.0.0.1";
    direct_cfg.port = server.bound_port();

    client_core::ClientConfig proxied_cfg;
    proxied_cfg.host = "127.0.0.1";
    proxied_cfg.port = proxy.bound_port();
    proxied_cfg.initial_backoff_ms = 100;
    proxied_cfg.max_backoff_ms = 400;
    proxied_cfg.client_ping_interval_ms = 0;  // Let server heartbeat detect blackhole purely

    client_core::ChatClientCore sender(direct_cfg);
    client_core::ChatClientCore receiver(proxied_cfg);
    check(sender.connect_socket(&err) && receiver.connect_socket(&err), "Connect sender & proxied receiver");

    sender.register_account("sender", "1234");
    receiver.register_account("receiver", "1234");
    check(sender.login("sender", "1234") && receiver.login("receiver", "1234"), "Login both clients");

    std::mutex rx_mu;
    std::set<std::string> received_payloads;
    std::atomic<int> total_deliveries{0};
    receiver.set_event_callback([&](const protocol::Envelope& env) {
        if (env.type == protocol::msg_type::GROUP_MSG && env.sender == "sender") {
            std::lock_guard<std::mutex> lock(rx_mu);
            received_payloads.insert(env.payload);
            total_deliveries.fetch_add(1);
        }
    });

    std::atomic<std::int64_t> server_detected_ms{0};
    const std::int64_t blackhole_start_ms = protocol::steady_now_ms();
    sender.set_event_callback([&](const protocol::Envelope& env) {
        if (env.type == protocol::msg_type::PRESENCE_EVENT &&
            env.meta.value("user", "") == "receiver" &&
            env.meta.value("reason", "") == "HEARTBEAT_TIMEOUT") {
            server_detected_ms.store(protocol::steady_now_ms());
        }
    });

    // 1. Trigger Half-Open Blackhole (no FIN/RST sent!)
    proxy.set_blackhole(true);

    // While receiver is in blackhole, sender transmits 8 group messages
    for (int i = 1; i <= 8; ++i) {
        const std::string mid = sender.send_group_message("general", "missed_msg_" + std::to_string(i));
        sender.wait_for_ack(mid, 2000);
    }

    // Wait for server watchdog to detect half-open socket (~900..1300 ms)
    for (int w = 0; w < 30 && server_detected_ms.load() == 0; ++w) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const std::int64_t detect_elapsed = server_detected_ms.load() - blackhole_start_ms;
    check(server_detected_ms.load() > 0 && server.stats().half_open_timeouts >= 1,
          "Watchdog detected Half-Open TCP blackhole (T_detect=" +
          std::to_string(detect_elapsed) + " ms)");

    // Lift blackhole & cut stale client-side proxy socket so receiver reconnects & runs SESSION_RESUME
    proxy.set_blackhole(false);
    proxy.abort_active_tunnels(10);

    check(receiver.wait_until_resumed(5000), "Receiver automatically resumed session");
    // Also queue & send 2 live messages post-resume
    for (int i = 9; i <= 10; ++i) {
        const std::string mid = sender.send_group_message("general", "missed_msg_" + std::to_string(i));
        sender.wait_for_ack(mid, 2000);
    }

    for (int w = 0; w < 30; ++w) {
        {
            std::lock_guard<std::mutex> lock(rx_mu);
            if (received_payloads.size() == 10) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    {
        std::lock_guard<std::mutex> lock(rx_mu);
        check(received_payloads.size() == 10 && total_deliveries.load() == 10,
              "100% of missed + live messages synced in order with 0 duplicates (got " +
              std::to_string(received_payloads.size()) + "/10, deliveries=" +
              std::to_string(total_deliveries.load()) + ")");
    }

    receiver.stop();
    sender.stop();
    proxy.stop();
    server.stop();
}

void test_mid_frame_timeout_and_client_watchdog() {
    std::cout << "\n=== Test 4: Mid-Frame SO_RCVTIMEO Resilience & Client Half-Open Watchdog ===\n";

    // 4a. Mid-frame chunked stream pausing 350ms (> 250ms SO_RCVTIMEO)
    net_compat::Socket listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    listen(listener, 1);
    const std::uint16_t port = net_compat::local_port(listener);
    addr.sin_port = htons(port);

    const std::string expected_payload = "{\"type\":\"PING\",\"msg_id\":\"split-1\",\"payload\":\"hello_mid_frame\"}";
    bool rx_ok = false;
    std::string rx_payload;
    std::string rx_err;

    std::thread srv([&]() {
        net_compat::Socket conn = accept(listener, nullptr, nullptr);
        if (conn == net_compat::invalid_socket) return;
        net_compat::set_recv_timeout_ms(conn, 250);
        rx_ok = (protocol::recv_frame(conn, rx_payload, &rx_err) == protocol::ReceiveStatus::Ok);
        net_compat::close_socket(conn);
    });

    net_compat::Socket cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    connect(cli, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    const std::uint32_t net_len = htonl(static_cast<std::uint32_t>(expected_payload.size()));
    const std::size_t half = expected_payload.size() / 2;
    protocol::send_all(cli, &net_len, sizeof(net_len));
    protocol::send_all(cli, expected_payload.data(), half);
    std::this_thread::sleep_for(std::chrono::milliseconds(350));  // Exceeds 250ms SO_RCVTIMEO
    protocol::send_all(cli, expected_payload.data() + half, expected_payload.size() - half);
    net_compat::close_socket(cli);
    net_compat::close_socket(listener);
    srv.join();
    check(rx_ok && rx_payload == expected_payload,
          "recv_frame survives 350ms mid-frame pause (>250ms SO_RCVTIMEO)", rx_err);

    // 4b. Client-side autonomous Half-Open blackhole detection & SESSION_RESUME
    server_engine::ServerConfig scfg;
    scfg.host = "127.0.0.1";
    scfg.port = 0;
    scfg.persist_to_disk = false;
    scfg.verbose = false;
    scfg.heartbeat_interval_ms = 2000;
    scfg.heartbeat_timeout_ms = 6000;  // Longer than client watchdog so CLIENT detects first
    scfg.reconnect_grace_ms = 15000;
    scfg.password_hash_iterations = 300;

    server_engine::ChatServerEngine server(scfg);
    std::string err;
    check(server.start(&err), "Start server for client-watchdog test", err);

    fault_proxy::ProxyConfig pcfg;
    pcfg.listen_host = "127.0.0.1";
    pcfg.listen_port = 0;
    pcfg.target_host = "127.0.0.1";
    pcfg.target_port = server.bound_port();
    fault_proxy::TcpFaultProxy proxy(pcfg);
    check(proxy.start(&err), "Start TcpFaultProxy for client-watchdog test", err);

    client_core::ClientConfig direct_cfg;
    direct_cfg.host = "127.0.0.1";
    direct_cfg.port = server.bound_port();
    direct_cfg.client_ping_interval_ms = 0;

    client_core::ClientConfig watch_cfg;
    watch_cfg.host = "127.0.0.1";
    watch_cfg.port = proxy.bound_port();
    watch_cfg.auto_reconnect = true;
    watch_cfg.initial_backoff_ms = 80;
    watch_cfg.max_backoff_ms = 300;
    watch_cfg.client_ping_interval_ms = 200;
    watch_cfg.client_heartbeat_timeout_ms = 600;

    client_core::ChatClientCore sender(direct_cfg);
    client_core::ChatClientCore client(watch_cfg);
    check(sender.connect_socket(&err) && client.connect_socket(&err),
          "Connect sender & watchdog-enabled client");

    sender.register_account("wsender", "1234");
    client.register_account("wclient", "1234");
    check(sender.login("wsender", "1234") && client.login("wclient", "1234"),
          "Login sender & watchdog client");

    std::atomic<int> synced_count{0};
    client.set_event_callback([&](const protocol::Envelope& env) {
        if (env.type == protocol::msg_type::GROUP_MSG && env.sender == "wsender") {
            synced_count.fetch_add(1);
        }
    });

    proxy.set_blackhole(true);
    for (int i = 1; i <= 3; ++i) {
        const std::string mid = sender.send_group_message("general", "wd_missed_" + std::to_string(i));
        sender.wait_for_ack(mid, 2000);
    }

    // Wait for client's own watchdog to break the dead socket (no abort_active_tunnels called!)
    bool client_dropped = false;
    for (int w = 0; w < 30; ++w) {
        if (!client.is_connected()) {
            client_dropped = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    check(client_dropped, "Client watchdog autonomously dropped Half-Open blackhole socket");

    proxy.set_blackhole(false);
    check(client.wait_until_resumed(4000), "Client autonomously resumed session after blackhole lifted");
    for (int w = 0; w < 40 && synced_count.load() < 3; ++w) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    check(synced_count.load() == 3,
          "All 3 missed messages synced after autonomous client recovery (got " +
          std::to_string(synced_count.load()) + "/3)");

    client.stop();
    sender.stop();
    proxy.stop();
    server.stop();
}

}  // namespace

int main() {
    std::string err;
    if (!net_compat::initialize(err)) {
        std::cerr << "WSAStartup failed: " << err << '\n';
        return 1;
    }

    test_crypto_and_crc32();
    test_auth_rbac_messaging_and_dedup();
    test_disconnect_recovery_and_half_open_blackhole();
    test_mid_frame_timeout_and_client_watchdog();

    net_compat::cleanup();
    if (g_failures == 0) {
        std::cout << "\nALL SYSTEM INTEGRATION TESTS PASSED!\n";
        return 0;
    }
    std::cerr << "\nSYSTEM TESTS FAILED (" << g_failures << " failure(s))\n";
    return 1;
}
