// The game style's font and pieces (game_style.h).
#include "game_style.h"

#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "imgui_internal.h"
#include "game_ui_art.h"
#include "../runtime.h"

namespace game_style {
namespace {

// ---------------------------------------------------------------- the font
std::shared_ptr<const game_ui_art::Font> g_font;
// sheet pixels per font size unit: Normal_00's cells are 39 high with the baseline at 32; 36 makes its
// capitals as tall as the system font's at the same size
constexpr float kEm = 36.0f;

bool src_contains(ImFontAtlas*, ImFontConfig*, ImWchar c) { return g_font && g_font->index(c) >= 0; }

bool baked_init(ImFontAtlas*, ImFontConfig* src, ImFontBaked* baked, void*) {
    if (!src->MergeMode) {
        const float k = baked->Size / kEm;
        baked->Ascent = ImCeil(g_font->ascent * k);
        baked->Descent = ImFloor(-(float)(g_font->cell_h - g_font->ascent) * k);
    }
    return true;
}

// coverage of the source cell at (x, y) in sheet pixels, bilinear, 0 outside the glyph's columns
float sample(const std::vector<uint8_t>& sheet, int sw, int cx, int cy, int gw, int gh, float x, float y) {
    x -= 0.5f;
    y -= 0.5f;
    const int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    const float fx = x - x0, fy = y - y0;
    auto at = [&](int X, int Y) -> float {
        if (X < 0 || Y < 0 || X >= gw || Y >= gh) return 0.0f;
        return sheet[(size_t)(cy + Y) * sw + cx + X];
    };
    return (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) + (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
}

bool load_glyph(ImFontAtlas* atlas, ImFontConfig* src, ImFontBaked* baked, void*, ImWchar c, ImFontGlyph* out, float* out_advance) {
    const game_ui_art::Font& f = *g_font;
    const int i = f.index(c);
    if (i < 0) return false;
    const game_ui_art::Font::Width& w = f.width(i);
    const float k = baked->Size / kEm;
    if (out_advance) {
        *out_advance = w.advance * k;
        return true;
    }
    out->Codepoint = c;
    out->AdvanceX = w.advance * k;
    const int sheet = i / f.per_sheet, cell = i % f.per_sheet;
    if (!w.glyph || (size_t)sheet >= f.sheets.size()) return true;  // a space
    const float density = src->RasterizerDensity * baked->RasterizerDensity, kr = k * density;
    const int cx = (cell % f.per_row) * (f.cell_w + 1), cy = (cell / f.per_row) * (f.cell_h + 1);
    const int gw = std::min<int>(w.glyph, f.cell_w), gh = f.cell_h;
    if (cx + gw > f.sheet_w || cy + gh > f.sheet_h) return true;
    const int dw = std::max(1, (int)std::ceil(gw * kr)), dh = std::max(1, (int)std::ceil(gh * kr));
    const ImFontAtlasRectId id = ImFontAtlasPackAddRect(atlas, dw, dh);
    if (id == ImFontAtlasRectId_Invalid) return false;
    ImTextureRect* r = ImFontAtlasPackGetRect(atlas, id);
    ImFontAtlasBuilder* b = atlas->Builder;
    b->TempBuffer.resize(dw * dh);
    unsigned char* px = b->TempBuffer.Data;
    // 4 x 4 samples per output pixel: smooth when the glyphs are drawn smaller than in the sheet
    const int n = 4;
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            float sum = 0;
            for (int sy = 0; sy < n; sy++)
                for (int sx = 0; sx < n; sx++)
                    sum += sample(f.sheets[sheet], f.sheet_w, cx, cy, gw, gh, (x + (sx + 0.5f) / n) / kr, (y + (sy + 0.5f) / n) / kr);
            px[y * dw + x] = (unsigned char)std::min(255.0f, sum / (n * n) + 0.5f);
        }
    const float top = baked->Ascent - f.ascent * k;
    out->X0 = w.left * k;
    out->Y0 = top;
    out->X1 = out->X0 + dw / density;
    out->Y1 = top + dh / density;
    out->Visible = true;
    out->PackId = id;
    ImFontAtlasBakedSetFontGlyphBitmap(atlas, baked, src, out, r, px, ImTextureFormat_Alpha8, dw);
    return true;
}

const ImFontLoader* loader() {
    static ImFontLoader l;
    l.Name = "game font";
    l.FontSrcContainsGlyph = src_contains;
    l.FontBakedInit = baked_init;
    l.FontBakedLoadGlyph = load_glyph;
    return &l;
}

// ---------------------------------------------------------------- the pieces
enum Piece { kCorner, kCursor, kCursorGlow, kGem, kSide, kEye, kEyeGlow, kFade, kPattern, kPieces };
const char* const kNames[kPieces] = {
    "Nt_MsgDecoL_01^s",       // message window corner: the L with its ornament, corner at (12, 12)
    "Nt_Cursor_00^t",         // cursor corner, corner at (32, 32), arms to the right and down
    "Nt_CursorS_00^s",        // its glow, corner at (32, 32)
    "Nt_MsgDecoL_02^s",       // a diamond on a spindle (upright)
    "Nt_MsgDecoL_00^s",       // a bracket with a diamond (left side)
    "IconSheikah_20CSlim^s",  // the Sheikah eye
    "IconSheikah_22CSlim^s",  // its glow
    "Gradation128_00^s",      // opaque at the left, clear at the right
    "CmnTexWallBoxPartsFiberB_00^s",  // the shrine walls' swirls, 512 x 512, tiles
};
struct Tex {
    std::unique_ptr<ImTextureData> data;
    int w = 0, h = 0;
};
Tex g_tex[kPieces];
int g_loaded = -1;  // pieces read (-1: not tried)

const Tex* tex(Piece p) {
    pieces();
    return g_tex[p].data ? &g_tex[p] : nullptr;
}

ImU32 alpha(ImU32 c, float a) {
    const int al = (int)(((c >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(a, 0.0f, 1.0f) + 0.5f);
    return (c & ~IM_COL32_A_MASK) | ((ImU32)al << IM_COL32_A_SHIFT);
}
// a picture into [p0, p1]; fx / fy mirror it
void image(ImDrawList* dl, const Tex* t, ImVec2 p0, ImVec2 p1, ImU32 col, bool fx = false, bool fy = false) {
    const ImVec2 uv0(fx ? 1.0f : 0.0f, fy ? 1.0f : 0.0f), uv1(fx ? 0.0f : 1.0f, fy ? 0.0f : 1.0f);
    dl->AddImage(t->data->GetTexRef(), p0, p1, uv0, uv1, col);
}
// a corner piece whose corner point is (cx, cy) in the picture, placed on `at`, s screen pixels per picture
// pixel; dx / dy: +1 when the arms go right / down (mirrored otherwise)
void corner(ImDrawList* dl, const Tex* t, float cx, float cy, ImVec2 at, float s, int dx, int dy, ImU32 col) {
    const float left = cx * s, right = (t->w - cx) * s, up = cy * s, down = (t->h - cy) * s;
    const ImVec2 p0(dx > 0 ? at.x - left : at.x - right, dy > 0 ? at.y - up : at.y - down);
    const ImVec2 p1(dx > 0 ? at.x + right : at.x + left, dy > 0 ? at.y + down : at.y + up);
    image(dl, t, p0, p1, col, dx < 0, dy < 0);
}

}  // namespace

ImFont* add_font(ImFontAtlas* atlas, float size, const char* fallback_ttf) {
    if (!g_font) {
        std::string why;
        g_font = game_ui_art::font("Normal_00", &why);
        if (!g_font) {
            LOG("[overlay] the game's menu font can't be read (%s): the game style uses Avenir Next", why.c_str());
            return nullptr;
        }
        LOG("[overlay] the game style uses the game's menu font (Normal_00, %zu characters)", g_font->cmap.size());
    }
    ImFontConfig cfg;
    cfg.FontLoader = loader();
    cfg.SizePixels = size;
    snprintf(cfg.Name, sizeof cfg.Name, "game font");
    ImFont* f = atlas->AddFont(&cfg);
    if (f && fallback_ttf) {
        ImFontConfig merge;
        merge.MergeMode = true;
        atlas->AddFontFromFileTTF(fallback_ttf, size, &merge);
    }
    return f;
}

bool pieces() {
    if (g_loaded >= 0) return g_loaded > 0;
    g_loaded = 0;
    std::string first_why;
    for (int i = 0; i < kPieces; i++) {
        game_ui_art::Image im;
        std::string why;
        if (!game_ui_art::load(kNames[i], im, &why)) {
            if (first_why.empty()) first_why = why;
            continue;
        }
        auto t = std::make_unique<ImTextureData>();
        t->Create(ImTextureFormat_RGBA32, im.w, im.h);
        t->UseColors = true;
        memcpy(t->GetPixels(), im.rgba.data(), im.rgba.size());
        ImGui::RegisterUserTexture(t.get());
        g_tex[i].data = std::move(t);
        g_tex[i].w = im.w;
        g_tex[i].h = im.h;
        g_loaded++;
    }
    game_ui_art::release();
    if (g_loaded < kPieces)
        LOG("[overlay] game style: %d of %d menu pieces read from the game (%s); plain lines for the rest", g_loaded, (int)kPieces,
            first_why.c_str());
    return g_loaded > 0;
}

void panel(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 line, float body_alpha) {
    // the body: clipped corners, a little lighter at the top
    const float cut = 9;
    const ImVec2 pts[8] = {ImVec2(a.x + cut, a.y), ImVec2(b.x - cut, a.y), ImVec2(b.x, a.y + cut), ImVec2(b.x, b.y - cut),
                           ImVec2(b.x - cut, b.y), ImVec2(a.x + cut, b.y), ImVec2(a.x, b.y - cut), ImVec2(a.x, a.y + cut)};
    const int v0 = dl->VtxBuffer.Size;
    dl->AddConvexPolyFilled(pts, 8, IM_COL32(255, 255, 255, 255));
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, v0, dl->VtxBuffer.Size, a, ImVec2(a.x, b.y),
                                                  IM_COL32(20, 23, 26, 255), IM_COL32(3, 4, 5, 255));
    const int al = (int)(std::clamp(body_alpha, 0.0f, 1.0f) * 255);
    for (int v = v0; v < dl->VtxBuffer.Size; v++) {
        ImU32& c = dl->VtxBuffer[v].col;
        const int ca = (int)((c >> IM_COL32_A_SHIFT) & 0xFF) * al / 255;
        c = (c & ~IM_COL32_A_MASK) | ((ImU32)ca << IM_COL32_A_SHIFT);
    }
    dl->AddPolyline(pts, 8, alpha(line, 0.35f), 1.0f, ImDrawFlags_Closed);
    const float in = 7;
    const ImVec2 ia(a.x + in, a.y + in), ib(b.x - in, b.y - in);
    // the shrine walls' swirls pressed faintly into the body, inside the inner line, fading downwards
    if (const Tex* t = tex(kPattern)) {
        const float tile = t->w * 0.5f;
        dl->PushClipRect(ia, ib, true);
        const int v1 = dl->VtxBuffer.Size;
        for (float y = ia.y; y < ib.y; y += tile)
            for (float x = ia.x; x < ib.x; x += tile) image(dl, t, ImVec2(x, y), ImVec2(x + tile, y + tile), IM_COL32(255, 255, 255, 255));
        for (int v = v1; v < dl->VtxBuffer.Size; v++) {  // the line colour, 7.5 % at the top to 2.5 % at the bottom
            const float f = std::clamp((dl->VtxBuffer[v].pos.y - ia.y) / std::max(1.0f, ib.y - ia.y), 0.0f, 1.0f);
            dl->VtxBuffer[v].col = alpha(line | IM_COL32_A_MASK, (0.075f - 0.05f * f) * body_alpha);
        }
        dl->PopClipRect();
    }
    // the inner line and the corner ornaments on it
    if (const Tex* t = tex(kCorner)) {
        const float s = 1.0f, arm = (t->w - 12) * s;  // the arms' length on screen
        dl->AddLine(ImVec2(ia.x + arm, ia.y + 0.5f), ImVec2(ib.x - arm, ia.y + 0.5f), alpha(line, 0.45f));
        dl->AddLine(ImVec2(ia.x + arm, ib.y - 0.5f), ImVec2(ib.x - arm, ib.y - 0.5f), alpha(line, 0.45f));
        dl->AddLine(ImVec2(ia.x + 0.5f, ia.y + arm), ImVec2(ia.x + 0.5f, ib.y - arm), alpha(line, 0.45f));
        dl->AddLine(ImVec2(ib.x - 0.5f, ia.y + arm), ImVec2(ib.x - 0.5f, ib.y - arm), alpha(line, 0.45f));
        corner(dl, t, 12, 12, ia, s, 1, 1, line);
        corner(dl, t, 12, 12, ImVec2(ib.x, ia.y), s, -1, 1, line);
        corner(dl, t, 12, 12, ImVec2(ia.x, ib.y), s, 1, -1, line);
        corner(dl, t, 12, 12, ib, s, -1, -1, line);
    } else {
        dl->AddRect(ia, ib, alpha(line, 0.40f));
    }
}

void cursor(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 col, bool strong) {
    const float t = (float)ImGui::GetTime();
    const float breathe = 0.5f + 0.5f * std::sin(t * 3.4f);
    // the band
    const ImU32 band = alpha(col, strong ? 0.20f : 0.11f);
    if (const Tex* g = tex(kFade)) image(dl, g, a, b, band);
    else dl->AddRectFilledMultiColor(a, b, band, alpha(band, 0), alpha(band, 0), band);
    // the corner marks, a pixel or two outside the item and breathing out and in
    const float out = 1.0f + (strong ? 1.5f * breathe : 0.0f);
    const ImVec2 ca(a.x - out, a.y - out), cb(b.x + out, b.y + out);
    const ImU32 mark = alpha(col, strong ? 0.85f + 0.15f * breathe : 0.55f);
    const float s = 0.55f;
    const Tex* c = tex(kCursor);
    const Tex* glow = tex(kCursorGlow);
    if (c) {
        if (glow && strong) {
            const ImU32 gc = alpha(col, 0.35f + 0.35f * breathe);
            corner(dl, glow, 32, 32, ca, s, 1, 1, gc);
            corner(dl, glow, 32, 32, ImVec2(cb.x, ca.y), s, -1, 1, gc);
            corner(dl, glow, 32, 32, ImVec2(ca.x, cb.y), s, 1, -1, gc);
            corner(dl, glow, 32, 32, cb, s, -1, -1, gc);
        }
        corner(dl, c, 32, 32, ca, s, 1, 1, mark);
        corner(dl, c, 32, 32, ImVec2(cb.x, ca.y), s, -1, 1, mark);
        corner(dl, c, 32, 32, ImVec2(ca.x, cb.y), s, 1, -1, mark);
        corner(dl, c, 32, 32, cb, s, -1, -1, mark);
    } else {
        const float L = std::min(14.0f, (cb.y - ca.y) * 0.4f);
        auto l = [&](ImVec2 p, float dx, float dy) {
            dl->AddLine(p, ImVec2(p.x + dx * L, p.y), mark, 1.5f);
            dl->AddLine(p, ImVec2(p.x, p.y + dy * L), mark, 1.5f);
        };
        l(ca, 1, 1);
        l(ImVec2(cb.x, ca.y), -1, 1);
        l(ImVec2(ca.x, cb.y), 1, -1);
        l(cb, -1, -1);
    }
}

void rule(ImDrawList* dl, float x0, float x1, float y, ImU32 col, bool gem) {
    const float cx = (x0 + x1) * 0.5f, gap = gem ? 18.0f : 0.0f;
    const ImU32 clear = alpha(col, 0);
    dl->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(cx - gap, y + 1), clear, col, col, clear);
    dl->AddRectFilledMultiColor(ImVec2(cx + gap, y), ImVec2(x1, y + 1), col, clear, clear, col);
    if (!gem) return;
    if (const Tex* g = tex(kGem)) {
        // the upright spindle laid on its side: its height becomes the width
        const float h = 9.0f, w = h * g->h / (float)g->w;
        const ImVec2 p0(cx - w * 0.5f, y + 0.5f - h * 0.5f), p1(cx + w * 0.5f, y + 0.5f + h * 0.5f);
        dl->AddImageQuad(g->data->GetTexRef(), p0, ImVec2(p1.x, p0.y), p1, ImVec2(p0.x, p1.y), ImVec2(0, 1), ImVec2(0, 0), ImVec2(1, 0),
                         ImVec2(1, 1), alpha(col | IM_COL32_A_MASK, 0.9f));
    } else {
        const ImVec2 d[4] = {ImVec2(cx, y - 4), ImVec2(cx + 4, y + 0.5f), ImVec2(cx, y + 5), ImVec2(cx - 4, y + 0.5f)};
        dl->AddConvexPolyFilled(d, 4, col);
    }
}

void emblem(ImDrawList* dl, ImVec2 c, float h, ImU32 col) {
    const Tex* e = tex(kEye);
    if (!e) return;  // no stand-in: the emblem is only ever the game's own
    const float w = h * e->w / (float)e->h;
    if (const Tex* g = tex(kEyeGlow)) {
        const float gh = h * 1.25f, gw = gh * g->w / (float)g->h;
        image(dl, g, ImVec2(c.x - gw * 0.5f, c.y - gh * 0.5f), ImVec2(c.x + gw * 0.5f, c.y + gh * 0.5f), alpha(col, 0.55f));
    }
    image(dl, e, ImVec2(c.x - w * 0.5f, c.y - h * 0.5f), ImVec2(c.x + w * 0.5f, c.y + h * 0.5f), col);
}

void side(ImDrawList* dl, ImVec2 c, float h, ImU32 col, bool right) {
    const Tex* t = tex(kSide);
    if (!t) return;
    const float w = h * t->w / (float)t->h;
    image(dl, t, ImVec2(c.x - w * 0.5f, c.y - h * 0.5f), ImVec2(c.x + w * 0.5f, c.y + h * 0.5f), col, right);
}

}  // namespace game_style
