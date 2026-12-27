#include <array>
#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include "../src/ed25519.hpp"
#include "../src/sha256.hpp"

using namespace progress;

namespace {
std::array<uint8_t, 32> parse32(std::string_view h) {
    std::array<uint8_t, 32> out{};
    bool ok = hexToBytes(h, out.data(), 32);
    assert(ok);
    return out;
}
std::array<uint8_t, 64> parse64(std::string_view h) {
    std::array<uint8_t, 64> out{};
    bool ok = hexToBytes(h, out.data(), 64);
    assert(ok);
    return out;
}
std::vector<uint8_t> parseVar(std::string_view h) {
    std::vector<uint8_t> out(h.size() / 2);
    bool ok = hexToBytes(h, out.data(), out.size());
    assert(ok);
    return out;
}
}

int main() {
    // 1. SHA-256 sanity vector ("abc")
    {
        auto h = sha256Hex(reinterpret_cast<uint8_t const*>("abc"), 3);
        assert(h == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    }

    // 2. RFC 8032 Section 7.1 Test Vector 1 (empty message)
    {
        auto pk = parse32("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
        auto sig = parse64(
            "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
            "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"
        );
        assert(ed25519Verify(pk, nullptr, 0, sig));
        // Flip 1 bit in signature -> must reject
        auto badSig = sig;
        badSig[0] ^= 0x01;
        assert(!ed25519Verify(pk, nullptr, 0, badSig));
        // Non-empty message -> must reject
        uint8_t one = 0x00;
        assert(!ed25519Verify(pk, &one, 1, sig));
    }

    // 3. RFC 8032 Section 7.1 Test Vector 2 (1-byte message 0x72)
    {
        auto pk = parse32("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c");
        auto msg = parseVar("72");
        auto sig = parse64(
            "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
            "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"
        );
        assert(ed25519Verify(pk, msg.data(), msg.size(), sig));
        // Malleated S = S + L (S >= L) must be rejected
        auto badS = sig;
        badS[63] |= 0x20;
        assert(!ed25519Verify(pk, msg.data(), msg.size(), badS));
    }

    // 4. RFC 8032 Section 7.1 Test Vector 3 (2-byte message 0xaf82)
    {
        auto pk = parse32("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025");
        auto msg = parseVar("af82");
        auto sig = parse64(
            "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
            "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"
        );
        assert(ed25519Verify(pk, msg.data(), msg.size(), sig));
    }

    // 5. Production offline key cross-check (generated with Node.js crypto.sign Ed25519)
    {
        auto pk = parse32("e125fb711913750886bb2e5cc8c2a46080dc13fc0d2447c412bffdf2ea968d13");
        auto payload = buildUpdateSignPayload("huashu.gdprogress", "0.3.7", "6.1.0", std::string(64, '0'));
        auto sig = parse64(
            "590a4c1ef723eddb7b80c38ae98e5ea50083173607f6fb4feb3ad26a3ca3c409"
            "3779285c57260011249fc7a3cf70da8e928feacd8da804ef440e40926efa680d"
        );
        assert(ed25519Verify(pk, reinterpret_cast<uint8_t const*>(payload.data()), payload.size(), sig));
        // Wrong version -> must reject (prevents downgrade/relabeling attacks)
        auto wrongVer = buildUpdateSignPayload("huashu.gdprogress", "9.9.9", "6.1.0", std::string(64, '0'));
        assert(!ed25519Verify(pk, reinterpret_cast<uint8_t const*>(wrongVer.data()), wrongVer.size(), sig));
        // Wrong hash -> must reject
        auto wrongHash = buildUpdateSignPayload("huashu.gdprogress", "0.3.7", "6.1.0", "1" + std::string(63, '0'));
        assert(!ed25519Verify(pk, reinterpret_cast<uint8_t const*>(wrongHash.data()), wrongHash.size(), sig));
    }

    std::cout << "PASS all SHA-256 + RFC 8032 Ed25519 + production key vectors\n";
    return 0;
}
