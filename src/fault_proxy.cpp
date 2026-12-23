#include "fault_proxy.hpp"
#include "net_compat.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <string>
#include <thread>

namespace {
std::atomic<bool> g_stop{false};
void on_sig(int) { g_stop.store(true); }
}  // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);
    net_compat::ScopedHighResTimer timer_guard;

    fault_proxy::ProxyConfig cfg;
    cfg.listen_host = "0.0.0.0";
    cfg.listen_port = 9100;
    cfg.target_host = "127.0.0.1";
    cfg.target_port = 9000;

    bool start_blackhole = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--listen-host" && i + 1 < argc) cfg.listen_host = argv[++i];
        else if (a == "--listen-port" && i + 1 < argc) cfg.listen_port = static_cast<std::uint16_t>(std::stoi(argv[++i]));
        else if (a == "--target-host" && i + 1 < argc) cfg.target_host = argv[++i];
        else if (a == "--target-port" && i + 1 < argc) cfg.target_port = static_cast<std::uint16_t>(std::stoi(argv[++i]));
        else if (a == "--delay-ms" && i + 1 < argc) cfg.one_way_delay_ms = std::stoi(argv[++i]);
        else if (a == "--jitter-ms" && i + 1 < argc) cfg.jitter_ms = std::stoi(argv[++i]);
        else if (a == "--drop-prob" && i + 1 < argc) cfg.chunk_drop_conn_prob = std::stod(argv[++i]);
        else if (a == "--seed" && i + 1 < argc) cfg.seed = static_cast<unsigned int>(std::stoul(argv[++i]));
        else if (a == "--blackhole") start_blackhole = true;
        else if (a == "--help" || a == "-h") {
            std::cout << "Usage: fault_proxy.exe [--listen-port 9100] [--target-host 127.0.0.1] "
                      << "[--target-port 9000] [--delay-ms 50] [--jitter-ms 10] "
                      << "[--drop-prob 0.05] [--blackhole]\n";
            return 0;
        }
    }

    std::string err;
    if (!net_compat::initialize(err)) {
        std::cerr << "Network init error: " << err << '\n';
        return 1;
    }

    fault_proxy::TcpFaultProxy proxy(cfg);
    proxy.set_blackhole(start_blackhole);
    if (!proxy.start(&err)) {
        std::cerr << "Proxy start failed: " << err << '\n';
        net_compat::cleanup();
        return 1;
    }

    std::cout << "[FAULT_PROXY] Listening on " << cfg.listen_host << ":" << proxy.bound_port()
              << " -> forwarding to " << cfg.target_host << ":" << cfg.target_port
              << " (delay=" << cfg.one_way_delay_ms << "ms, jitter=" << cfg.jitter_ms
              << "ms, drop_prob=" << cfg.chunk_drop_conn_prob << ")\n"
              << "Interactive keys: 'b' + Enter = toggle blackhole, 'r' + Enter = abort 1 tunnel, 'q' + Enter = quit\n";

    std::thread console_thread([&]() {
        std::string cmd;
        while (!g_stop.load() && std::getline(std::cin, cmd)) {
            if (cmd == "b") {
                start_blackhole = !start_blackhole;
                proxy.set_blackhole(start_blackhole);
                std::cout << "[FAULT_PROXY] Blackhole = " << (start_blackhole ? "ON" : "OFF") << '\n';
            } else if (cmd == "r") {
                const auto n = proxy.abort_active_tunnels(1);
                std::cout << "[FAULT_PROXY] Sent TCP RST to " << n << " active tunnel(s)\n";
            } else if (cmd == "q") {
                g_stop.store(true);
                break;
            }
        }
    });
    console_thread.detach();

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    proxy.stop();
    net_compat::cleanup();
    return 0;
}
