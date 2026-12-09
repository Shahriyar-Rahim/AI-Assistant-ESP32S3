#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace MinerSha256 {

using State = std::array<uint32_t, 8>;

struct Midstate {
    State words{};
};

inline constexpr State INITIAL_STATE = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
};

inline constexpr std::array<uint32_t, 64> ROUND_CONSTANTS = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

inline uint32_t rotate_right(uint32_t value, uint32_t count) {
    return (value >> count) | (value << (32 - count));
}

inline uint32_t load_be32(const uint8_t* bytes) {
    return (static_cast<uint32_t>(bytes[0]) << 24) |
           (static_cast<uint32_t>(bytes[1]) << 16) |
           (static_cast<uint32_t>(bytes[2]) << 8) |
           static_cast<uint32_t>(bytes[3]);
}

inline void store_be32(uint32_t value, uint8_t* bytes) {
    bytes[0] = static_cast<uint8_t>(value >> 24);
    bytes[1] = static_cast<uint8_t>(value >> 16);
    bytes[2] = static_cast<uint8_t>(value >> 8);
    bytes[3] = static_cast<uint8_t>(value);
}

inline void compress(State& state, const uint8_t block[64]) {
    std::array<uint32_t, 64> schedule{};
    for (size_t i = 0; i < 16; ++i) {
        schedule[i] = load_be32(block + i * 4);
    }
    for (size_t i = 16; i < schedule.size(); ++i) {
        const uint32_t s0 = rotate_right(schedule[i - 15], 7) ^
                            rotate_right(schedule[i - 15], 18) ^ (schedule[i - 15] >> 3);
        const uint32_t s1 = rotate_right(schedule[i - 2], 17) ^
                            rotate_right(schedule[i - 2], 19) ^ (schedule[i - 2] >> 10);
        schedule[i] = schedule[i - 16] + s0 + schedule[i - 7] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (size_t i = 0; i < schedule.size(); ++i) {
        const uint32_t sum1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25);
        const uint32_t choose = (e & f) ^ (~e & g);
        const uint32_t temp1 = h + sum1 + choose + ROUND_CONSTANTS[i] + schedule[i];
        const uint32_t sum0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22);
        const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = sum0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

inline void write_digest(const State& state, uint8_t output[32]) {
    for (size_t i = 0; i < state.size(); ++i) {
        store_be32(state[i], output + i * 4);
    }
}

inline void sha256(const uint8_t* input, size_t length, uint8_t output[32]) {
    State state = INITIAL_STATE;
    size_t offset = 0;
    while (length - offset >= 64) {
        compress(state, input + offset);
        offset += 64;
    }

    std::array<uint8_t, 128> tail{};
    const size_t remaining = length - offset;
    for (size_t i = 0; i < remaining; ++i) {
        tail[i] = input[offset + i];
    }
    tail[remaining] = 0x80;
    const size_t padded_size = remaining < 56 ? 64 : 128;
    const uint64_t bit_length = static_cast<uint64_t>(length) * 8;
    for (size_t i = 0; i < 8; ++i) {
        tail[padded_size - 1 - i] = static_cast<uint8_t>(bit_length >> (i * 8));
    }
    compress(state, tail.data());
    if (padded_size == 128) {
        compress(state, tail.data() + 64);
    }
    write_digest(state, output);
}

inline void sha256d(const uint8_t* input, size_t length, uint8_t output[32]) {
    std::array<uint8_t, 32> first{};
    sha256(input, length, first.data());
    sha256(first.data(), first.size(), output);
}

inline void make_midstate(const uint8_t first_block[64], Midstate& midstate) {
    midstate.words = INITIAL_STATE;
    compress(midstate.words, first_block);
}

inline void sha256d_from_midstate(
    const Midstate& midstate,
    const uint8_t header_tail[16],
    uint8_t output[32]) {
    State first_state = midstate.words;
    std::array<uint8_t, 64> block{};
    for (size_t i = 0; i < 16; ++i) {
        block[i] = header_tail[i];
    }
    block[16] = 0x80;
    block[62] = 0x02;
    block[63] = 0x80;
    compress(first_state, block.data());

    State second_state = INITIAL_STATE;
    block.fill(0);
    write_digest(first_state, block.data());
    block[32] = 0x80;
    block[62] = 0x01;
    block[63] = 0x00;
    compress(second_state, block.data());
    write_digest(second_state, output);
}

} // namespace MinerSha256
