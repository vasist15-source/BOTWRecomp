// An amiibo figure read from a dump file (an NTAG215 image as amiibo tools save them, 532-572 bytes):
// the plain identification block plus the encrypted settings and application area, decrypted.
// Host code only (no guest memory), so tools/tests can use it on its own.
//
// SPDX-License-Identifier: MPL-2.0
// The tag layout, key derivation and master keys follow Cemu's nn_nfp (src/Cafe/OS/libs/nn_nfp,
// AmiiboCrypto.h, MPL-2.0); the code is our own.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace amiibo {

constexpr size_t kTagSize = 532;        // pages 0..132 (the dynamic lock and config pages included)
constexpr size_t kAppAreaSize = 0xD8;

struct Tag {
    uint8_t uid[7] = {};
    // tag 0x54..0x5F: game and character id (2, big-endian), variation, figure type, model number
    // (2, big-endian), series, 0x02, 4 more
    uint8_t ident[12] = {};
    uint8_t write_counter[2] = {};
    // decrypted settings
    uint8_t flags = 0;            // 0x10 registered (owner and nickname), 0x20 has an application area
    uint32_t app_id = 0;          // the application area's id (the game that made it)
    uint8_t nickname[20] = {};    // UTF-16BE
    uint8_t mii[0x60] = {};
    uint8_t app_data[kAppAreaSize] = {};
    bool tag_hmac_ok = false, data_hmac_ok = false;

    uint16_t character() const { return (uint16_t)(ident[0] << 8 | ident[1]); }
    uint8_t variation() const { return ident[2]; }
    uint8_t figure_type() const { return ident[3]; }
    uint16_t model() const { return (uint16_t)(ident[4] << 8 | ident[5]); }
    uint8_t series() const { return ident[6]; }
    bool registered() const { return flags & 0x10; }
    bool has_app_area() const { return flags & 0x20; }
    std::string id_hex() const;   // the 8-byte amiibo id as amiibo databases write it ("0x0100000000040002" style, no 0x)
    std::string nickname_utf8() const;
};

// parse and decrypt; false and `error` (for the player) if it isn't an amiibo dump
bool parse(const std::vector<uint8_t>& file, Tag& out, std::string& error);
bool load(const std::string& path, Tag& out, std::string& error);

// for tests: build a dump from a decrypted tag (the inverse of parse), with valid HMACs
std::vector<uint8_t> build_for_test(const Tag& tag, const uint8_t salt[32]);

// primitives (exposed for the self-test)
void sha256(const uint8_t* data, size_t len, uint8_t out[32]);
void hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* data, size_t len, uint8_t out[32]);
void aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void aes128_ctr(const uint8_t key[16], const uint8_t iv[16], uint8_t* data, size_t len);

}  // namespace amiibo
