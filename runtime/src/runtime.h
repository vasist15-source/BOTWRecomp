// Internal runtime API shared by the loader, dispatcher, threads and HLE libraries.
#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "ppc.h"
#include "exception_report.h"

// ---- guest memory layout ----
namespace mem {
// Two layouts, chosen at boot (mem::init) and fixed for the run. The Wii U's: MEM2 0x10000000-0x50000000,
// the overlay arena 0xA0000000 + 0x1C000000, the runtime's own objects at 0x60000000-0x70000000. With
// "More memory" (Settings > Graphics > View distance, host setting moreMemory; WWHD_MORE_MEMORY=0/1),
// Cemu's Extended Memory pack: MEM2 to 0xA0000000, the overlay arena 0xA0000000 + 0x40000000 (to the
// foreground bucket), and the runtime's region moved to 0xE4000000-0xF4000000, out of their way. The
// game's heaps grow at the sites of tools/botw_cheat_patches.py MEMORY_SITES (botw_memory.h).
struct Layout {
    uint32_t mem2_end, runtime_start, host_start, fixed_start, overlay_size;
    bool more;
};
inline Layout g_layout{0x50000000, 0x60000000, 0x68000000, 0x6FFF0000, 0x1C000000, false};
constexpr uint32_t kMem2Start = 0x10000000;   // app data + heap (MEM2)
constexpr uint32_t kRuntimeSize = 0x10000000;  // runtime-owned guest objects (stacks, OS structs) ...
inline uint32_t mem2_end() { return g_layout.mem2_end; }
inline uint32_t runtime_start() { return g_layout.runtime_start; }
inline uint32_t runtime_end() { return g_layout.runtime_start + kRuntimeSize; }
inline uint32_t host_start() { return g_layout.host_start; }    // ... of them host-only (not part of save states)
inline uint32_t fixed_start() { return g_layout.fixed_start; }  // fixed slots for small buffers the guest may keep pointers to
inline uint32_t overlay_size() { return g_layout.overlay_size; }  // the overlay arena at 0xA0000000
inline bool more_memory() { return g_layout.more; }
constexpr uint32_t kOverlayStart = 0xA0000000;
constexpr uint32_t kFixedSize = 0x10000;
constexpr uint32_t kFgBucket = 0xE0000000;     // foreground bucket
constexpr uint32_t kFgBucketSize = 0x02800000;
constexpr uint32_t kMem1 = 0xF4000000;         // MEM1, 32 MiB
constexpr uint32_t kMem1Size = 0x02000000;
constexpr uint32_t kHleFuncBase = 0xC2000000;  // synthetic addresses of host functions

// before init: the More memory layout (true) or the Wii U's
void choose_layout(bool more);
void init();
// bump allocator for runtime-owned guest memory (never freed). Guest-visible objects (the game may
// keep pointers to them) go through runtime_alloc and are part of save states; scratch memory that
// only host code uses (shader copies, service thread stacks) through host_alloc.
uint32_t runtime_alloc(uint32_t size, uint32_t align = 16);
uint32_t host_alloc(uint32_t size, uint32_t align = 16);
// fixed 0x100-byte guest buffer number `id` (lazily used features: same address in every session)
enum FixedSlot : uint32_t { kFixInterpEye = 0, kFixInterpMtx, kFixFxMidPos, kFixLinkScratch, kFixCount };
inline uint32_t fixed_slot(FixedSlot id) { return fixed_start() + 0x100 * id; }
uint32_t runtime_top();
bool overlay_arena_enabled();  // OSEnableOverlayArena was called (kOverlayStart, overlay_size() bytes)
void raise_runtime_top(uint32_t top);
struct AllocRec { uint32_t addr, size; uint64_t tag; };
std::vector<AllocRec> runtime_alloc_log();  // sorted by address
inline uint8_t* ptr(uint32_t ea) { return PPC_MEM_BASE + ea; }
inline uint32_t guest(const void* p) { return (uint32_t)((const uint8_t*)p - PPC_MEM_BASE); }
std::string read_cstr(uint32_t ea);
void write_cstr(uint32_t ea, const std::string& s, uint32_t max);
}  // namespace mem

// ---- loader ----
struct LoadedModule {
    uint32_t entry;
    uint32_t sda_base;   // r13
    uint32_t sda2_base;  // r2
    uint32_t stack_size;
    uint32_t data_end;   // end of .bss: first free MEM2 address
};
bool load_rpx(const std::string& path, LoadedModule& out);

// ---- dispatch ----
namespace dispatch {
void init();
// register a host function callable from guest code; returns its guest address
uint32_t register_host(PpcFunc fn, const char* name);
void set(uint32_t addr, PpcFunc fn);
PpcFunc lookup(uint32_t addr);
// WWHD_GAMECODE_AB: more copies of the game code (core.cpp); copy 0 (A) is this executable's
int ab_copies();  // 1 without
int ab_selected();
void ab_select(int copy);
}  // namespace dispatch

// call a guest function from host code (on the current guest thread)
uint32_t guest_call(Cpu* c, uint32_t fn, std::initializer_list<uint32_t> args = {});

// ---- threads ----
// Per-core scheduling: like the hardware, only one guest thread runs on each emulated core at a
// time, chosen by priority. Code that blocks the host thread (waits, sleeps, I/O) runs inside a
// BlockingScope so other threads on the core can run meanwhile.
namespace threads {
void block_begin();   // give up the core
void block_end();     // take it back (waits for a turn)
bool ensure_core();   // service threads entering guest code; true if the core was taken
void release_core();
void set_service_core(uint32_t core);
// OSInitEvent / OSSignalEvent for host code (any thread)
void host_init_event(uint32_t addr, bool signaled, bool auto_reset);
void host_signal_event(uint32_t addr);
void report_sched();  // log per-thread core usage
double guest_cpu_seconds();  // CPU time of the guest threads so far, those that ended too (macOS; 0 elsewhere)
void dump_threads(const char* why);  // every guest thread's state (freeze watchdog)
}  // namespace threads
struct BlockingScope {
    BlockingScope() { threads::block_begin(); }
    ~BlockingScope() { threads::block_end(); }
    BlockingScope(const BlockingScope&) = delete;
};

namespace threads {
void init(const LoadedModule& m);
void run_main(const LoadedModule& m, int argc, uint32_t argv);  // does not return until the game exits
Cpu* current();          // Cpu of the calling host thread (null if not a guest thread)
uint32_t current_thread();  // guest OSThread* of the calling thread
// a Cpu + guest stack for host-created threads that need to call guest code (alarms, audio)
Cpu* make_service_cpu(const char* name, uint32_t stack_size = 0x10000);
// service threads bracket their guest work (callbacks, guest memory access) with these, so a save
// state can wait until they are idle; service_begin blocks while the game is frozen
void service_begin();
void service_end();
// a blocking sleep that counts as parked for save states (OSSleepTicks, GX2WaitForVsync)
void park_sleep_until(std::chrono::steady_clock::time_point t,
                      bool precise = false, void (*before_resume)() = nullptr);

// ---- save states (savestate.cpp) ----
// Freeze every other guest thread at a parked point; the caller (the game's main thread, between
// frames) gives up its core meanwhile. False (and `busy` names the culprits) if they did not all
// park within the timeout; thaw() must be called either way.
// entry_mode: threads still running after entry_after_ms park at a guest function entry
// (1: any such thread, 2: only at the place a loaded snapshot has them)
bool quiesce(int timeout_ms, std::string& busy, int entry_mode = 0, int entry_after_ms = 0);
void thaw();
}  // namespace threads

// ---- time ----
namespace timebase {
constexpr uint64_t kTicksPerSec = 62156250ull;  // Espresso bus clock / 4
uint64_t now();  // host ticks since boot (monotonic; host-side timing)
// Guest-visible time (OSGetTime, mftb, alarms): the accelerated simulation clock plus
// a save-state offset, so a restored guest continues from its saved time.
uint64_t guest_now();
uint64_t simulation_now(); // host time plus accumulated fast-forward time (before state offset)
void set_clock_rate(unsigned rate);
uint64_t to_guest(uint64_t simulation_ticks);
uint64_t to_host(uint64_t guest_ticks); // simulated host ticks, before the save-state offset
void set_guest_now(uint64_t guest_ticks);
}

// ---- HLE registration ----
struct HleReg {
    const char* lib;
    const char* name;
    PpcFunc fn;
    HleReg(const char* l, const char* n, PpcFunc f);
};
PpcFunc hle_find(const char* lib, const char* name);  // null if not implemented
PpcFunc hle_find_any(const char* name);

struct GuestExit { uint32_t value; };
// debug: WWHD_TRACE_LIB=snd_core,gx2 logs the first 20 calls of each function of those libraries
// (five argument registers, the value left in r3, the caller)
bool hle_traced(const char* lib);
void hle_trace_call(const char* name, const uint32_t in[5], uint32_t r3, uint32_t lr);
#define HLE(lib, name)                                                        \
    static void hle_impl_##lib##_##name(Cpu* c);                               \
    extern "C" void imp_##lib##_##name(Cpu* c) {                               \
        static const bool traced = hle_traced(#lib);                          \
        uint32_t in[5];                                                       \
        if (traced) memcpy(in, &c->r[3], sizeof in);                          \
        exception_report::boundary<GuestExit>("HLE " #lib "." #name, [&] {      \
            hle_impl_##lib##_##name(c);                                       \
        });                                                                  \
        if (traced) hle_trace_call(#lib "." #name, in, c->r[3], c->lr);        \
    }                                                                        \
    static HleReg hle_reg_##lib##_##name(#lib, #name, imp_##lib##_##name);       \
    static void hle_impl_##lib##_##name(Cpu* c)

// argument helpers (PPC SysV ABI)
inline uint32_t arg(Cpu* c, int i) { return c->r[3 + i]; }
inline uint64_t arg64(Cpu* c, int reg) { return ((uint64_t)c->r[reg] << 32) | c->r[reg + 1]; }  // reg = first of pair
inline void ret(Cpu* c, uint32_t v) { c->r[3] = v; }
inline void ret64(Cpu* c, uint64_t v) { c->r[3] = (uint32_t)(v >> 32); c->r[4] = (uint32_t)v; }

// ---- logging ----
extern bool g_trace_hle;
void log_msg(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) log_msg(__VA_ARGS__)
// every later log line also goes to `sink` (one line without '\n'); nullptr stops (main.cpp: log file)
void log_set_sink(void (*sink)(const char*, size_t));
void log_ring_write(int fd, void (*out)(int, const char*, size_t));  // the recent lines, oldest first
// writes the last ~200 log lines through out(fd, text, len) (used by crash logs; no locking)
void log_ring_write(int fd, void (*out)(int, const char*, size_t));
#define TRACE(...) do { if (g_trace_hle) log_msg(__VA_ARGS__); } while (0)

// ---- configuration ----
namespace config {
extern std::string game_dir;   // extracted game root (contains code/, content/, meta/): the update
extern std::string base_dir;   // base game; content/meta the update lacks come from here (optional)
extern std::string aoc_dir;    // DLC title, mounted at /vol/aoc<title id> (optional)
extern std::string save_dir;   // host directory for save data
}
