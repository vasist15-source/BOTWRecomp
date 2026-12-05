// The overlay's game style drawn with the game's own lettering and menu pieces, read at run time from the
// user's game files (game_ui_art.h; nothing of the game is stored in the port): the menu font Normal_00 as a
// Dear ImGui font, and the message-window corners, the cursor's corners, the Sheikah eye and gradients as
// textures. Every piece has a plain fallback (lines, fills) for when the files can't be read.
//
// Render thread only (the ImGui context's thread).
#pragma once
#include "imgui.h"

namespace game_style {

// the game's menu font as a font of `atlas` (size: the font's default size in pixels), with `fallback_ttf`
// merged in for characters the game lacks (null: none); null when the font can't be read (logged)
ImFont* add_font(ImFontAtlas* atlas, float size, const char* fallback_ttf);

// the pieces as textures, loaded the first time (false: none could be read; the helpers draw fallbacks)
bool pieces();

// a menu panel: dark body with clipped corners, an inner line and the message window's corner ornaments
void panel(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 line, float body_alpha);
// the cursor on the chosen item: a band fading to the right and the four corner marks with their glow,
// breathing slowly; `strong`: focused (else hovered / chosen without focus)
void cursor(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 col, bool strong);
// a rule from x0 to x1 at y, fading at both ends, with the message window's diamond in the middle
void rule(ImDrawList* dl, float x0, float x1, float y, ImU32 col, bool gem = true);
// the Sheikah eye, centred on c, h pixels high, with a soft glow behind it
void emblem(ImDrawList* dl, ImVec2 c, float h, ImU32 col);
// the side ornament (a bracket with a diamond) centred on c, h high; mirrored for the right side
void side(ImDrawList* dl, ImVec2 c, float h, ImU32 col, bool right);

}  // namespace game_style
