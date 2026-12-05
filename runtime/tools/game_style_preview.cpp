// A look at the overlay's game style without the game (overlay/game_style.h): the Home menu and a
// settings sidebar mock-up drawn with the game's font and pieces, read from the user's game folder, into a
// BMP. For checking the style by eye; the picture holds the game's lettering: keep it out of the repository.
//   game_style_preview <game folder> <out.bmp>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"
#include "overlay/game_style.h"

namespace config { std::string game_dir, base_dir; }
void log_msg(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
}

namespace {
const int kW = 1100, kH = 640;
std::vector<float> g_fb;  // RGB, 0..1

void honor_textures() {
    for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
        if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
            t->SetTexID((ImTextureID)(intptr_t)1);
            t->SetStatus(ImTextureStatus_OK);
        } else if (t->Status == ImTextureStatus_WantDestroy) {
            t->SetTexID(ImTextureID_Invalid);
            t->SetStatus(ImTextureStatus_Destroyed);
        }
    }
}
float tex_at(ImTextureData* t, float u, float v, float rgb[3]) {
    // bilinear
    const float x = u * t->Width - 0.5f, y = v * t->Height - 0.5f;
    const int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    const float fx = x - x0, fy = y - y0;
    float acc[4] = {};
    for (int k = 0; k < 4; k++) {
        const int X = std::clamp(x0 + (k & 1), 0, t->Width - 1), Y = std::clamp(y0 + (k >> 1), 0, t->Height - 1);
        const float wgt = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
        const uint8_t* p = t->Pixels + ((size_t)Y * t->Width + X) * t->BytesPerPixel;
        if (t->BytesPerPixel == 4) for (int c = 0; c < 4; c++) acc[c] += wgt * p[c] / 255.0f;
        else { acc[0] += wgt; acc[1] += wgt; acc[2] += wgt; acc[3] += wgt * p[0] / 255.0f; }
    }
    for (int c = 0; c < 3; c++) rgb[c] = acc[c];
    return acc[3];
}
void raster(ImDrawData* dd) {
    ImTextureData* font_atlas = ImGui::GetIO().Fonts->TexData;
    for (ImDrawList* dl : dd->CmdLists)
        for (const ImDrawCmd& cmd : dl->CmdBuffer) {
            if (cmd.UserCallback) continue;
            ImTextureData* tex = cmd.TexRef._TexData ? cmd.TexRef._TexData : font_atlas;
            const int cx0 = std::max(0, (int)cmd.ClipRect.x), cy0 = std::max(0, (int)cmd.ClipRect.y);
            const int cx1 = std::min(kW, (int)cmd.ClipRect.z), cy1 = std::min(kH, (int)cmd.ClipRect.w);
            for (unsigned e = 0; e + 2 < cmd.ElemCount; e += 3) {
                const ImDrawVert* v[3];
                for (int q = 0; q < 3; q++) v[q] = &dl->VtxBuffer[cmd.VtxOffset + dl->IdxBuffer[cmd.IdxOffset + e + q]];
                const float area = (v[1]->pos.x - v[0]->pos.x) * (v[2]->pos.y - v[0]->pos.y) - (v[2]->pos.x - v[0]->pos.x) * (v[1]->pos.y - v[0]->pos.y);
                if (std::fabs(area) < 1e-6f) continue;
                const int x0 = std::max(cx0, (int)std::floor(std::min({v[0]->pos.x, v[1]->pos.x, v[2]->pos.x})));
                const int x1 = std::min(cx1 - 1, (int)std::ceil(std::max({v[0]->pos.x, v[1]->pos.x, v[2]->pos.x})));
                const int y0 = std::max(cy0, (int)std::floor(std::min({v[0]->pos.y, v[1]->pos.y, v[2]->pos.y})));
                const int y1 = std::min(cy1 - 1, (int)std::ceil(std::max({v[0]->pos.y, v[1]->pos.y, v[2]->pos.y})));
                for (int y = y0; y <= y1; y++)
                    for (int x = x0; x <= x1; x++) {
                        // 2x2 samples per pixel: the edges come out smooth
                        for (int s = 0; s < 4; s++) {
                            const float px = x + 0.25f + 0.5f * (s & 1), py = y + 0.25f + 0.5f * (s >> 1);
                            float w[3];
                            w[0] = ((v[1]->pos.x - px) * (v[2]->pos.y - py) - (v[2]->pos.x - px) * (v[1]->pos.y - py)) / area;
                            w[1] = ((v[2]->pos.x - px) * (v[0]->pos.y - py) - (v[0]->pos.x - px) * (v[2]->pos.y - py)) / area;
                            w[2] = 1 - w[0] - w[1];
                            if (w[0] < 0 || w[1] < 0 || w[2] < 0) continue;
                            float c[4] = {}, u = 0, vv = 0;
                            for (int q = 0; q < 3; q++) {
                                for (int ch = 0; ch < 4; ch++) c[ch] += w[q] * ((v[q]->col >> (ch * 8)) & 255) / 255.0f;
                                u += w[q] * v[q]->uv.x;
                                vv += w[q] * v[q]->uv.y;
                            }
                            float rgb[3] = {1, 1, 1}, ta = 1;
                            if (tex && tex->Pixels) ta = tex_at(tex, u, vv, rgb);
                            const float a = c[3] * ta * 0.25f;
                            float* out = &g_fb[((size_t)y * kW + x) * 3];
                            for (int ch = 0; ch < 3; ch++) out[ch] = out[ch] * (1 - a) + c[ch] * rgb[ch] * a;
                        }
                    }
            }
        }
}
void write_bmp(const char* path) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    const int row = (kW * 3 + 3) & ~3, size = 54 + row * kH;
    uint8_t h[54] = {'B', 'M'};
    auto put = [&](int at, int v) { memcpy(h + at, &v, 4); };
    put(2, size); put(10, 54); put(14, 40); put(18, kW); put(22, kH);
    h[26] = 1; h[28] = 24;
    put(34, row * kH);
    fwrite(h, 1, 54, f);
    std::vector<uint8_t> line(row);
    for (int y = kH - 1; y >= 0; y--) {
        for (int x = 0; x < kW; x++)
            for (int c = 0; c < 3; c++) line[x * 3 + 2 - c] = (uint8_t)std::clamp(g_fb[((size_t)y * kW + x) * 3 + c] * 255.0f + 0.5f, 0.0f, 255.0f);
        fwrite(line.data(), 1, row, f);
    }
    fclose(f);
}
ImU32 rgba(float r, float g, float b, float a) { return ImGui::GetColorU32(ImVec4(r, g, b, a)); }
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "game_style_preview <game folder> <out.bmp>\n");
        return 2;
    }
    config::game_dir = argv[1];
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(kW, kH);
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    io.IniFilename = nullptr;
    ImFont* font = game_style::add_font(io.Fonts, 16, "/System/Library/Fonts/SFNS.ttf");
    if (!font) return 1;
    // a stand-in for the game picture behind the menu: a dim green-blue gradient
    g_fb.assign((size_t)kW * kH * 3, 0);
    for (int y = 0; y < kH; y++)
        for (int x = 0; x < kW; x++) {
            float* p = &g_fb[((size_t)y * kW + x) * 3];
            p[0] = 0.18f + 0.10f * x / kW;
            p[1] = 0.26f + 0.12f * y / kH;
            p[2] = 0.22f + 0.06f * x / kW;
        }
    for (int frame = 0; frame < 2; frame++) {
        io.DeltaTime = 1 / 60.0f;
        ImGui::NewFrame();
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        const ImU32 cream = rgba(0.94f, 0.93f, 0.88f, 1), glow = rgba(1.00f, 0.91f, 0.60f, 1), sheikah = rgba(0.38f, 0.84f, 1.0f, 1);
        const ImU32 label = rgba(0.96f, 0.95f, 0.91f, 0.97f), secondary = rgba(0.80f, 0.79f, 0.74f, 0.66f);
        // the Home menu
        const ImVec2 a(40, 70), b(420, 560);
        game_style::panel(dl, a, b, cream, 0.97f);
        game_style::side(dl, ImVec2(a.x + 7, (a.y + b.y) * 0.5f), 74, rgba(0.94f, 0.93f, 0.88f, 0.85f), false);
        game_style::side(dl, ImVec2(b.x - 7, (a.y + b.y) * 0.5f), 74, rgba(0.94f, 0.93f, 0.88f, 0.85f), true);
        game_style::emblem(dl, ImVec2((a.x + b.x) * 0.5f, a.y + 52), 56, sheikah);
        auto centred = [&](float y, float size, ImU32 c, const char* t) {
            const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, t);
            dl->AddText(font, size, ImVec2((a.x + b.x - ts.x) * 0.5f, y), c, t);
        };
        centred(a.y + 96, 24, label, "Breath of the Wild");
        centred(a.y + 128, 16, secondary, "The game is paused.");
        game_style::rule(dl, a.x + 30, b.x - 30, a.y + 160, rgba(0.94f, 0.93f, 0.88f, 0.55f));
        const char* rows[] = {"Resume", "Settings", "Quit"};
        for (int i = 0; i < 3; i++) {
            const ImVec2 p(a.x + 22, a.y + 182 + i * 55), q(b.x - 22, p.y + 46);
            if (i == 0) game_style::cursor(dl, p, q, glow, true);
            const ImU32 c = i == 2 ? rgba(0.95f, 0.40f, 0.33f, 0.85f) : i == 0 ? rgba(1, 1, 1, 1) : label;
            const ImVec2 ts = font->CalcTextSizeA(19, FLT_MAX, 0, rows[i]);
            dl->AddText(font, 19, ImVec2((p.x + q.x - ts.x) * 0.5f, p.y + (46 - ts.y) * 0.5f), c, rows[i]);
        }
        dl->AddText(font, 14, ImVec2(a.x + 22, b.y - 40), secondary, "84 h 46 min played");
        // a settings window: sidebar and a page
        const ImVec2 sa(460, 40), sb(1070, 600);
        game_style::panel(dl, sa, sb, cream, 0.97f);
        const float side_w = 220;
        dl->AddRectFilledMultiColor(ImVec2(sa.x + 8, sa.y + 8), ImVec2(sa.x + side_w + 2, sb.y - 8), rgba(0, 0, 0, 0), rgba(0, 0, 0, 0.28f),
                                    rgba(0, 0, 0, 0.28f), rgba(0, 0, 0, 0));
        dl->AddRectFilledMultiColor(ImVec2(sa.x + side_w + 2, sa.y + 30), ImVec2(sa.x + side_w + 3, (sa.y + sb.y) * 0.5f), rgba(0.94f, 0.93f, 0.88f, 0),
                                    rgba(0.94f, 0.93f, 0.88f, 0), rgba(0.94f, 0.93f, 0.88f, 0.3f), rgba(0.94f, 0.93f, 0.88f, 0.3f));
        dl->AddRectFilledMultiColor(ImVec2(sa.x + side_w + 2, (sa.y + sb.y) * 0.5f), ImVec2(sa.x + side_w + 3, sb.y - 30), rgba(0.94f, 0.93f, 0.88f, 0.3f),
                                    rgba(0.94f, 0.93f, 0.88f, 0.3f), rgba(0.94f, 0.93f, 0.88f, 0), rgba(0.94f, 0.93f, 0.88f, 0));
        const float scx = sa.x + 10 + (side_w - 10) * 0.5f;
        game_style::emblem(dl, ImVec2(scx, sa.y + 62), 44, sheikah);
        const ImVec2 ns = font->CalcTextSizeA(15, FLT_MAX, 0, "Breath of the Wild");
        dl->AddText(font, 15, ImVec2(scx - ns.x * 0.5f, sa.y + 94), secondary, "Breath of the Wild");
        game_style::rule(dl, sa.x + 26, sa.x + side_w - 10, sa.y + 122, rgba(0.94f, 0.93f, 0.88f, 0.45f));
        const char* tabs[] = {"Graphics", "Display", "Audio", "Controls", "Keyboard & Mouse", "Cheats", "Mods", "Language & About"};
        for (int i = 0; i < 8; i++) {
            const ImVec2 p(sa.x + 22, sa.y + 140 + i * 35), q(sa.x + side_w - 10, p.y + 32);
            if (i == 1) game_style::cursor(dl, p, q, glow, true);
            dl->AddText(font, 16, ImVec2(p.x + 38, p.y + 7), i == 1 ? rgba(1, 1, 1, 1) : label, tabs[i]);
            dl->AddRect(ImVec2(p.x + 9, p.y + 7), ImVec2(p.x + 27, p.y + 25), cream, 2, 1.5f);
        }
        const float px = sa.x + side_w + 24;
        dl->AddText(font, 24, ImVec2(px, sa.y + 22), label, "Display");
        dl->AddRectFilledMultiColor(ImVec2(px, sa.y + 56), ImVec2(sb.x - 24, sa.y + 57), rgba(0.94f, 0.93f, 0.88f, 0.4f), rgba(0.94f, 0.93f, 0.88f, 0),
                                    rgba(0.94f, 0.93f, 0.88f, 0), rgba(0.94f, 0.93f, 0.88f, 0.4f));
        dl->AddText(font, 13, ImVec2(px, sa.y + 76), secondary, "MENU STYLE");
        dl->AddRectFilled(ImVec2(px, sa.y + 98), ImVec2(px + 120, sa.y + 126), rgba(1, 1, 1, 0.07f), 3);
        dl->AddText(font, 16, ImVec2(px + 14, sa.y + 104), label, "Liquid Glass");
        dl->AddRectFilled(ImVec2(px + 130, sa.y + 98), ImVec2(px + 240, sa.y + 126), rgba(0.52f, 0.44f, 0.22f, 1), 3);
        dl->AddText(font, 16, ImVec2(px + 144, sa.y + 104), rgba(1, 1, 1, 1), "Game style");
        dl->AddText(font, 16, ImVec2(px, sa.y + 146), label, "Pause the game while the menu is open");
        dl->AddText(font, 14, ImVec2(px, sa.y + 172), secondary, "0123456789  -  ABCDEFGHIJKLMNOPQRSTUVWXYZ  \xE2\x96\xB6 \xE2\x97\x80");
        ImGui::Render();
        honor_textures();
    }
    raster(ImGui::GetDrawData());
    write_bmp(argv[2]);
    ImGui::DestroyContext();
    return 0;
}
