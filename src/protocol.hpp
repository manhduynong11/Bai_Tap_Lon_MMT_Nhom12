#pragma once

#include "json.hpp"
#include "net_compat.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace protocol {

constexpr std::uint32_t max_frame_size = 1024U * 1024U;
constexpr int protocol_version = 1;

enum class ReceiveStatus {
    Ok,
    CleanEof,
    Timeout,
    Error
};

namespace msg_type {
constexpr const char* REGISTER       = "REGISTER";
constexpr const char* LOGIN          = "LOGIN";
constexpr const char* AUTH_OK        = "AUTH_OK";
constexpr const char* LOGOUT         = "LOGOUT";
constexpr const char* SESSION_RESUME = "SESSION_RESUME";
constexpr const char* RESUME_OK      = "RESUME_OK";

constexpr const char* PING           = "PING";
constexpr const char* PONG           = "PONG";

constexpr const char* ROOM_CREATE    = "ROOM_CREATE";
constexpr const char* ROOM_JOIN      = "ROOM_JOIN";
constexpr const char* ROOM_LEAVE     = "ROOM_LEAVE";
constexpr const char* ROOM_LIST      = "ROOM_LIST";
constexpr const char* ROOM_ADMIN     = "ROOM_ADMIN";
constexpr const char* USER_LIST      = "USER_LIST";
constexpr const char* PRESENCE_EVENT = "PRESENCE_EVENT";

constexpr const char* GROUP_MSG      = "GROUP_MSG";
constexpr const char* DM_MSG         = "DM_MSG";
constexpr const char* SERVER_ACK     = "SERVER_ACK";
constexpr const char* SYNC_BATCH     = "SYNC_BATCH";
constexpr const char* SYSTEM_NOTICE  = "SYSTEM_NOTICE";
constexpr const char* ERROR_MSG      = "ERROR";
}  // namespace msg_type

namespace err_code {
constexpr int BAD_REQUEST   = 400;
constexpr int UNAUTHORIZED  = 401;
constexpr int FORBIDDEN     = 403;
constexpr int NOT_FOUND     = 404;
constexpr int CONFLICT      = 409;
constexpr int QUEUE_FULL    = 429;
constexpr int INTERNAL_ERR  = 500;
}  // namespace err_code

inline std::int64_t now_epoch_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(
        system_clock::now().time_since_epoch()).count();
}

inline std::int64_t steady_now_us() {
    using namespace std::chrono;
    static const auto base = steady_clock::now();
    return duration_cast<microseconds>(steady_clock::now() - base).count();
}

inline std::int64_t steady_now_ms() {
    return steady_now_us() / 1000;
}

inline std::uint32_t crc32_bytes(const void* data, std::size_t length) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= static_cast<std::uint32_t>(bytes[i]);
        for (int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask = -(crc & 1U);
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

inline std::string crc32_hex(const std::string& text) {
    const std::uint32_t crc = crc32_bytes(text.data(), text.size());
    char buf[9] = {0};
    std::snprintf(buf, sizeof(buf), "%08x", crc);
    return std::string(buf);
}

inline bool send_all(net_compat::Socket socket, const void* data,
                     std::size_t size, std::string* error = nullptr) {
    const char* bytes = static_cast<const char*>(data);
    std::size_t sent = 0;

    while (sent < size) {
        const std::int64_t result =
            net_compat::socket_send(socket, bytes + sent, size - sent);
        if (result > 0) {
            sent += static_cast<std::size_t>(result);
            continue;
        }
        if (result == 0) {
            if (error != nullptr) {
                *error = "socket closed while sending";
            }
            return false;
        }

        const int socket_error = net_compat::last_socket_error();
        if (net_compat::is_interrupted(socket_error)) {
            continue;
        }
        if (error != nullptr) {
            *error = net_compat::socket_error_message("send", socket_error);
        }
        return false;
    }
    return true;
}

inline ReceiveStatus recv_all(net_compat::Socket socket, void* data,
                              std::size_t size, std::string* error = nullptr,
                              bool allow_clean_eof = false) {
    char* bytes = static_cast<char*>(data);
    std::size_t received = 0;
    std::int64_t stall_start_ms = -1;
    constexpr std::int64_t max_mid_frame_stall_ms = 5000;

    while (received < size) {
        const std::int64_t result =
            net_compat::socket_recv(socket, bytes + received, size - received);
        if (result > 0) {
            received += static_cast<std::size_t>(result);
            stall_start_ms = -1;
            continue;
        }
        if (result == 0) {
            if (received == 0 && allow_clean_eof) {
                return ReceiveStatus::CleanEof;
            }
            if (error != nullptr) {
                *error = "connection closed before all requested bytes arrived";
            }
            return ReceiveStatus::Error;
        }

        const int socket_error = net_compat::last_socket_error();
        if (net_compat::is_interrupted(socket_error)) {
            continue;
        }
        if (net_compat::is_timeout(socket_error)) {
            if (received == 0 && allow_clean_eof) {
                return ReceiveStatus::Timeout;
            }
            const std::int64_t now_ms = steady_now_ms();
            if (stall_start_ms < 0) {
                stall_start_ms = now_ms;
            }
            if ((now_ms - stall_start_ms) < max_mid_frame_stall_ms) {
                continue;
            }
            if (error != nullptr) {
                *error = "socket timeout mid-frame";
            }
            return ReceiveStatus::Error;
        }
        if (error != nullptr) {
            *error = net_compat::socket_error_message("recv", socket_error);
        }
        return ReceiveStatus::Error;
    }
    return ReceiveStatus::Ok;
}

inline bool send_frame(net_compat::Socket socket, const std::string& payload,
                       std::string* error = nullptr) {
    if (payload.empty() || payload.size() > max_frame_size) {
        if (error != nullptr) {
            *error = "frame payload size must be between 1 byte and 1 MiB";
        }
        return false;
    }

    const std::uint32_t network_length =
        htonl(static_cast<std::uint32_t>(payload.size()));
    std::string frame(sizeof(network_length) + payload.size(), '\0');
    std::memcpy(&frame[0], &network_length, sizeof(network_length));
    std::memcpy(&frame[sizeof(network_length)], payload.data(), payload.size());
    return send_all(socket, frame.data(), frame.size(), error);
}

inline ReceiveStatus recv_frame(net_compat::Socket socket, std::string& payload,
                                std::string* error = nullptr) {
    std::uint32_t network_length = 0;
    const ReceiveStatus header_status =
        recv_all(socket, &network_length, sizeof(network_length), error, true);
    if (header_status != ReceiveStatus::Ok) {
        return header_status;
    }

    const std::uint32_t payload_length = ntohl(network_length);
    if (payload_length == 0 || payload_length > max_frame_size) {
        if (error != nullptr) {
            *error = "received frame size is outside the 1-byte to 1-MiB limit";
        }
        return ReceiveStatus::Error;
    }

    std::string received_payload(payload_length, '\0');
    const ReceiveStatus payload_status =
        recv_all(socket, &received_payload[0], payload_length, error);
    if (payload_status != ReceiveStatus::Ok) {
        return ReceiveStatus::Error;
    }

    payload.swap(received_payload);
    return ReceiveStatus::Ok;
}

struct Envelope {
    int v = protocol_version;
    std::string type;
    std::string msg_id;
    std::uint64_t seq = 0;
    std::int64_t timestamp_ms = 0;
    std::string sender;
    std::string target;
    std::string payload;
    nlohmann::json meta = nlohmann::json::object();

    nlohmann::json to_json(bool attach_crc = true) const {
        nlohmann::json m = meta.is_object() ? meta : nlohmann::json::object();
        if (attach_crc && !payload.empty()) {
            m["crc32"] = crc32_hex(payload);
        }
        return nlohmann::json{
            {"v", v},
            {"type", type},
            {"msg_id", msg_id},
            {"seq", seq},
            {"timestamp_ms", timestamp_ms != 0 ? timestamp_ms : now_epoch_ms()},
            {"sender", sender},
            {"target", target},
            {"payload", payload},
            {"meta", std::move(m)}
        };
    }

    std::string serialize(bool attach_crc = true) const {
        return to_json(attach_crc).dump();
    }

    static bool from_json(const nlohmann::json& j, Envelope& out,
                          std::string* error = nullptr, bool verify_crc = true) {
        if (!j.is_object()) {
            if (error != nullptr) *error = "envelope must be a JSON object";
            return false;
        }
        if (!j.contains("type") || !j["type"].is_string()) {
            if (error != nullptr) *error = "envelope missing string 'type'";
            return false;
        }

        out.v = j.value("v", protocol_version);
        out.type = j.value("type", std::string{});
        out.msg_id = j.value("msg_id", std::string{});
        out.seq = j.value("seq", static_cast<std::uint64_t>(0));
        out.timestamp_ms = j.value("timestamp_ms", static_cast<std::int64_t>(0));
        out.sender = j.value("sender", std::string{});
        out.target = j.value("target", std::string{});
        out.payload = j.value("payload", std::string{});
        if (j.contains("meta") && j["meta"].is_object()) {
            out.meta = j["meta"];
        } else {
            out.meta = nlohmann::json::object();
        }

        if (verify_crc && out.meta.contains("crc32") && out.meta["crc32"].is_string()) {
            const std::string claimed = out.meta["crc32"].get<std::string>();
            const std::string actual = crc32_hex(out.payload);
            if (claimed != actual) {
                if (error != nullptr) {
                    *error = "CRC32 mismatch (expected " + claimed + ", got " + actual + ")";
                }
                return false;
            }
        }
        return true;
    }

    static bool from_string(const std::string& raw, Envelope& out,
                            std::string* error = nullptr, bool verify_crc = true) {
        nlohmann::json j = nlohmann::json::parse(raw, nullptr, false);
        if (j.is_discarded()) {
            if (error != nullptr) *error = "invalid UTF-8 JSON frame";
            return false;
        }
        return from_json(j, out, error, verify_crc);
    }
};

inline Envelope make_error_envelope(int code, const std::string& message,
                                    const std::string& ref_msg_id = "") {
    Envelope env;
    env.type = msg_type::ERROR_MSG;
    env.msg_id = ref_msg_id;
    env.sender = "SERVER";
    env.payload = message;
    env.timestamp_ms = now_epoch_ms();
    env.meta = nlohmann::json{{"code", code}};
    return env;
}

}  // namespace protocol
