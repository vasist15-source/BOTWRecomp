// amiibo dumps (runtime/src/hle/amiibo_tag.cpp): crypto vectors, a build -> parse round trip, and
// optionally real dumps given on the command line (printed, HMACs must check).
#include <cstdio>
#include <cstring>
#include <string>

#include "hle/amiibo_tag.h"

static int g_fail = 0;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}
static std::string hex(const uint8_t* p, size_t n) {
    std::string s;
    char b[3];
    for (size_t i = 0; i < n; i++) { snprintf(b, 3, "%02x", p[i]); s += b; }
    return s;
}

int main(int argc, char** argv) {
    uint8_t h[32];
    amiibo::sha256((const uint8_t*)"abc", 3, h);
    check(hex(h, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 abc");
    std::string million(1000000, 'a');
    amiibo::sha256((const uint8_t*)million.data(), million.size(), h);
    check(hex(h, 32) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "sha256 million a");
    const char* msg = "what do ya want for nothing?";
    amiibo::hmac_sha256((const uint8_t*)"Jefe", 4, (const uint8_t*)msg, strlen(msg), h);
    check(hex(h, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", "hmac-sha256 RFC 4231 case 2");
    uint8_t key[16], pt[16], ct[16];
    for (int i = 0; i < 16; i++) { key[i] = (uint8_t)i; pt[i] = (uint8_t)(i * 0x11); }
    amiibo::aes128_encrypt_block(key, pt, ct);
    check(hex(ct, 16) == "69c4e0d86a7b0430d8cdb78070b4c55a", "aes128 FIPS-197 C.1");

    // round trip: a registered figure with an application area
    amiibo::Tag t;
    const uint8_t uid[7] = {0x04, 0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0x80};
    memcpy(t.uid, uid, 7);
    const uint8_t ident[12] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x2A, 0x0A, 0x02, 0, 0, 0, 0};  // "Wolf Link"-like
    memcpy(t.ident, ident, 12);
    t.write_counter[1] = 7;
    t.flags = 0x30;
    t.app_id = 0x1019C800;
    t.nickname[1] = 'W'; t.nickname[3] = 'o'; t.nickname[5] = 'l'; t.nickname[7] = 'f';
    for (size_t i = 0; i < amiibo::kAppAreaSize; i++) t.app_data[i] = (uint8_t)(i * 7 + 3);
    uint8_t salt[32];
    for (int i = 0; i < 32; i++) salt[i] = (uint8_t)(0xC0 + i);
    const std::vector<uint8_t> file = amiibo::build_for_test(t, salt);
    amiibo::Tag r;
    std::string err;
    check(amiibo::parse(file, r, err), "round trip parses");
    check(r.tag_hmac_ok && r.data_hmac_ok, "round trip HMACs");
    check(!memcmp(r.uid, t.uid, 7) && !memcmp(r.ident, t.ident, 12), "round trip uid and ident");
    check(r.flags == 0x30 && r.app_id == 0x1019C800 && r.registered() && r.has_app_area(), "round trip settings");
    check(!memcmp(r.app_data, t.app_data, amiibo::kAppAreaSize), "round trip application area");
    check(r.nickname_utf8() == "Wolf" && r.character() == 0x0103 && r.model() == 0x002A && r.series() == 0x0A, "round trip fields");
    // the encrypted part really is encrypted, and a flipped bit fails the HMAC
    check(memmem(file.data(), file.size(), t.app_data, 16) == nullptr, "application area not in plain text");
    std::vector<uint8_t> bad = file;
    bad[0x130] ^= 1;
    check(amiibo::parse(bad, r, err) && !r.data_hmac_ok, "corrupted dump: data HMAC fails");
    std::vector<uint8_t> junk(540, 0);
    check(!amiibo::parse(junk, r, err) && !err.empty(), "junk rejected");
    check(!amiibo::parse(std::vector<uint8_t>(100), r, err), "short file rejected");

    for (int i = 1; i < argc; i++) {
        amiibo::Tag d;
        if (!amiibo::load(argv[i], d, err)) {
            printf("FAIL %s: %s\n", argv[i], err.c_str());
            g_fail++;
            continue;
        }
        printf("%s: id %s uid %s flags %02x app %08x nickname \"%s\" hmac tag %d data %d\n", argv[i], d.id_hex().c_str(),
               hex(d.uid, 7).c_str(), d.flags, d.app_id, d.nickname_utf8().c_str(), d.tag_hmac_ok, d.data_hmac_ok);
        if (!d.tag_hmac_ok || !d.data_hmac_ok) g_fail++;
    }
    printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
