#pragma once
// memcmp(a, b, n) == 0 for short spans, inline: the render thread compares a few words tens of thousands of times a
// frame (register writes, raster records, small uniform blocks), where the call costs more than the comparison.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

inline bool same_bytes(const void* a, const void* b, size_t n) {
    if (n > 256) return memcmp(a, b, n) == 0;
    const uint8_t* p = (const uint8_t*)a;
    const uint8_t* q = (const uint8_t*)b;
    auto diff8 = [&](size_t i) {
        uint64_t x, y;
        memcpy(&x, p + i, 8);
        memcpy(&y, q + i, 8);
        return x ^ y;
    };
    if (n >= 8) {
        size_t i = 0;
        for (; i + 32 <= n; i += 32)
            if (diff8(i) | diff8(i + 8) | diff8(i + 16) | diff8(i + 24)) return false;
        uint64_t d = 0;
        for (; i + 8 <= n; i += 8) d |= diff8(i);
        return !(d | diff8(n - 8));  // the tail, overlapping what was compared
    }
    if (n >= 4) {
        uint32_t x, y, z, w;
        memcpy(&x, p, 4);
        memcpy(&y, q, 4);
        memcpy(&z, p + n - 4, 4);
        memcpy(&w, q + n - 4, 4);
        return !((x ^ y) | (z ^ w));
    }
    for (size_t i = 0; i < n; i++)
        if (p[i] != q[i]) return false;
    return true;
}

// draw trims (WWHD_DRAW_TRIM=0: off; WWHD_DRAW_TRIM_AB=1 alternates, metal_main.mm ab_frame): the render thread's short
// compares inline, and shader programs hashed only after a write (metal_draw.mm program_hash). Render thread only.
inline bool g_draw_trim = [] {
    const char* e = getenv("WWHD_DRAW_TRIM");
    return !e || strcmp(e, "0") != 0;
}();
inline bool same_short(const void* a, const void* b, size_t n) { return g_draw_trim ? same_bytes(a, b, n) : memcmp(a, b, n) == 0; }
