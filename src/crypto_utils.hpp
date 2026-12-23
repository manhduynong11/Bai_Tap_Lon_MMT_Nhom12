#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>

namespace crypto_utils {

class Sha256 {
public:
    Sha256() { reset(); }

    void reset() {
        state_[0] = 0x6a09e667U;
        state_[1] = 0xbb67ae85U;
        state_[2] = 0x3c6ef372U;
        state_[3] = 0xa54ff53aU;
        state_[4] = 0x510e527fU;
        state_[5] = 0x9b05688cU;
        state_[6] = 0x1f83d9abU;
        state_[7] = 0x5be0cd19U;
        bit_len_ = 0;
        buf_len_ = 0;
    }

    void update(const void* data, std::size_t len) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < len; ++i) {
            buffer_[buf_len_++] = bytes[i];
            if (buf_len_ == 64) {
                transform(buffer_.data());
                bit_len_ += 512;
                buf_len_ = 0;
            }
        }
    }

    void update(const std::string& s) {
        update(s.data(), s.size());
    }

    std::array<std::uint8_t, 32> digest() {
        std::uint64_t total_bits = bit_len_ + static_cast<std::uint64_t>(buf_len_) * 8ULL;
        buffer_[buf_len_++] = 0x80U;
        if (buf_len_ > 56) {
            while (buf_len_ < 64) {
                buffer_[buf_len_++] = 0x00U;
            }
            transform(buffer_.data());
            buf_len_ = 0;
        }
        while (buf_len_ < 56) {
            buffer_[buf_len_++] = 0x00U;
        }
        for (int i = 7; i >= 0; --i) {
            buffer_[buf_len_++] = static_cast<std::uint8_t>((total_bits >> (i * 8)) & 0xFFU);
        }
        transform(buffer_.data());

        std::array<std::uint8_t, 32> out{};
        for (std::size_t i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<std::uint8_t>((state_[i] >> 24) & 0xFFU);
            out[i * 4 + 1] = static_cast<std::uint8_t>((state_[i] >> 16) & 0xFFU);
            out[i * 4 + 2] = static_cast<std::uint8_t>((state_[i] >> 8) & 0xFFU);
            out[i * 4 + 3] = static_cast<std::uint8_t>(state_[i] & 0xFFU);
        }
        return out;
    }

private:
    static constexpr std::uint32_t rotr(std::uint32_t x, std::uint32_t n) {
        return (x >> n) | (x << (32U - n));
    }

    void transform(const std::uint8_t block[64]) {
        static constexpr std::uint32_t k[64] = {
            0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
            0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
            0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
            0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
            0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
            0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
            0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
            0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
            0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
            0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
            0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
            0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
            0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
            0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
            0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
            0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
        };

        std::uint32_t w[64]{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(block[i * 4 + 0]) << 24) |
                   (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
                   (static_cast<std::uint32_t>(block[i * 4 + 3]));
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        std::uint32_t a = state_[0];
        std::uint32_t b = state_[1];
        std::uint32_t c = state_[2];
        std::uint32_t d = state_[3];
        std::uint32_t e = state_[4];
        std::uint32_t f = state_[5];
        std::uint32_t g = state_[6];
        std::uint32_t h = state_[7];

        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = h + S1 + ch + k[i] + w[i];
            const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = S0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
    }

    std::uint32_t state_[8]{};
    std::uint64_t bit_len_ = 0;
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buf_len_ = 0;
};

inline std::string bytes_to_hex(const std::uint8_t* data, std::size_t len) {
    static constexpr char hex_chars[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (std::size_t i = 0; i < len; ++i) {
        out[i * 2 + 0] = hex_chars[(data[i] >> 4) & 0x0FU];
        out[i * 2 + 1] = hex_chars[data[i] & 0x0FU];
    }
    return out;
}

inline std::string sha256_hex(const std::string& input) {
    Sha256 sha;
    sha.update(input);
    const auto digest = sha.digest();
    return bytes_to_hex(digest.data(), digest.size());
}

inline std::string random_hex(std::size_t num_bytes) {
    thread_local std::mt19937_64 rng([]() {
        std::random_device rd;
        const auto now_ns = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        const auto tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
        std::seed_seq seq{
            rd(), rd(), rd(), rd(),
            static_cast<unsigned int>(now_ns & 0xFFFFFFFFULL),
            static_cast<unsigned int>((now_ns >> 32) & 0xFFFFFFFFULL),
            static_cast<unsigned int>(tid & 0xFFFFFFFFULL)
        };
        return std::mt19937_64(seq);
    }());

    std::string bytes(num_bytes, '\0');
    std::uniform_int_distribution<int> dist(0, 255);
    for (std::size_t i = 0; i < num_bytes; ++i) {
        bytes[i] = static_cast<char>(dist(rng));
    }
    return bytes_to_hex(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
}

inline std::string hash_password(const std::string& password,
                                 const std::string& salt_hex,
                                 int iterations = 10000) {
    if (iterations < 1) {
        iterations = 1;
    }
    Sha256 sha;
    sha.update(salt_hex);
    sha.update(":");
    sha.update(password);
    auto acc = sha.digest();

    for (int i = 1; i < iterations; ++i) {
        sha.reset();
        sha.update(acc.data(), acc.size());
        sha.update(password);
        sha.update(salt_hex);
        acc = sha.digest();
    }
    return bytes_to_hex(acc.data(), acc.size());
}

inline bool constant_time_equals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

}  // namespace crypto_utils
