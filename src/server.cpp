#include "net_compat.hpp"
#include "server_engine.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {
std::atomic<bool> g_stop_requested{false};

void signal_handler(int) {
    g_stop_requested.store(true);
}

void print_usage() {
    std::cout
        << "Usage: server.exe [options]\n"
        << "  --config <path>       Path to server JSON config (default: configs/server.json)\n"
        << "  --host <ip>           Bind IPv4 address (default: 0.0.0.0)\n"
        << "  --port <port>         Bind TCP port (default: 9000)\n"
        << "  --nodelay <0|1>       Enable/disable TCP_NODELAY (default: 1)\n"
        << "  --hb-interval <ms>    Heartbeat PING interval in ms (default: 5000)\n"
        << "  --hb-timeout <ms>     Heartbeat timeout in ms (default: 15000)\n"
        << "  --grace-ms <ms>       Session reconnect grace period in ms (default: 60000)\n"
        << "  --data-dir <dir>      Persistence folder (default: data)\n"
        << "  --in-memory           Disable disk writes (ephemeral run)\n"
        << "  --quiet               Suppress verbose console logs\n";
}
}  // namespace

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    std::string config_path = "configs/server.json";
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--config") {
            config_path = argv[i + 1];
        }
    }

    server_engine::ServerConfig cfg =
        server_engine::ServerConfig::from_json_file(config_path);

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--config" && i + 1 < argc) {
            ++i;
        } else if (arg == "--host" && i + 1 < argc) {
            cfg.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            cfg.port = static_cast<std::uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--nodelay" && i + 1 < argc) {
            cfg.tcp_nodelay = (std::stoi(argv[++i]) != 0);
        } else if (arg == "--hb-interval" && i + 1 < argc) {
            cfg.heartbeat_interval_ms = std::stoll(argv[++i]);
        } else if (arg == "--hb-timeout" && i + 1 < argc) {
            cfg.heartbeat_timeout_ms = std::stoll(argv[++i]);
        } else if (arg == "--grace-ms" && i + 1 < argc) {
            cfg.reconnect_grace_ms = std::stoll(argv[++i]);
        } else if (arg == "--data-dir" && i + 1 < argc) {
            cfg.data_dir = argv[++i];
        } else if (arg == "--in-memory") {
            cfg.persist_to_disk = false;
        } else if (arg == "--quiet") {
            cfg.verbose = false;
        }
    }

    std::string net_err;
    if (!net_compat::initialize(net_err)) {
        std::cerr << "Network init error: " << net_err << '\n';
        return 1;
    }

    server_engine::ChatServerEngine engine(cfg);
    std::string start_err;
    if (!engine.start(&start_err)) {
        std::cerr << "Failed to start server: " << start_err << '\n';
        net_compat::cleanup();
        return 1;
    }

    std::cout << "Press Ctrl+C to stop the server cleanly.\n";
    while (!g_stop_requested.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::cout << "\nShutting down server...\n";
    engine.stop();
    const auto st = engine.stats();
    std::cout << "Final Stats: accepted=" << st.accepted_connections
              << ", frames_in=" << st.frames_in
              << ", frames_out=" << st.frames_out
              << ", resumed_sessions=" << st.resumed_sessions
              << ", half_open_timeouts=" << st.half_open_timeouts
              << ", deduplicated_retries=" << st.deduplicated_retries << '\n';

    net_compat::cleanup();
    return 0;
}
