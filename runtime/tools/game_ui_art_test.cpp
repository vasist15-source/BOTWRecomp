// game_ui_art (overlay/game_ui_art.h): a synthetic BFLIM in two layouts decodes to the pixels written;
// with --dump <game folder> <out folder> <name>... the named pictures of the user's own game files are
// written as TGA files to look at (never into the repository: they are the game's).
#include "overlay/game_ui_art.h"

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "cemu_shim.h"  // Cemu's integer types for the address library
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"

namespace config { std::string game_dir, base_dir; }
void log_msg(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
}

static void put16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(x >> 8); v.push_back(x & 255); }
static void put32(std::vector<uint8_t>& v, uint32_t x) { put16(v, x >> 16); put16(v, x & 0xFFFF); }

// an RGBA8 picture w x h in tile mode tm: pixel (x, y) = (x, y, x ^ y, 255 - x)
static std::vector<uint8_t> make_flim(uint32_t w, uint32_t h, Latte::E_HWTILEMODE tm) {
    LatteAddrLib::AddrSurfaceInfo_OUT info{};
    LatteAddrLib::GX2CalculateSurfaceInfo((Latte::E_GX2SURFFMT)0x1A, w, h, 1, Latte::E_DIM::DIM_2D, Latte::MakeGX2TileMode(tm), 0, 0, &info);
    std::vector<uint8_t> img(info.surfSize);
    LatteAddrLib::CachedSurfaceAddrInfo ci;
    const bool macro = Latte::TM_IsMacroTiled(info.hwTileMode);
    if (macro) LatteAddrLib::SetupCachedSurfaceAddrInfo(&ci, 0, 0, 32, info.pitch, info.height, 1, 1, info.hwTileMode, false, 0, 0);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t off = macro ? LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached(x, y, &ci)
                                       : LatteAddrLib::ComputeSurfaceAddrFromCoordLinear(x, y, 0, 0, 32, info.pitch, info.height, 1);
            const uint8_t px[4] = {(uint8_t)x, (uint8_t)y, (uint8_t)(x ^ y), (uint8_t)(255 - x)};
            memcpy(&img[off], px, 4);
        }
    std::vector<uint8_t> f = img;
    const size_t size = img.size() + 0x28;
    f.insert(f.end(), {'F', 'L', 'I', 'M'});
    put16(f, 0xFEFF); put16(f, 0x14); put32(f, 0x07020000); put32(f, (uint32_t)size); put16(f, 1); put16(f, 0);
    f.insert(f.end(), {'i', 'm', 'a', 'g'});
    put32(f, 0x10); put16(f, w); put16(f, h); put16(f, 0x200);
    f.push_back(9);  // RGBA8
    f.push_back((uint8_t)tm);
    put32(f, (uint32_t)img.size());
    return f;
}

static void write_tga(const std::string& path, const game_ui_art::Image& im) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    uint8_t h[18] = {0, 0, 2};
    h[12] = im.w & 255; h[13] = im.w >> 8; h[14] = im.h & 255; h[15] = im.h >> 8; h[16] = 32; h[17] = 0x28;
    fwrite(h, 1, 18, f);
    for (size_t p = 0; p < im.rgba.size(); p += 4) {
        const uint8_t bgra[4] = {im.rgba[p + 2], im.rgba[p + 1], im.rgba[p], im.rgba[p + 3]};
        fwrite(bgra, 1, 4, f);
    }
    fclose(f);
}

// a line of text in a game font, white on dark (to check cell geometry by eye)
static void font_sample(const game_ui_art::Font& f, const char* text, const std::string& path) {
    game_ui_art::Image im;
    im.w = 1400;
    im.h = f.cell_h + 8;
    im.rgba.assign((size_t)im.w * im.h * 4, 0);
    for (size_t p = 0; p < im.rgba.size(); p += 4) im.rgba[p] = 30, im.rgba[p + 1] = 34, im.rgba[p + 2] = 38, im.rgba[p + 3] = 255;
    int pen = 4;
    for (const char* c = text; *c; c++) {
        const int g = f.index((unsigned char)*c);
        const auto& w = f.width(g);
        if (g >= 0) {
            const int sheet = g / f.per_sheet, cell = g % f.per_sheet;
            const int cx = (cell % f.per_row) * (f.cell_w + 1), cy = (cell / f.per_row) * (f.cell_h + 1);
            for (int y = 0; y < f.cell_h; y++)
                for (int x = 0; x < w.glyph; x++) {
                    const int X = pen + w.left + x, Y = 4 + y;
                    if (X < 0 || X >= im.w || (size_t)sheet >= f.sheets.size()) continue;
                    const uint8_t a = f.sheets[sheet][(size_t)(cy + y) * f.sheet_w + cx + x];
                    uint8_t* p = &im.rgba[((size_t)Y * im.w + X) * 4];
                    for (int k = 0; k < 3; k++) p[k] = (uint8_t)(p[k] + (255 - p[k]) * a / 255);
                }
        }
        pen += w.advance;
    }
    write_tga(path, im);
}

int main(int argc, char** argv) {
    if (argc >= 5 && !strcmp(argv[1], "--font")) {
        config::game_dir = argv[2];
        std::string why;
        auto f = game_ui_art::font(argv[4], &why);
        if (!f) { fprintf(stderr, "%s\n", why.c_str()); return 1; }
        printf("%s: cell %dx%d ascent %d height %d, %zu sheets %dx%d, %zu codes\n", argv[4], f->cell_w, f->cell_h, f->ascent, f->height,
               f->sheets.size(), f->sheet_w, f->sheet_h, f->cmap.size());
        game_ui_art::Image sheet;
        sheet.w = f->sheet_w;
        sheet.h = f->sheet_h;
        for (uint8_t a : f->sheets[0]) sheet.rgba.insert(sheet.rgba.end(), {255, 255, 255, a});
        write_tga(std::string(argv[3]) + "/" + argv[4] + "_sheet0.tga", sheet);
        font_sample(*f, "Graphics  Display  Audio  Controls  Resume  Settings  Quit  0123456789 Ag", std::string(argv[3]) + "/" + argv[4] + "_sample.tga");
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "--dump")) {
        config::game_dir = argv[2];
        int bad = 0;
        for (int i = 4; i < argc; i++) {
            game_ui_art::Image im;
            std::string why;
            if (!game_ui_art::load(argv[i], im, &why)) {
                fprintf(stderr, "%s: %s\n", argv[i], why.c_str());
                bad++;
                continue;
            }
            write_tga(std::string(argv[3]) + "/" + argv[i] + ".tga", im);
        }
        return bad ? 1 : 0;
    }
    for (auto tm : {Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED, Latte::E_HWTILEMODE::TM_2D_TILED_THIN1}) {
        const uint32_t w = 40, h = 24;
        auto f = make_flim(w, h, tm);
        game_ui_art::Image im;
        std::string why;
        assert(game_ui_art::decode_bflim(f.data(), f.size(), im, &why));
        assert(im.w == (int)w && im.h == (int)h);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint8_t* p = &im.rgba[((size_t)y * w + x) * 4];
                assert(p[0] == (uint8_t)x && p[1] == (uint8_t)y && p[2] == (uint8_t)(x ^ y) && p[3] == (uint8_t)(255 - x));
            }
    }
    std::string why;
    game_ui_art::Image im;
    const uint8_t junk[64] = {};
    assert(!game_ui_art::decode_bflim(junk, sizeof junk, im, &why));
    printf("game_ui_art_test: ok\n");
    return 0;
}
