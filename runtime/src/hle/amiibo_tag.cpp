// amiibo dump files: parse and decrypt (amiibo_tag.h).
//
// SPDX-License-Identifier: MPL-2.0
// The tag layout, key derivation and master keys follow Cemu's nn_nfp (src/Cafe/OS/libs/nn_nfp,
// AmiiboCrypto.h, MPL-2.0); the code is our own. SHA-256 and AES-128 are plain FIPS 180-4 / FIPS 197.
#include "amiibo_tag.h"

#include <cstdio>
#include <cstring>

namespace amiibo {

// ---------------------------------------------------------------- SHA-256, HMAC
namespace {
constexpr uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

void sha256_block(uint32_t h[8], const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = k + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + kK[i] + w[i];
        const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}
}  // namespace

void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    size_t i = 0;
    for (; i + 64 <= len; i += 64) sha256_block(h, data + i);
    uint8_t tail[128] = {};
    const size_t rest = len - i;
    memcpy(tail, data + i, rest);
    tail[rest] = 0x80;
    const size_t n = rest < 56 ? 64 : 128;
    const uint64_t bits = (uint64_t)len * 8;
    for (int b = 0; b < 8; b++) tail[n - 1 - b] = (uint8_t)(bits >> (8 * b));
    sha256_block(h, tail);
    if (n == 128) sha256_block(h, tail + 64);
    for (int j = 0; j < 8; j++)
        for (int b = 0; b < 4; b++) out[4 * j + b] = (uint8_t)(h[j] >> (24 - 8 * b));
}

void hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* data, size_t len, uint8_t out[32]) {
    uint8_t k[64] = {};
    if (key_len > 64) sha256(key, key_len, k);
    else memcpy(k, key, key_len);
    std::vector<uint8_t> buf(64 + len);
    for (int i = 0; i < 64; i++) buf[i] = k[i] ^ 0x36;
    memcpy(buf.data() + 64, data, len);
    uint8_t inner[32];
    sha256(buf.data(), buf.size(), inner);
    uint8_t outer[64 + 32];
    for (int i = 0; i < 64; i++) outer[i] = k[i] ^ 0x5c;
    memcpy(outer + 64, inner, 32);
    sha256(outer, sizeof outer, out);
}

// ---------------------------------------------------------------- AES-128 (encryption only: CTR)
namespace {
constexpr uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};
inline uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
}  // namespace

void aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
    uint8_t rk[176];
    memcpy(rk, key, 16);
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4] = {rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1]};
        if (i % 16 == 0) {
            const uint8_t t0 = t[0];
            t[0] = kSbox[t[1]] ^ rcon; t[1] = kSbox[t[2]]; t[2] = kSbox[t[3]]; t[3] = kSbox[t0];
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; j++) rk[i + j] = rk[i - 16 + j] ^ t[j];
    }
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk[i];
    for (int round = 1; round <= 10; round++) {
        uint8_t t[16];
        for (int i = 0; i < 16; i++) t[i] = kSbox[s[i]];
        // shift rows (column-major state: byte r + 4c)
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) s[r + 4 * c] = t[r + 4 * ((c + r) % 4)];
        if (round != 10)
            for (int c = 0; c < 4; c++) {
                uint8_t* col = s + 4 * c;
                const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3], all = a0 ^ a1 ^ a2 ^ a3;
                col[0] ^= all ^ xtime(a0 ^ a1);
                col[1] ^= all ^ xtime(a1 ^ a2);
                col[2] ^= all ^ xtime(a2 ^ a3);
                col[3] ^= all ^ xtime(a3 ^ a0);
            }
        for (int i = 0; i < 16; i++) s[i] ^= rk[16 * round + i];
    }
    memcpy(out, s, 16);
}

void aes128_ctr(const uint8_t key[16], const uint8_t iv[16], uint8_t* data, size_t len) {
    uint8_t counter[16], stream[16];
    memcpy(counter, iv, 16);
    for (size_t off = 0; off < len; off += 16) {
        aes128_encrypt_block(key, counter, stream);
        for (size_t i = 0; i < 16 && off + i < len; i++) data[off + i] ^= stream[i];
        for (int i = 15; i >= 0 && ++counter[i] == 0; i--) {}  // big-endian increment
    }
}

// ---------------------------------------------------------------- amiibo keys
namespace {
// the decrypted ("internal") layout, 0x208 bytes; offsets below are into it
constexpr size_t kInternalSize = 0x208;
constexpr size_t kCryptStart = 0x2C, kCryptLen = 0x188;  // settings + application area
constexpr size_t kFlags = 0x2C, kNickname = 0x38, kMii = 0x4C, kAppIdHigh = 0xB6, kAppData = 0xDC;
constexpr size_t kTagHmac = 0x1B4, kDataHmac = 0x008, kSerial = 0x1D4, kSalt = 0x1E8;

struct MasterKey {
    const char* type;  // with its NUL
    uint8_t magic[16];
    uint8_t magic_len;
    uint8_t xor_pad[32];
    uint8_t hmac_key[16];
};
// key_retail.bin, as in Cemu
constexpr uint8_t kXorPad[32] = {0x04, 0x49, 0x17, 0xDC, 0x76, 0xB4, 0x96, 0x40, 0xD6, 0xF8, 0x39, 0x39, 0x96, 0x0F, 0xAE, 0xD4,
                                 0xEF, 0x39, 0x2F, 0xAA, 0xB2, 0x14, 0x28, 0xAA, 0x21, 0xFB, 0x54, 0xE5, 0x45, 0x05, 0x47, 0x66};
MasterKey data_key() {
    MasterKey k{"unfixed infos",
                {0xDB, 0x4B, 0x9E, 0x3F, 0x45, 0x27, 0x8F, 0x39, 0x7E, 0xFF, 0x9B, 0x4F, 0xB9, 0x93},
                14,
                {},
                {0x1D, 0x16, 0x4B, 0x37, 0x5B, 0x72, 0xA5, 0x57, 0x28, 0xB9, 0x1D, 0x64, 0xB6, 0xA3, 0xC2, 0x05}};
    memcpy(k.xor_pad, kXorPad, 32);
    return k;
}
MasterKey tag_key() {
    MasterKey k{"locked secret",
                {0xFD, 0xC8, 0xA0, 0x76, 0x94, 0xB8, 0x9E, 0x4C, 0x47, 0xD3, 0x7D, 0xE8, 0xCE, 0x5C, 0x74, 0xC1},
                16,
                {},
                {0x7F, 0x75, 0x2D, 0x28, 0x73, 0xA2, 0x00, 0x17, 0xFE, 0xF8, 0x5C, 0x05, 0x75, 0x90, 0x4B, 0x6D}};
    memcpy(k.xor_pad, kXorPad, 32);
    return k;
}

struct Derived { uint8_t aes_key[16], aes_iv[16], hmac_key[16]; };

Derived derive(const MasterKey& mk, const uint8_t* in) {
    // seed: the write counter, 14 zeros, the serial twice, the salt
    uint8_t seed[0x40] = {};
    memcpy(seed, in + 0x029, 2);
    memcpy(seed + 0x10, in + kSerial, 8);
    memcpy(seed + 0x18, in + kSerial, 8);
    memcpy(seed + 0x20, in + kSalt, 32);
    // type string, seed head, magic, seed 0x10..0x20, salt xor pad; behind a 2-byte counter
    std::vector<uint8_t> msg(2);
    msg.insert(msg.end(), mk.type, mk.type + strlen(mk.type) + 1);
    msg.insert(msg.end(), seed, seed + 16 - mk.magic_len);
    msg.insert(msg.end(), mk.magic, mk.magic + mk.magic_len);
    msg.insert(msg.end(), seed + 0x10, seed + 0x20);
    for (int i = 0; i < 32; i++) msg.push_back(seed[0x20 + i] ^ mk.xor_pad[i]);
    uint8_t out[64];
    for (uint16_t n = 0; n < 2; n++) {
        msg[0] = (uint8_t)(n >> 8);
        msg[1] = (uint8_t)n;
        hmac_sha256(mk.hmac_key, 16, msg.data(), msg.size(), out + 32 * n);
    }
    Derived d;
    memcpy(&d, out, sizeof d);
    return d;
}

// tag file order <-> internal order: {tag offset, internal offset, length}
constexpr struct { size_t tag, in, len; } kMap[] = {
    {0x008, 0x000, 0x008}, {0x080, 0x008, 0x020}, {0x010, 0x028, 0x024}, {0x0A0, 0x04C, 0x168},
    {0x034, 0x1B4, 0x020}, {0x000, 0x1D4, 0x008}, {0x054, 0x1DC, 0x02C}};

void compute_hmacs(const uint8_t* in, const Derived& data, const Derived& tag, uint8_t tag_hmac[32], uint8_t data_hmac[32]) {
    hmac_sha256(tag.hmac_key, 16, in + kSerial, 0x34, tag_hmac);
    std::vector<uint8_t> copy(in, in + kInternalSize);
    memcpy(copy.data() + kTagHmac, tag_hmac, 32);  // the data HMAC covers the tag HMAC
    hmac_sha256(data.hmac_key, 16, copy.data() + 0x029, 0x1DF, data_hmac);
}
}  // namespace

std::string Tag::id_hex() const {
    char s[17];
    for (int i = 0; i < 8; i++) snprintf(s + 2 * i, 3, "%02x", ident[i]);
    return s;
}

std::string Tag::nickname_utf8() const {
    std::string s;
    for (int i = 0; i < 10; i++) {
        const uint32_t ch = (uint32_t)nickname[2 * i] << 8 | nickname[2 * i + 1];
        if (!ch) break;
        if (ch < 0x80) s += (char)ch;
        else if (ch < 0x800) { s += (char)(0xC0 | ch >> 6); s += (char)(0x80 | (ch & 0x3F)); }
        else { s += (char)(0xE0 | ch >> 12); s += (char)(0x80 | ((ch >> 6) & 0x3F)); s += (char)(0x80 | (ch & 0x3F)); }
    }
    return s;
}

bool parse(const std::vector<uint8_t>& file, Tag& out, std::string& error) {
    if (file.size() < kTagSize || file.size() > 1024) {
        error = "not an amiibo dump (" + std::to_string(file.size()) + " bytes; dumps are 532 to 572 bytes)";
        return false;
    }
    const uint8_t* t = file.data();
    static const uint8_t cc[4] = {0xF1, 0x10, 0xFF, 0xEE}, cfg0[4] = {0, 0, 0, 4}, cfg1[4] = {0x5F, 0, 0, 0};
    if (memcmp(t + 0x0C, cc, 4) || t[0x0A] != 0x0F || t[0x0B] != 0xE0 || memcmp(t + 0x20C, cfg0, 4) || memcmp(t + 0x210, cfg1, 4)) {
        error = "not an amiibo dump (no NTAG215 amiibo header)";
        return false;
    }
    Tag tag;
    const uint8_t uid[7] = {t[0], t[1], t[2], t[4], t[5], t[6], t[7]};
    memcpy(tag.uid, uid, 7);
    memcpy(tag.ident, t + 0x54, 12);
    memcpy(tag.write_counter, t + 0x11, 2);

    uint8_t in[kInternalSize];
    for (const auto& m : kMap) memcpy(in + m.in, t + m.tag, m.len);
    const Derived dk = derive(data_key(), in), tk = derive(tag_key(), in);
    aes128_ctr(dk.aes_key, dk.aes_iv, in + kCryptStart, kCryptLen);
    uint8_t tag_hmac[32], data_hmac[32];
    compute_hmacs(in, dk, tk, tag_hmac, data_hmac);
    tag.tag_hmac_ok = !memcmp(tag_hmac, t + 0x34, 32);
    tag.data_hmac_ok = !memcmp(data_hmac, t + 0x80, 32);

    tag.flags = in[kFlags];
    tag.app_id = (uint32_t)in[kAppIdHigh] << 24 | (uint32_t)in[kAppIdHigh + 1] << 16 | (uint32_t)in[kAppIdHigh + 2] << 8 | in[kAppIdHigh + 3];
    memcpy(tag.nickname, in + kNickname, 20);
    memcpy(tag.mii, in + kMii, 0x60);
    memcpy(tag.app_data, in + kAppData, kAppAreaSize);
    out = tag;
    return true;
}

bool load(const std::string& path, Tag& out, std::string& error) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        error = "cannot open the file";
        return false;
    }
    std::vector<uint8_t> data(2048);
    data.resize(fread(data.data(), 1, data.size(), f));
    fclose(f);
    return parse(data, out, error);
}

std::vector<uint8_t> build_for_test(const Tag& tag, const uint8_t salt[32]) {
    uint8_t in[kInternalSize] = {};
    // plain parts: lock and CC, 0xA5 + write counter, serial (uid with its check bytes), ident, salt
    in[0x002] = 0x0F; in[0x003] = 0xE0;
    in[0x004] = 0xF1; in[0x005] = 0x10; in[0x006] = 0xFF; in[0x007] = 0xEE;
    in[0x028] = 0xA5;
    memcpy(in + 0x029, tag.write_counter, 2);
    const uint8_t* u = tag.uid;
    const uint8_t serial[8] = {u[0], u[1], u[2], (uint8_t)(u[0] ^ u[1] ^ u[2] ^ 0x88), u[3], u[4], u[5], u[6]};
    memcpy(in + kSerial, serial, 8);
    in[0x000] = u[3] ^ u[4] ^ u[5] ^ u[6];  // tag 0x08: second check byte
    memcpy(in + 0x1DC, tag.ident, 12);
    memcpy(in + kSalt, salt, 32);
    // secret parts
    in[kFlags] = tag.flags;
    memcpy(in + kNickname, tag.nickname, 20);
    memcpy(in + kMii, tag.mii, 0x60);
    for (int b = 0; b < 4; b++) in[kAppIdHigh + b] = (uint8_t)(tag.app_id >> (24 - 8 * b));
    memcpy(in + kAppData, tag.app_data, kAppAreaSize);

    const Derived dk = derive(data_key(), in), tk = derive(tag_key(), in);
    uint8_t tag_hmac[32], data_hmac[32];
    compute_hmacs(in, dk, tk, tag_hmac, data_hmac);
    memcpy(in + kTagHmac, tag_hmac, 32);
    memcpy(in + kDataHmac, data_hmac, 32);
    aes128_ctr(dk.aes_key, dk.aes_iv, in + kCryptStart, kCryptLen);

    std::vector<uint8_t> t(540, 0);
    for (const auto& m : kMap) memcpy(t.data() + m.tag, in + m.in, m.len);
    const uint8_t dyn[4] = {0x01, 0x00, 0x0F, 0xBD}, cfg0[4] = {0, 0, 0, 4}, cfg1[4] = {0x5F, 0, 0, 0};
    memcpy(t.data() + 0x208, dyn, 4);
    memcpy(t.data() + 0x20C, cfg0, 4);
    memcpy(t.data() + 0x210, cfg1, 4);
    return t;
}

}  // namespace amiibo
