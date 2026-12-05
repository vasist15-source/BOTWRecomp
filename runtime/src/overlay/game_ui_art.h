// The game's own menu textures for the overlay's game style, read at run time from the user's game files
// (nothing of the game is stored in the port, as with game_font.h): the BFLIM pictures in
// Layout/Common.sblarc inside Pack/Bootup.pack (the update's, else the base game's), decoded from the
// Wii U layout (GX2 tiling, BC1-5) to straight RGBA.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace game_ui_art {

struct Image {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;  // w * h * 4, straight alpha
};

// timg/<name>.bflim from Common.sblarc (name without folder or extension): false with the reason in `why`
// (logged by the caller). Any thread; the archive is read once and kept while pictures are asked for.
bool load(const std::string& name, Image& out, std::string* why);
// drops the archive (about 6 MB) once the overlay has what it needs
void release();

// A font of the game (BFFNT in content/Font/Font_*.sbfarc, e.g. "Normal_00"): glyph sheets as coverage
// (one byte per pixel), cells, widths and the code map. Null with the reason in `why` when it can't be read.
struct Font {
    int height = 0, ascent = 0;          // line height and baseline from the cell top, in sheet pixels
    int cell_w = 0, cell_h = 0;          // a cell holds one glyph; cells are 1 pixel apart
    int per_row = 0, per_sheet = 0;      // cells per sheet row, per sheet
    int sheet_w = 0, sheet_h = 0;
    std::vector<std::vector<uint8_t>> sheets;
    struct Width { int8_t left = 0; uint8_t glyph = 0, advance = 0; };
    std::vector<Width> widths;           // by glyph index
    Width fallback;
    std::unordered_map<uint32_t, uint16_t> cmap;  // code point -> glyph index
    // the glyph of `code`, or -1
    int index(uint32_t code) const { auto it = cmap.find(code); return it == cmap.end() ? -1 : it->second; }
    const Width& width(int i) const { return i >= 0 && (size_t)i < widths.size() ? widths[i] : fallback; }
};
std::shared_ptr<const Font> font(const std::string& name, std::string* why);
bool parse_bffnt(const uint8_t* data, size_t size, Font& out, std::string* why);  // exposed for tests

// A BFLIM (Wii U layout picture) to RGBA: false if the data is no picture or uses a format not handled.
// Exposed for tests.
bool decode_bflim(const uint8_t* data, size_t size, Image& out, std::string* why);

}  // namespace game_ui_art
