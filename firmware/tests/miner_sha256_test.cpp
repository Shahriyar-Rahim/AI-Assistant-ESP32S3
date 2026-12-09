#include "miner_sha256.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>

namespace {

std::array<uint8_t, 32> digest(const char* input, size_t length) {
    std::array<uint8_t, 32> result{};
    MinerSha256::sha256(reinterpret_cast<const uint8_t*>(input), length, result.data());
    return result;
}

void check_header_midstate() {
    std::array<uint8_t, 80> header{};
    for (size_t i = 0; i < header.size(); ++i) {
        header[i] = static_cast<uint8_t>(i * 29 + 7);
    }

    MinerSha256::Midstate midstate{};
    MinerSha256::make_midstate(header.data(), midstate);
    for (uint32_t nonce = 0; nonce < 8; ++nonce) {
        header[76] = static_cast<uint8_t>(nonce);
        header[77] = static_cast<uint8_t>(nonce >> 8);
        header[78] = static_cast<uint8_t>(nonce >> 16);
        header[79] = static_cast<uint8_t>(nonce >> 24);
        std::array<uint8_t, 32> expected{};
        std::array<uint8_t, 32> actual{};
        MinerSha256::sha256d(header.data(), header.size(), expected.data());
        MinerSha256::sha256d_from_midstate(midstate, header.data() + 64, actual.data());
        assert(actual == expected);
    }
}

} // namespace

int main() {
    static constexpr uint8_t expected[] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
        0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
        0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
    };
    const auto actual = digest("abc", 3);
    assert(std::memcmp(actual.data(), expected, sizeof(expected)) == 0);
    check_header_midstate();
}
