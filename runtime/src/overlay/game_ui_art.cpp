// The game's menu textures (game_ui_art.h): SARC pack -> Yaz0 SARC (Common.sblarc) -> BFLIM -> RGBA.
#include "game_ui_art.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>

#include "cemu_shim.h"  // Cemu's integer types for the address library
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"
#include "../runtime.h"

namespace game_ui_art {
namespace {

namespace fs = std::filesystem;

uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

std::vector<uint8_t> yaz0(std::vector<uint8_t> in) {
    if (in.size() < 16 || memcmp(in.data(), "Yaz0", 4)) return in;
    const size_t size = be32(&in[4]);
    std::vector<uint8_t> out;
    out.reserve(size);
    size_t i = 16;
    while (out.size() < size && i < in.size()) {
        const uint8_t code = in[i++];
        for (int b = 0; b < 8 && out.size() < size; b++) {
            if (code & (0x80 >> b)) {
                if (i >= in.size()) return {};
                out.push_back(in[i++]);
                continue;
            }
            if (i + 1 >= in.size()) return {};
            const size_t dist = ((in[i] & 15) << 8 | in[i + 1]) + 1;
            size_t len = in[i] >> 4;
            i += 2;
            if (!len) {
                if (i >= in.size()) return {};
                len = in[i++] + 0x12;
            } else {
                len += 2;
            }
            if (dist > out.size()) return {};
            for (size_t k = 0; k < len && out.size() < size; k++) out.push_back(out[out.size() - dist]);
        }
    }
    return out;
}

// a big-endian SARC's file `name` (the game's archives are all big-endian)
bool sarc_find(const uint8_t* h, size_t n, const std::string& name, size_t* off, size_t* len) {
    if (n < 0x20 || memcmp(h, "SARC", 4) || h[6] != 0xFE) return false;
    const uint32_t data = be32(h + 0x0C);
    const uint16_t count = be16(h + 0x1A);
    const size_t names = 0x20 + (size_t)count * 16 + 8;
    for (uint16_t k = 0; k < count; k++) {
        const size_t e = 0x20 + (size_t)k * 16;
        if (e + 16 > n) return false;
        const uint32_t attr = be32(h + e + 4), begin = be32(h + e + 8), end = be32(h + e + 12);
        const size_t at = names + (attr & 0xFFFF) * 4;
        if (at + name.size() + 1 > n || memcmp(h + at, name.c_str(), name.size() + 1)) continue;
        if (end < begin) return false;  // the data may lie past `n` (only the pack's header is read)
        *off = (size_t)data + begin;
        *len = end - begin;
        return true;
    }
    return false;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)tolower(c); });
    return s;
}
// <root>/<parts...> matched without case (the disc's spelling, any host file system)
fs::path find_path(const std::string& root, std::initializer_list<const char*> parts) {
    std::error_code ec;
    fs::path at = fs::path(root);
    for (const char* part : parts) {
        fs::path next;
        for (auto& e : fs::directory_iterator(at, ec))
            if (lower(e.path().filename().string()) == part) next = e.path();
        if (next.empty()) return {};
        at = next;
    }
    return at;
}
fs::path bootup_pack(const std::string& root) { return find_path(root, {"content", "pack", "bootup.pack"}); }
std::vector<uint8_t> read_file(const fs::path& p) {
    std::vector<uint8_t> out;
    FILE* f = fopen(p.string().c_str(), "rb");
    if (!f) return out;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0 && n < (64l << 20)) {
        out.resize((size_t)n);
        if (fread(out.data(), 1, out.size(), f) != out.size()) out.clear();
    }
    fclose(f);
    return out;
}

std::mutex g_mu;
std::vector<uint8_t> g_common;  // Common.sblarc, decompressed
bool g_tried = false;
std::string g_why;

bool open_common() {
    if (g_tried) return !g_common.empty();
    g_tried = true;
    fs::path pack = bootup_pack(config::game_dir);
    if (pack.empty() && !config::base_dir.empty()) pack = bootup_pack(config::base_dir);
    if (pack.empty()) {
        g_why = "no content/Pack/Bootup.pack in the game folder";
        return false;
    }
    FILE* f = fopen(pack.string().c_str(), "rb");
    if (!f) {
        g_why = "can't open " + pack.string();
        return false;
    }
    std::vector<uint8_t> head(0x20);
    std::vector<uint8_t> inner;
    size_t off = 0, len = 0;
    if (fread(head.data(), 1, head.size(), f) == head.size() && !memcmp(head.data(), "SARC", 4)) {
        const uint32_t data = be32(head.data() + 0x0C);
        if (data > 0x20 && data < (64u << 20)) {
            head.resize(data);
            if (fread(head.data() + 0x20, 1, data - 0x20, f) == data - 0x20 &&
                sarc_find(head.data(), head.size(), "Layout/Common.sblarc", &off, &len) && len < (64u << 20)) {
                inner.resize(len);
                if (fseek(f, (long)off, SEEK_SET) || fread(inner.data(), 1, len, f) != len) inner.clear();
            }
        }
    }
    fclose(f);
    if (inner.empty()) {
        g_why = "no Layout/Common.sblarc in " + pack.string();
        return false;
    }
    g_common = yaz0(std::move(inner));
    if (g_common.size() < 0x20 || memcmp(g_common.data(), "SARC", 4)) {
        g_common.clear();
        g_why = "Layout/Common.sblarc in " + pack.string() + " can't be unpacked";
        return false;
    }
    return true;
}

// ---- block decoders (BC1-5), each to a 4x4 RGBA block
void bc_colors(const uint8_t* b, uint8_t pal[4][4], bool bc1) {
    const uint16_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    auto expand = [](uint16_t c, uint8_t* o) {
        o[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31);
        o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63);
        o[2] = (uint8_t)((c & 31) * 255 / 31);
        o[3] = 255;
    };
    expand(c0, pal[0]);
    expand(c1, pal[1]);
    for (int k = 0; k < 4; k++) {
        if (c0 > c1 || !bc1) {
            pal[2][k] = (uint8_t)((2 * pal[0][k] + pal[1][k]) / 3);
            pal[3][k] = (uint8_t)((pal[0][k] + 2 * pal[1][k]) / 3);
        } else {
            pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k]) / 2);
            pal[3][k] = 0;
        }
    }
    if (!(c0 > c1 || !bc1)) pal[2][3] = 255;
}
void bc_color_block(const uint8_t* b, uint8_t out[16][4], bool bc1) {
    uint8_t pal[4][4];
    bc_colors(b, pal, bc1);
    const uint32_t idx = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
    for (int p = 0; p < 16; p++) memcpy(out[p], pal[(idx >> (2 * p)) & 3], 4);
}
// a BC3/BC4/BC5 8-byte channel block
void bc_channel(const uint8_t* b, uint8_t out[16]) {
    uint8_t v[8];
    v[0] = b[0];
    v[1] = b[1];
    if (v[0] > v[1]) {
        for (int k = 1; k < 7; k++) v[k + 1] = (uint8_t)(((7 - k) * v[0] + k * v[1]) / 7);
    } else {
        for (int k = 1; k < 5; k++) v[k + 1] = (uint8_t)(((5 - k) * v[0] + k * v[1]) / 5);
        v[6] = 0;
        v[7] = 255;
    }
    uint64_t bits = 0;
    for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << (8 * k);
    for (int p = 0; p < 16; p++) out[p] = v[(bits >> (3 * p)) & 7];
}

// BFLIM image formats -> (GX2 surface format, bytes per element, block)
struct Fmt {
    uint32_t gx2;
    uint32_t bytes;  // per pixel, or per 4x4 block when compressed
    bool block;
};
bool flim_format(uint8_t f, Fmt& o) {
    switch (f) {
    case 0: case 1: o = {0x01, 1, false}; return true;          // L8, A8
    case 2: o = {0x02, 1, false}; return true;                  // LA4
    case 3: case 4: o = {0x07, 2, false}; return true;          // LA8, HILO8
    case 5: o = {0x08, 2, false}; return true;                  // RGB565
    case 6: case 9: o = {0x1A, 4, false}; return true;          // RGBX8, RGBA8
    case 7: o = {0x0A, 2, false}; return true;                  // RGB5A1
    case 8: o = {0x0B, 2, false}; return true;                  // RGBA4
    case 12: o = {0x31, 8, true}; return true;                  // BC1
    case 13: o = {0x32, 16, true}; return true;                 // BC2
    case 14: o = {0x33, 16, true}; return true;                 // BC3
    case 15: case 16: o = {0x34, 8, true}; return true;         // BC4 L, BC4 A
    case 17: o = {0x35, 16, true}; return true;                 // BC5 (LA)
    case 20: o = {0x41A, 4, false}; return true;                // RGBA8 sRGB
    case 21: o = {0x431, 8, true}; return true;                 // BC1 sRGB
    case 22: o = {0x432, 16, true}; return true;                // BC2 sRGB
    case 23: o = {0x433, 16, true}; return true;                // BC3 sRGB
    case 24: o = {0x19, 4, false}; return true;                 // RGB10A2
    default: return false;
    }
}

// one element (pixel or block) in guest bytes -> RGBA pixels (1 or 16)
void element(uint8_t f, const uint8_t* e, uint8_t px[16][4]) {
    switch (f) {
    case 0: px[0][0] = px[0][1] = px[0][2] = e[0]; px[0][3] = 255; break;
    case 1: px[0][0] = px[0][1] = px[0][2] = 255; px[0][3] = e[0]; break;
    case 2: px[0][0] = px[0][1] = px[0][2] = (uint8_t)((e[0] >> 4) * 17); px[0][3] = (uint8_t)((e[0] & 15) * 17); break;
    case 3: px[0][0] = px[0][1] = px[0][2] = e[0]; px[0][3] = e[1]; break;
    case 4: px[0][0] = e[0]; px[0][1] = e[1]; px[0][2] = 0; px[0][3] = 255; break;
    case 5: {
        const uint16_t c = (uint16_t)(e[0] | e[1] << 8);
        px[0][0] = (uint8_t)((c & 31) * 255 / 31);
        px[0][1] = (uint8_t)(((c >> 5) & 63) * 255 / 63);
        px[0][2] = (uint8_t)(((c >> 11) & 31) * 255 / 31);
        px[0][3] = 255;
        break;
    }
    case 6: case 9: case 20: memcpy(px[0], e, 4); if (f == 6) px[0][3] = 255; break;
    case 7: {
        const uint16_t c = (uint16_t)(e[0] | e[1] << 8);
        px[0][0] = (uint8_t)((c & 31) * 255 / 31);
        px[0][1] = (uint8_t)(((c >> 5) & 31) * 255 / 31);
        px[0][2] = (uint8_t)(((c >> 10) & 31) * 255 / 31);
        px[0][3] = (c >> 15) ? 255 : 0;
        break;
    }
    case 8: {
        const uint16_t c = (uint16_t)(e[0] | e[1] << 8);
        for (int k = 0; k < 4; k++) px[0][k] = (uint8_t)(((c >> (4 * k)) & 15) * 17);
        break;
    }
    case 24: {
        const uint32_t c = e[0] | e[1] << 8 | e[2] << 16 | (uint32_t)e[3] << 24;
        for (int k = 0; k < 3; k++) px[0][k] = (uint8_t)(((c >> (10 * k)) & 1023) * 255 / 1023);
        px[0][3] = (uint8_t)((c >> 30) * 85);
        break;
    }
    case 12: case 21: bc_color_block(e, px, true); break;
    case 13: case 22: {
        bc_color_block(e + 8, px, false);
        for (int p = 0; p < 16; p++) px[p][3] = (uint8_t)(((e[p / 2] >> (4 * (p & 1))) & 15) * 17);
        break;
    }
    case 14: case 23: {
        uint8_t a[16];
        bc_channel(e, a);
        bc_color_block(e + 8, px, false);
        for (int p = 0; p < 16; p++) px[p][3] = a[p];
        break;
    }
    case 15: case 16: {
        uint8_t v[16];
        bc_channel(e, v);
        for (int p = 0; p < 16; p++) {
            if (f == 15) { px[p][0] = px[p][1] = px[p][2] = v[p]; px[p][3] = 255; }
            else { px[p][0] = px[p][1] = px[p][2] = 255; px[p][3] = v[p]; }
        }
        break;
    }
    case 17: {
        uint8_t l[16], a[16];
        bc_channel(e, l);
        bc_channel(e + 8, a);
        for (int p = 0; p < 16; p++) { px[p][0] = px[p][1] = px[p][2] = l[p]; px[p][3] = a[p]; }
        break;
    }
    }
}

}  // namespace

namespace {
// a Wii U surface (one level, one slice) in BFLIM format `format` to RGBA
bool decode_surface(const uint8_t* d, size_t size, uint32_t w, uint32_t h, uint8_t format, Latte::E_HWTILEMODE tm, uint32_t swizzle,
                    Image& out, std::string* why) {
    Fmt f;
    if (!flim_format(format, f)) { *why = "picture format " + std::to_string(format) + " not handled"; return false; }
    if (!w || !h || w > 4096 || h > 4096) { *why = "bad picture size"; return false; }
    LatteAddrLib::AddrSurfaceInfo_OUT info{};
    LatteAddrLib::GX2CalculateSurfaceInfo((Latte::E_GX2SURFFMT)f.gx2, w, h, 1, Latte::E_DIM::DIM_2D, Latte::MakeGX2TileMode(tm), 0, 0, &info);
    const uint32_t pitch = info.pitch, height = info.height, bpp = f.bytes * 8;
    const auto hw = info.hwTileMode;
    const bool macro = Latte::TM_IsMacroTiled(hw);
    LatteAddrLib::CachedSurfaceAddrInfo ci;
    if (macro) LatteAddrLib::SetupCachedSurfaceAddrInfo(&ci, 0, 0, bpp, pitch, height, 1, 1, hw, false, (swizzle >> 8) & 1, (swizzle >> 9) & 3);
    const uint32_t bs = f.block ? 4 : 1, bw = (w + bs - 1) / bs, bh = (h + bs - 1) / bs;
    out.w = (int)w;
    out.h = (int)h;
    out.rgba.assign((size_t)w * h * 4, 0);
    for (uint32_t y = 0; y < bh; y++)
        for (uint32_t x = 0; x < bw; x++) {
            uint32_t off;
            if (hw == Latte::E_HWTILEMODE::TM_LINEAR_GENERAL || hw == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED)
                off = LatteAddrLib::ComputeSurfaceAddrFromCoordLinear(x, y, 0, 0, bpp, pitch, height, 1);
            else if (!macro)
                off = LatteAddrLib::ComputeSurfaceAddrFromCoordMicroTiled(x, y, 0, bpp, pitch, height, hw, false);
            else
                off = LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached(x, y, &ci);
            if ((size_t)off + f.bytes > size) continue;
            uint8_t px[16][4];
            element(format, d + off, px);
            for (uint32_t k = 0; k < bs * bs; k++) {
                const uint32_t X = x * bs + k % bs, Y = y * bs + k / bs;
                if (X < w && Y < h) memcpy(&out.rgba[((size_t)Y * w + X) * 4], px[k], 4);
            }
        }
    return true;
}
}  // namespace

bool decode_bflim(const uint8_t* d, size_t n, Image& out, std::string* why) {
    // the footer: FLIM header (0x14) then the imag block (0x14), big-endian on the Wii U
    if (n < 0x28) { *why = "too small for a BFLIM"; return false; }
    const uint8_t* flim = d + n - 0x28;
    const uint8_t* imag = flim + 0x14;
    if (memcmp(flim, "FLIM", 4) || flim[4] != 0xFE || memcmp(imag, "imag", 4)) { *why = "no FLIM footer"; return false; }
    const uint32_t w = be16(imag + 8), h = be16(imag + 10);
    const uint8_t format = imag[14], flags = imag[15];
    const uint32_t imageSize = be32(imag + 16);
    if (imageSize > n) { *why = "bad picture size"; return false; }
    return decode_surface(d, imageSize, w, h, format, (Latte::E_HWTILEMODE)(flags & 0x1F), (uint32_t)(flags >> 5) << 8, out, why);
}

bool parse_bffnt(const uint8_t* d, size_t n, Font& out, std::string* why) {
    auto ok = [&](size_t at, size_t len) { return at <= n && len <= n - at; };
    if (n < 0x14 || memcmp(d, "FFNT", 4) || d[4] != 0xFE) { *why = "no big-endian FFNT"; return false; }
    const size_t finf = be16(d + 6);
    if (!ok(finf, 0x20) || memcmp(d + finf, "FINF", 4)) { *why = "no FINF"; return false; }
    out.height = d[finf + 9];
    out.ascent = d[finf + 11];
    out.fallback = {(int8_t)d[finf + 0x10], d[finf + 0x11], d[finf + 0x12]};
    // TGLP: the glyph sheets
    const size_t tg = (size_t)be32(d + finf + 0x14) - 8;
    if (!ok(tg, 0x20) || memcmp(d + tg, "TGLP", 4)) { *why = "no TGLP"; return false; }
    out.cell_w = d[tg + 8];
    out.cell_h = d[tg + 9];
    const int sheets = d[tg + 10];
    const uint32_t sheet_size = be32(d + tg + 12);
    out.ascent = be16(d + tg + 16);  // the baseline in the cell
    const uint16_t sheet_format = be16(d + tg + 18);
    out.per_row = be16(d + tg + 20);
    out.per_sheet = out.per_row * be16(d + tg + 22);
    out.sheet_w = be16(d + tg + 24);
    out.sheet_h = be16(d + tg + 26);
    const size_t data = be32(d + tg + 28);
    // the sheet formats of NW4F fonts, as BFLIM formats (coverage in alpha)
    static const int8_t kAsFlim[] = {9, 6, 7, 5, 8, 3, 2, 19, 1, 12, 13, 14, 16, 17};
    if (sheet_format >= sizeof kAsFlim || kAsFlim[sheet_format] == 19) { *why = "sheet format " + std::to_string(sheet_format) + " not handled"; return false; }
    if (!sheets || !out.per_sheet || !ok(data, (size_t)sheet_size * sheets)) { *why = "bad TGLP"; return false; }
    for (int i = 0; i < sheets; i++) {
        Image im;
        if (!decode_surface(d + data + (size_t)i * sheet_size, sheet_size, out.sheet_w, out.sheet_h, (uint8_t)kAsFlim[sheet_format],
                            Latte::E_HWTILEMODE::TM_2D_TILED_THIN1, 0, im, why))
            return false;
        // sheets are stored bottom row first: flip so cells count from the top
        std::vector<uint8_t> a((size_t)im.w * im.h);
        for (int y = 0; y < im.h; y++)
            for (int x = 0; x < im.w; x++) a[(size_t)y * im.w + x] = im.rgba[((size_t)(im.h - 1 - y) * im.w + x) * 4 + 3];
        out.sheets.push_back(std::move(a));
    }
    // CWDH: widths by glyph index (a chain of blocks)
    size_t cw = be32(d + finf + 0x18);
    for (int guard = 0; cw >= 8 && guard < 4096; guard++) {
        const size_t b = cw - 8;
        if (!ok(b, 16) || memcmp(d + b, "CWDH", 4)) break;
        const uint16_t first = be16(d + b + 8), last = be16(d + b + 10);
        if (last >= first && ok(b + 16, (size_t)(last - first + 1) * 3)) {
            if (out.widths.size() <= last) out.widths.resize((size_t)last + 1, out.fallback);
            for (uint32_t i = first; i <= last; i++) {
                const uint8_t* e = d + b + 16 + (i - first) * 3;
                out.widths[i] = {(int8_t)e[0], e[1], e[2]};
            }
        }
        cw = be32(d + b + 12);
    }
    // CMAP: code points to glyph indices (a chain of blocks)
    size_t cm = be32(d + finf + 0x1C);
    for (int guard = 0; cm >= 8 && guard < 4096; guard++) {
        const size_t b = cm - 8;
        if (!ok(b, 20) || memcmp(d + b, "CMAP", 4)) break;
        // FFNT v4 (Wii U): 16-bit code range, method, next block
        const uint16_t first = be16(d + b + 8), last = be16(d + b + 10), method = be16(d + b + 12);
        const size_t p = b + 20;
        if (method == 0 && ok(p, 2)) {
            const uint16_t base = be16(d + p);
            for (uint32_t c = first; c <= last; c++) out.cmap[c] = (uint16_t)(base + c - first);
        } else if (method == 1) {
            for (uint32_t c = first; c <= last; c++)
                if (ok(p + (c - first) * 2, 2) && be16(d + p + (c - first) * 2) != 0xFFFF) out.cmap[c] = be16(d + p + (c - first) * 2);
        } else if (method == 2 && ok(p, 2)) {
            const uint16_t count = be16(d + p);
            for (uint16_t k = 0; k < count && ok(p + 2 + k * 4, 4); k++) out.cmap[be16(d + p + 2 + k * 4)] = be16(d + p + 4 + k * 4);
        }
        cm = be32(d + b + 16);
    }
    if (out.cmap.empty()) { *why = "no CMAP"; return false; }
    return true;
}

std::shared_ptr<const Font> font(const std::string& name, std::string* why) {
    static std::mutex mu;
    static std::unordered_map<std::string, std::shared_ptr<const Font>> cache;
    std::lock_guard<std::mutex> lk(mu);
    if (auto it = cache.find(name); it != cache.end()) {
        if (!it->second) *why = "failed before";
        return it->second;
    }
    std::shared_ptr<const Font>& slot = cache[name];
    // content/Font/Font_<region>.sbfarc (the update's, else the base game's)
    fs::path arc;
    for (const std::string& root : {config::game_dir, config::base_dir}) {
        if (root.empty() || !arc.empty()) continue;
        const fs::path dir = find_path(root, {"content", "font"});
        std::error_code ec;
        if (!dir.empty())
            for (auto& e : fs::directory_iterator(dir, ec)) {
                const std::string s = lower(e.path().filename().string());
                if (s.rfind("font_", 0) == 0 && s.size() > 7 && s.compare(s.size() - 7, 7, ".sbfarc") == 0) arc = e.path();
            }
    }
    if (arc.empty()) { *why = "no content/Font/Font_*.sbfarc in the game folder"; return nullptr; }
    const std::vector<uint8_t> sarc = yaz0(read_file(arc));
    size_t off = 0, len = 0;
    if (!sarc_find(sarc.data(), sarc.size(), name + ".bffnt", &off, &len) || off + len > sarc.size()) {
        *why = "no " + name + ".bffnt in " + arc.filename().string();
        return nullptr;
    }
    auto f = std::make_shared<Font>();
    if (!parse_bffnt(sarc.data() + off, len, *f, why)) return nullptr;
    slot = f;
    return slot;
}

bool load(const std::string& name, Image& out, std::string* why) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!open_common()) {
        *why = g_why;
        return false;
    }
    size_t off = 0, len = 0;
    if (!sarc_find(g_common.data(), g_common.size(), "timg/" + name + ".bflim", &off, &len) || off + len > g_common.size()) {
        *why = "no timg/" + name + ".bflim in Common.sblarc";
        return false;
    }
    return decode_bflim(g_common.data() + off, len, out, why);
}

void release() {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<uint8_t>().swap(g_common);
    g_tried = false;
}

}  // namespace game_ui_art
