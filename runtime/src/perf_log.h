#pragma once
// Run-level performance log (perf_log.cpp): [perf] lines every 10 s and a [load] line after each loading
// screen, for comparing builds of the game code (translator passes, compiler flags), also inside one run (WWHD_GAMECODE_AB).
#include <cstdint>

namespace perflog {
void game_frame(uint64_t draws_total);  // the game thread, once a frame (GX2SwapScanBuffers): draws executed so far
void button_press();                    // a GamePad button went down (not hooked yet: [load] lines then time from the screen)
void file_read(uint64_t bytes);         // the game read from a file (FSReadFile)
}  // namespace perflog
