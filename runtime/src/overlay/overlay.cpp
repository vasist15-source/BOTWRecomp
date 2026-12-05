#include <mutex>
// In-game settings overlay: the Dear ImGui user interface (see overlay.h). The renderers draw the
// resulting ImDrawData (gfx/overlay_metal.mm, gfx/vulkan/overlay.cpp); the hosts feed input and apply
// changes on their main thread (hostui.h).
#include "overlay.h"
#include "../aspect.h"
#include "../audio_out.h"
#include "guest_hud.h"
#include "gamepad_nav.h"
#include "pane_focus.h"
#include "../game_pause.h"
#include "../play_time.h"
#include "perf_average.h"
#ifdef __ANDROID__
#include "android_telemetry.h"
#endif

#include <algorithm>
#include <cstdarg>
#include <functional>
#include <atomic>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <set>
#include <thread>
#include <map>
#include <memory>
#include <vector>

#include "imgui.h"
#include "trace.h"
#include "hostui.h"
#include "controls_view.h"
#include "text_entry.h"
#include "game_style.h"
#include "../game_languages.h"
#include "../gfx/renderer.h"
#ifdef __ANDROID__
#include "../gfx/vulkan/android_driver.h"
#endif
#ifdef WWHD_HAS_VULKAN
#include "../gfx/vulkan/settings.h"
namespace gfxvk { bool buffer_cache_enabled(); }  // gfx/vulkan/buffer_cache.h
#endif
#include "../input.h"
#include "../input_map.h"
#include "../hle/amiibo.h"
#include "../mods/mods.h"
#include "../mods/cheats.h"
#include "../mods/distance.h"
#include "../mods/manager.h"
#include "../mods/mod_loader.h"
#include "../mods/code_patches.h"
#include "../mods/packages.h"
#include "../mods/graphic_packs.h"
#include "../mods/catalogue_client.h"
#include "../platform/https.h"
#include "guest_addr.h"
#include "../motion/motion.h"
#include "../platform/keycodes.h"
#include "../rumble.h"
#include "../interp.h"
#include "../runtime.h"
#include "../savestate.h"
#include "../screenshot.h"
#include "../render_prof.h"
#include "../perf_metrics.h"
#include "../dynres.h"
#include "../metalfx_opts.h"
#include "../build_info.h"
#include "../report_header.h"

namespace gx2 { uint64_t flips_presented(); uint64_t game_frames(); bool uncapped(); void set_uncapped(bool on); int fps_target(); void set_fps_target(int fps); }

namespace overlay {
namespace {

using clock = std::chrono::steady_clock;
double now_s() { return std::chrono::duration<double>(clock::now().time_since_epoch()).count(); }

std::atomic<bool> g_open{false};
std::atomic<bool> g_perf{false};
std::atomic<bool> g_metal_hud{false};
PerfAverage g_average;
std::atomic<float> g_density{1.0f};
std::atomic<double> g_last_frame{0};      // frame() ran (alive(): the game's text prompt can show)
const bool g_no_host = getenv("WWHD_NO_HOST_INPUT") != nullptr;  // test runs ignore the user's input
// ... except keys a test posts itself (WWHD_TEST_POST_KEYS, gfx/input.mm; the hidden test window never
// has the user's keyboard)
const bool g_no_host_keys = g_no_host && !getenv("WWHD_TEST_POST_KEYS");
bool g_pad_b_used = false;  // B answered a dialog this frame: it does not also close the menu
// what the open overlay shows: the settings window, or the Home menu (Home on a controller or the key
// bound to Home: Resume, Settings, Quit) and its quit confirmation. Settings opened from the Home menu
// go back to it (B, Esc, the close button); opened with F1 / Cmd+, / Select they close.
enum Screen : int { kScreenSettings, kScreenHome, kScreenQuit };
std::atomic<int> g_screen{kScreenSettings};
std::atomic<bool> g_settings_from_home{false};
std::atomic<bool> g_focus_screen{false};  // the screen just changed: it takes keyboard / controller focus
void open_screen(bool open, int screen);
void back();
void home_pressed();

// input events from the host's main thread, replayed into ImGui on the render thread
struct Event {
    enum Kind { Key, MousePos, MouseButton, Wheel, Focus, Text } kind;
    int code = 0;
    bool down = false;
    float x = 0, y = 0;
    int mods = 0;
    std::string text = {};  // Text: typed characters (UTF-8)
};
std::mutex g_mu;
std::vector<Event> g_events;
// the system clipboard as the host last read it (main thread, before it passes the paste shortcut on);
// Dear ImGui reads it on the render thread when Ctrl/Cmd+V reaches a text field
std::string g_clipboard;
std::atomic<bool> g_wants_text{false};  // a text field of the overlay has the keyboard
std::atomic<int> g_capture_key{-2};  // remap: key pressed while capturing (-2 none, -1 cancel, -3 clear)
std::atomic<bool> g_capturing_keys{false};
// keys held while the overlay is open (the Controls tab lights them; the game never sees them)
std::atomic<bool> g_held_keys[256];

void push(const Event& e) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_events.size() < 4096) g_events.push_back(e);
}

ImGuiKey imgui_key(int code) {
    switch (code) {
    case kVK_ANSI_A: return ImGuiKey_A; case kVK_ANSI_B: return ImGuiKey_B; case kVK_ANSI_C: return ImGuiKey_C;
    case kVK_ANSI_D: return ImGuiKey_D; case kVK_ANSI_E: return ImGuiKey_E; case kVK_ANSI_F: return ImGuiKey_F;
    case kVK_ANSI_G: return ImGuiKey_G; case kVK_ANSI_H: return ImGuiKey_H; case kVK_ANSI_I: return ImGuiKey_I;
    case kVK_ANSI_J: return ImGuiKey_J; case kVK_ANSI_K: return ImGuiKey_K; case kVK_ANSI_L: return ImGuiKey_L;
    case kVK_ANSI_M: return ImGuiKey_M; case kVK_ANSI_N: return ImGuiKey_N; case kVK_ANSI_O: return ImGuiKey_O;
    case kVK_ANSI_P: return ImGuiKey_P; case kVK_ANSI_Q: return ImGuiKey_Q; case kVK_ANSI_R: return ImGuiKey_R;
    case kVK_ANSI_S: return ImGuiKey_S; case kVK_ANSI_T: return ImGuiKey_T; case kVK_ANSI_U: return ImGuiKey_U;
    case kVK_ANSI_V: return ImGuiKey_V; case kVK_ANSI_W: return ImGuiKey_W; case kVK_ANSI_X: return ImGuiKey_X;
    case kVK_ANSI_Y: return ImGuiKey_Y; case kVK_ANSI_Z: return ImGuiKey_Z;
    case kVK_ANSI_0: return ImGuiKey_0; case kVK_ANSI_1: return ImGuiKey_1; case kVK_ANSI_2: return ImGuiKey_2;
    case kVK_ANSI_3: return ImGuiKey_3; case kVK_ANSI_4: return ImGuiKey_4; case kVK_ANSI_5: return ImGuiKey_5;
    case kVK_ANSI_6: return ImGuiKey_6; case kVK_ANSI_7: return ImGuiKey_7; case kVK_ANSI_8: return ImGuiKey_8;
    case kVK_ANSI_9: return ImGuiKey_9;
    case kVK_Return: case kVK_ANSI_KeypadEnter: return ImGuiKey_Enter;
    case kVK_Tab: return ImGuiKey_Tab;
    case kVK_Space: return ImGuiKey_Space;
    case kVK_Delete: return ImGuiKey_Backspace;
    case kVK_ForwardDelete: return ImGuiKey_Delete;
    case kVK_Escape: return ImGuiKey_Escape;
    case kVK_LeftArrow: return ImGuiKey_LeftArrow; case kVK_RightArrow: return ImGuiKey_RightArrow;
    case kVK_UpArrow: return ImGuiKey_UpArrow; case kVK_DownArrow: return ImGuiKey_DownArrow;
    case kVK_Home: return ImGuiKey_Home; case kVK_End: return ImGuiKey_End;
    case kVK_PageUp: return ImGuiKey_PageUp; case kVK_PageDown: return ImGuiKey_PageDown;
    case kVK_Shift: return ImGuiKey_LeftShift; case kVK_RightShift: return ImGuiKey_RightShift;
    case kVK_Control: return ImGuiKey_LeftCtrl; case kVK_RightControl: return ImGuiKey_RightCtrl;
    case kVK_Option: return ImGuiKey_LeftAlt; case kVK_RightOption: return ImGuiKey_RightAlt;
    case kVK_Command: return ImGuiKey_LeftSuper; case kVK_RightCommand: return ImGuiKey_RightSuper;
    default: return ImGuiKey_None;
    }
}

// ---------------------------------------------------------------- UI state (render thread)
// Mods: BotW content mods (mods/mod_loader.h), not Wind Waker's code mods; no Saves: save states have no
// menu or shortcut (removed 2026-11-06)
enum Tab { kGraphics, kDisplay, kAudio, kControls, kKeyboard, kCheats, kMods, kAbout, kTabs };
const char* const kTabNames[kTabs] = {"Graphics", "Display", "Audio", "Controls", "Keyboard & Mouse", "Cheats", "Mods", "Language & About"};
const char* const kTabIds[kTabs] = {"graphics", "display", "audio", "controls", "keyboard", "cheats", "mods", "about"};

struct Ui {
    bool init = false;
    int tab = kGraphics, select_tab = -1;  // select_tab: switch to this tab next frame (shoulder buttons, tests)
    double last_time = 0;
    // controller
    float values[input_map::kPadCount] = {};
    float prev[input_map::kPadCount] = {};
    GamepadNavigation gamepad_navigation;
    PaneFocus pane;  // settings window: the controller's focus is in the sidebar or in the page
    ImVec2 mouse_position = {-FLT_MAX, -FLT_MAX};
    double options_since = -1;
    bool options_latched = false;
    // remap capture: action, column (0, 1 keys; 2 controller)
    int cap_action = -1, cap_col = 0;
    bool cap_pad_released = false;
    double cap_started = 0;
    std::string cap_note;
    // performance
    double fps_t0 = 0, fps = 0;
    uint64_t fps_n0 = 0;
    float frame_ms[120] = {};
    int frame_i = 0;
    double last_present = 0;
    // language (applies on the next start)
    int language = -1;
    int language_at_start = -1;  // the language this start runs with (game_lang: the one on the disc)
    int language_region = 0;     // game_lang region of a language source (0: the installed game)
    int language_region_at_start = 0;
    bool linearized = false;
    bool just_opened = false;
    bool list_view = false;  // Controls: the table instead of the drawing
    int hover_action = -1;   // Controls: input under the cursor (status line)
};
Ui U;

bool controller_down(int p) { return U.values[p] > 0.5f; }
bool controller_pressed(int p) { return U.values[p] > 0.5f && U.prev[p] <= 0.5f; }
bool navigation_pressed(int p) { return U.gamepad_navigation.pressed(U.values, U.prev, p); }

void post_changed(std::function<void()> fn) {
    hostui::post([fn] {
        fn();
        hostui::graphics_changed();
    });
}

// ---------------------------------------------------------------- style
// macOS dark appearance on Liquid Glass: the Metal renderer blurs the game picture behind every window
// (GlassPanel); the windows themselves draw no background then, only cards, controls and text.
std::atomic<bool> g_glass{false};   // the renderer can draw Liquid Glass (Metal)
std::vector<GlassPanel> g_panels;  // this frame's (frame(), render thread)
ImFont* g_font = nullptr;          // the theme's body font: SF Pro (Liquid Glass) / Avenir Next (game style)
ImFont* g_bold = nullptr;          // the same, heavier: titles
ImFont* g_glass_font = nullptr;    // SF Pro (system font), Arial Unicode merged in for missing glyphs
ImFont* g_glass_bold = nullptr;
ImFont* g_game_font = nullptr;     // Avenir Next Medium / Demi Bold (null: not on this system, SF Pro then)
ImFont* g_game_bold = nullptr;

// The menus' look (Settings > Display > Menu style): macOS Liquid Glass, or the game style: the game's own
// menu font, message-window ornaments, cursor and Sheikah eye, read at run time from the user's game files
// (game_style.h), on dark panels with a warm white cursor.
// The pause: Settings > Display > Pause the game while the menu is open (game_pause.h).
enum Theme : int { kThemeGlass, kThemeGame };
std::atomic<int> g_theme{kThemeGlass};
std::atomic<bool> g_pause_on{true};
bool game_theme() { return g_theme.load(std::memory_order_relaxed) == kThemeGame; }
bool glass_on() { return g_glass.load(std::memory_order_relaxed) && !game_theme(); }

// the theme's colours (apply_theme)
ImVec4 kAccent(0.04f, 0.52f, 1.00f, 1.0f);         // systemBlue (dark)
ImVec4 kAccentHover(0.20f, 0.60f, 1.00f, 1.0f);
ImVec4 kAccentDown(0.02f, 0.42f, 0.88f, 1.0f);
ImVec4 kLabel(1.0f, 1.0f, 1.0f, 0.92f);            // labelColor
ImVec4 kSecondary(0.92f, 0.92f, 0.96f, 0.58f);     // secondaryLabelColor
ImVec4 kOrange(1.0f, 0.62f, 0.04f, 1.0f);          // systemOrange
ImVec4 kRed(1.0f, 0.37f, 0.34f, 1.0f);             // close button
// game style only: the cursor's warm white, the lines' off-white, the Sheikah blue of the eye
const ImVec4 kGlow(1.00f, 0.91f, 0.60f, 1.0f);
const ImVec4 kCream(0.94f, 0.93f, 0.88f, 1.0f);
const ImVec4 kSheikah(0.38f, 0.84f, 1.00f, 1.0f);
const float kTitleSize = 24.0f, kSectionSize = 13.0f, kSmallSize = 13.0f, kBodySize = 16.0f;

ImU32 col32(const ImVec4& c) { return ImGui::GetColorU32(c); }  // with the style's (disabled) alpha
ImVec4 with_alpha(ImVec4 c, float a) { c.w = a; return c; }

void setup_style() {
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 26;      // Tahoe's large window corners
    s.ChildRounding = 14;
    s.FrameRounding = 12;       // capsule buttons, fields and sliders
    s.PopupRounding = 14;
    s.GrabRounding = 12;
    s.TabRounding = 8;
    s.ScrollbarRounding = 12;
    s.WindowPadding = ImVec2(16, 14);
    s.FramePadding = ImVec2(12, 5);
    s.ItemSpacing = ImVec2(10, 8);
    s.ItemInnerSpacing = ImVec2(8, 6);
    s.CellPadding = ImVec2(8, 5);
    s.WindowBorderSize = 0;
    s.ChildBorderSize = 0;
    s.PopupBorderSize = 0;
    s.FrameBorderSize = 0;
    s.TabBorderSize = 0;
    s.ScrollbarSize = 10;
    s.GrabMinSize = 18;
    s.DisabledAlpha = 0.42f;
    s.SeparatorTextBorderSize = 1;
    s.WindowTitleAlign = ImVec2(0.5f, 0.5f);
    ImVec4* c = s.Colors;
    c[ImGuiCol_Text] = kLabel;
    c[ImGuiCol_TextDisabled] = ImVec4(1, 1, 1, 0.38f);
    c[ImGuiCol_ChildBg] = ImVec4(1, 1, 1, 0.055f);        // the grouped cards
    c[ImGuiCol_Border] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_TitleBgCollapsed] = ImVec4(1, 1, 1, 0.04f);
    c[ImGuiCol_FrameBg] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(1, 1, 1, 0.15f);
    c[ImGuiCol_FrameBgActive] = ImVec4(1, 1, 1, 0.20f);
    c[ImGuiCol_Button] = ImVec4(1, 1, 1, 0.12f);
    c[ImGuiCol_ButtonHovered] = ImVec4(1, 1, 1, 0.18f);
    c[ImGuiCol_ButtonActive] = ImVec4(1, 1, 1, 0.26f);
    c[ImGuiCol_Header] = ImVec4(1, 1, 1, 0.10f);           // a selected list row
    c[ImGuiCol_HeaderHovered] = with_alpha(kAccent, 0.85f); // menu highlight
    c[ImGuiCol_HeaderActive] = kAccent;
    c[ImGuiCol_Tab] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_TabHovered] = ImVec4(1, 1, 1, 0.16f);
    c[ImGuiCol_TabSelected] = ImVec4(1, 1, 1, 0.20f);
    c[ImGuiCol_CheckMark] = ImVec4(1, 1, 1, 1);
    c[ImGuiCol_SliderGrab] = ImVec4(1, 1, 1, 0.95f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(1, 1, 1, 1);
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_SeparatorHovered] = ImVec4(1, 1, 1, 0.20f);
    c[ImGuiCol_SeparatorActive] = kAccent;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(1, 1, 1, 0.22f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1, 1, 1, 0.32f);
    c[ImGuiCol_ScrollbarGrabActive] = ImVec4(1, 1, 1, 0.42f);
    c[ImGuiCol_ResizeGrip] = c[ImGuiCol_ResizeGripHovered] = c[ImGuiCol_ResizeGripActive] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PlotLines] = kAccent;
    c[ImGuiCol_PlotHistogram] = kAccent;
    c[ImGuiCol_TextSelectedBg] = with_alpha(kAccent, 0.40f);
    c[ImGuiCol_NavCursor] = ImVec4(0.30f, 0.66f, 1.0f, 1.0f);  // the focus ring (keyboard / controller)
    c[ImGuiCol_TableHeaderBg] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_TableBorderStrong] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_TableBorderLight] = ImVec4(1, 1, 1, 0.07f);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    if (!game_theme()) return;
    // game style: squarer shapes, thin cream frames, the cyan highlight
    s.WindowRounding = 5;
    s.ChildRounding = 3;
    s.FrameRounding = 3;
    s.PopupRounding = 3;
    s.GrabRounding = 2;
    s.TabRounding = 2;
    s.ScrollbarRounding = 2;
    s.ChildBorderSize = 1;
    c[ImGuiCol_TextDisabled] = with_alpha(kCream, 0.40f);
    c[ImGuiCol_ChildBg] = ImVec4(1, 1, 1, 0.03f);
    c[ImGuiCol_Border] = with_alpha(kCream, 0.20f);
    c[ImGuiCol_FrameBg] = ImVec4(1, 1, 1, 0.07f);
    c[ImGuiCol_FrameBgHovered] = with_alpha(kGlow, 0.16f);
    c[ImGuiCol_FrameBgActive] = with_alpha(kGlow, 0.26f);
    c[ImGuiCol_Button] = ImVec4(1, 1, 1, 0.07f);
    c[ImGuiCol_ButtonHovered] = with_alpha(kGlow, 0.20f);
    c[ImGuiCol_ButtonActive] = with_alpha(kGlow, 0.32f);
    c[ImGuiCol_Header] = with_alpha(kGlow, 0.14f);
    c[ImGuiCol_HeaderHovered] = with_alpha(kGlow, 0.24f);
    c[ImGuiCol_HeaderActive] = with_alpha(kGlow, 0.34f);
    c[ImGuiCol_CheckMark] = kCream;
    c[ImGuiCol_SliderGrab] = kCream;
    c[ImGuiCol_SliderGrabActive] = kGlow;
    c[ImGuiCol_Separator] = with_alpha(kCream, 0.20f);
    c[ImGuiCol_SeparatorHovered] = with_alpha(kCream, 0.35f);
    c[ImGuiCol_SeparatorActive] = kGlow;
    c[ImGuiCol_ScrollbarGrab] = with_alpha(kCream, 0.22f);
    c[ImGuiCol_ScrollbarGrabHovered] = with_alpha(kCream, 0.32f);
    c[ImGuiCol_ScrollbarGrabActive] = with_alpha(kCream, 0.42f);
    c[ImGuiCol_PlotLines] = c[ImGuiCol_PlotHistogram] = kGlow;
    c[ImGuiCol_TextSelectedBg] = with_alpha(kGlow, 0.35f);
    c[ImGuiCol_NavCursor] = kGlow;
    c[ImGuiCol_TableHeaderBg] = ImVec4(1, 1, 1, 0.05f);
    c[ImGuiCol_TableBorderStrong] = with_alpha(kCream, 0.18f);
    c[ImGuiCol_TableBorderLight] = with_alpha(kCream, 0.10f);
}

// the colours, style and fonts of the chosen theme (render thread, between frames)
void apply_theme() {
    if (game_theme()) {
        kAccent = ImVec4(0.52f, 0.44f, 0.22f, 1.0f);  // the cursor's gold, dimmed: fills under white text
        kAccentHover = ImVec4(0.60f, 0.51f, 0.26f, 1.0f);
        kAccentDown = ImVec4(0.44f, 0.37f, 0.18f, 1.0f);
        kLabel = ImVec4(0.96f, 0.95f, 0.91f, 0.97f);
        kSecondary = ImVec4(0.80f, 0.79f, 0.74f, 0.66f);
        kOrange = ImVec4(0.98f, 0.70f, 0.25f, 1.0f);
        kRed = ImVec4(0.95f, 0.40f, 0.33f, 1.0f);
    } else {
        kAccent = ImVec4(0.04f, 0.52f, 1.00f, 1.0f);
        kAccentHover = ImVec4(0.20f, 0.60f, 1.00f, 1.0f);
        kAccentDown = ImVec4(0.02f, 0.42f, 0.88f, 1.0f);
        kLabel = ImVec4(1.0f, 1.0f, 1.0f, 0.92f);
        kSecondary = ImVec4(0.92f, 0.92f, 0.96f, 0.58f);
        kOrange = ImVec4(1.0f, 0.62f, 0.04f, 1.0f);
        kRed = ImVec4(1.0f, 0.37f, 0.34f, 1.0f);
    }
    setup_style();
    const bool game_fonts = game_theme() && g_game_font;
    g_font = game_fonts ? g_game_font : g_glass_font;
    g_bold = game_fonts ? g_game_bold : g_glass_bold;
    ImGui::GetIO().FontDefault = g_font;
}

// Settings > Display > Menu: the style (remembered as menuStyle = glass / game) and the pause (menuPause)
void set_menu_style(int theme) {
    if (g_theme.exchange(theme) == theme) return;
    LOG("[overlay] menu style: %s", theme == kThemeGame ? "game style" : "Liquid Glass");
    hostui::post([theme] { hostui::set("menuStyle", theme == kThemeGame ? "game" : "glass"); });
}
void set_menu_pause(bool on) {
    if (g_pause_on.exchange(on) == on) return;
    game_pause::wanted = on && g_open.load();
    LOG("[overlay] pause while the menu is open: %s", on ? "on" : "off");
    hostui::post([on] { hostui::set("menuPause", on ? "1" : "0"); });
}

// game style: a window's panel (game_style::panel), drawn under its content; the window itself draws no
// background (game_window_bg)
void game_frame(ImDrawList* dl, ImVec2 a, ImVec2 b, float body_alpha = 0.97f) {
    game_style::panel(dl, a, b, col32(kCream), body_alpha);
}
// game style: the cursor on the chosen item (game_style::cursor)
void game_select(ImDrawList* dl, ImVec2 a, ImVec2 b, bool strong = true) {
    game_style::cursor(dl, a, b, col32(kGlow), strong);
}
// game style: before Begin of a window that draws game_frame: no background or border of its own
struct GameWindowBg {
    bool on;
    explicit GameWindowBg(bool game) : on(game) {
        if (!on) return;
        ImGui::SetNextWindowBgAlpha(0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    }
    ~GameWindowBg() { if (on) ImGui::PopStyleVar(); }
};

// the window backgrounds: none on glass; dense dark ones where the renderer has no glass (Vulkan)
void apply_backgrounds() {
    ImVec4* c = ImGui::GetStyle().Colors;
    const bool glass = glass_on();
    // sRGB targets blend in linear light: the fallback stays dense
    const bool game = game_theme();
    c[ImGuiCol_WindowBg] = glass ? ImVec4(0, 0, 0, 0) : game ? ImVec4(0.016f, 0.024f, 0.032f, 0.90f) : ImVec4(0.11f, 0.11f, 0.13f, 0.97f);
    c[ImGuiCol_PopupBg] = glass ? ImVec4(0, 0, 0, 0) : game ? ImVec4(0.02f, 0.03f, 0.04f, 0.96f) : ImVec4(0.15f, 0.15f, 0.17f, 0.98f);
    c[ImGuiCol_ModalWindowDimBg] = glass ? ImVec4(0, 0, 0, 0) : ImVec4(0, 0, 0, game ? 0.45f : 0.35f);  // glass: the renderer dims
    if (game) c[ImGuiCol_Border] = with_alpha(kCream, 0.30f);
    ImGui::GetStyle().WindowBorderSize = glass ? 0.0f : 1.0f;
    ImGui::GetStyle().PopupBorderSize = glass ? 0.0f : 1.0f;
}

// SF Pro (the system font) with Arial Unicode merged in for the glyphs it lacks; Dear ImGui's own
// scalable font where neither exists
void setup_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    auto exists = [](const char* path) {
        FILE* f = fopen(path, "rb");
        if (f) fclose(f);
        return f != nullptr;
    };
    auto add = [&](const char* path, float multiply) -> ImFont* {
        ImFontConfig cfg;
        cfg.RasterizerMultiply = multiply;
        ImFont* f = io.Fonts->AddFontFromFileTTF(path, kBodySize, &cfg);
        if (!f) return nullptr;
#if defined(__APPLE__)
        static const char* const fallback = "/System/Library/Fonts/Supplemental/Arial Unicode.ttf";
        if (strcmp(path, fallback) && exists(fallback)) {
            ImFontConfig merge;
            merge.MergeMode = true;
            merge.RasterizerMultiply = multiply;
            io.Fonts->AddFontFromFileTTF(fallback, kBodySize, &merge);
        }
#endif
        return f;
    };
    static const char* const candidates[] = {
#if defined(__APPLE__)
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
#elif defined(_WIN32)
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
#else
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
#endif
    };
    for (const char* path : candidates) {
        if (!exists(path)) continue;
        if ((g_font = add(path, 1.0f))) {
            g_bold = add(path, 1.6f);  // the variable font's default instance is Regular: heavier coverage for titles
            LOG("[overlay] font %s", path);
            break;
        }
    }
    if (!g_font) {
        ImFontConfig cfg;
        cfg.SizePixels = kBodySize;
        g_font = io.Fonts->AddFontDefaultVector(&cfg);
    }
    if (!g_bold) g_bold = g_font;
    g_glass_font = g_font;
    g_glass_bold = g_bold;
    // the game style's lettering: the game's own menu font (one weight, titles larger), the system font
    // merged in for what it lacks; Avenir Next where the game's font can't be read
    const char* merge_ttf = nullptr;
    for (const char* path : candidates)
        if (!merge_ttf && exists(path)) merge_ttf = path;
    if ((g_game_font = game_style::add_font(io.Fonts, kBodySize, merge_ttf))) g_game_bold = g_game_font;
#if defined(__APPLE__)
    // Avenir Next Medium and Demi Bold (faces 5 and 2 of the collection)
    static const char* const avenir = "/System/Library/Fonts/Avenir Next.ttc";
    if (!g_game_font && exists(avenir)) {
        auto face = [&](int index) -> ImFont* {
            ImFontConfig cfg;
            cfg.FontNo = index;
            ImFont* f = io.Fonts->AddFontFromFileTTF(avenir, kBodySize, &cfg);
            static const char* const fallback = "/System/Library/Fonts/Supplemental/Arial Unicode.ttf";
            if (f && exists(fallback)) {
                ImFontConfig merge;
                merge.MergeMode = true;
                io.Fonts->AddFontFromFileTTF(fallback, kBodySize, &merge);
            }
            return f;
        };
        g_game_font = face(5);
        g_game_bold = g_game_font ? face(2) : nullptr;
        if (!g_game_bold) g_game_bold = g_game_font;
    }
#endif
    io.FontDefault = g_font;
}

void init_context() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // nothing written next to the game
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "wwhd";
    io.ConfigNavCaptureKeyboard = true;
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    pio.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* {
        static std::string copy;
        std::lock_guard<std::mutex> lk(g_mu);
        copy = g_clipboard;
        return copy.c_str();
    };
    pio.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        std::string copy = text ? text : "";
        { std::lock_guard<std::mutex> lk(g_mu); g_clipboard = copy; }
        hostui::post([copy] { hostui::set_clipboard(copy); });
    };
    setup_style();
    setup_fonts();
    ImGui::GetStyle().FontSizeBase = kBodySize;
    U.init = true;
}

// ---------------------------------------------------------------- test switch
struct TestSwitch {
    bool open = false, perf = false;
    int tab = -1;
    uint64_t at = 1;
    bool done = false;
};
TestSwitch parse_test() {
    TestSwitch t;
    const char* e = getenv("WWHD_TEST_OVERLAY");
    if (!e || !*e) { t.done = true; return t; }
    std::string s = e;
    if (size_t at = s.find('@'); at != std::string::npos) {
        t.at = strtoull(s.c_str() + at + 1, nullptr, 10);
        s.resize(at);
    }
    std::string what = s, tab;
    if (size_t c = s.find(':'); c != std::string::npos) { what = s.substr(0, c); tab = s.substr(c + 1); }
    t.open = what == "open";
    t.perf = what == "perf";
    for (int i = 0; i < kTabs; i++)
        if (tab == kTabIds[i]) t.tab = i;
    return t;
}

// ---------------------------------------------------------------- controller
// debug: WWHD_TEST_PAD=320-400:B+LeftStickRight:0.8+LeftStickUp:0.4 holds host controller inputs
// (controls.json names, value 1 unless given) during TV frames 320..400. They reach only the
// Controls tab's live display and the game's text prompt (not the menu navigation, capture or the game).
void test_pad(float* v) {
    struct Hold { uint64_t from, to; int pad; float value; };
    static const std::vector<Hold> holds = [] {
        std::vector<Hold> out;
        const char* e = getenv("WWHD_TEST_PAD");
        while (e && *e) {
            unsigned long long a, b;
            int n;
            if (sscanf(e, "%llu-%llu:%n", &a, &b, &n) != 2) break;
            e += n;
            for (;;) {
                size_t len = strcspn(e, "+,");
                std::string item(e, len), id = item;
                float value = 1;
                if (size_t c = item.find(':'); c != std::string::npos) { id = item.substr(0, c); value = (float)atof(item.c_str() + c + 1); }
                int p = input_map::pad_from_id(id);
                if (p > 0) out.push_back({a, b, p, value});
                else LOG("[overlay] WWHD_TEST_PAD: unknown controller input %s", id.c_str());
                e += len;
                if (*e != '+') break;
                e++;
            }
            if (*e != ',') break;
            e++;
        }
        return out;
    }();
    const uint64_t f = render::frame_count();
    for (const Hold& h : holds)
        if (f >= h.from && f <= h.to) v[h.pad] = std::max(v[h.pad], h.value);
}

void read_controller() {
    std::copy(std::begin(U.values), std::end(U.values), std::begin(U.prev));
    if (g_no_host) {
        std::fill(std::begin(U.values), std::end(U.values), 0.0f);
        return;
    }
    input::host_controller_values(U.values);
    using namespace input_map;
    const double t = now_s();
    // Home (the controller input bound to Home, the Guide / PS button by default): the Home menu, a
    // press again resumes; Select / Minus (View / Share): held half a second opens Settings, a press closes
    const int home = input_map::current().pad[input_map::kHome];
    if (U.cap_action < 0 && home > kPadNone && home < kPadCount && controller_pressed(home)) home_pressed();
    if (controller_down(kPadOptions)) {
        if (!U.options_latched) {
            if (is_open()) {
                set_open(false);
                U.options_latched = true;
            } else {
                if (U.options_since < 0) U.options_since = t;
                if (t - U.options_since >= 0.5) {
                    set_open(true);
                    U.options_latched = true;
                }
            }
        }
    } else {
        U.options_since = -1;
        U.options_latched = false;
    }
}

// ---------------------------------------------------------------- widgets
void help(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("%s", text);
}

// System Settings layout: a page is a column of grouped cards, each under a small secondary title.
// heading() closes the open card and starts the next one; outside the page (tables, popups) it is
// only the title.
ImGuiWindow* g_page = nullptr;  // the settings page child
ImGuiWindow* g_card = nullptr;  // the open card (a child of the page)
void close_card() {
    if (g_card && ImGui::GetCurrentWindow() == g_card && !ImGui::GetCurrentTable()) {
        ImGui::EndChild();
        g_card = nullptr;
    }
}
void section_title(const char* text) {
    ImGui::PushFont(g_bold, kSectionSize);
    ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}
void heading(const char* text, bool card = true) {
    close_card();
    const bool page = ImGui::GetCurrentWindow() == g_page && !ImGui::GetCurrentTable();
    if (page && ImGui::GetCursorPosY() > ImGui::GetStyle().ItemSpacing.y * 2) ImGui::Dummy(ImVec2(0, 6));
    else if (!page) ImGui::Spacing();
    if (page) ImGui::Indent(4);
    section_title(text);
    if (page) ImGui::Unindent(4);
    if (page && card) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 12));
        ImGui::BeginChild(text, ImVec2(0, 0),
                          ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened,
                          ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        g_card = ImGui::GetCurrentWindow();
    }
}
void note(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ImGui::PushFont(nullptr, kSmallSize);
    ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
    ImGui::TextWrappedV(fmt, ap);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    va_end(ap);
}
void warn(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void warn(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ImGui::PushFont(nullptr, kSmallSize);
    ImGui::PushStyleColor(ImGuiCol_Text, kOrange);
    ImGui::TextWrappedV(fmt, ap);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    va_end(ap);
}

// a filled accent button (the default action: Done)
bool primary_button(const char* label) {
    ImGui::PushStyleColor(ImGuiCol_Button, kAccent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentDown);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    const bool clicked = ImGui::Button(label);
    ImGui::PopStyleColor(4);
    return clicked;
}
// right-aligned Done button of a sheet
bool done_button() {
    const char* label = "Done";
    const float w = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::Spacing();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - w));
    return primary_button(label);
}
void sheet_title(const char* text) {
    ImGui::PushFont(g_bold, 19.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopFont();
    ImGui::Spacing();
}

// one choice of a group (was a radio button): a capsule, filled with the accent colour when chosen.
// Returns true when it was chosen now.
bool radio(const char* label, bool active, bool enabled = true) {
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, game_theme() ? 3.0f : ImGui::GetFrameHeight() * 0.5f);
    if (active) {
        ImGui::PushStyleColor(ImGuiCol_Button, kAccent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentDown);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1, 1, 1, 0.08f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.16f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1, 1, 1, 0.24f));
        ImGui::PushStyleColor(ImGuiCol_Text, kLabel);
    }
    const bool clicked = ImGui::Button(label) && !active;
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar();
    ImGui::EndDisabled();
    return clicked;
}

// a macOS switch (capsule track, white knob that slides over), then the label
bool toggle(const char* label, bool* v) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (w->SkipItems) return false;
    ImGuiContext& g = *ImGui::GetCurrentContext();
    const ImGuiStyle& st = g.Style;
    const ImGuiID id = w->GetID(label);
    const ImVec2 label_size = ImGui::CalcTextSize(label, nullptr, true);
    const float fh = ImGui::GetFrameHeight(), h = std::round(fh * 0.78f), tw = std::round(h * 1.72f);
    const ImVec2 pos = w->DC.CursorPos;
    const ImRect bb(pos, ImVec2(pos.x + tw + (label_size.x > 0 ? st.ItemInnerSpacing.x + 2 + label_size.x : 0), pos.y + fh));
    ImGui::ItemSize(bb, st.FramePadding.y);
    if (!ImGui::ItemAdd(bb, id)) return false;
    bool hovered = false, held = false;
    const bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held);
    if (pressed) {
        *v = !*v;
        ImGui::MarkItemEdited(id);
    }
    float* t = ImGui::GetStateStorage()->GetFloatRef(id, *v ? 1.0f : 0.0f);
    const float step = g.IO.DeltaTime * 9.0f;
    *t = *v ? std::min(1.0f, *t + step) : std::max(0.0f, *t - step);
    const float e = *t * *t * (3 - 2 * *t);
    const ImVec2 a(pos.x, pos.y + std::round((fh - h) * 0.5f)), b(a.x + tw, a.y + h);
    ImVec4 off(1, 1, 1, hovered ? 0.24f : 0.17f);
    ImVec4 on = hovered ? kAccentHover : kAccent;
    ImVec4 track(off.x + (on.x - off.x) * e, off.y + (on.y - off.y) * e, off.z + (on.z - off.z) * e, off.w + (on.w - off.w) * e);
    ImDrawList* dl = w->DrawList;
    const bool game = game_theme();
    if (game) track = ImVec4(off.x + (on.x - off.x) * e, off.y + (on.y - off.y) * e, off.z + (on.z - off.z) * e, 0.10f + (1.0f - 0.10f) * e);
    dl->AddRectFilled(a, b, col32(track), game ? 3.0f : h * 0.5f);
    if (game) dl->AddRect(a, b, col32(with_alpha(e > 0.5f ? kGlow : kCream, e > 0.5f ? 0.80f : 0.30f)), 3.0f);
    const float kr = h * 0.5f - 2.0f;
    const float knob_w = held ? kr * 0.35f : 0.0f;  // the knob stretches while pressed
    const ImVec2 kc(a.x + h * 0.5f + e * (tw - h), a.y + h * 0.5f);
    dl->AddRectFilled(ImVec2(kc.x - kr - knob_w * (1 - e), kc.y - kr + 1), ImVec2(kc.x + kr + knob_w * e, kc.y + kr + 1),
                      col32(ImVec4(0, 0, 0, 0.22f)), kr);
    dl->AddRectFilled(ImVec2(kc.x - kr - knob_w * (1 - e), kc.y - kr), ImVec2(kc.x + kr + knob_w * e, kc.y + kr),
                      col32(game ? kCream : ImVec4(1, 1, 1, 1)), game ? 2.0f : kr);
    if (label_size.x > 0) ImGui::RenderText(ImVec2(b.x + st.ItemInnerSpacing.x + 2, pos.y + st.FramePadding.y), label);
    ImGui::RenderNavCursor(ImRect(a, b), id, ImGuiNavRenderCursorFlags_None, h * 0.5f);
    return pressed;
}
bool check(const char* label, bool value, bool* out, bool enabled = true) {
    ImGui::BeginDisabled(!enabled);
    bool v = value;
    bool changed = toggle(label, &v);
    ImGui::EndDisabled();
    *out = v;
    return changed;
}

// Sliders a controller (or the arrow keys) moves as soon as one has the focus: Left/Right step it, as
// in game menus. Dear ImGui's own way (A, then Left/Right) still works; Left no longer leaves the page
// from a slider, and Right no longer jumps to a setting beside it. 0: unchanged, 1: dragged (save when
// ImGui::IsItemDeactivatedAfterEdit), 2: stepped (a finished change: save it)
int slider_step_dir() {
    if (!ImGui::IsItemFocused() || ImGui::IsItemActive() || (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled)) return 0;
    const bool pad = U.gamepad_navigation.controller_active();
    const bool left = ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true) ||
                      (pad && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft, true)));
    const bool right = ImGui::IsKeyPressed(ImGuiKey_RightArrow, true) ||
                       (pad && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight, true)));
    if (left == right) return 0;
    ImGui::NavMoveRequestCancel();  // the press moves the value, not the focus
    if (left) U.pane.keep_left();
    return left ? -1 : 1;
}
// step: how much one press moves it (0: a twentieth of the range; logarithmic sliders by a factor)
int slider_float(const char* label, float* v, float lo, float hi, const char* fmt = "%.3f", ImGuiSliderFlags flags = 0,
                 float step = 0) {
    if (ImGui::SliderFloat(label, v, lo, hi, fmt, flags)) return 1;
    const int dir = slider_step_dir();
    if (!dir) return 0;
    const float before = *v;
    if (step > 0) *v += dir * step;
    else if ((flags & ImGuiSliderFlags_Logarithmic) && lo > 0) *v *= std::pow(hi / lo, dir / 20.0f);
    else *v += dir * (hi - lo) / 20.0f;
    *v = std::clamp(*v, lo, hi);
    return *v != before ? 2 : 0;
}
int slider_int(const char* label, int* v, int lo, int hi, const char* fmt = "%d", ImGuiSliderFlags flags = 0) {
    if (ImGui::SliderInt(label, v, lo, hi, fmt, flags)) return 1;
    const int dir = slider_step_dir();
    if (!dir) return 0;
    const int before = *v;
    *v = std::clamp(*v + dir, lo, hi);
    return *v != before ? 2 : 0;
}

// ---------------------------------------------------------------- tabs
// the Screenshot binding (Controls tab) and the folder (Display page)
void screenshots_section() {
    heading("Screenshots");
    const input_map::Mapping m = input_map::current();
    std::string keys;
    for (int k : m.keys[input_map::kScreenshot])
        if (k != input_map::kNoKey) keys += (keys.empty() ? "" : " or ") + input_map::key_label(k);
    if (m.pad[input_map::kScreenshot] != input_map::kPadNone)
        keys += (keys.empty() ? "controller " : " or controller ") + std::string(input_map::pad_short_label(m.pad[input_map::kScreenshot]));
    if (keys.empty()) note("Screenshot is not bound: set a key in Controls (Screenshot).");
    else note("%s in game saves the TV picture as a PNG at the internal resolution, without this menu (change the key in Controls).", keys.c_str());
    if (hostui::can_open_folder()) {
        if (ImGui::Button("Show in Finder")) {
            std::string d = screenshot::dir();
            hostui::post([d] { hostui::open_folder(d); });
        }
        ImGui::SameLine();
    }
    ImGui::AlignTextToFramePadding();
    ImGui::PushFont(nullptr, kSmallSize);
    ImGui::TextDisabled("%s", screenshot::dir().c_str());
    ImGui::PopFont();
}

std::string performance_device() {
    std::string device = render::device();
#ifdef __APPLE__
    if (!render::vulkan()) device += ", driver: " + reporthdr::os_description();
#endif
#ifdef __ANDROID__
    const auto driver = gfxvk::drivers::active_name();
    if (!driver.empty()) device += " (" + driver + ")";
#endif
    return device.empty() ? "GPU/driver: n/a" : device;
}

std::string performance_report() {
    float sum = 0, worst = 0;
    for (float f : U.frame_ms) { sum += f; worst = std::max(worst, f); }
    char frame[180];
    snprintf(frame, sizeof frame, "FPS %.1f (average %.1f), frame %.2f ms (worst %.2f), average game frames/s %.1f\n",
             U.fps, g_average.fps, sum / 120.0f, worst, g_average.logic);
    std::string report = std::string(frame) + perf::summary();
    if (!render::vulkan()) report += dynres::status() + "\n";
#ifdef __ANDROID__
    report += android_telemetry() + "\n";
#endif
    report += "CPU time is thread running time per output frame. GPU on Metal is busy time per frame (gaps and stalls left out); on Vulkan, submission intervals that may include stalls.\n";
    const std::string detailed = rprof::latest_report();
    report += detailed.empty() ? "No detailed report yet: play for a few seconds, then copy again.\n" : detailed;
    // which build, system, GPU and rendering-path switches (report_header.h)
    reporthdr::Info h;
    h.version = build::version();
    h.commit = build::commit();
    h.os = reporthdr::os_description();
    h.gpu = performance_device();
    h.renderer = render::vulkan() ? "Vulkan" : "Metal";
    h.host = hostui::name();
    h.fps = interp::mode() == 2 ? "true 60 fps" : interp::mode() == 1 ? "60 fps interpolation" : "30 fps";
    h.scale = hostui::res_scale();
#ifdef WWHD_HAS_VULKAN
    if (render::vulkan()) {
        h.bufferCache = gfxvk::buffer_cache_enabled();
        h.overrides = reporthdr::vulkan_overrides([](const char* n) -> const char* { return getenv(n); });
    }
#endif
    if (const int g = motion::settings().source; g != motion::kOff) h.gyro = motion::source_id(g);
    report = reporthdr::format(h) + report;
    return report;
}

void tab_graphics() {
#ifdef __ANDROID__
    heading("GPU driver (Snapdragon / Adreno)");
    note("Active: %s", gfxvk::drivers::active_name().c_str());
    auto driver_action = [](auto fn) { hostui::post([fn] { try { fn(); } catch (const std::exception& e) { LOG("[vulkan driver] %s", e.what()); } }); };
    if (ImGui::Button("Install driver ZIP...")) driver_action([] { gfxvk::drivers::request_install(); });
    auto selected = gfxvk::drivers::selection();
    if (radio("System driver", selected.empty())) driver_action([] { gfxvk::drivers::select(""); });
    for (const auto& driver : gfxvk::drivers::installed()) {
        ImGui::PushID(driver.id.c_str());
        auto id = driver.id;
        if (radio((driver.name + " " + driver.version).c_str(), selected == id))
            driver_action([id] { gfxvk::drivers::select(id); });
        ImGui::SameLine();
        if (ImGui::Button("Remove")) driver_action([id] { gfxvk::drivers::remove(id); });
        ImGui::PopID();
    }
    note("%s", gfxvk::drivers::message().c_str());
    help("Driver changes take effect on restart. An unfinished first 120-frame probe selects the system driver on the next start.");
#endif
    heading("Frame rate");
    {
        const int t = gx2::fps_target();
        if (radio("30 fps (original)", t == 30)) post_changed([] { gx2::set_fps_target(30); });
        ImGui::SameLine();
        if (radio("60 fps", t == 60)) post_changed([] { gx2::set_fps_target(60); });
        ImGui::SameLine();
        if (radio("90 fps", t == 90)) post_changed([] { gx2::set_fps_target(90); });
        ImGui::SameLine();
        if (radio("120 fps", t == 120)) post_changed([] { gx2::set_fps_target(120); });
        ImGui::SameLine();
        if (radio("Uncapped", t == 0)) post_changed([] { gx2::set_fps_target(0); });
        help("Above 30 fps the game's own frame-time scaling follows the real frame time, so it keeps its\n"
             "normal speed at any frame rate (and no longer slows down when frames take longer than 1/30 s,\n"
             "down to 20 fps). 90/120 fps use host pacing without vsync. Sensitive cutscenes temporarily lower the cap.\n"
             "Uncapped: as many frames as this computer can draw, without vsync.");
    }
    // debug only, not saved (gx2::uncapped)
    bool unc;
    if (check("Uncapped (debug: the game runs too fast)", gx2::uncapped(), &unc)) hostui::post([unc] { gx2::set_uncapped(unc); });
    help("Debug only, to see how many frames a second this computer can draw: no frame limit and no\n"
         "vsync. The game counts frames, so it runs faster than normal. The frame rate is in the window\n"
         "title and the performance overlay. Not saved. (With frame interpolation and Keep game speed\n"
         "on, the game logic still keeps 30 steps a second.)");

    heading("Internal resolution");
    static const float scales[] = {1.0f, 1.5f, 2.0f, 3.0f};
    static const char* const names[] = {"1x  (1280x720)", "1.5x  (1920x1080)", "2x  (2560x1440)", "3x  (3840x2160)"};
    float cur = hostui::res_scale();
    for (int i = 0; i < 4; i++) {
        if (i) ImGui::SameLine();
        float s = scales[i];
        if (radio(names[i], std::fabs(cur - s) < 0.01f)) post_changed([s] { hostui::set_res_scale(s); });
    }

    if (!render::vulkan()) {  // the Metal renderer's (dynres.h)
        heading("Dynamic resolution");
        static const float mins[] = {0.0f, 0.75f, 0.5f};
        static const char* const dnames[] = {"Off##dynres", "Down to 75%##dynres", "Down to 50%##dynres"};
        const float dm = dynres::min_factor();
        for (int i = 0; i < 3; i++) {
            if (i) ImGui::SameLine();
            const float m = mins[i];
            if (radio(dnames[i], std::fabs(dm - m) < 0.01f, !dynres::min_from_env()))
                post_changed([m] { dynres::set_min(m); hostui::set("dynResMin", m > 0 ? std::to_string(m) : "0"); });
        }
        help("Lowers the internal resolution while the graphics chip cannot keep up with the frame rate, down to\n"
             "the chosen share of it (never below 1x, 1280x720), and raises it again when there is room. The\n"
             "picture is softer while it is lower; the HUD and the window layout stay as they are. Helps at 1.5x\n"
             "and above where the graphics chip is the limit (villages at 2x); when the processor is the limit,\n"
             "the resolution stays.");
        if (dynres::on()) note("%s", dynres::status().c_str());

        // MetalFX (metalfx_opts.h, gfx/metalfx.mm)
        heading("MetalFX");
        bool on;
        if (check("Upscaling (MetalFX spatial)", mfx::upscale(), &on, mfx::upscale_available() && !mfx::from_env()))
            post_changed([on] { mfx::set_upscale(on); });
        help("Scales the picture to the window with Apple's MetalFX upscaler instead of the Picture scaling filter,\n"
             "whenever the window is larger than the internal resolution. Sharper than bilinear at a low internal\n"
             "resolution (1x in a large window, or while dynamic resolution has lowered it); costs a little GPU time.");
        if (check("Frame generation", mfx::framegen(), &on, mfx::framegen_available() && !mfx::from_env()))
            post_changed([on] { mfx::set_framegen(on); });
        help("Draws one generated frame between each pair of game frames: 30 fps shows as 60, or 60 as 120 on a\n"
             "120 Hz display. It runs while twice the game's frame rate fits the display (pick 30 fps on a 60 Hz\n"
             "screen) and adds half a game frame of latency. Motion is estimated from the pictures, so fast motion,\n"
             "the HUD over moving scenes and transparent effects can show artefacts.");
        if (!mfx::framegen_available()) note("Frame generation is not available on this Mac (see the log).");
        if (mfx::from_env()) note("Set by WWHD_METALFX_UPSCALE / WWHD_METALFX_FRAMEGEN.");
        const std::string st = mfx::status();
        if (!st.empty()) note("%s", st.c_str());
    }

    // Cemu's Draw Distance mod as live sliders (mods/distance.h): each applies at once
    heading("View distance");
    {
        namespace dist = mods::distance;
        const bool en = !dist::disabled();
        ImGui::BeginDisabled(!en);
        float a = dist::actors();
        ImGui::SetNextItemWidth(320);
        if (const int r = slider_float("People, enemies and animals", &a, dist::kActorMin, dist::actor_max(), "%.2fx", ImGuiSliderFlags_AlwaysClamp, 0.05f))
            dist::set_actors(std::round(a * 20.0f) / 20.0f, r == 2);
        if (ImGui::IsItemDeactivatedAfterEdit()) dist::set_actors(dist::actors(), true);
        help("How far away characters, enemies, animals and other things that move are drawn and run.\n"
             "1.00x is the game's own: it also pulls them in when the scene is busy. Any other value is\n"
             "used all the time. Higher costs processor time and memory (the game's memory is that of a\n"
             "Wii U, so 1.5x is the most offered; 2x with More memory).");
        float o = dist::objects();
        ImGui::SetNextItemWidth(320);
        if (const int r = slider_float("Buildings, rocks and bushes", &o, dist::kObjectMin, dist::object_max(), "%.2fx", ImGuiSliderFlags_AlwaysClamp, 0.05f))
            dist::set_objects(std::round(o * 20.0f) / 20.0f, r == 2);
        if (ImGui::IsItemDeactivatedAfterEdit()) dist::set_objects(dist::objects(), true);
        help("How far away buildings, rocks, bushes and other placed objects are drawn. 1.00x is the\n"
             "game's own. Below 0.75x some events stop starting; above 1.25x needs More memory.");
        int t = dist::trees();
        ImGui::SetNextItemWidth(320);
        if (const int r = slider_int("Trees", &t, 0, dist::kTreeLevels - 1, dist::kTreeNames[t], ImGuiSliderFlags_AlwaysClamp))
            dist::set_trees(t, r == 2);
        if (ImGui::IsItemDeactivatedAfterEdit()) dist::set_trees(dist::trees(), true);
        help("How far away trees keep their full 3D model before they turn into flat pictures (billboards).\n"
             "Higher draws more full trees: more graphics chip time.");
        int gr = dist::grass();
        ImGui::SetNextItemWidth(320);
        if (const int r = slider_int("Grass", &gr, 0, dist::kGrassLevels - 1, dist::kGrassNames[gr], ImGuiSliderFlags_AlwaysClamp))
            dist::set_grass(gr, r == 2);
        if (ImGui::IsItemDeactivatedAfterEdit()) dist::set_grass(dist::grass(), true);
        help("How many grass blades are drawn. Higher is denser grass reaching farther, and costs graphics chip\n"
             "time; Ultra and Extreme are experimental in the original mod.");
        if (!render::vulkan()) {
            int d = dist::texture_detail();
            static const char* const kDetail[] = {"Sharpest (-3)", "Sharper (-2)", "Sharp (-1)", "Game's own",
                                                   "Softer (+1)", "Softest (+2)"};
            ImGui::SetNextItemWidth(320);
            if (const int r = slider_int("Texture detail in the distance", &d, dist::kTextureMin, dist::kTextureMax,
                                 kDetail[d - dist::kTextureMin], ImGuiSliderFlags_AlwaysClamp))
                dist::set_texture_detail(d, r == 2);
            if (ImGui::IsItemDeactivatedAfterEdit()) dist::set_texture_detail(dist::texture_detail(), true);
            help("Picks sharper (or softer) texture levels for surfaces farther away. Sharper can shimmer on\n"
                 "fine patterns while moving, and uses a little more graphics chip time.");
        }
        ImGui::EndDisabled();
        // More memory: read at start (runtime.h mem::Layout), so a change waits for a restart
        bool more;
        if (check("More memory", dist::more_memory_saved(), &more, !dist::more_memory_from_env()))
            hostui::post([more] { dist::set_more_memory(more); });
        help("Gives the game more memory than a Wii U has, as Cemu's Extended Memory pack does: 2.25 GB of main\n"
             "memory instead of 1 GB and larger game heaps. Unlocks 2x for people, enemies and animals and 1.5x\n"
             "for buildings, rocks and bushes. The Mac only uses the memory the game fills. Mod SDK modules\n"
             "do not load while it is on. Takes effect after a restart.");
        if (dist::more_memory_from_env()) note("Set by WWHD_MORE_MEMORY this run.");
        else if (dist::more_memory_saved() != dist::more_memory()) {
            warn("Restart the game to apply More memory.");
            if (hostui::can_restart() && primary_button("Restart now##memory")) hostui::post([] { hostui::restart_game(); });
        }
        if (ImGui::Button("Game's own view distances")) dist::reset();
        help("All of the above back to the game's own.");
        if (!en) note("WWHD_DISTANCE=off: the game's own view distances this run.");
    }

    heading("Effects");
    bool v;
    if (check("16x anisotropic filtering", render::aniso(), &v, render::feature_available(render::kFeatureAniso)))
        post_changed([v] { render::set_aniso(v); });
    ImGui::SameLine(0, 30);
    if (check("Edge smoothing (FXAA)", render::fxaa(), &v, render::feature_available(render::kFeatureFXAA)))
        post_changed([v] { render::set_fxaa(v); });
    if (!render::vulkan()) {
        // Cemu's graphic packs (bundled, mods/graphic_packs.h); the shaders read the choices at start-up
        for (const auto& pack : graphic_packs::packs()) {
            heading(pack.name.c_str());
            for (const auto& cat : pack.categories) {
                const std::string cur = graphic_packs::selected(pack, cat);
                ImGui::SetNextItemWidth(320);
                if (ImGui::BeginCombo(cat.name.c_str(), cur.c_str())) {
                    for (const auto& name : cat.presets)
                        if (ImGui::Selectable(name.c_str(), name == cur))
                            hostui::post([&pack, &cat, name] { graphic_packs::select(pack, cat, name); });
                    ImGui::EndCombo();
                }
            }
            help("From Cemu's community graphic pack of the same name (Enhancements: Clarity colour presets;\n"
                 "Graphics: anti-aliasing, shadow resolution, and shader fixes that follow the internal resolution).\n"
                 "Changes, and a new internal resolution for those shader fixes, apply after restarting the game.");
        }
        if (graphic_packs::restart_needed()) note("Restart the game to apply the changed enhancements.");
    }
    heading("Overlay");
    if (check("Performance overlay (FPS, frame time)", perf_shown(), &v)) set_perf_shown(v);
    if (!render::vulkan()) {
        bool hud;
        if (check("Metal HUD instead (Apple's: FPS, GPU time, memory)", metal_hud_shown(), &hud)) set_metal_hud_shown(hud);
        help("Apple's Metal performance HUD in the corner of the game window, in place of the overlay above.\n"
             "Turning it on takes effect after a restart (Metal starts it with the app).");
        if (metal_hud_shown() && !getenv("MTL_HUD_ENABLED")) note("Restart the game to show the Metal HUD.");
    }
    if (ImGui::Button("Reset performance averages")) { g_average.reset(); perf::reset(); }
    // the render-thread profiler's latest report (render_prof.h), for performance bug reports
    static double copiedAt = -10;
    if (ImGui::Button("Copy performance report")) {
        std::string report = performance_report();
        hostui::post([report] { hostui::set_clipboard(report); });
        copiedAt = ImGui::GetTime();
    }
    if (ImGui::GetTime() - copiedAt < 2.0) {
        ImGui::SameLine();
        ImGui::TextDisabled("Copied");
    }
    help("Where the renderer spends its time over the last few seconds, as text for a bug report");
    heading("Bug reports");
    // read once at start-up (main.cpp start_log_file); WWHD_LOG_FILE decides when set
    static bool logFile = [] { std::string v; return hostui::get("logFile", v) && v == "1"; }();
    if (check("Write a log file", logFile, &v, !getenv("WWHD_LOG_FILE"))) {
        logFile = v;
        hostui::post([v] { hostui::set("logFile", v ? "1" : "0"); });
    }
    help("From the next start: captures/wwhd.log in the game's data folder (the previous run's is kept as "
         "wwhd-previous.log), with your user paths removed. Turn it on before reproducing a bug and attach "
         "the file to the bug report.");
}

void tab_display() {
    bool v;
    heading("Window");
    if (check("Full screen", hostui::fullscreen(), &v)) hostui::post([v] { hostui::set_fullscreen(v); });
#ifndef __ANDROID__  // always full screen there
    help(!strcmp(hostui::name(), "AppKit") ? "The TV window (Cmd+F); remembered for the next start"
                                           : "The TV window (F11 or Alt+Enter); remembered for the next start");
#endif
    heading("Aspect ratio");
    {
        const int cur = aspect::saved();
        for (int i = 0; i < aspect::choices(); i++) {
            if (i % 6) ImGui::SameLine();
            if (radio(aspect::choice(i).label, i == cur)) hostui::post([i] { aspect::set_saved(i); });
        }
        if (aspect::restart_needed()) {
            warn("Restart the game to apply the aspect ratio.");
            // asks first while a game is in progress, as Quit does (gfx/quit_prompt.mm)
            if (hostui::can_restart() && primary_button("Restart now##aspect")) hostui::post([] { hostui::restart_game(); });
        }
    }
    heading("Menu");
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Style");
        ImGui::SameLine();
        if (radio("Liquid Glass", !game_theme())) set_menu_style(kThemeGlass);
        ImGui::SameLine();
        if (radio("Game style", game_theme())) set_menu_style(kThemeGame);
        help("How the Home menu, these settings and the performance overlay look: macOS Liquid Glass, or dark "
             "panels with thin frames and a cyan highlight in the manner of the game's own menus");
        if (!g_glass && !game_theme()) note("This renderer has no Liquid Glass: the menus get dark panels instead.");
        if (check("Pause the game while the menu is open", g_pause_on.load(), &v)) set_menu_pause(v);
        help("The game stops at its next frame while the Home menu or these settings show, sound too, and goes on "
             "from there when they close. Changes that need new frames (internal resolution, effects) show then.");
    }
    heading("Picture scaling");
    static const char* const f[] = {"Smooth", "Sharp", "Integer scale (pixel exact)"};
    const bool fok = hostui::scale_filter_available();
    for (int i = 0; i < 3; i++) {
        if (i) ImGui::SameLine();
        if (radio(f[i], hostui::scale_filter() == i, fok)) hostui::post([i] { hostui::set_scale_filter(i); });
    }
    if (!render::vulkan() && mfx::upscale()) note("MetalFX upscaling is on (Graphics): it scales the picture up in place of this filter.");
    screenshots_section();
}

void start_capture(int a, int col) {
    U.cap_action = a;
    U.cap_col = col;
    U.cap_pad_released = false;
    U.cap_started = now_s();
    U.cap_note.clear();
    g_capture_key = -2;
    g_capturing_keys = col != kColPad;
}

void clear_binding(int a, int col) {
    input_map::Mapping m = input_map::current();
    if (col == kColPad) input_map::set_pad_binding(m, a, input_map::kPadNone);
    else m.keys[a][col] = input_map::kNoKey;
    input_map::set_current(m);
}

void apply_capture() {
    if (U.cap_action < 0) return;
    using namespace input_map;
    input_map::Mapping m = input_map::current();
    const int a = U.cap_action, colm = U.cap_col;
    int code = g_capture_key.exchange(-2);
    bool done = false;
    if (code == -1) done = true;  // Esc: cancel
    else if (code == -3) {         // Backspace / Delete: clear
        if (colm == kColPad) set_pad_binding(m, a, kPadNone);
        else m.keys[a][colm == kColAny ? 0 : colm] = kNoKey;
        input_map::set_current(m);
        done = true;
    } else if (code >= 0 && colm != kColPad) {
        if (const char* r = input_map::reserved_key(code)) U.cap_note = std::string("That key is used for ") + r;
        else {
            m.keys[a][colm == kColAny ? 0 : colm] = code;
            input_map::set_current(m);
            done = true;
        }
    }
    if (!done) {
        // controller: wait for all inputs to be released, then take the first one pressed (controller
        // slots); for a key slot, B cancels
        int pressed = -1;
        bool any = false;
        for (int p = 1; p < kPadCount; p++) {
            any |= U.values[p] > 0.3f;
            if (U.values[p] > 0.6f && pressed < 0) pressed = p;
        }
        if (!U.cap_pad_released) U.cap_pad_released = !any;
        else if (pressed > 0) {
            if (colm == kColPad || colm == kColAny) {
                set_pad_binding(m, a, pressed);
                input_map::set_current(m);
            }
            done = true;  // (key slots: any controller input cancels)
            g_pad_b_used = true;  // issue #111: the input just assigned (B too) does not also close the menu this frame
        }
    }
    if (!done && now_s() - U.cap_started > 8) done = true;  // nothing pressed: give up
    if (done) {
        // the controller input just assigned was pressed while the menu had the input: it stays from
        // the game until released (gfx/input.mm's release gates, release_gate.h)
        U.cap_action = -1;
        g_capturing_keys = false;
    }
}

// The controller the Controls page draws and names the host inputs after (input_map::host_pad).
// WWHD_TEST_PAD_KIND=xbox|dualsense|dualshock4|switchpro|steam|generic shows that one without a controller.
input_map::HostPad shown_pad() {
    static const input_map::PadKind test = input_map::pad_kind_from_id(getenv("WWHD_TEST_PAD_KIND") ? getenv("WWHD_TEST_PAD_KIND") : "");
    if (test != input_map::PadKind::kNone) return {test, std::string(input_map::pad_kind_label(test)) + " (test)"};
    return input_map::host_pad();
}

// The picture of a controller as a texture, null where there is none (hostui::controller_picture: Xbox,
// DualSense, DualShock 4 and Switch Pro on the AppKit host; WWHD_PAD_PICTURES=0 keeps the page's own
// drawings). Decoded the first time that controller is shown and kept: under 3 MB each, four at most.
ImTextureData* controller_picture(input_map::PadKind kind) {
    static const bool off = getenv("WWHD_PAD_PICTURES") && !strcmp(getenv("WWHD_PAD_PICTURES"), "0");
    const char* name = kind == input_map::PadKind::kXbox ? "xbox" : kind == input_map::PadKind::kDualSense ? "dualsense"
                       : kind == input_map::PadKind::kDualShock4 ? "dualshock4" : kind == input_map::PadKind::kSwitchPro ? "switchpro" : nullptr;
    if (off || !name) return nullptr;
    static std::map<std::string, std::unique_ptr<ImTextureData>> pictures;  // an entry without a texture: tried, none
    auto it = pictures.find(name);
    if (it == pictures.end()) {
        it = pictures.emplace(name, nullptr).first;
        int w = 0, h = 0;
        std::vector<unsigned char> rgba;
        if (hostui::controller_picture(name, w, h, rgba)) {
            auto t = std::make_unique<ImTextureData>();
            t->Create(ImTextureFormat_RGBA32, w, h);
            t->UseColors = true;
            memcpy(t->GetPixels(), rgba.data(), rgba.size());
            ImGui::RegisterUserTexture(t.get());
            it->second = std::move(t);
        }
    }
    return it->second.get();
}

std::string summary(const input_map::Mapping& m, int a) {
    std::string out;
    for (int k : m.keys[a])
        if (k != input_map::kNoKey) out += (out.empty() ? "" : "  -  ") + input_map::key_label(k);
    if (m.pad[a] != input_map::kPadNone) out += (out.empty() ? "controller " : "  -  controller ") + std::string(input_map::pad_label(shown_pad().kind, m.pad[a]));
    for (int b : input_map::mouse_inputs(m, a)) out += (out.empty() ? "mouse " : "  -  mouse ") + std::string(input_map::mouse_label(b));
    return out.empty() ? "not bound" : out;
}

static bool g_mouse_open = false;  // the Mouse window (Controls tab)
std::string mouse_summary(const input_map::Mapping& m, int a) {
    std::string out;
    for (int b : input_map::mouse_inputs(m, a)) out += (out.empty() ? "" : ", ") + std::string(input_map::mouse_label(b));
    return out.empty() ? "-" : out;
}

// the table (List view)
void controls_list(input_map::Mapping& m, float h) {
    if (ImGui::BeginTable("map", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchSame,
                          ImVec2(0, h))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Wii U input", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Key");
        ImGui::TableSetupColumn("Key 2");
        ImGui::TableSetupColumn("Controller");
        ImGui::TableSetupColumn("Mouse");
        ImGui::TableHeadersRow();
        for (int a = 0; a < input_map::kActionCount; a++) {
            ImGui::PushID(a);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            const bool conflict = input_map::has_conflict(m, a);
            if (conflict) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.62f, 0.20f, 1.0f));
            ImGui::TextUnformatted(input_map::action_label(a));
            if (conflict) ImGui::PopStyleColor();
            for (int col = 0; col < 3; col++) {
                ImGui::TableNextColumn();
                std::string label;
                if (U.cap_action == a && (U.cap_col == col || (U.cap_col == kColAny && col != kColKey1))) label = "...";
                else if (col < 2) label = m.keys[a][col] == input_map::kNoKey ? "-" : input_map::key_label(m.keys[a][col]);
                else label = m.pad[a] == input_map::kPadNone ? "-" : input_map::pad_label(shown_pad().kind, m.pad[a]);
                label += "##c" + std::to_string(col);
                if (ImGui::Button(label.c_str(), ImVec2(-FLT_MIN, 0)) && U.cap_action < 0) start_capture(a, col);
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
                    (ImGui::IsItemFocused() && U.cap_action < 0 &&
                     (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false))))
                    clear_binding(a, col);
            }
            ImGui::TableNextColumn();  // mouse: edited in the Mouse window (one action per mouse input)
            if (ImGui::Button((mouse_summary(m, a) + "##mouse").c_str(), ImVec2(-FLT_MIN, 0)) && U.cap_action < 0) g_mouse_open = true;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// ---------------------------------------------------------------- gyro (motion/motion.h)
void save_gyro(const motion::Settings& g) {
    hostui::post([g] {
        motion::set_settings(g);
        for (const char* k : motion::kKeys) hostui::set(k, motion::value_of(g, k));
    });
}
void load_gyro() {
    motion::Settings g;
    std::string v;
    bool saved = false, axis = false, mapping = false;
    for (const char* k : motion::kKeys)
        if (hostui::get(k, v)) {
            motion::from_kv(g, k, v);
            saved = true;
            axis |= !strcmp(k, "gyro.axis");
            mapping |= !strcmp(k, "gyro.mappingVersion");
        }
    if (saved && !axis) motion::upgrade_from_first_release(g);
    if (!mapping) g.mapping_version = 0;
    if (g.mapping_version < 2) {
        motion::upgrade_controller_mapping(g);
        for (const char* k : motion::kKeys) hostui::set(k, motion::value_of(g, k));
    }
    motion::set_settings(g);
}
// the Gyro window (Controls tab > Gyro...): source, axis, sensitivity, invert, recalibrate, Cemuhook server
void gyro_window(bool& open) {
    const char* title = "Gyro aiming##gyro";
    if (open) { ImGui::OpenPopup(title); open = false; }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                                    ImGuiWindowFlags_NoTitleBar)) return;
    sheet_title("Gyro Aiming");
    motion::Settings g = motion::settings(), before = g;
    bool v;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34);
    note("On the Wii U you aim the bow and the Sheikah Slate's scope by moving the controller. This works with the "
         "GamePad and the Pro Controller choice alike. The game's own Options > Motion Controls still decides "
         "whether it uses the motion.");
    for (int i = 0; i < motion::kSourceCount; i++)
        if (radio(motion::source_label(i), g.source == i)) g.source = i;
    if (motion::env_override()) note("WWHD_GYRO=%s overrides the saved source.", getenv("WWHD_GYRO"));
    if (g.source == motion::kOff && motion::gyro_controllers() > 0) note("A controller with a gyro is connected: choose Controller gyro to use it.");
    if (g.source == motion::kController || g.source == motion::kCemuhook) {
        ImGui::SetNextItemWidth(220);
        if (ImGui::BeginCombo("Motion mapping", motion::axis_label(g.tuning.axis))) {
            for (int a : {motion::kNativeAxes, motion::kPlayerSpace, motion::kYawAxis, motion::kRollAxis})
                if (ImGui::Selectable(motion::axis_label(a), g.tuning.axis == a)) g.tuning.axis = a;
            ImGui::EndCombo();
        }
        help("Native preserves pitch, yaw and roll for aiming and shrine apparatus. The other modes "
             "project motion onto two aiming axes and do not preserve full shrine orientation.");
        if (g.tuning.axis == motion::kNativeAxes)
            note("Sensitivity changes aiming rate; shrine orientation follows the physical controller.");
    }
    const float lo = motion::Tuning::kMinSensitivity, hi = motion::Tuning::kMaxSensitivity;
    ImGui::SetNextItemWidth(220);
    slider_float("Sensitivity left/right", &g.tuning.sensitivity_x, lo, hi, "%.2fx", ImGuiSliderFlags_Logarithmic);
    ImGui::SameLine(0, 16);
    if (check("Invert##x", g.tuning.invert_x, &v)) g.tuning.invert_x = v;
    ImGui::SetNextItemWidth(220);
    slider_float("Sensitivity up/down", &g.tuning.sensitivity_y, lo, hi, "%.2fx", ImGuiSliderFlags_Logarithmic);
    ImGui::SameLine(0, 16);
    if (check("Invert##y", g.tuning.invert_y, &v)) g.tuning.invert_y = v;
    if (ImGui::Button("Default sensitivity"))
        g.tuning.sensitivity_x = g.tuning.sensitivity_y = motion::Tuning::kDefaultSensitivity;
    help("1.0 passes physical rotation to the game at its original scale. Left/right sensitivity also "
         "affects roll aiming; up/down sensitivity affects pitch. Native orientation is not scaled.");
    if (g.source == motion::kMouse) {
        ImGui::SetNextItemWidth(220);
        slider_float("Mouse: degrees per point", &g.mouse_degrees, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_Logarithmic);
        help("How far one point of mouse movement turns the GamePad (before the sensitivity above). With Steam "
             "Input's gyro to mouse, tune this and Steam's own sensitivity together.");
        note("While the game aims, the pointer is captured and the mouse turns the GamePad (the mouse camera mod "
             "leaves it alone then).");
    }
    if (g.source == motion::kCemuhook) {
        static char host[256] = "";
        static int port = 0;
        static bool init = false;
        if (!init || ImGui::IsWindowAppearing()) { snprintf(host, sizeof host, "%s", g.dsu_host.c_str()); port = g.dsu_port; init = true; }
        ImGui::SetNextItemWidth(220);
        if (ImGui::InputText("Server", host, sizeof host, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit())
            g.dsu_host = host[0] ? host : "127.0.0.1";
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt("Port", &port, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit())
            g.dsu_port = std::clamp(port, 1, 65535);
        ImGui::SetNextItemWidth(120);
        int slot = g.dsu_slot + 1;
        if (slider_int("Controller slot", &slot, 1, 4)) g.dsu_slot = slot - 1;
        note("A Cemuhook (DSU) server: DS4Windows, BetterJoy, SteamDeckGyroDSU or a phone app; default 127.0.0.1, port 26760.");
    }
    // recalibrate: a controller input and/or a key
    const input_map::PadKind pad_kind = shown_pad().kind;
    const char* pad_name = g.recenter_pad > 0 ? input_map::pad_label(pad_kind, g.recenter_pad) : "None";
    ImGui::SetNextItemWidth(220);
    if (ImGui::BeginCombo("Recalibrate: controller", pad_name)) {
        for (int p = 0; p < input_map::kPadCount; p++)
            if (ImGui::Selectable(p ? input_map::pad_label(pad_kind, p) : "None", g.recenter_pad == p)) g.recenter_pad = p;
        ImGui::EndCombo();
    }
    std::string key_name = g.recenter_key >= 0 ? input_map::key_label(g.recenter_key) : "None";
    ImGui::SetNextItemWidth(220);
    if (ImGui::BeginCombo("Recalibrate: key", key_name.c_str())) {
        if (ImGui::Selectable("None", g.recenter_key < 0)) g.recenter_key = -1;
        for (int k = 0; k < 256; k++) {
            std::string id = input_map::key_id(k);
            if (id.rfind("Key", 0) == 0) continue;  // unnamed codes
            if (ImGui::Selectable(input_map::key_label(k).c_str(), g.recenter_key == k)) g.recenter_key = k;
        }
        ImGui::EndCombo();
    }
    help("If the view drifts while the controller rests, recalibrate and put the controller down for a second: "
         "the gyro's offset is learnt anew. The button or key also reaches the game if the controls use it; pick "
         "a free one.");
    if (ImGui::Button("Recalibrate now")) motion::recalibrate();
    ImGui::SameLine();
    ImGui::TextUnformatted(motion::status().c_str());
    ImGui::PopTextWrapPos();
    if (!(g == before)) save_gyro(g);
    if (done_button() || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// mouse settings (the Keyboard & Mouse tab, and the Mouse window of the Controls tab)
void mouse_camera_settings(input_map::Mapping& m) {
    bool v;
    if (check("Mouse controls", m.mouse_look, &v)) m.mouse_look = v;
    help("Click the game to capture the pointer: it disappears, moving the mouse turns the camera and the "
         "buttons and wheel do what is set here. Esc or a quick tap of Cmd lets the pointer go; so do this "
         "menu, dialogs and switching to another app. Click the game again to capture it.");
    ImGui::BeginDisabled(!m.mouse_look);
    ImGui::SetNextItemWidth(220);
    slider_float("Camera sensitivity", &m.mouse_sensitivity, 0.1f, 10.0f, "%.2fx", ImGuiSliderFlags_Logarithmic);
    help("How fast moving the mouse turns the camera. The game's camera has a top speed (a fully pushed "
         "stick); past that, faster movement turns no faster.");
    if (check("Invert up/down", m.mouse_invert_y, &v)) m.mouse_invert_y = v;
    float floor = m.mouse_floor * 100.0f;
    ImGui::SetNextItemWidth(220);
    if (slider_float("Smallest camera push", &floor, 0.0f, 50.0f, "%.0f%%")) m.mouse_floor = std::clamp(floor / 100.0f, 0.0f, 0.5f);
    help("The game ignores a slightly pushed stick. Even slow mouse movement pushes the camera stick at "
         "least this far; raise it if small movements do nothing, lower it if the camera jumps.");
    if (check("Mouse moves the highlight in the game's menus", m.mouse_menu_nav, &v)) m.mouse_menu_nav = v;
    help("After + (inventory) or − (map) the mouse moves the selection instead of the camera: left click "
         "is A, right click B, the wheel L / R. B, or the same button again, goes back to the camera. The "
         "game's own menu state is not visible to the port, so this follows those presses.");
    ImGui::EndDisabled();
}
void mouse_buttons(input_map::Mapping& m) {
    ImGui::BeginDisabled(!m.mouse_look);
    for (int b = 0; b < input_map::kMouseCount; b++) {
        ImGui::PushID(b);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(input_map::mouse_label(b));
        ImGui::SameLine(ImGui::GetFontSize() * 9);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 17);
        const int cur = m.mouse[b];
        if (ImGui::BeginCombo("##act", cur == input_map::kNoAction ? "Nothing" : input_map::action_label(cur))) {
            if (ImGui::Selectable("Nothing", cur == input_map::kNoAction)) m.mouse[b] = input_map::kNoAction;
            for (int a = 0; a < input_map::kActionCount; a++)
                if (a != input_map::kScreenshot && ImGui::Selectable(input_map::action_label(a), cur == a)) m.mouse[b] = a;
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }
    help("Quick select: one step through the item bar per wheel notch (it opens the weapons; hold a D-pad "
         "key first for the runes, shields or bows), and lets go after a moment, which equips the item.\n"
         "Bow (ZR): hold to draw and aim; a left click shoots and the next arrow is drawn while you hold; "
         "the wheel steps through the arrows while it is drawn.");
    if (ImGui::Button("Default mouse settings")) {
        const input_map::Mapping d = input_map::Mapping::defaults();
        m.mouse = d.mouse;
        m.mouse_look = d.mouse_look;
        m.mouse_sensitivity = d.mouse_sensitivity;
        m.mouse_invert_y = d.mouse_invert_y;
        m.mouse_floor = d.mouse_floor;
        m.mouse_menu_nav = d.mouse_menu_nav;
    }
    ImGui::EndDisabled();
}
// applied at once; a slider is saved to controls.json when it is let go, not on every step of the drag
void commit_mouse(const input_map::Mapping& m, const input_map::Mapping& before) {
    static bool unsaved = false;
    const bool dragging = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (!(m == before)) {
        input_map::set_current(m, !dragging);
        unsaved = dragging;
    } else if (unsaved && !dragging) {
        input_map::set_current(m);
        unsaved = false;
    }
}

// the Mouse window (Controls tab > Mouse...)
void mouse_window(bool& open) {
    const char* title = "Mouse##mouse";
    if (open) { ImGui::OpenPopup(title); open = false; }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                                    ImGuiWindowFlags_NoTitleBar)) return;
    sheet_title("Mouse");
    input_map::Mapping m = input_map::current();
    const input_map::Mapping before = m;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34);
    mouse_camera_settings(m);
    heading("Buttons and wheel");
    mouse_buttons(m);
    ImGui::PopTextWrapPos();
    commit_mouse(m, before);
    if (done_button() || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Keyboard & Mouse: the mouse settings and every input's keys in one list
void tab_keyboard() {
    input_map::Mapping m = input_map::current();
    const input_map::Mapping before = m;
    if (ImGui::BeginTable("kbm", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableNextColumn();
        heading("Mouse camera");
        mouse_camera_settings(m);
        ImGui::TableNextColumn();
        heading("Mouse buttons and wheel");
        mouse_buttons(m);
        ImGui::EndTable();
    }
    commit_mouse(m, before);
    m = input_map::current();
    heading("Keys", false);
    std::string status;
    if (U.cap_action >= 0)
        status = std::string(input_map::action_label(U.cap_action)) + ": " +
                 (U.cap_col == kColPad ? "press a controller button or stick direction (Esc cancels)"
                                       : "press a key (Esc cancels, Backspace clears)");
    else if (!U.cap_note.empty())
        status = U.cap_note;
    else if (int n = input_map::conflict_count(m))
        status = std::to_string(n) + " key(s) or controller input(s) are bound to more than one action (orange).";
    else
        status = "Click a key to change it, right-click to clear it. Saved to controls.json.";
    ImGui::TextColored(U.cap_action >= 0 ? kOrange : kSecondary, "%s", status.c_str());
    const float h = std::max(160.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 4);
    controls_list(m, h);
    if (ImGui::Button("Reset keys to defaults")) {
        input_map::Mapping d = input_map::current();
        d.keys = input_map::Mapping::defaults().keys;
        input_map::set_current(d);
    }
    mouse_window(g_mouse_open);  // the list's Mouse column
}

// amiibo (hle/nn_nfp.cpp): a dump file placed on the GamePad's reader
std::mutex g_amiibo_mu;
std::string g_amiibo_error;  // the last file that wasn't an amiibo
void place_amiibo(const std::string& path) {
    std::string error;
    const bool ok = amiibo::place(path, error);
    {
        std::lock_guard<std::mutex> lk(g_amiibo_mu);
        g_amiibo_error = ok ? std::string() : path.substr(path.find_last_of("/\\") + 1) + ": " + error;
    }
    if (ok) hostui::post([path] { hostui::set("amiiboFile", path); });
}
std::string file_name(const std::string& path) { return path.substr(path.find_last_of("/\\") + 1); }
void amiibo_section() {
    heading("amiibo");
    const amiibo::Status st = amiibo::status();
    std::string last = st.file;
    if (last.empty()) hostui::get("amiiboFile", last);
    if (ImGui::Button("Scan amiibo file...")) hostui::choose_amiibo(place_amiibo);
    help("Choose an amiibo dump (.bin) to place on the GamePad's reader");
    if (!last.empty() && !st.placed) {
        ImGui::SameLine();
        if (ImGui::Button(("Scan " + file_name(last) + " again").c_str())) place_amiibo(last);
    }
    if (st.placed) {
        ImGui::SameLine();
        if (ImGui::Button("Take it off")) amiibo::lift();
    }
    if (st.placed) {
        note("On the reader: %s (%s). %s", file_name(st.file).c_str(), st.figure.c_str(),
             st.read ? "The game has read it." : st.searching ? "The game is reading it..."
                                                              : "Use the amiibo rune and the game reads it.");
    } else if (!st.file.empty()) {
        note("Last figure: %s (%s)%s", file_name(st.file).c_str(), st.figure.c_str(), st.read ? ", read by the game." : ", not read.");
    } else {
        note("Use the amiibo rune in the game (switch it on under the game's Options > amiibo) and choose a figure's "
             "dump file here; one chosen earlier waits on the reader until the rune looks for it. Each figure gives "
             "items once a day; Settings > Cheats lifts that limit.");
    }
    if (!st.warning.empty()) warn("%s", st.warning.c_str());
    std::lock_guard<std::mutex> lk(g_amiibo_mu);
    if (!g_amiibo_error.empty()) warn("%s", g_amiibo_error.c_str());
}

void tab_controls() {
    bool v;
    input_map::Mapping m = input_map::current();
    // top: which controller the keyboard and controllers act as (the drawing follows), view switch
    const bool pro = input::pro_controller();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Keyboard and controllers act as");
    ImGui::SameLine();
    // the choice is saved (issue #26: every start went back to the GamePad and showed its screen)
    if (radio("Wii U GamePad", !pro))
        hostui::post([] { hostui::set_pro_controller(false); hostui::set("proController", "0"); });
    ImGui::SameLine();
    if (radio("Wii U Pro Controller", pro))
        hostui::post([] { hostui::set_pro_controller(true); hostui::set("proController", "1"); });
    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - ImGui::CalcTextSize("List view").x -
                    std::round(std::round(ImGui::GetFrameHeight() * 0.78f) * 1.72f) - ImGui::GetStyle().ItemInnerSpacing.x - 2);
    toggle("List view", &U.list_view);
    help("A plain table of all inputs instead of the controller drawing");
    // face-button preset (issue #78): which host face buttons drive A/B/X/Y
    const input_map::FaceLayout fl = input_map::face_layout(m);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Face buttons");
    ImGui::SameLine();
    if (radio(input_map::face_layout_label(input_map::FaceLayout::kPosition),
              !m.face_auto && fl == input_map::FaceLayout::kPosition)) {
        input_map::apply_face_layout(m, input_map::FaceLayout::kPosition);
        input_map::set_current(m);
    }
    ImGui::SameLine();
    if (radio(input_map::face_layout_label(input_map::FaceLayout::kLabels),
              !m.face_auto && fl == input_map::FaceLayout::kLabels)) {
        input_map::apply_face_layout(m, input_map::FaceLayout::kLabels);
        input_map::set_current(m);
    }
    ImGui::SameLine();
    if (radio("automatic", m.face_auto)) {
        input_map::set_face_auto(m, true);
        input_map::set_current(m);
    }
    help("How the controller's face buttons drive the Wii U's A/B/X/Y. By position: the bottom "
         "button is B (Nintendo layout). By label: the button named A is A — on an Xbox pad that "
         "makes A accept/act and B go back (issue #78). Automatic reads the labels printed on the "
         "pad that was plugged in first and follows them. Only these four bindings are rewritten; "
         "keyboard keys and the other inputs stay as they are.");
    if (m.face_auto) {
        ImGui::SameLine();
        ImGui::TextDisabled("(-> %s)", input_map::face_layout_label(fl));
    } else if (fl == input_map::FaceLayout::kCustom) {
        ImGui::SameLine();
        ImGui::TextDisabled("(custom)");
    }
    // status line: capture prompt > note > hovered input > duplicates > help
    std::string status;
    ImVec4 sc = kSecondary;
    if (U.cap_action >= 0) {
        sc = kOrange;
        status = std::string(input_map::action_label(U.cap_action)) + ": " +
                 (U.cap_col == kColPad   ? "press a controller button or stick direction (Esc cancels)"
                  : U.cap_col == kColAny ? "press a key or a controller button (Esc cancels, Backspace clears)"
                                         : "press a key (Esc cancels, Backspace clears)");
    } else if (!U.cap_note.empty()) {
        status = U.cap_note;
    } else if (U.hover_action >= 0) {
        status = std::string(input_map::action_label(U.hover_action)) + "  -  " + summary(m, U.hover_action) +
                 ".  A / Enter / click: rebind; X / Delete / right-click: clear.";
    } else if (int n = input_map::conflict_count(m)) {
        sc = kOrange;
        status = std::to_string(n) + " input(s) are bound to more than one action (orange).";
    } else {
        status = "Select a button on the controller or a chip to rebind it. Changes are saved to controls.json.";
        // which controller the drawing is; without one, why it is a Wii U controller
        if (!U.list_view && shown_pad().kind == input_map::PadKind::kNone)
            status += std::string("  No controller connected: the Wii U ") + (pro ? "Pro Controller" : "GamePad") + " is shown.";
    }
    const float bottom = ImGui::GetFrameHeightWithSpacing() * 2 + 4;
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float h = std::max(160.0f, avail.y - bottom);
    U.hover_action = -1;
    if (U.list_view) {
        controls_list(m, h);
    } else {
        ControlsView cv;
        cv.m = m;
        cv.pro = pro;
        cv.host = shown_pad();
        cv.picture_tex = controller_picture(cv.host.kind);
        cv.picture = cv.picture_tex != nullptr;
        cv.cap_action = U.cap_action;
        cv.cap_col = U.cap_col;
        static float live[input_map::kPadCount];
        std::copy(std::begin(U.values), std::end(U.values), live);
        test_pad(live);
        cv.pad = live;
        cv.t = now_s();
        // live display: pressed inputs and stick deflection through the current mapping, from the raw
        // host state (as the Controls window's poll; camera inversion left out)
        static bool keys[256];
        for (int i = 0; i < 256; i++) keys[i] = g_held_keys[i].load(std::memory_order_relaxed);
        cv.keys = keys;
        for (int a = 0; a < input_map::kActionCount; a++) {
            float x = 0;
            for (int key : m.keys[a])
                if (key != input_map::kNoKey && keys[key]) x = 1;
            if (int p = m.pad[a]; p != input_map::kPadNone) x = std::max(x, live[p]);
            cv.act[a] = x;
        }
        input_map::Mapping mm = m;
        mm.invert_camera_y = false;
        input::PadState ks = input_map::keyboard_state(mm, keys), cs = input_map::controller_state(mm, live);
        const bool kl = ks.lx || ks.ly, kr = ks.rx || ks.ry;
        cv.stick[0][0] = kl ? ks.lx : cs.lx;
        cv.stick[0][1] = kl ? ks.ly : cs.ly;
        cv.stick[1][0] = kr ? ks.rx : cs.rx;
        cv.stick[1][1] = kr ? ks.ry : cs.ry;
        draw_controls(cv, avail.x, h);
        U.hover_action = cv.hover_action;
        if (cv.start_action >= 0) start_capture(cv.start_action, cv.start_col);
        if (cv.clear_action >= 0) clear_binding(cv.clear_action, cv.clear_col);
    }
    ImGui::PushStyleColor(ImGuiCol_Text, sc);
    ImGui::TextUnformatted(status.c_str());
    ImGui::PopStyleColor();
    float dz = m.deadzone * 100.0f;
    ImGui::SetNextItemWidth(200);
    if (slider_float("Stick dead zone", &dz, 0.0f, 90.0f, "%.0f%%")) {
        m.deadzone = std::clamp(dz / 100.0f, 0.0f, 0.9f);
        input_map::set_current(m);
    }
    ImGui::SameLine(0, 24);
    if (check("Invert camera up/down", m.invert_camera_y, &v)) {
        m.invert_camera_y = v;
        input_map::set_current(m);
    }
    ImGui::SameLine(0, 24);
    // issue #35: a way to keep the controller motors still (saved; WWHD_RUMBLE=0 starts with it off)
    if (check("Rumble", rumble::enabled(), &v, input::has_rumble())) {
        rumble::set_enabled(v);
        hostui::post([v] { hostui::set("rumble", v ? "1" : "0"); });
    }
    help(input::has_rumble() ? "Controller vibration when the game asks for it. Off keeps the motors still."
                             : "Controller vibration: no connected controller can vibrate.");
    ImGui::SameLine(0, 24);
    static bool gyro_open = false;
    {
        const motion::Settings g = motion::settings();
        std::string label = std::string("Gyro: ") + (g.source == motion::kOff ? "off" : motion::source_label(g.source)) + "...";
        if (ImGui::Button(label.c_str())) gyro_open = true;
        help("Aim in first person by moving a controller with a gyro, a Cemuhook (DSU) source or the mouse (Steam Input)");
    }
    gyro_window(gyro_open);
    ImGui::SameLine(0, 24);
    if (ImGui::Button(m.mouse_look ? "Mouse..." : "Mouse: off...")) g_mouse_open = true;
    help("Mouse camera, sensitivity, and what the mouse buttons and wheel do");
    mouse_window(g_mouse_open);
    ImGui::SameLine(0, 24);
    if (ImGui::Button("Reset to defaults")) input_map::set_current(input_map::Mapping::defaults());
    amiibo_section();
}

int saved_language() {
    std::string v;
    if (hostui::get("language", v) && !v.empty()) {
        int l = atoi(v.c_str());
        if (l >= 0 && l < game_lang::kLanguages) return l;
    }
    return 1;
}

// the region of the saved language when it comes from a language source (game_lang::kNoRegion: the game's own)
int saved_language_region() {
    std::string v;
    if (hostui::get("language_region", v)) {
        const int r = game_lang::region_from_code(v);
        if (r != game_lang::kUsa) return r;
    }
    return game_lang::kNoRegion;
}

// "English, French and Spanish"
std::string language_list(const std::vector<int>& langs) {
    std::string s;
    for (size_t k = 0; k < langs.size(); k++)
        s += std::string(k == 0 ? "" : k + 1 == langs.size() ? " and " : ", ") + game_lang::name(langs[k]);
    return s;
}

void choose_language(int language, int region) {
    U.language = language;
    U.language_region = region;
    hostui::post([language, region] {
        hostui::set("language", std::to_string(language));
        hostui::set("language_region", game_lang::region_code(region));
    });
}

void tab_about() {
    const char* env = getenv("WWHD_LANGUAGE");
    const bool env_set = env && *env;
    char* end = nullptr;
    const long env_value = env_set ? strtol(env, &end, 10) : 1;
    const int env_language = env_set && !*end && env_value >= 0 && env_value < game_lang::kLanguages ? (int)env_value : 1;
    if (U.language < 0) {
        U.language = saved_language();
        U.language_region = saved_language_region();
        const game_lang::Start now = game_lang::current();
        U.language_at_start = now.language;  // the game reads it early in the boot
        U.language_region_at_start = now.pack ? now.region : game_lang::kNoRegion;
        if (U.language_at_start < 0) {
            const game_lang::Start s = game_lang::choose(env_set ? env_language : U.language,
                                                         env_set ? game_lang::kNoRegion : U.language_region);
            U.language_at_start = s.language;
            U.language_region_at_start = s.pack ? s.region : game_lang::kNoRegion;
        }
    }
    const std::vector<int>& avail = game_lang::available();
    heading("Console language (applies on the next start)");
    if (avail.empty())
        note("The game picks its text language from the console language. Its language packs (content/Common/Pack) "
             "were not found, so every language is offered; the game shows only those its disc carries.");
    else
        note("The game picks its text language from the console language. This game (%s) contains %s; the other "
             "languages need a disc that carries them.", game_lang::region().c_str(), language_list(avail).c_str());
    ImGui::BeginDisabled(env_set);
    for (int i : {1, 2, 5, 3, 4, 8, 9, 10, 7, 0, 6, 11}) {
        if (i != 1 && i != 3 && i != 9 && i != 0) ImGui::SameLine();  // rows of three
        if (radio(game_lang::name(i), U.language == i && U.language_region == game_lang::kNoRegion,
                  game_lang::is_available(i)))
            choose_language(i, game_lang::kNoRegion);
    }
    // the languages of the language sources (a European or Japanese disc of the player's, set up with
    // the setup's --language-source): docs/language-packs.md
    for (int region : {(int)game_lang::kEurope, (int)game_lang::kJapan}) {
        const std::vector<int> langs = game_lang::source_languages(region);
        if (langs.empty()) continue;
        heading(region == game_lang::kEurope ? "From your European game (language source, experimental)"
                                             : "From your Japanese game (language source, experimental)");
        for (size_t k = 0; k < langs.size(); k++) {
            if (k % 3) ImGui::SameLine();
            const std::string label = std::string(game_lang::name(langs[k])) + " (" + game_lang::region_name(region) + ")";
            if (radio(label.c_str(), U.language == langs[k] && U.language_region == region))
                choose_language(langs[k], region);
        }
    }
    if (!game_lang::source_languages(game_lang::kJapan).empty())
        note("Japanese language sources are untested so far: report what looks wrong.");
    ImGui::EndDisabled();
    const bool from_source = U.language_region != game_lang::kNoRegion &&
                             game_lang::source_pack(U.language, U.language_region) != nullptr;
    if (env_set) {
        note("WWHD_LANGUAGE=%s is set for this start and takes precedence.", env);
        if (!game_lang::is_available(env_language))
            warn("%s is not on this disc: the game runs in %s.", game_lang::name(env_language),
                 game_lang::name(game_lang::usable(env_language)));
    } else if (U.language_region != game_lang::kNoRegion && !from_source) {
        warn("%s (%s) is saved but its language source is missing (%s): the game runs in %s.",
             game_lang::name(U.language), game_lang::region_name(U.language_region),
             game_lang::sources_dir().c_str(), game_lang::name(game_lang::usable(U.language)));
    } else if (!from_source && !game_lang::is_available(U.language)) {
        warn("%s is saved but is not on this disc: the game runs in %s. Choose one of the languages above.",
             game_lang::name(U.language), game_lang::name(game_lang::usable(U.language)));
    } else if (U.language != U.language_at_start || (from_source ? U.language_region : 0) != U.language_region_at_start) {
        warn("%s is saved. Restart the game to apply it: the game reads the console language only when it starts.",
             game_lang::name(U.language));
    }
    heading("About");
    ImGui::PushFont(g_bold, 17.0f);
    ImGui::TextUnformatted("The Legend of Zelda: Breath of the Wild");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
    ImGui::Text("Native port  ·  %s host  ·  %s renderer", hostui::name(), render::api_name(render::active()));
    ImGui::PopStyleColor();
    ImGui::Spacing();
    {  // time played (play_time.h): this port's own count plus what playtime.txt carries over
        const play_time::Total t = play_time::total();
        ImGui::Text("Time played: %s", play_time::text(t.played + t.earlier).c_str());
        if (t.earlier > 0) {
            ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
            ImGui::Text("%s in this port  ·  %s before it, in other versions of the game",
                        play_time::text(t.played).c_str(), play_time::text(t.earlier).c_str());
            ImGui::PopStyleColor();
        }
        ImGui::Spacing();
    }
#ifdef __APPLE__
    note("Home menu (Resume, Settings, Quit): Home on a controller or H on the keyboard (the Home rows of Controls and "
         "Keyboard & Mouse change them). Settings directly: F1 (Fn+F1 on most Mac keyboards), Cmd+, or Settings... in "
         "the app menu, or hold Select on a controller. Esc, B or the close button goes back. "
#else
    note("Home menu (Resume, Settings, Quit): Home on a controller or H on the keyboard (the Home rows of Controls and "
         "Keyboard & Mouse change them). Settings directly: F1, or hold Select on a controller. Esc or B goes back. "
#endif
         "L / R switch pages on a controller. The game keeps running and sees no input while this menu is open.");
    note("When the game asks for text (your name), a text window appears over the game: type on the keyboard "
         "(Enter = OK, Esc = Cancel), click the on-screen keys, or use a controller: D-pad / left stick choose a key, "
         "A types it, B deletes, X adds a space, Y is Shift, L / R switch between letters, accents and symbols, "
         "Start confirms.");
    note("Built with Dear ImGui %s (MIT License, Omar Cornut and contributors).", IMGUI_VERSION);
}

// frame-time sparkline: accent line over a soft fill, the frame target as a faint line
void frame_graph(float w, float h) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, h));
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col32(ImVec4(1, 1, 1, game_theme() ? 0.04f : 0.06f)), game_theme() ? 2.0f : 8.0f);
    if (game_theme()) dl->AddRect(p, ImVec2(p.x + w, p.y + h), col32(with_alpha(kCream, 0.16f)), 2.0f);
    float top = 50.0f;
    for (float f : U.frame_ms) top = std::max(top, std::min(f * 1.15f, 120.0f));
    const float pad = 4;
    auto y_of = [&](float ms) { return p.y + h - pad - std::min(ms, top) / top * (h - 2 * pad); };
    const int fps = gx2::fps_target();
    if (fps > 0) {
        const float ty = y_of(1000.0f / fps);
        dl->AddLine(ImVec2(p.x + 6, ty), ImVec2(p.x + w - 6, ty), col32(ImVec4(1, 1, 1, 0.16f)), 1.0f);
    }
    const int n = 120;
    const float dx = (w - 2 * pad) / (n - 1);
    ImVec2 pts[n];
    for (int i = 0; i < n; i++) pts[i] = ImVec2(p.x + pad + i * dx, y_of(U.frame_ms[(U.frame_i + i) % n]));
    const float base = p.y + h - pad;
    for (int i = 0; i + 1 < n; i++)
        dl->AddQuadFilled(pts[i], pts[i + 1], ImVec2(pts[i + 1].x, base), ImVec2(pts[i].x, base),
                          col32(with_alpha(game_theme() ? kGlow : kAccent, game_theme() ? 0.12f : 0.16f)));
    dl->AddPolyline(pts, n, col32(game_theme() ? kGlow : kAccentHover), 1.5f);
}

void perf_window(bool menu_open) {
    const double t = now_s();
    if (U.fps_t0 == 0) { U.fps_t0 = t; U.fps_n0 = gx2::flips_presented(); }
    if (t - U.fps_t0 >= 0.5) {
        uint64_t n = gx2::flips_presented();
        U.fps = (double)(n - U.fps_n0) / (t - U.fps_t0);
        U.fps_t0 = t;
        U.fps_n0 = n;
    }
    float worst = 0, sum = 0;
    for (float f : U.frame_ms) { worst = std::max(worst, f); sum += f; }
    ImGui::SetNextWindowPos(ImVec2(12, 12), ImGuiCond_Always);
    if (!glass_on()) ImGui::SetNextWindowBgAlpha(game_theme() ? 0.84f : 0.70f);
    GameWindowBg game_bg(game_theme());
    ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                          ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 12));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, game_theme() ? 4.0f : 20.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8, 3));
    if (ImGui::Begin("##perf", nullptr, fl)) {
        if (game_theme()) {
            const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
            game_frame(ImGui::GetWindowDrawList(), wp, ImVec2(wp.x + ws.x, wp.y + ws.y), 0.92f);
        }
        // the frame rate large, frame time beside it
        const float y0 = ImGui::GetCursorPosY();
        ImGui::PushFont(g_bold, 34.0f);
        ImGui::Text("%.0f", U.fps);
        ImGui::PopFont();
        const float big_h = ImGui::GetItemRectSize().y;
        ImGui::SameLine(0, 5);
        ImGui::SetCursorPosY(y0 + big_h - kSmallSize - 6);
        ImGui::PushFont(g_bold, kSmallSize);
        ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
        ImGui::TextUnformatted("FPS");
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::SameLine(0, 22);
        ImGui::SetCursorPosY(y0 + 4);
        ImGui::BeginGroup();
        ImGui::PushFont(g_bold, kBodySize);
        ImGui::Text("%.1f ms", sum / 120.0f);
        ImGui::PopFont();
        ImGui::PushFont(nullptr, kSmallSize);
        ImGui::PushStyleColor(ImGuiCol_Text, worst > 1000.0f / std::max(gx2::fps_target(), 20) * 1.5f ? kOrange : kSecondary);
        ImGui::Text("worst %.1f ms", worst);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::EndGroup();
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), y0 + big_h + 4));
        frame_graph(std::max(250.0f, ImGui::GetContentRegionAvail().x), 40);
        ImGui::PushFont(nullptr, kSmallSize);
        ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
        ImGui::Text("Average %.1f FPS  ·  game %.1f frames/s", g_average.fps, g_average.logic);
        {
            // slow motion: frame interpolation without Keep game speed below its frame target
            static double t0 = 0; static uint64_t s0 = 0; static double rate = 30;
            if (t0 == 0 || t - t0 < 0) { t0 = t; s0 = interp::executed_steps(); }
            else if (t - t0 >= 2.0) { rate = (double)(interp::executed_steps() - s0) / (t - t0); t0 = t; s0 = interp::executed_steps(); }
            if (interp::mode() == 1 && !interp::paced_interpolation() && rate > 1 && rate < 26)
                ImGui::TextColored(kOrange, "Slow motion: %.0f of 30 logic steps/s. Turn on Keep game speed", rate);
        }
#ifdef __ANDROID__
        ImGui::TextUnformatted(android_telemetry().c_str());
#endif
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextUnformatted(performance_device().c_str());
        ImGui::TextUnformatted(perf::summary().c_str());
        ImGui::PopStyleColor();
        ImGui::TextDisabled("%s  ·  %gx  ·  %s", render::api_name(render::active()), hostui::res_scale(), interp::mode_name());
        if (dynres::on() && !render::vulkan()) ImGui::TextDisabled("%s", dynres::status().c_str());
        if (float share = interp::paced_drawn_share(); share >= 0)
            ImGui::TextDisabled("in-between frames drawn: %.0f%%", share * 100.0f);
        ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    (void)menu_open;
}

void tab_audio() {
    heading("Volume");
    float volume = audio::master_volume() * 100.0f;
    ImGui::SetNextItemWidth(260);
    if (slider_float("Master volume", &volume, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
        hostui::post([volume] { audio::set_master_volume(volume / 100.0f); });
    ImGui::SameLine();
    if (ImGui::Button("Mute##volume")) hostui::post([] { audio::set_master_volume(0.0f); });
    ImGui::SameLine();
    if (ImGui::Button("Default##volume")) hostui::post([] { audio::set_master_volume(1.0f); });
    help("Master volume for the game's sound and mod audio. Applies immediately and is remembered for the next start.");
    heading("Speakers");
    int speakers = audio::requested_surround() ? 1 : 0;
    ImGui::SetNextItemWidth(260);
    if (ImGui::Combo("Speakers", &speakers, "Stereo\0Surround 5.1\0"))
        hostui::post([speakers] { audio::set_requested_surround(speakers == 1); });
    note("Restart the game after changing Speakers.");
    if (audio::surround_fallback())
        note("Surround 5.1 unavailable on this output. Using stereo; restart after connecting a 5.1 device.");
    if (audio::output_device_changed())
        note("Output device changed. Audio is muted; restart the game to use the current device.");
    note("Current output: %s", audio::channels() == 6 ? "Surround 5.1" : "Stereo");
    if (const char *ch = audio::speaker_test_channel()) {
        note("Speaker test: %s", ch);
        if (ImGui::Button("Stop speaker test"))
            audio::stop_speaker_test();
    } else if (ImGui::Button("Test speakers"))
        audio::start_speaker_test();
    note("Plays each active channel in turn at a low level. Subwoofer uses an 80 Hz tone.");
}

// Cheats (mods/cheats.cpp): each switch applies at once, in game or in a menu
void cheat_switch(int id) {
    const mods::cheats::Info& c = mods::cheats::info(id);
    bool v = mods::cheats::on(id);
    if (toggle(c.name, &v)) mods::cheats::set(id, v);
    help(c.help);
}
void tab_cheats() {
    heading("Items");
    cheat_switch(BOTW_CHEAT_ARROWS);
    cheat_switch(BOTW_CHEAT_WEAPONS);
    cheat_switch(BOTW_CHEAT_SHIELDS);
    heading("Champion abilities");
    cheat_switch(BOTW_CHEAT_REVALI);
    cheat_switch(BOTW_CHEAT_DARUK);
    cheat_switch(BOTW_CHEAT_URBOSA);
    cheat_switch(BOTW_CHEAT_MIPHA);
    note("Ready again straight after each use. An ability that is already recharging finishes that recharge first.");
    heading("Link");
    cheat_switch(BOTW_CHEAT_HEARTS);
    cheat_switch(BOTW_CHEAT_STAMINA);
    heading("Enemies");
    cheat_switch(BOTW_CHEAT_NO_BLOOD_MOON);
    cheat_switch(BOTW_CHEAT_NO_RANDOM_ENEMIES);
    heading("Weather");
    {
        int w = mods::cheats::value(BOTW_CHEAT_WEATHER);
        ImGui::SetNextItemWidth(260);
        if (ImGui::Combo("Weather", &w, mods::cheats::kWeatherNames, IM_ARRAYSIZE(mods::cheats::kWeatherNames)))
            mods::cheats::set_value(BOTW_CHEAT_WEATHER, (uint8_t)w);
        help(mods::cheats::info(BOTW_CHEAT_WEATHER).help);
    }
    heading("Master Cycle Zero");
    cheat_switch(BOTW_CHEAT_CYCLE_FUEL);
    cheat_switch(BOTW_CHEAT_CYCLE_ANYWHERE);
    heading("amiibo");
    cheat_switch(BOTW_CHEAT_AMIIBO);
    close_card();
    if (mods::cheats::from_env()) note("WWHD_CHEATS chose these switches for this run; changes here are not saved.");
    else note("Switches take effect at once and are remembered for the next start. They are not part of your save: "
              "switch one off and the game plays as normal again.");
}

// Mods (mods/mod_loader.cpp): content mods in the Mods folder, merged when the game starts
void help_wrapped(const std::string& text) {  // a tooltip for a mod's own text, often one long line
    if (text.empty() || !ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled) ||
        !ImGui::BeginTooltip())
        return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}
void option_status(const mods::loader::OptionView& o, bool named) {  // this run: what an option changed
    if (!o.active) return;
    note("%s%s %zu of its %zu files read by the game", named ? o.name.c_str() : "", named ? ": in use," : "In use,", o.used, o.files);
    for (const auto& n : o.notes) note("%s", n.c_str());
}
// a BCML mod's options, under it: a switch for each of its own, a row of choices for each group (with
// None when the group isn't required). Greyed while the mod is off.
void mod_options(const mods::loader::ModView& m) {
    if (m.options.empty()) return;
    const float fh = ImGui::GetFrameHeight();
    const float indent = std::round(std::round(fh * 0.78f) * 1.72f) + ImGui::GetStyle().ItemInnerSpacing.x + 2;  // the mod's name
    ImGui::Indent(indent);
    ImGui::BeginDisabled(!m.enabled);
    for (size_t k = 0; k < m.options.size(); k++) {
        const mods::loader::OptionView& o = m.options[k];
        if (o.group >= 0) continue;
        ImGui::PushID(int(k));
        bool on = o.on;
        if (toggle(o.name.c_str(), &on)) mods::loader::set_option(m.id, o.key, on);
        help_wrapped(o.description);
        option_status(o, false);
        ImGui::PopID();
    }
    for (size_t g = 0; g < m.groups.size(); g++) {
        const mods::loader::Layout::Group& group = m.groups[g];
        ImGui::PushID(int(m.options.size() + g));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(group.name.empty() ? "Choose one" : group.name.c_str());
        help_wrapped(group.description);
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        bool first = true;
        auto place = [&](const char* label) {  // the next choice: on the same row while it fits
            const float w = ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2;
            if (!first) {
                ImGui::SameLine();
                if (ImGui::GetCursorPosX() + w > right) ImGui::NewLine();
            }
            first = false;
        };
        const mods::loader::OptionView* pick = nullptr;
        for (const auto& o : m.options)
            if (o.group == int(g) && o.on) pick = &o;
        if (!group.required) {
            place("None");
            if (radio("None", !pick) && pick) mods::loader::set_option(m.id, pick->key, false);
        }
        for (size_t k = 0; k < m.options.size(); k++) {
            const mods::loader::OptionView& o = m.options[k];
            if (o.group != int(g)) continue;
            ImGui::PushID(int(k));
            place(o.name.c_str());
            if (radio(o.name.c_str(), o.on)) mods::loader::set_option(m.id, o.key, true);
            help_wrapped(o.description);
            ImGui::PopID();
        }
        for (const auto& o : m.options)
            if (o.group == int(g)) option_status(o, true);
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    ImGui::Unindent(indent);
}
// a Cemu graphic pack's code patches (mods/code_patches.h), under its mod: whether the game code holds
// them, its notes and its presets (they apply at once, as its switch does)
void code_mod_part(const mods::loader::ModView& m, const mods::patches::View& pv) {
    using mods::patches::Build;
    switch (pv.build) {
    case Build::Current:
        note("Code patches: %zu of the game's instructions. Switching it on or off and its presets apply at once.", pv.changes);
        break;
    case Build::Changed:
        warn("Its files changed since the game code was built: rebuild the game code (below) to use this version.");
        break;
    case Build::Missing:
        warn("Its code patches aren't in the game code yet: rebuild the game code (below) to use them.");
        break;
    case Build::Refused:
        warn("Its code patches can't be used: %s.", pv.problem.c_str());
        break;
    }
    for (const auto& n : pv.notes) note("%s", n.c_str());
    if (pv.categories.empty()) return;
    const float fh = ImGui::GetFrameHeight();
    const float indent = std::round(std::round(fh * 0.78f) * 1.72f) + ImGui::GetStyle().ItemInnerSpacing.x + 2;  // the mod's name
    ImGui::Indent(indent);
    for (size_t k = 0; k < pv.categories.size(); k++) {
        const mods::patches::Category& c = pv.categories[k];
        ImGui::PushID(int(k));
        int pick = c.active;
        ImGui::SetNextItemWidth(260);
        auto item = [](void* data, int i) { return (*static_cast<const std::vector<std::string>*>(data))[size_t(i)].c_str(); };
        if (ImGui::Combo(c.name.empty() ? "Preset" : c.name.c_str(), &pick, item, (void*)&c.presets, int(c.presets.size())) &&
            pick != c.active && pick >= 0)
            mods::patches::set_preset(m.id, c.name, c.presets[size_t(pick)]);
        ImGui::PopID();
    }
    ImGui::Unindent(indent);
}
// rebuilding the game code for new or changed code mods, then the restart into it
void code_mods_rebuild() {
    const mods::patches::RebuildState s = mods::patches::rebuild_state();
    if (!s.running && !s.done && s.error.empty() && !mods::patches::rebuild_needed()) return;
    heading("Game code");
    if (s.running) {
        note("%s", s.stage.c_str());
        ImGui::ProgressBar(float(s.progress), ImVec2(-FLT_MIN, 0));
        if (ImGui::Button("Cancel")) mods::patches::rebuild_cancel();
        note("The game keeps running while its code is rebuilt; it takes a few minutes.");
    } else if (s.done) {
        note("The game code is rebuilt with the Mods folder's code mods. Restart the game to use it.");
        // asks first while a game is in progress, as Quit does (gfx/quit_prompt.mm)
        if (hostui::can_restart() && primary_button("Restart now##code")) hostui::post([] { hostui::restart_game(); });
    } else {
        if (!s.error.empty()) warn("%s", s.error.c_str());
        note("Code mods are built into the game code, so a new or changed one needs it rebuilt: a few minutes, and the "
             "game keeps running meanwhile. Switching code mods on or off and choosing presets need no rebuild.");
        ImGui::BeginDisabled(!s.possible);
        if (primary_button("Rebuild the game code")) mods::patches::rebuild_start();
        ImGui::EndDisabled();
        if (s.possible) help(s.how.c_str());
        else warn("%s", s.how.c_str());
    }
    close_card();
}
void tab_mods() {
    const std::vector<mods::loader::ModView> list = mods::loader::list();
    heading("Mods");
    if (list.empty())
        note("No mods yet. Put each mod in the Mods folder (Show in Finder below), made for the Wii U version: a "
             "BCML .bnp, a .zip, .7z or .rar as downloaded, or a folder of its own: a Cemu graphic pack (rules.txt "
             "with content and aoc folders, or code patches), an SDCafiine folder, or one with content and aoc folders.");
    for (size_t i = 0; i < list.size(); i++) {
        const mods::loader::ModView& m = list[i];
        ImGui::PushID(m.id.c_str());
        if (i) ImGui::Spacing();
        mods::patches::View pv;
        const bool code = m.code && mods::patches::find(m.id, pv);
        const bool usable = m.problem.empty() && (!code || m.content || pv.build != mods::patches::Build::Refused);
        bool on = m.enabled && usable;
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;  // the card's right edge
        ImGui::BeginDisabled(!usable);
        if (toggle(m.name.c_str(), &on)) {
            mods::loader::set_enabled(m.id, on);  // saved; its content at the next start
            if (code) mods::patches::set_on(m.id, on);  // its code patches at once
        }
        ImGui::EndDisabled();
        help_wrapped(m.description);
        // order: higher in the list wins
        const float bw = ImGui::GetFrameHeight(), sp = ImGui::GetStyle().ItemSpacing.x;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX(), right - 2 * bw - sp));
        ImGui::BeginDisabled(i == 0);
        if (ImGui::ArrowButton("up", ImGuiDir_Up)) mods::loader::move(m.id, -1);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(i + 1 == list.size());
        if (ImGui::ArrowButton("down", ImGuiDir_Down)) mods::loader::move(m.id, +1);
        ImGui::EndDisabled();
        if (!m.problem.empty()) {
            warn("%s", m.problem.c_str());
        } else {
            std::string line = m.kind + (m.id != m.name ? ", folder " + m.id : std::string());
            if (m.active) line += ": in use, " + std::to_string(m.used) + " of its " + std::to_string(m.files) + " files read by the game";
            note("%s", line.c_str());
            if (!m.warning.empty()) warn("%s", m.warning.c_str());
            if (code) {
                const auto failed = mods::patches::turned_off_after_failed_start();
                if (std::find(failed.begin(), failed.end(), m.id) != failed.end())
                    warn("Turned off at this start: the last start with it on hung or crashed before the game got going. "
                         "Switch it on to try again.");
            }
            for (const auto& n : m.notes) note("%s", n.c_str());
            if (code) code_mod_part(m, pv);
            mod_options(m);
        }
        ImGui::PopID();
    }
    close_card();
    code_mods_rebuild();
    if (hostui::can_open_folder()) {
        if (ImGui::Button("Show in Finder")) {
            std::string d = mods::loader::directory();
            hostui::post([d] { hostui::open_folder(d); });
        }
        ImGui::SameLine();
    }
    if (ImGui::Button("Look for new mods")) {
        mods::loader::rescan();
        mods::patches::rescan();
    }
    if (mods::loader::restart_needed()) {
        warn("Restart the game to apply these changes.");
        // asks first while a game is in progress, as Quit does (gfx/quit_prompt.mm)
        if (hostui::can_restart() && primary_button("Restart now")) hostui::post([] { hostui::restart_game(); });
    }
    const std::string summary = mods::loader::summary();
    if (!summary.empty()) note("This start: %s", summary.c_str());
    note("Mods higher in the list win where two change the same file. Archives that several mods change are "
         "merged file by file, and the resource size table is updated for you. Changes to content mods apply when "
         "the game starts again; code mods (Cemu graphic packs' code patches) switch at once. Mods for the Switch "
         "version don't work here. When you start with a different set of mods, your saves are backed up first "
         "(Save backups, next to the Mods folder).");
}

// sidebar icons: a coloured rounded tile with a white glyph, as System Settings draws them
void draw_icon(ImDrawList* dl, int tab, ImVec2 o, float sz) {
    static const ImVec4 tiles[kTabs] = {
        ImVec4(0.69f, 0.32f, 0.87f, 1),  // Graphics: purple
        ImVec4(0.04f, 0.52f, 1.00f, 1),  // Display: blue
        ImVec4(1.00f, 0.22f, 0.37f, 1),  // Audio: pink
        ImVec4(0.19f, 0.78f, 0.35f, 1),  // Controls: green
        ImVec4(0.56f, 0.56f, 0.58f, 1),  // Keyboard & Mouse: gray
        ImVec4(1.00f, 0.58f, 0.00f, 1),  // Cheats: orange
        ImVec4(0.00f, 0.66f, 0.68f, 1),  // Mods: teal
        ImVec4(0.37f, 0.36f, 0.90f, 1),  // Language & About: indigo
    };
    const bool game = game_theme();
    const ImVec4 tile = game ? ImVec4(0.05f, 0.07f, 0.09f, 1) : tiles[tab];
    const ImU32 white = col32(game ? kCream : ImVec4(1, 1, 1, 1)), ink = col32(tile);
    const float k = sz / 22.0f;  // glyphs drawn on a 22 pt grid
    auto P = [&](float x, float y) { return ImVec2(o.x + x * k, o.y + y * k); };
    if (game) {  // no tile: the glyph alone, off-white (cut-outs in the panel's dark)
    } else {
        dl->AddRectFilled(o, P(22, 22), col32(ImVec4(tile.x * 1.12f, tile.y * 1.12f, tile.z * 1.12f, 1)), 6 * k);
        dl->AddRectFilled(P(0, 11), P(22, 22), col32(tile), 6 * k, ImDrawFlags_RoundCornersBottom);  // a faint top-lit gradient
    }
    switch (tab) {
    case kGraphics: {  // sparkles
        const ImVec2 big[4] = {P(9, 3.5f), P(11, 9), P(9, 14.5f), P(7, 9)};
        const ImVec2 big2[4] = {P(3.5f, 9), P(9, 7), P(14.5f, 9), P(9, 11)};
        dl->AddConvexPolyFilled(big, 4, white);
        dl->AddConvexPolyFilled(big2, 4, white);
        const ImVec2 s1[4] = {P(16, 12.5f), P(17, 15), P(16, 17.5f), P(15, 15)};
        const ImVec2 s2[4] = {P(13.5f, 15), P(16, 14), P(18.5f, 15), P(16, 16)};
        dl->AddConvexPolyFilled(s1, 4, white);
        dl->AddConvexPolyFilled(s2, 4, white);
        break;
    }
    case kDisplay:  // monitor on a stand
        dl->AddRect(P(4, 5), P(18, 14.5f), white, 1.5f * k, 1.6f * k);
        dl->AddLine(P(11, 14.5f), P(11, 17), white, 1.6f * k);
        dl->AddLine(P(7.5f, 17.5f), P(14.5f, 17.5f), white, 1.6f * k);
        break;
    case kAudio: {  // speaker with sound waves
        dl->AddRectFilled(P(4, 9), P(7, 13), white, 0.8f * k);
        const ImVec2 cone[4] = {P(6.5f, 9), P(11, 5.5f), P(11, 16.5f), P(6.5f, 13)};
        dl->AddConvexPolyFilled(cone, 4, white);
        dl->PathArcTo(P(11, 11), 3.6f * k, -0.9f, 0.9f, 10);
        dl->PathStroke(white, 1.5f * k);
        dl->PathArcTo(P(11, 11), 6.6f * k, -0.9f, 0.9f, 14);
        dl->PathStroke(white, 1.5f * k);
        break;
    }
    case kControls:  // game controller
        dl->AddRectFilled(P(3, 7), P(19, 16), white, 4.5f * k);
        dl->AddRectFilled(P(5.6f, 10.9f), P(9.4f, 12.1f), ink);
        dl->AddRectFilled(P(6.9f, 9.6f), P(8.1f, 13.4f), ink);
        dl->AddCircleFilled(P(14.2f, 10.6f), 1.05f * k, ink);
        dl->AddCircleFilled(P(16.2f, 12.4f), 1.05f * k, ink);
        break;
    case kKeyboard:  // keyboard
        dl->AddRect(P(3, 6.5f), P(19, 15.5f), white, 2 * k, 1.5f * k);
        for (int r = 0; r < 2; r++)
            for (int c = 0; c < 5; c++) dl->AddRectFilled(P(5.2f + c * 2.5f, 8.4f + r * 2.3f), P(6.6f + c * 2.5f, 9.6f + r * 2.3f), white, 0.3f * k);
        dl->AddRectFilled(P(7.5f, 13), P(14.5f, 14), white, 0.4f * k);
        break;
    case kMods: {  // stacked layers
        const ImVec2 top[4] = {P(11, 4.5f), P(18, 8.5f), P(11, 12.5f), P(4, 8.5f)};
        dl->AddConvexPolyFilled(top, 4, white);
        for (float y : {12.0f, 15.5f}) {
            const ImVec2 v[3] = {P(4, y), P(11, y + 4), P(18, y)};
            dl->AddPolyline(v, 3, white, 1.6f * k);
        }
        break;
    }
    case kCheats: {  // heart
        dl->AddCircleFilled(P(8.1f, 8.9f), 3.5f * k, white, 20);
        dl->AddCircleFilled(P(13.9f, 8.9f), 3.5f * k, white, 20);
        const ImVec2 tip[3] = {P(4.75f, 9.9f), P(17.25f, 9.9f), P(11, 17.2f)};
        dl->AddConvexPolyFilled(tip, 3, white);
        break;
    }
    default:  // info
        dl->AddCircle(P(11, 11), 7 * k, white, 24, 1.6f * k);
        dl->AddCircleFilled(P(11, 7.6f), 1.15f * k, white);
        dl->AddRectFilled(P(10.1f, 9.8f), P(11.9f, 15.2f), white, 0.8f * k);
        break;
    }
}

// one sidebar row: icon tile and name; the chosen page sits on an accent capsule
bool sidebar_item(int i, bool selected) {
    const float w = ImGui::GetContentRegionAvail().x, h = 32;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(i);
    const bool clicked = ImGui::InvisibleButton("##page", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool focused = ImGui::IsItemFocused();
    if (game_theme()) {
        if (selected || focused) game_select(dl, p, ImVec2(p.x + w, p.y + h), selected);
        else if (hovered) game_style::cursor(dl, p, ImVec2(p.x + w, p.y + h), col32(with_alpha(kCream, 0.6f)), false);
    } else if (selected) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col32(kAccent), 9);
    else if (hovered) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col32(ImVec4(1, 1, 1, 0.08f)), 9);
    draw_icon(dl, i, ImVec2(p.x + 7, p.y + 5), 22);
    dl->AddText(ImVec2(p.x + 38, p.y + (h - ImGui::GetFontSize()) * 0.5f), col32(selected ? ImVec4(1, 1, 1, 1) : kLabel), kTabNames[i]);
    return clicked;
}

// the three window buttons at the top left: close works; minimise and zoom are off (a fixed sheet)
bool window_buttons() {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float r = 6.5f, gap = 8.5f;
    const bool clicked = ImGui::InvisibleButton("##close", ImVec2(r * 2, r * 2));
    const bool hovered = ImGui::IsItemHovered();
    if (hovered) ImGui::SetTooltip("Close (Esc)");
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + r, p.y + r);
    if (game_theme()) {  // a framed cross
        const ImU32 ink = col32(with_alpha(hovered ? kGlow : kCream, hovered ? 1.0f : 0.70f));
        dl->AddRect(p, ImVec2(p.x + 2 * r, p.y + 2 * r), ink, 2, 1.2f);
        const float x = r * 0.45f;
        dl->AddLine(ImVec2(c.x - x, c.y - x), ImVec2(c.x + x, c.y + x), ink, 1.4f);
        dl->AddLine(ImVec2(c.x - x, c.y + x), ImVec2(c.x + x, c.y - x), ink, 1.4f);
        return clicked;
    }
    dl->AddCircleFilled(c, r, col32(kRed), 20);
    if (hovered) {
        const float x = r * 0.42f;
        const ImU32 dark = col32(ImVec4(0.30f, 0.0f, 0.0f, 0.85f));
        dl->AddLine(ImVec2(c.x - x, c.y - x), ImVec2(c.x + x, c.y + x), dark, 1.4f);
        dl->AddLine(ImVec2(c.x - x, c.y + x), ImVec2(c.x + x, c.y - x), dark, 1.4f);
    }
    for (int i = 1; i <= 2; i++)
        dl->AddCircleFilled(ImVec2(c.x + i * (2 * r + gap), c.y), r, col32(ImVec4(1, 1, 1, 0.16f)), 20);
    return clicked;
}

void settings_window() {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 ds = io.DisplaySize;
    // the Controls drawing wants room: that page gets (almost) the whole picture
    const ImVec2 size = U.tab == kControls || U.tab == kKeyboard ? ImVec2(std::min(1280.0f, ds.x * 0.98f), std::min(740.0f, ds.y * 0.97f))
                                           : ImVec2(std::min(940.0f, ds.x * 0.94f), std::min(640.0f, ds.y * 0.92f));
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGuiWindowFlags fl = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoScrollWithMouse;
    bool open = true;
    if (U.just_opened) {
        ImGui::SetNextWindowFocus();  // keyboard / controller navigation starts in the menu,
        U.pane.focus_sidebar();       // on the row of the page that is shown
        U.just_opened = false;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    GameWindowBg game_bg(game_theme());
    const bool shown = ImGui::Begin("Settings###settings", nullptr, fl);
    ImGui::PopStyleVar();
    if (shown) {
        // the controller's (and the arrow keys') way between the sidebar and the page: pane_focus.h
        const bool free = U.cap_action < 0 && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
        const bool nav_right = free && (navigation_pressed(input_map::kPadDRight) || navigation_pressed(input_map::kPadLSRight) ||
                                        ImGui::IsKeyPressed(ImGuiKey_RightArrow, false));
        const bool nav_left = free && (navigation_pressed(input_map::kPadDLeft) || navigation_pressed(input_map::kPadLSLeft) ||
                                       ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false));
        U.pane.begin(free && U.gamepad_navigation.controller_active());
        // L / R on a controller switch pages; the focus stays in its pane (the new page's row or first setting)
        if (free) {
            if (navigation_pressed(input_map::kPadLB)) U.select_tab = (U.tab + kTabs - 1) % kTabs;
            if (navigation_pressed(input_map::kPadRB)) U.select_tab = (U.tab + 1) % kTabs;
            if (U.select_tab >= 0 && U.select_tab != U.tab) {
                if (U.pane.in_page()) U.pane.focus_page();
                else U.pane.focus_sidebar();
            }
        }
        int want = U.select_tab;
        U.select_tab = -1;
        const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        const float inset = 10, sidebar = std::min(236.0f, ws.x * 0.28f);
        if (game_theme()) game_frame(ImGui::GetWindowDrawList(), wp, ImVec2(wp.x + ws.x, wp.y + ws.y));
        // the sidebar: a floating pane of lighter glass inside the window (game style: a darker column
        // behind a fading upright rule)
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (game_theme()) {
            const float x = wp.x + sidebar + 2, y0 = wp.y + 30, y1 = wp.y + ws.y - 30;
            dl->AddRectFilledMultiColor(ImVec2(wp.x + 8, wp.y + 8), ImVec2(x, wp.y + ws.y - 8), col32(ImVec4(0, 0, 0, 0.0f)),
                                        col32(ImVec4(0, 0, 0, 0.28f)), col32(ImVec4(0, 0, 0, 0.28f)), col32(ImVec4(0, 0, 0, 0.0f)));
            const ImU32 line = col32(with_alpha(kCream, 0.30f)), clear = col32(with_alpha(kCream, 0.0f));
            dl->AddRectFilledMultiColor(ImVec2(x, y0), ImVec2(x + 1, (y0 + y1) * 0.5f), clear, clear, line, line);
            dl->AddRectFilledMultiColor(ImVec2(x, (y0 + y1) * 0.5f), ImVec2(x + 1, y1), line, line, clear, clear);
        } else {
            dl->AddRectFilled(ImVec2(wp.x + inset, wp.y + inset), ImVec2(wp.x + sidebar, wp.y + ws.y - inset),
                              col32(ImVec4(1, 1, 1, glass_on() ? 0.07f : 0.05f)), ImGui::GetStyle().WindowRounding - inset);
            dl->AddRect(ImVec2(wp.x + inset, wp.y + inset), ImVec2(wp.x + sidebar, wp.y + ws.y - inset),
                        col32(ImVec4(1, 1, 1, 0.08f)), ImGui::GetStyle().WindowRounding - inset);
        }
        ImGui::SetCursorPos(ImVec2(inset, inset));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 14));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8, 3));
        // the sidebar and the page are navigation scopes of their own (not NavFlattened): a move stays in
        // its pane, and U.pane hands the focus from one to the other
        ImGui::BeginChild("sidebar", ImVec2(sidebar - inset, ws.y - 2 * inset), ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        ImGui::SetCursorPos(ImVec2(16, 16));
        if (window_buttons()) open = false;
        if (game_theme()) {  // the Sheikah eye over the game's name, centred, a rule under them
            const float cw = ImGui::GetContentRegionAvail().x, x0 = ImGui::GetCursorScreenPos().x;
            const float y = ImGui::GetCursorScreenPos().y;
            game_style::emblem(ImGui::GetWindowDrawList(), ImVec2(x0 + cw * 0.5f, y + 28), 44, col32(kSheikah));
            ImGui::Dummy(ImVec2(0, 56));
            ImGui::PushFont(g_bold, kSectionSize + 2);
            ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
            const char* name = "Breath of the Wild";
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (cw - ImGui::CalcTextSize(name).x) * 0.5f);
            ImGui::TextUnformatted(name);
            ImGui::PopStyleColor();
            ImGui::PopFont();
            game_style::rule(ImGui::GetWindowDrawList(), x0 + 4, x0 + cw - 4, ImGui::GetCursorScreenPos().y + 6, col32(with_alpha(kCream, 0.45f)));
            ImGui::Dummy(ImVec2(0, 16));
        } else {
            ImGui::Dummy(ImVec2(0, 12));
            ImGui::PushFont(g_bold, kSectionSize);
            ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6);
            ImGui::TextUnformatted("Breath of the Wild");
            ImGui::PopStyleColor();
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, 2));
        }
        for (int i = 0; i < kTabs; i++) {
            // the row that is shown takes the focus when the page gives it back; `want` may be L / R's page
            U.pane.before_row((want >= 0 ? want : U.tab) == i);
            const bool clicked = sidebar_item(i, U.tab == i);
            // A or Right on a row: its page, with the focus on the page's first setting
            const bool opened = U.pane.after_row(clicked, nav_right);
            if (clicked || opened) want = i;
        }
        // keyboard / controller hint at the bottom
        const float hint_h = kSmallSize * 4 + 16;
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY() + 8, ImGui::GetWindowHeight() - hint_h - 14));
        ImGui::PushFont(nullptr, kSmallSize);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 0.40f));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6);
        ImGui::TextUnformatted("A or \xE2\x96\xB6: into the page");
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6);
        ImGui::TextUnformatted(g_settings_from_home ? "B: back (Esc: to the menu)" : "B: back (Esc closes)");
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6);
        ImGui::TextUnformatted("L / R switch pages");
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6);
        ImGui::TextUnformatted("Sliders: A, then \xE2\x97\x80 \xE2\x96\xB6");
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        if (want >= 0 && want != U.tab) {
            U.cap_action = -1, g_capturing_keys = false, U.cap_note.clear();
            U.tab = want;
        }
        // the page: large title, then its cards
        const float px = sidebar + 22, top = 22;
        ImGui::SetCursorPos(ImVec2(px, top));
        ImGui::PushFont(g_bold, kTitleSize);
        ImGui::TextUnformatted(kTabNames[U.tab]);
        ImGui::PopFont();
        if (game_theme()) {  // a rule under the page's title, fading out to the right
            const float y = ImGui::GetCursorScreenPos().y + 2, x0 = wp.x + px, x1 = wp.x + ws.x - 24;
            const ImU32 line = col32(with_alpha(kCream, 0.40f)), clear = col32(with_alpha(kCream, 0.0f));
            ImGui::GetWindowDrawList()->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(x1, y + 1), line, clear, clear, line);
        }
        const float py = ImGui::GetCursorPosY() + (game_theme() ? 10 : 6);
        ImGui::SetCursorPos(ImVec2(px, py));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("page", ImVec2(ws.x - px - 14, ws.y - py - 16));
        ImGui::PopStyleColor();
        g_page = ImGui::GetCurrentWindow();
        g_card = nullptr;
        U.pane.begin_page(nav_left);  // before the page's items: the first one takes the focus when a row opened it
        ImGui::PushID(U.tab);
        switch (U.tab) {
        case kGraphics: tab_graphics(); break;
        case kDisplay: tab_display(); break;
        case kAudio: tab_audio(); break;
        case kControls: tab_controls(); break;
        case kKeyboard: tab_keyboard(); break;
        case kCheats: tab_cheats(); break;
        case kMods: tab_mods(); break;
        default: tab_about(); break;
        }
        close_card();
        ImGui::PopID();
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::EndChild();
        g_page = nullptr;
    }
    ImGui::End();
    // B (not while choosing an input or in a list): in the page, back to the sidebar (or it only ends the
    // edit of a slider); in the sidebar, as Esc or the close button: back to the Home menu when it opened
    // these settings, else the menu closes
    if (!open) back();
    else if (U.cap_action < 0 && navigation_pressed(input_map::face_input(input_map::kB)) && !g_pad_b_used &&
             !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) && !U.pane.back())
        back();
    g_pad_b_used = false;
}

// one row of the Home menu: a full-width capsule, filled while focused (controller, keyboard) or under
// the pointer; `danger`: the quit button (red)
bool home_row(const char* label, bool danger = false) {
    const float w = ImGui::GetContentRegionAvail().x, h = 46;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(label, ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused(), down = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (game_theme()) {  // a line of the list: the chosen one framed in cyan with a pointer before it
        const char* end = ImGui::FindRenderedTextEnd(label);
        if (hot) game_select(dl, p, ImVec2(p.x + w, p.y + h), !down);
        ImGui::PushFont(g_bold, kBodySize + 3);
        const ImVec2 ts = ImGui::CalcTextSize(label, end);
        const float tx = p.x + (w - ts.x) * 0.5f, ty = p.y + (h - ts.y) * 0.5f;  // centred, as the game's lists
        dl->AddText(ImVec2(tx, ty), col32(danger ? with_alpha(kRed, hot ? 1.0f : 0.85f) : hot ? ImVec4(1, 1, 1, 1) : kLabel), label, end);
        ImGui::PopFont();
        return clicked;
    }
    const ImVec4 fill = !hot ? ImVec4(1, 1, 1, 0.08f) : danger ? with_alpha(kRed, down ? 0.75f : 0.90f) : down ? kAccentDown : kAccent;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col32(fill), h * 0.5f);
    const char* end = ImGui::FindRenderedTextEnd(label);
    ImGui::PushFont(g_bold, kBodySize + 1);
    const ImVec2 ts = ImGui::CalcTextSize(label, end);
    dl->AddText(ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f),
                col32(hot ? ImVec4(1, 1, 1, 1) : danger ? kRed : kLabel), label, end);
    ImGui::PopFont();
    return clicked;
}

// the Home menu: Resume, Settings, Quit (then Quit / Cancel), on Liquid Glass like the settings window
void home_window() {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const int screen = g_screen.load();
    const bool quit = screen == kScreenQuit;
    const float w = std::min(380.0f, ds.x * 0.9f);
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, ds.y * 0.95f));
    if (g_focus_screen.exchange(false) || U.just_opened) {
        ImGui::SetNextWindowFocus();
        U.just_opened = false;
    }
    const ImGuiWindowFlags fl = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                ImGuiWindowFlags_AlwaysAutoResize;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22, 22));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10, 9));
    GameWindowBg game_bg(game_theme());
    // one window per screen, so each one starts with its default button focused
    if (ImGui::Begin(quit ? "##home_quit" : "##home_menu", nullptr, fl)) {
        const bool game = game_theme();
        const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        if (game) {  // the panel, its side ornaments, the Sheikah eye over the title
            ImDrawList* dl = ImGui::GetWindowDrawList();
            game_frame(dl, wp, ImVec2(wp.x + ws.x, wp.y + ws.y));
            game_style::side(dl, ImVec2(wp.x + 7, wp.y + ws.y * 0.5f), 74, col32(with_alpha(kCream, 0.85f)), false);
            game_style::side(dl, ImVec2(wp.x + ws.x - 7, wp.y + ws.y * 0.5f), 74, col32(with_alpha(kCream, 0.85f)), true);
            if (!quit) {
                game_style::emblem(dl, ImVec2(wp.x + ws.x * 0.5f, ImGui::GetCursorScreenPos().y + 30), 56, col32(kSheikah));
                ImGui::Dummy(ImVec2(0, 66));
            }
        }
        const char* title = quit ? "Quit Breath of the Wild?" : "Breath of the Wild";
        ImGui::PushFont(g_bold, kTitleSize);
        if (game) ImGui::SetCursorPosX((ws.x - ImGui::CalcTextSize(title).x) * 0.5f);  // centred, as the game's titles
        ImGui::TextUnformatted(title);
        ImGui::PopFont();
        const char* sub = quit ? "Progress since your last in-game save is lost."
                        : game_pause::wanted.load() ? "The game is paused." : "The game keeps running behind this menu.";
        ImGui::PushStyleColor(ImGuiCol_Text, kSecondary);
        if (game) ImGui::SetCursorPosX(std::max(22.0f, (ws.x - ImGui::CalcTextSize(sub).x) * 0.5f));
        ImGui::TextWrapped("%s", sub);
        ImGui::PopStyleColor();
        if (game) {  // the message window's rule, a diamond at its middle, under the title
            const float y = ImGui::GetCursorScreenPos().y + 6;
            game_style::rule(ImGui::GetWindowDrawList(), wp.x + 30, wp.x + ws.x - 30, y, col32(with_alpha(kCream, 0.55f)));
            ImGui::Dummy(ImVec2(0, 12));
        }
        ImGui::Dummy(ImVec2(0, 4));
        if (!quit) {
            if (home_row("Resume")) set_open(false);
            ImGui::SetItemDefaultFocus();
            if (home_row("Settings")) {
                g_settings_from_home = true;
                g_screen = kScreenSettings;
                U.just_opened = true;  // the settings window takes focus
            }
            if (home_row("Quit", true)) {
                g_screen = kScreenQuit;
                g_focus_screen = true;
            }
        } else {
            if (home_row("Quit", true)) {
                LOG("[overlay] quit from the Home menu");
                hostui::post([] { hostui::quit_game(); });
            }
            if (home_row("Cancel")) back();
            ImGui::SetItemDefaultFocus();
        }
        ImGui::Dummy(ImVec2(0, 2));
        const play_time::Total pt = play_time::total();  // "84 h 46 min played", small, under the list
        const std::string played = play_time::text(pt.played + pt.earlier) + " played";
        if (game) {  // the controls, right-aligned: (A) Select  (B) Back, as button glyphs
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImGui::PushFont(nullptr, kSmallSize + 1);
            const char* back_label = quit ? "Back" : "Resume";
            auto width = [&](const char* t) { return 18 + 6 + ImGui::CalcTextSize(t).x; };
            const float total = width("Select") + 18 + width(back_label);
            ImVec2 p(wp.x + ws.x - 22 - total, ImGui::GetCursorScreenPos().y + 2);
            if (!quit) dl->AddText(ImVec2(wp.x + 22, p.y + 9 - ImGui::GetFontSize() * 0.5f), col32(kSecondary), played.c_str());
            auto glyph = [&](const char* letter, const char* text) {
                const ImVec2 c(p.x + 9, p.y + 9);
                dl->AddCircleFilled(c, 9, col32(with_alpha(kCream, 0.90f)), 20);
                const ImVec2 ls = ImGui::CalcTextSize(letter);
                dl->AddText(ImVec2(c.x - ls.x * 0.5f, c.y - ls.y * 0.5f), col32(ImVec4(0.03f, 0.04f, 0.05f, 1)), letter);
                const ImVec2 ts = ImGui::CalcTextSize(text);
                dl->AddText(ImVec2(p.x + 24, c.y - ts.y * 0.5f), col32(kLabel), text);
                p.x += width(text) + 18;
            };
            glyph("A", "Select");
            glyph("B", back_label);
            ImGui::Dummy(ImVec2(0, 20));
            ImGui::PopFont();
        } else {
            ImGui::PushFont(nullptr, kSmallSize);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 0.40f));
            if (!quit) ImGui::TextUnformatted(played.c_str());
            ImGui::TextUnformatted(quit ? "A chooses  ·  B or Esc goes back" : "A chooses  ·  B, Esc or Home resumes");
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    if (navigation_pressed(input_map::face_input(input_map::kB)) && !g_pad_b_used) back();
    g_pad_b_used = false;
}

// the windows that sit on glass this frame, in target pixels (after Render: positions are final)
void collect_glass(float scale) {
    g_panels.clear();
    if (!glass_on()) return;  // the game style draws its own panels
    ImGuiContext& g = *ImGui::GetCurrentContext();
    for (ImGuiWindow* w : g.Windows) {
        if (!w->Active || w->Hidden || (w->Flags & ImGuiWindowFlags_ChildWindow) || !w->DrawList || w->DrawList->CmdBuffer.Size == 0)
            continue;
        GlassPanel p{};
        p.list = w->DrawList;
        p.x = w->Pos.x * scale, p.y = w->Pos.y * scale, p.w = w->Size.x * scale, p.h = w->Size.y * scale;
        p.radius = w->WindowRounding * scale;
        p.shadow = 0.35f;
        if (!strncmp(w->Name, "Settings###settings", 19)) p.tint = 0.46f;
        else if (!strncmp(w->Name, "##home_", 7)) p.tint = 0.46f;
        else if (!strcmp(w->Name, "##perf")) p.tint = 0.40f, p.shadow = 0.25f;
        else if (!strcmp(w->Name, "##savestate_notice")) p.tint = 0.42f, p.radius = std::min(p.h * 0.5f, 22 * scale);
        else if (!strcmp(w->Name, "##text_entry")) p.tint = 0.50f;
        else if (w->Flags & ImGuiWindowFlags_Modal) p.tint = 0.52f, p.dim = true;
        else if (w->Flags & (ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_Popup)) p.tint = 0.62f, p.shadow = 0.30f;
        else continue;  // anything else (debug windows) draws its own background
        g_panels.push_back(p);
    }
}

}  // namespace

// ---------------------------------------------------------------- API
bool is_open() { return g_open.load(std::memory_order_relaxed); }
int glass_panels(const GlassPanel** out) {
    *out = g_panels.data();
    return (int)g_panels.size();
}
void set_glass(bool on) { g_glass = on; }
void set_open(bool open) { open_screen(open, kScreenSettings); }
void open_home_menu() { open_screen(true, kScreenHome); }
namespace {
void open_screen(bool open, int screen) {
    if (open && !is_open()) {
        g_screen = screen;
        g_settings_from_home = false;
    }
    game_pause::wanted = open && g_pause_on.load();  // the game parks at its next frame (gx2_core.cpp)
    if (g_open.exchange(open) == open) return;
    for (auto& k : g_held_keys) k = false;
    input::release_keys();  // keys held now belong to the menu (opening) or are not stuck in the game (closing)
    if (open) {
        mods::fast_forward_reset();
        mods::mouse_release();
        U.just_opened = true;
    }
    LOG("[overlay] %s%s", open ? "opened" : "closed",
        open && screen == kScreenHome ? " (Home menu)" : "");
}
// B, Esc, the close button: Quit -> the Home menu, Settings -> the Home menu when it opened them, else close
void back() {
    const int s = g_screen.load();
    if (s == kScreenQuit || (s == kScreenSettings && g_settings_from_home.load())) {
        g_settings_from_home = false;
        g_screen = kScreenHome;
        g_focus_screen = true;
    } else {
        set_open(false);
    }
}
// Home: opens the Home menu; while it shows (or Settings over the game), closes the overlay
void home_pressed() {
    if (!is_open()) open_home_menu();
    else set_open(false);
}
bool home_key(int code) {
    const input_map::Mapping m = input_map::current();
    for (int k : m.keys[input_map::kHome])
        if (k == code) return true;
    return false;
}
}  // namespace
// controller inputs still held when the overlay closes stay from the game in the host's input pump, each
// until released (gfx/input.mm, release_gate.h); keys held then were released by set_open, and their
// repeats press nothing
bool blocks_input() { return captures(); }
bool captures() { return is_open() || text_entry::active(); }
bool alive() { return now_s() - g_last_frame.load(std::memory_order_relaxed) < 1.0; }
bool perf_shown() { return g_perf.load(std::memory_order_relaxed); }
void set_perf_shown(bool on) {
    g_perf = on;
    hostui::post([on] { hostui::set("perfOverlay", on ? "1" : "0"); });
    if (on && g_metal_hud) set_metal_hud_shown(false);
}
bool metal_hud_shown() { return g_metal_hud.load(std::memory_order_relaxed); }
void set_metal_hud_shown(bool on) {
    g_metal_hud = on;
    hostui::post([on] { hostui::set("metalHud", on ? "1" : "0"); });
    if (on && g_perf) set_perf_shown(false);
}

bool key(int code, bool down, bool repeat, int mods) {
    if (g_no_host_keys) return false;
#ifdef __APPLE__
    // Cmd+, (the macOS settings shortcut; the AppKit host gets it as the app menu's Settings... item)
    if (code == kVK_ANSI_Comma && (mods & kSuper) && !g_capturing_keys.load()) {
        if (down && !repeat) set_open(!is_open());
        return true;
    }
#endif
    // F1 (no modifiers) toggles; Esc closes
    if (code == kVK_F1 && !(mods & (kShift | kCtrl | kAlt | kSuper))) {
        if (down && !repeat && !g_capturing_keys.load()) set_open(!is_open());
        if (!g_capturing_keys.load()) return true;
    }
    // the key bound to Home (H by default; Keyboard & Mouse page): the Home menu. It doesn't reach the game
    // (the Wii U's Home button does nothing in it). While Settings show it types as any key does.
    if (!g_capturing_keys.load() && !(mods & (kCtrl | kAlt | kSuper)) && !text_entry::active() && home_key(code) &&
        (!is_open() || g_screen.load() != kScreenSettings)) {
        if (down && !repeat) home_pressed();
        return true;
    }
    if (!is_open()) {
        // the game's text prompt (text_entry.h) has the keyboard while it shows
        if (!text_entry::active()) return false;
        text_entry::key(code, down, repeat);
        return true;
    }
    if (code >= 0 && code < 256 && !repeat) g_held_keys[code] = down;
    if (g_capturing_keys.load()) {
        if (down && !repeat) {
            if (code == kVK_Escape) g_capture_key = -1;
            else if (code == kVK_Delete || code == kVK_ForwardDelete) g_capture_key = -3;
            else g_capture_key = code;
        }
        return true;
    }
    if (code == kVK_Escape && down && !repeat) {
        back();
        return true;
    }
    push({Event::Key, code, down, 0, 0, mods});
    return true;
}
bool text(const char* utf8) {
    if (!is_open() || g_no_host_keys || !utf8 || !*utf8) return false;
    Event e{Event::Text};
    e.text = utf8;
    push(e);
    return true;
}
void set_clipboard_text(const char* utf8) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_clipboard = utf8 ? utf8 : "";
}
bool wants_text() { return is_open() && g_wants_text.load(); }
bool mouse_move(float nx, float ny) {
    if (!captures() || g_no_host) return false;
    push({Event::MousePos, 0, false, nx, ny, 0});
    return true;
}
bool mouse_button(int button, bool down) {
    if (!captures() || g_no_host) return false;
    push({Event::MouseButton, button, down, 0, 0, 0});
    return true;
}
bool mouse_wheel(float dx, float dy) {
    if (!captures() || g_no_host) return false;
    push({Event::Wheel, 0, false, dx, dy, 0});
    return true;
}
void set_density(float d) { g_density = d > 0.5f ? d : 1.0f; }

ImDrawData* frame(float pw, float ph, void (*renderer_init)()) {
    static TestSwitch test = parse_test();
    static bool prefs_read = false;
    if (!prefs_read) {
        prefs_read = true;
        std::string v;
        if (hostui::get("perfOverlay", v)) g_perf = v == "1";
        if (hostui::get("metalHud", v)) g_metal_hud = v == "1";
        if (hostui::get("menuStyle", v)) g_theme = v == "game" ? kThemeGame : kThemeGlass;
        if (hostui::get("menuPause", v)) g_pause_on = v != "0";
        // the saved controller choice (WWHD_PRO_CONTROLLER wins); it also hides or shows the GamePad screen
        if (!getenv("WWHD_PRO_CONTROLLER") && hostui::get("proController", v))
            hostui::post([pro = v == "1"] { hostui::set_pro_controller(pro); });
        // the saved rumble choice (WWHD_RUMBLE wins)
        if (!rumble::env_override() && hostui::get("rumble", v)) rumble::set_enabled(v != "0");
        // the saved dynamic resolution (WWHD_DYNRES_MIN wins)
        if (!dynres::min_from_env() && hostui::get("dynResMin", v)) dynres::set_min(strtof(v.c_str(), nullptr));
        mfx::load_saved();  // the saved MetalFX choices (WWHD_METALFX_* win)
        mods::cheats::load_saved();  // the saved cheat switches (WWHD_CHEATS wins)
        aspect::load_saved();  // the saved aspect ratio (read at launch on the Mac; applies at the next start)
        // the saved gyro settings (WWHD_GYRO overrides the source)
        hostui::post([] { load_gyro(); });
    }
    if (!test.done && render::frame_count() + 1 >= test.at) {
        test.done = true;
        if (test.tab >= 0) U.select_tab = U.tab = test.tab;
        if (test.open) set_open(true);
        if (test.perf) g_perf = true;
        LOG("[overlay] test switch: %s", getenv("WWHD_TEST_OVERLAY"));
    }
#ifdef WWHD_HAS_VULKAN
    // debug: WWHD_TEST_PRESENT_MODE=mailbox@330 picks Graphics > Presentation at TV frame 330, as the
    // radio button does (the swapchains are recreated)
    static const char* tpm = getenv("WWHD_TEST_PRESENT_MODE");
    if (tpm) {
        const char* at = strchr(tpm, '@');
        if (render::frame_count() + 1 >= (at ? strtoull(at + 1, nullptr, 10) : 1)) {
            std::string m(tpm, at ? at - tpm : strlen(tpm));
            int mode = m == "mailbox" ? gfxvk::kPresentMailbox : m == "immediate" ? gfxvk::kPresentImmediate : gfxvk::kPresentFifo;
            LOG("[overlay] test: presentation %s", m.c_str());
            post_changed([mode] { gfxvk::set_present_mode(mode); });
            tpm = nullptr;
        }
    }
#endif
    const double t = now_s();
    if (U.last_present > 0) {
        U.frame_ms[U.frame_i] = (float)((t - U.last_present) * 1000.0);
        U.frame_i = (U.frame_i + 1) % 120;
    }
    U.last_present = t;
    g_last_frame = t;
    g_average.sample(t, gx2::flips_presented(), gx2::game_frames(), int(render::active()),
                     interp::mode(), interp::fps(), hostui::res_scale());
    read_controller();
    // the game's text prompt shows unless the menu is open over it (the menu has the input then)
    const bool open = is_open(), perf = perf_shown(), text = !open && text_entry::active();
    if (wwhd_trace::enabled()) {
        wwhd_trace::sink = [](const char* line) { LOG("[overlay-trace] %s",line); };
        wwhd_trace::open = open;
        static bool was_open = false;
        if (open && !was_open) { U.gamepad_navigation.reset_trace(); wwhd_trace::emit("open frame=%d", U.init ? ImGui::GetFrameCount() : 0); }
        was_open = open;
    }
    perf::set_demand(perf, open && g_screen.load() == kScreenSettings && U.tab == kGraphics);
    // Headless report QA uses the same formatter as the clipboard button; no clipboard mutation.
    static const char* testReport = getenv("WWHD_TEST_PERF_REPORT");
    static const uint64_t reportAt = getenv("WWHD_TEST_PERF_REPORT_AT")
        ? strtoull(getenv("WWHD_TEST_PERF_REPORT_AT"), nullptr, 10) : 300;
    static bool reportWritten = false;
    if (testReport && !reportWritten && gx2::flips_presented() >= reportAt) {
        if (FILE* f = fopen(testReport, "w")) {
            const std::string report = performance_report();
            fwrite(report.data(), 1, report.size(), f); fclose(f);
            reportWritten = true;
        }
    }
    // save state notices (saved, refused during a cutscene, loaded into another Quest Log) show over the
    // game for a few seconds while the menu is closed (the window title is not visible everywhere)
    std::string toast = open ? std::string() : ss::last_message();
    // code mods kept off because the last start with them on never got going (code_patches.h): named over
    // the game for its first 900 frames
    if (toast.empty() && !open && render::frame_count() < 900) {
        static const std::vector<std::string> failed = mods::patches::turned_off_after_failed_start();
        if (!failed.empty()) {
            std::string names;
            for (const auto& id : failed) names += (names.empty() ? "" : ", ") + id;
            toast = (failed.size() == 1 ? "Code mod " + names + " is off" : "Code mods " + names + " are off") +
                    ": the last start with " + (failed.size() == 1 ? "it" : "them") +
                    " on didn't finish. Settings > Mods turns " + (failed.size() == 1 ? "it" : "them") + " back on.";
        }
    }
    U.linearized = false;
    g_panels.clear();
    if (!open && !perf && !text && toast.empty() && !guesthud::active()) {
        if (U.init) {  // forget events and pressed keys while nothing is shown
            std::lock_guard<std::mutex> lk(g_mu);
            g_events.clear();
        }
        return nullptr;
    }
    if (pw < 16 || ph < 16) return nullptr;
    if (!U.init) {
        init_context();
        if (renderer_init) renderer_init();
    }
    ImGuiIO& io = ImGui::GetIO();
    // UI scale: HiDPI backing scale, and larger on large windows (a TV across the room)
    const float scale = std::max({1.0f, g_density.load(), ph / 820.0f});
    io.DisplaySize = ImVec2(pw / scale, ph / scale);
    io.DisplayFramebufferScale = ImVec2(scale, scale);
    io.DeltaTime = U.last_time > 0 ? (float)std::clamp(t - U.last_time, 1e-4, 0.25) : 1.0f / 60.0f;
    U.last_time = t;
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        events.swap(g_events);
    }
    bool mouse_used = false;
    for (const Event& e : events) {
        if (wwhd_trace::enabled() && open && e.kind == Event::Key)
            wwhd_trace::emit("event kind=%d code=%d down=%d x=%.6f y=%.6f mods=%d", int(e.kind), e.code, e.down, e.x, e.y, e.mods);
        switch (e.kind) {
        case Event::Key:
            io.AddKeyEvent(ImGuiMod_Shift, e.mods & kShift);
            io.AddKeyEvent(ImGuiMod_Ctrl, e.mods & kCtrl);
            io.AddKeyEvent(ImGuiMod_Alt, e.mods & kAlt);
            io.AddKeyEvent(ImGuiMod_Super, e.mods & kSuper);
            if (ImGuiKey k = imgui_key(e.code); k != ImGuiKey_None) io.AddKeyEvent(k, e.down);
            break;
        case Event::MousePos:
            mouse_used |= e.x != U.mouse_position.x || e.y != U.mouse_position.y;
            U.mouse_position = ImVec2(e.x, e.y);
            overlay_trace::mouse_pos(io, e.x * io.DisplaySize.x, e.y * io.DisplaySize.y);
            break;
        case Event::MouseButton: mouse_used = true; overlay_trace::mouse_button(io, e.code, e.down); break;
        case Event::Wheel: mouse_used |= e.x != 0 || e.y != 0; overlay_trace::wheel(io, e.x, e.y); break;
        case Event::Text: io.AddInputCharactersUTF8(e.text.c_str()); break;
        default: break;
        }
    }
    apply_capture();
    {
        static int applied = -1;  // the menu style takes effect between frames
        const int theme = g_theme.load(std::memory_order_relaxed);
        if (applied != theme) {
            applied = theme;
            apply_theme();
        }
    }
    const int face[4] = {input_map::face_input(input_map::kA), input_map::face_input(input_map::kB),
                          input_map::face_input(input_map::kX), input_map::face_input(input_map::kY)};
    U.gamepad_navigation.feed(io, U.values, U.prev, open && U.cap_action < 0, mouse_used, face);  // the text prompt reads the controller itself
    apply_backgrounds();
    ImGui::NewFrame();
    g_wants_text = open && io.WantTextInput;
    guesthud::frame();
    if (open) {
        if (g_screen.load() == kScreenSettings) settings_window();
        else home_window();
    }
    if (text) {
        float pad[input_map::kPadCount];
        std::copy(std::begin(U.values), std::end(U.values), pad);
        if (g_no_host) test_pad(pad);  // WWHD_TEST_PAD drives the on-screen keyboard in test runs
        if (text_entry::draw(pad)) {
            // answered: the button that confirmed stays from the game until released (release_gate.h)
            for (auto& k : g_held_keys) k = false;
        }
    }
    if (perf) perf_window(open);
    if (!toast.empty()) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 28), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
        if (!glass_on()) ImGui::SetNextWindowBgAlpha(game_theme() ? 0.9f : 0.8f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20, 11));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 22.0f);
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(io.DisplaySize.x * 0.8f, FLT_MAX));
        const ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
        if (ImGui::Begin("##savestate_notice", nullptr, fl)) {
            ImGui::PushTextWrapPos(io.DisplaySize.x * 0.75f);
            ImGui::TextUnformatted(toast.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    }
    ImGui::Render();
    collect_glass(scale);
    overlay_trace::state();
    return ImGui::GetDrawData();
}

void linearize_colors(ImDrawData* d,bool fresh_copy) {
    if (!d || (!fresh_copy && U.linearized)) return;
    if (!fresh_copy) U.linearized = true;
    static uint8_t table[256];
    static bool made = false;
    if (!made) {
        for (int i = 0; i < 256; i++) {
            float c = i / 255.0f;
            c = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
            table[i] = (uint8_t)std::lround(c * 255.0f);
        }
        made = true;
    }
    for (ImDrawList* l : d->CmdLists)
        for (ImDrawVert& v : l->VtxBuffer) {
            uint32_t c = v.col;
            v.col = (c & 0xFF000000u) | (uint32_t)table[(c >> 16) & 0xFF] << 16 | (uint32_t)table[(c >> 8) & 0xFF] << 8 |
                    table[c & 0xFF];
        }
}

}  // namespace overlay
