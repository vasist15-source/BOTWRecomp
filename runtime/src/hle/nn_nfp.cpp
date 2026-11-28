// nn_nfp: amiibo (NFC) on the GamePad's reader. A figure is a dump file placed from the settings overlay
// (amiibo.h); it waits on the reader until the game searches (the amiibo rune), is read, and is lifted a
// moment after the game lets go of it, as when the player takes it off. BotW only reads figures (no
// write, create or flush imports), so dump files are never changed.
// States, structures and result codes follow Cemu's nn_nfp.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#include "../runtime.h"
#include "amiibo.h"
#include "amiibo_tag.h"

namespace {
using Clock = std::chrono::steady_clock;
enum : uint32_t {
    NFP_STATE_NONE = 0, NFP_STATE_INIT = 1, NFP_STATE_RW_SEARCH = 2, NFP_STATE_RW_ACTIVE = 3,
    NFP_STATE_RW_MOUNT = 5, NFP_STATE_RW_MOUNT_ROM = 7,
};
constexpr uint32_t kOk = 0;
constexpr uint32_t nfp_status(uint32_t code) { return (5u << 29) | (27u << 20) | code; }
constexpr uint32_t kNoTag = nfp_status(0);  // Cemu's "todo: correct error code"
constexpr uint32_t kNoAppArea = nfp_status(0x10400), kAppAreaIdMismatch = nfp_status(0x11300);
// the figure is lifted this long after the game unmounts it, or after it was shown if never mounted
constexpr std::chrono::milliseconds kLiftAfterRead{1000}, kLiftUnread{5000};

std::mutex g_mu;
std::condition_variable g_lift_cv;
bool g_init = false, g_detecting = false, g_mounted = false, g_read_only = false, g_app_open = false;
uint32_t g_activate_event = 0, g_deactivate_event = 0;
// the figure
amiibo::Tag g_tag;
bool g_placed = false, g_active = false, g_read = false, g_lifter = false;
Clock::time_point g_shown, g_unmounted;
std::string g_file, g_figure, g_warning;

void lift_locked(const char* why) {
    if (!g_placed) return;
    const bool was_active = g_active;
    g_placed = g_active = g_mounted = g_app_open = false;
    LOG("[nfp] amiibo lifted (%s)", why);
    if (was_active && g_deactivate_event) threads::host_signal_event(g_deactivate_event);
    g_lift_cv.notify_all();
}

// lifts the figure once the game is done with it (runs only while a figure is shown)
void lifter() {
    std::unique_lock<std::mutex> lk(g_mu);
    while (g_placed && g_active) {
        g_lift_cv.wait_for(lk, std::chrono::milliseconds(100));
        if (!g_placed || !g_active || g_mounted) continue;
        const auto now = Clock::now();
        if (g_read && now - g_unmounted >= kLiftAfterRead) lift_locked("read");
        else if (!g_read && now - g_shown >= kLiftUnread) lift_locked("the game did not read it");
    }
    g_lifter = false;
}

// the game is searching and a figure is waiting: it touches the reader
void show_locked() {
    if (!g_placed || g_active || !g_init || !g_detecting) return;
    g_active = true;
    g_read = false;
    g_shown = Clock::now();
    LOG("[nfp] amiibo on the reader: %s", g_figure.c_str());
    if (g_activate_event) threads::host_signal_event(g_activate_event);
    if (!g_lifter) {
        g_lifter = true;
        std::thread(lifter).detach();
    }
}

bool tag_ready() { return g_placed && g_active; }
void copy_out(uint32_t ea, const void* src, size_t n) { memcpy(mem::ptr(ea), src, n); }
}  // namespace

// ---------------------------------------------------------------- host side (overlay)
namespace amiibo {
bool place(const std::string& path, std::string& error) {
    Tag tag;
    if (!load(path, tag, error)) {
        LOG("[nfp] %s: %s", path.c_str(), error.c_str());
        return false;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    lift_locked("another figure placed");
    g_tag = tag;
    g_file = path;
    g_figure = "id " + tag.id_hex();
    const std::string nick = tag.nickname_utf8();
    if (!nick.empty()) g_figure += ", \"" + nick + "\"";
    g_warning = tag.tag_hmac_ok && tag.data_hmac_ok ? std::string()
                : "Its checksums don't match: the figure's own data (Wolf Link's hearts) may read as garbage.";
    LOG("[nfp] amiibo placed: %s (%s, app area %s %08X, hmac tag %d data %d)", path.c_str(), g_figure.c_str(),
        tag.has_app_area() ? "yes" : "no", tag.app_id, tag.tag_hmac_ok, tag.data_hmac_ok);
    g_placed = true;
    g_active = g_read = false;
    show_locked();
    return true;
}
void lift() {
    std::lock_guard<std::mutex> lk(g_mu);
    lift_locked("taken off in Settings");
}
Status status() {
    std::lock_guard<std::mutex> lk(g_mu);
    Status s;
    s.library = g_init;
    s.searching = g_init && g_detecting;
    s.placed = g_placed;
    s.read = g_read;
    s.file = g_file;
    s.figure = g_figure;
    s.warning = g_warning;
    return s;
}
}  // namespace amiibo

// ---------------------------------------------------------------- library
HLE(nn_nfp, Initialize__Q2_2nn3nfpFv) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_init) LOG("[nfp] amiibo library initialized");
    g_init = true;
    g_detecting = g_mounted = g_app_open = false;
    g_activate_event = g_deactivate_event = 0;
    ret(c, kOk);
}
HLE(nn_nfp, Finalize__Q2_2nn3nfpFv) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_init = g_detecting = g_mounted = g_app_open = false;
    g_activate_event = g_deactivate_event = 0;
    if (g_active) {
        if (g_read) lift_locked("library closed");
        else g_active = false;  // still waiting for the next search
    }
    ret(c, kOk);
}
HLE(nn_nfp, GetNfpState__Q2_2nn3nfpFv) {
    std::lock_guard<std::mutex> lk(g_mu);
    uint32_t s = NFP_STATE_INIT;
    if (!g_init) s = NFP_STATE_NONE;
    else if (g_mounted && tag_ready()) s = g_read_only ? NFP_STATE_RW_MOUNT_ROM : NFP_STATE_RW_MOUNT;
    else if (g_detecting) s = tag_ready() ? NFP_STATE_RW_ACTIVE : NFP_STATE_RW_SEARCH;
    ret(c, s);
}
HLE(nn_nfp, StartDetection__Q2_2nn3nfpFv) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_init) {
        ret(c, kNoTag);
        return;
    }
    g_detecting = true;
    show_locked();
    ret(c, kOk);
}
HLE(nn_nfp, StopDetection__Q2_2nn3nfpFv) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_detecting = false;
    ret(c, kOk);
}
// signalled when a figure arrives or leaves (auto-reset, as Cemu initializes them)
HLE(nn_nfp, SetActivateEvent__Q2_2nn3nfpFP7OSEvent) {
    const uint32_t ev = arg(c, 0);
    if (ev) threads::host_init_event(ev, false, true);
    std::lock_guard<std::mutex> lk(g_mu);
    g_activate_event = ev;
    ret(c, kOk);
}
HLE(nn_nfp, SetDeactivateEvent__Q2_2nn3nfpFP7OSEvent) {
    const uint32_t ev = arg(c, 0);
    if (ev) threads::host_init_event(ev, false, true);
    std::lock_guard<std::mutex> lk(g_mu);
    g_deactivate_event = ev;
    ret(c, kOk);
}

// ---------------------------------------------------------------- the figure
// TagInfo (0x54): uid length, uid[10], ...
HLE(nn_nfp, GetTagInfo__Q2_2nn3nfpFPQ3_2nn3nfp7TagInfo) {
    std::lock_guard<std::mutex> lk(g_mu);
    const uint32_t out = arg(c, 0);
    if (!tag_ready() || !out) {
        ret(c, kNoTag);
        return;
    }
    memset(mem::ptr(out), 0, 0x54);
    st8(out, 7);
    copy_out(out + 1, g_tag.uid, 7);
    ret(c, kOk);
}
static void mount(Cpu* c, bool read_only) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!tag_ready()) {
        ret(c, kNoTag);
        return;
    }
    g_mounted = true;
    g_read_only = read_only;
    g_detecting = false;
    g_app_open = false;
    if (!g_read) LOG("[nfp] amiibo read by the game (%s)", read_only ? "figure data" : "figure and its saved data");
    g_read = true;
    ret(c, kOk);
}
HLE(nn_nfp, Mount__Q2_2nn3nfpFv) { mount(c, false); }
HLE(nn_nfp, MountRom__Q2_2nn3nfpFv) { mount(c, true); }
HLE(nn_nfp, Unmount__Q2_2nn3nfpFv) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_mounted) g_unmounted = Clock::now();
    g_mounted = g_app_open = false;
    g_lift_cv.notify_all();
    ret(c, kOk);
}
// RomInfo (0x36): character id[3], series, number (BE16), type
static void write_rom_info(uint32_t out) {
    memset(mem::ptr(out), 0, 0x36);
    st8(out + 0, g_tag.ident[0]);
    st8(out + 1, g_tag.ident[1]);
    st8(out + 2, g_tag.variation());
    st8(out + 3, g_tag.series());
    st16(out + 4, g_tag.model());
    st8(out + 6, g_tag.figure_type());
}
HLE(nn_nfp, GetNfpRomInfo__Q2_2nn3nfpFPQ3_2nn3nfp7RomInfo) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!tag_ready() || !arg(c, 0)) {
        ret(c, kNoTag);
        return;
    }
    write_rom_info(arg(c, 0));
    ret(c, kOk);
}
// CommonInfo (0x40): date, write count[2], character id[3], series, number (BE16), type, version, area size
HLE(nn_nfp, GetNfpCommonInfo__Q2_2nn3nfpFPQ3_2nn3nfp10CommonInfo) {
    std::lock_guard<std::mutex> lk(g_mu);
    const uint32_t out = arg(c, 0);
    if (!tag_ready() || !out) {
        ret(c, kNoTag);
        return;
    }
    memset(mem::ptr(out), 0, 0x40);
    st8(out + 4, g_tag.write_counter[0]);
    st8(out + 5, g_tag.write_counter[1]);
    st8(out + 6, g_tag.ident[0]);
    st8(out + 7, g_tag.ident[1]);
    st8(out + 8, g_tag.variation());
    st8(out + 9, g_tag.series());
    st16(out + 10, g_tag.model());
    st8(out + 12, g_tag.figure_type());
    st16(out + 14, (uint16_t)amiibo::kAppAreaSize);
    ret(c, kOk);
}
// RegisterInfo (0xA8): owner Mii (0x60), nickname (0x14), ...
HLE(nn_nfp, GetNfpRegisterInfo__Q2_2nn3nfpFPQ3_2nn3nfp12RegisterInfo) {
    std::lock_guard<std::mutex> lk(g_mu);
    const uint32_t out = arg(c, 0);
    if (!out) {
        ret(c, 0xC1B03780);  // Cemu: null argument
        return;
    }
    if (!tag_ready()) {
        ret(c, kNoTag);
        return;
    }
    memset(mem::ptr(out), 0, 0xA8);
    if (g_tag.registered()) {
        copy_out(out, g_tag.mii, 0x60);
        copy_out(out + 0x60, g_tag.nickname, 20);
    }
    ret(c, kOk);
}
HLE(nn_nfp, OpenApplicationArea__Q2_2nn3nfpFUi) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!tag_ready() || !g_mounted) {
        ret(c, kNoTag);
        return;
    }
    if (!g_tag.has_app_area()) {
        ret(c, kNoAppArea);
        return;
    }
    if (g_tag.app_id != arg(c, 0)) {
        LOG("[nfp] amiibo saved data is another game's (%08X, asked for %08X)", g_tag.app_id, arg(c, 0));
        ret(c, kAppAreaIdMismatch);
        return;
    }
    g_app_open = true;
    ret(c, kOk);
}
HLE(nn_nfp, ReadApplicationArea__Q2_2nn3nfpFPvUi) {
    std::lock_guard<std::mutex> lk(g_mu);
    const uint32_t buf = arg(c, 0);
    if (!tag_ready() || !g_app_open || !buf) {
        ret(c, kNoTag);
        return;
    }
    copy_out(buf, g_tag.app_data, std::min<uint32_t>(arg(c, 1), amiibo::kAppAreaSize));
    ret(c, kOk);
}

// the amiibo settings applet is not available
HLE(nn_nfp, InitializeAmiiboSettingsArgsIn__Q2_2nn3nfpFPQ3_2nn3nfp20AmiiboSettingsArgsIn) { ret(c, kOk); }
HLE(nn_nfp, SwitchToAmiiboSettings__Q2_2nn3nfpFRCQ3_2nn3nfp20AmiiboSettingsArgsInPCcUi) {
    LOG("[nfp] amiibo settings requested: not available");
    ret(c, kNoTag);
}
// (const Result&) -> the number shown to the player (Cemu's mapping)
HLE(nn_nfp, GetErrorCode__Q2_2nn3nfpFRCQ2_2nn6Result) {
    const uint32_t result = arg(c, 0) ? ld32(arg(c, 0)) : 0;
    const uint32_t level = (result >> 27) & 3;
    uint32_t code = 1680000;
    if ((result & (level != 3 ? 0x1FF00000u : 0x7F00000u)) == 0x1B00000u && (result & 0x80000000u))
        code = ((result & (level != 3 ? 0xFFFFFu : 0x3FFu)) >> 7) + 1680000;
    ret(c, code);
}
