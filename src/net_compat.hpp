#pragma once

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace net_compat {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket invalid_socket = INVALID_SOCKET;

inline bool initialize(std::string& error) {
    WSADATA data{};
    const int result = WSAStartup(MAKEWORD(2, 2), &data);
    if (result != 0) {
        error = "WSAStartup failed (code " + std::to_string(result) + ")";
        return false;
    }
    return true;
}

inline void cleanup() {
    WSACleanup();
}

inline void close_socket(Socket socket) {
    if (socket != invalid_socket) {
        closesocket(socket);
    }
}

inline bool shutdown_send(Socket socket) {
    return shutdown(socket, SD_SEND) == 0;
}

inline bool shutdown_both(Socket socket) {
    if (socket == invalid_socket) {
        return false;
    }
    return shutdown(socket, SD_BOTH) == 0;
}

inline int last_socket_error() {
    return WSAGetLastError();
}

inline bool is_interrupted(int error) {
    return error == WSAEINTR;
}

inline bool is_timeout(int error) {
    return error == WSAETIMEDOUT || error == WSAEWOULDBLOCK;
}

inline std::int64_t socket_send(Socket socket, const char* data, std::size_t size) {
    const int chunk_size = size > static_cast<std::size_t>(INT_MAX)
        ? INT_MAX
        : static_cast<int>(size);
    return static_cast<std::int64_t>(send(socket, data, chunk_size, 0));
}

inline std::int64_t socket_recv(Socket socket, char* data, std::size_t size) {
    const int chunk_size = size > static_cast<std::size_t>(INT_MAX)
        ? INT_MAX
        : static_cast<int>(size);
    return static_cast<std::int64_t>(recv(socket, data, chunk_size, 0));
}

inline bool set_recv_timeout_ms(Socket socket, std::uint32_t timeout_ms) {
    DWORD val = static_cast<DWORD>(timeout_ms);
    return setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
                      reinterpret_cast<const char*>(&val), sizeof(val)) == 0;
}

inline bool set_send_timeout_ms(Socket socket, std::uint32_t timeout_ms) {
    DWORD val = static_cast<DWORD>(timeout_ms);
    return setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO,
                      reinterpret_cast<const char*>(&val), sizeof(val)) == 0;
}
#else
using Socket = int;
constexpr Socket invalid_socket = -1;

inline bool initialize(std::string&) {
    return true;
}

inline void cleanup() {}

inline void close_socket(Socket socket) {
    if (socket != invalid_socket) {
        close(socket);
    }
}

inline bool shutdown_send(Socket socket) {
    return shutdown(socket, SHUT_WR) == 0;
}

inline bool shutdown_both(Socket socket) {
    if (socket == invalid_socket) {
        return false;
    }
    return shutdown(socket, SHUT_RDWR) == 0;
}

inline int last_socket_error() {
    return errno;
}

inline bool is_interrupted(int error) {
    return error == EINTR;
}

inline bool is_timeout(int error) {
    return error == EAGAIN || error == EWOULDBLOCK || error == ETIMEDOUT;
}

inline std::int64_t socket_send(Socket socket, const char* data, std::size_t size) {
#ifdef MSG_NOSIGNAL
    constexpr int send_flags = MSG_NOSIGNAL;
#else
    constexpr int send_flags = 0;
#endif
    return static_cast<std::int64_t>(send(socket, data, size, send_flags));
}

inline std::int64_t socket_recv(Socket socket, char* data, std::size_t size) {
    return static_cast<std::int64_t>(recv(socket, data, size, 0));
}

inline bool set_recv_timeout_ms(Socket socket, std::uint32_t timeout_ms) {
    timeval tv{};
    tv.tv_sec = static_cast<long>(timeout_ms / 1000U);
    tv.tv_usec = static_cast<long>((timeout_ms % 1000U) * 1000U);
    return setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
}

inline bool set_send_timeout_ms(Socket socket, std::uint32_t timeout_ms) {
    timeval tv{};
    tv.tv_sec = static_cast<long>(timeout_ms / 1000U);
    tv.tv_usec = static_cast<long>((timeout_ms % 1000U) * 1000U);
    return setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
}
#endif

inline std::string socket_error_message(const char* operation, int error) {
    return std::string(operation) + " failed (socket error " +
        std::to_string(error) + ")";
}

inline bool set_tcp_nodelay(Socket socket, bool enabled, std::string* error = nullptr) {
    int flag = enabled ? 1 : 0;
    if (setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&flag), sizeof(flag)) != 0) {
        if (error != nullptr) {
            *error = socket_error_message("setsockopt(TCP_NODELAY)", last_socket_error());
        }
        return false;
    }
    return true;
}

inline bool set_keepalive(Socket socket, bool enabled) {
    int flag = enabled ? 1 : 0;
    return setsockopt(socket, SOL_SOCKET, SO_KEEPALIVE,
                      reinterpret_cast<const char*>(&flag), sizeof(flag)) == 0;
}

inline bool set_reuse_addr(Socket socket, bool enabled) {
#ifdef _WIN32
    // On Windows, avoid SO_REUSEADDR port hijacking; use SO_EXCLUSIVEADDRUSE when enabled is false
    (void)socket;
    (void)enabled;
    return true;
#else
    int flag = enabled ? 1 : 0;
    return setsockopt(socket, SOL_SOCKET, SO_REUSEADDR,
                      reinterpret_cast<const char*>(&flag), sizeof(flag)) == 0;
#endif
}

inline bool set_abortive_close(Socket socket) {
    linger lg{};
    lg.l_onoff = 1;
    lg.l_linger = 0;
    return setsockopt(socket, SOL_SOCKET, SO_LINGER,
                      reinterpret_cast<const char*>(&lg), sizeof(lg)) == 0;
}

inline bool resolve_ipv4(const std::string& host, std::uint16_t port,
                         sockaddr_in& out_addr, std::string* error = nullptr) {
    std::memset(&out_addr, 0, sizeof(out_addr));
    out_addr.sin_family = AF_INET;
    out_addr.sin_port = htons(port);

    if (host.empty() || host == "0.0.0.0" || host == "*") {
        out_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        return true;
    }
    if (host == "localhost") {
        out_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return true;
    }
    if (inet_pton(AF_INET, host.c_str(), &out_addr.sin_addr) == 1) {
        return true;
    }

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const int rc = getaddrinfo(host.c_str(), nullptr, &hints, &res);
    if (rc != 0 || res == nullptr) {
        if (error != nullptr) {
            *error = "cannot resolve IPv4 host '" + host + "'";
        }
        return false;
    }
    const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
    out_addr.sin_addr = ipv4->sin_addr;
    freeaddrinfo(res);
    return true;
}

inline std::uint16_t local_port(Socket socket) {
    sockaddr_in addr{};
#ifdef _WIN32
    int len = sizeof(addr);
#else
    socklen_t len = sizeof(addr);
#endif
    if (getsockname(socket, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        return 0;
    }
    return ntohs(addr.sin_port);
}

inline std::string peer_address_string(Socket socket) {
    sockaddr_in addr{};
#ifdef _WIN32
    int len = sizeof(addr);
#else
    socklen_t len = sizeof(addr);
#endif
    if (getpeername(socket, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        return "unknown";
    }
    char ip_buf[INET_ADDRSTRLEN] = {0};
    if (inet_ntop(AF_INET, &addr.sin_addr, ip_buf, sizeof(ip_buf)) == nullptr) {
        return "unknown";
    }
    return std::string(ip_buf) + ":" + std::to_string(ntohs(addr.sin_port));
}

class ScopedHighResTimer {
public:
    explicit ScopedHighResTimer(unsigned int period_ms = 1)
#ifdef _WIN32
        : period_ms_(period_ms)
#endif
    {
#ifdef _WIN32
        winmm_module_ = LoadLibraryA("winmm.dll");
        if (winmm_module_ != nullptr) {
            using TimePeriodFn = UINT(WINAPI*)(UINT);
            void* raw_begin = reinterpret_cast<void*>(
                GetProcAddress(winmm_module_, "timeBeginPeriod"));
            end_fn_ = reinterpret_cast<void*>(
                GetProcAddress(winmm_module_, "timeEndPeriod"));
            if (raw_begin != nullptr && end_fn_ != nullptr) {
                auto begin_fn = reinterpret_cast<TimePeriodFn>(raw_begin);
                if (begin_fn(period_ms_) == 0) {
                    active_ = true;
                }
            }
        }
#else
        (void)period_ms;
#endif
    }

    ~ScopedHighResTimer() {
#ifdef _WIN32
        if (active_ && end_fn_ != nullptr) {
            using TimePeriodFn = UINT(WINAPI*)(UINT);
            auto end_fn = reinterpret_cast<TimePeriodFn>(end_fn_);
            end_fn(period_ms_);
        }
        if (winmm_module_ != nullptr) {
            FreeLibrary(winmm_module_);
        }
#endif
    }

    ScopedHighResTimer(const ScopedHighResTimer&) = delete;
    ScopedHighResTimer& operator=(const ScopedHighResTimer&) = delete;

private:
#ifdef _WIN32
    unsigned int period_ms_ = 1;
    HMODULE winmm_module_ = nullptr;
    void* end_fn_ = nullptr;
    bool active_ = false;
#endif
};

}  // namespace net_compat
