// Run-level performance log, for comparing separate builds (translator passes, compiler flags), and for the A/B
// of game code builds inside one run (WWHD_GAMECODE_AB, below).
//
// [perf], every 10 s: process CPU, the guest threads' CPU (the game code and the HLE calls it makes), game
// frames a second, display frame time and draws; and per game frame, the process's instructions, cycles
// and CPU energy (proc_pid_rusage). Cycles and joules per frame move far less with the clock than CPU % or
// milliseconds do, so they compare runs that heat throttled differently on a fanless Mac.
//
// [load], when gameplay resumes after a loading screen: loading screens, the title and menus draw ~120
// times a frame, gameplay thousands (gx2_core.cpp's frame-rate code tells them apart the same way). A
// few-draw period ends at the first of 30 gameplay-sized frames in a row; it is logged if the game read
// 8 MiB or more meanwhile (a load, not a menu): its length from its first frame, from the last button press
// in it (the title's Continue, a fast travel's confirmation), and from its first frame that read 1 MiB,
// with the bytes read and the CPU time and energy it took.
//
// WWHD_GAMECODE_AB (core.cpp: one or two more copies of the game code, B and C): gameplay windows take turns
// in the copies, each loading screen runs in one copy, in turn (a logged load takes a turn; menus, which
// read less, do not), and each line starts with its copy.
#include "perf_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <sys/resource.h>
#ifdef __APPLE__
#include <libproc.h>
#include <unistd.h>
#endif
#include "gfx/renderer.h"
#include "runtime.h"

namespace perflog {
namespace {
constexpr double kWindowSeconds = 10;
constexpr uint64_t kFewDraws = 300;
constexpr int kGameplayFrames = 30;
constexpr uint64_t kLoadBytes = 8u << 20, kReadingBytes = 1u << 20;

std::atomic<uint64_t> g_bytes{0};
std::atomic<int64_t> g_press_ns{0};

double seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

struct Mark {
    double wall = 0, cpu = 0, guest = 0;
    uint64_t frames = 0, display = 0, draws = 0, bytes = 0;
    uint64_t instructions = 0, cycles = 0, pcycles = 0, energy_nj = 0;
};

Mark take(uint64_t frames, uint64_t draws) {
    Mark m;
    m.wall = seconds();
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    m.cpu = ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
    m.guest = threads::guest_cpu_seconds();
    m.frames = frames;
    m.display = render::frame_count();
    m.draws = draws;
    m.bytes = g_bytes.load(std::memory_order_relaxed);
#ifdef __APPLE__
    rusage_info_v6 ri{};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V6, (rusage_info_t*)&ri) == 0) {
        m.energy_nj = ri.ri_energy_nj;
        m.pcycles = ri.ri_pcycles;
    } else if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t*)&ri) != 0) {
        return m;
    }
    m.instructions = ri.ri_instructions;
    m.cycles = ri.ri_cycles;
#endif
    return m;
}

struct Load {
    bool quiet = true;  // in a few-draw period: the run starts in one (boot, the title)
    bool started = false;
    double first_read = 0;  // its first frame that read 1 MiB or more
    int busy = 0;           // gameplay-sized frames in a row
    double busy_since = 0;  // the first of them
    Mark at;                // its first frame
};
}  // namespace

void button_press() {
    g_press_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                     std::memory_order_relaxed);
}

void file_read(uint64_t bytes) { g_bytes.fetch_add(bytes, std::memory_order_relaxed); }

void game_frame(uint64_t draws_total) {
    static uint64_t frames = 0, last_draws = 0, last_bytes = 0;
    static double last_frame = 0, longest = 0;
    static uint32_t over50 = 0;
    static int window = 0, loads = 0;
    static Mark start;
    static Load load;
    static const int copies = dispatch::ab_copies();
    static const bool ab = copies > 1;
    frames++;
    const double now = seconds();
    const uint64_t draws = draws_total - last_draws, bytes = g_bytes.load(std::memory_order_relaxed);
    last_draws = draws_total;
    if (last_frame) {
        longest = std::max(longest, now - last_frame);
        over50 += now - last_frame > 0.05;
    }
    last_frame = now;
    auto restart_window = [&] {
        start = take(frames, draws_total);
        longest = 0;
        over50 = 0;
    };
    if (!load.started) {
        load.started = true;
        load.at = start = take(frames, draws_total);
    }
    const char labels[3][4] = {"A: ", "B: ", "C: "};
    const char* copy = ab ? labels[dispatch::ab_selected()] : "";

    // loads
    if (load.quiet) {
        if (!load.first_read && bytes - last_bytes >= kReadingBytes) load.first_read = now;
        if (draws < kFewDraws) {
            load.busy = 0;
        } else if (load.busy++ == 0) {
            load.busy_since = now;
        } else if (load.busy >= kGameplayFrames) {
            load.quiet = false;
            const Mark m = take(frames, draws_total);
            if (m.bytes - load.at.bytes >= kLoadBytes) {
                loads++;
                const double end = load.busy_since, secs = end - load.at.wall;
                const double press = g_press_ns.load(std::memory_order_relaxed) / 1e9;
                char from_press[48] = "no button press in it", from_read[40] = "";
                if (press > load.at.wall && press < end) snprintf(from_press, sizeof from_press, "%.2f s from the last button press", end - press);
                if (load.first_read && load.first_read < end)
                    snprintf(from_read, sizeof from_read, ", %.2f s from reading", end - load.first_read);
                LOG("[load] %sgameplay after %.2f s of loading screen (%s%s): %.0f MiB read, process CPU %.1f s (%.0f%%), guest "
                    "threads %.1f s, %.1f G cycles, %.1f J",
                    copy, secs, from_press, from_read, (m.bytes - load.at.bytes) / 1048576.0, m.cpu - load.at.cpu,
                    100 * (m.cpu - load.at.cpu) / std::max(1e-3, m.wall - load.at.wall), m.guest - load.at.guest,
                    (m.cycles - load.at.cycles) / 1e9, (m.energy_nj - load.at.energy_nj) / 1e9);
            }
            if (ab) restart_window();  // gameplay windows hold no loading screen frames
        }
    } else if (draws < kFewDraws) {
        load = Load{};
        load.started = true;
        load.at = take(frames, draws_total);
        if (bytes - last_bytes >= kReadingBytes) load.first_read = now;
        if (ab) {  // each loading screen runs in one copy, in turn
            dispatch::ab_select(loads % copies);
            restart_window();
        }
    }
    last_bytes = bytes;

    // 10 s windows; with more copies of the game code, gameplay windows take turns in them
    if (now - start.wall < kWindowSeconds) return;
    const Mark m = take(frames, draws_total);
    const double secs = m.wall - start.wall, n = std::max<double>(1, (double)(m.frames - start.frames));
    const double display = (double)(m.display - start.display);
    LOG("[perf] %sCPU %.0f%%, guest threads %.0f%% (%.2f ms/frame), %.1f frames/s, display %.2f ms/frame, %.0f draws/frame; per "
        "frame %.1f M instructions, %.1f M cycles (%.0f%% on P cores), %.2f mJ (CPU %.2f W); longest frame %.0f ms, %u over 50 ms, "
        "%.0f MiB read (%.1f s, window %d)",
        copy, 100 * (m.cpu - start.cpu) / secs, 100 * (m.guest - start.guest) / secs, 1000 * (m.guest - start.guest) / n, n / secs,
        display > 0 ? 1000 * secs / display : 0.0, (m.draws - start.draws) / n, (m.instructions - start.instructions) / 1e6 / n,
        (m.cycles - start.cycles) / 1e6 / n, m.cycles > start.cycles ? 100.0 * (m.pcycles - start.pcycles) / (m.cycles - start.cycles) : 0.0,
        (m.energy_nj - start.energy_nj) / 1e6 / n, (m.energy_nj - start.energy_nj) / 1e9 / secs, 1000 * longest, over50,
        (m.bytes - start.bytes) / 1048576.0, secs, ++window);
    if (ab && !load.quiet) dispatch::ab_select((dispatch::ab_selected() + 1) % copies);
    restart_window();
}
}  // namespace perflog
