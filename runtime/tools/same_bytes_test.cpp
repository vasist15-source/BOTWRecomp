// same_bytes.h against memcmp: every length to 300 at several alignments, equal and with one bit changed anywhere
#include "same_bytes.h"
#include <cassert>
#include <cstdio>
int main() {
    alignas(16) uint8_t a[400], b[400];
    for (int off = 0; off < 5; off++)
        for (size_t n = 0; n <= 300; n++) {
            for (size_t i = 0; i < sizeof a; i++) a[i] = b[i] = (uint8_t)(i * 37 + n);
            b[off + n] ^= 0xFF;  // past the end: not read
            assert(same_bytes(a + off, b + off, n));
            for (size_t i = 0; i < n; i++) {
                b[off + i] ^= 1;
                assert(!same_bytes(a + off, b + off, n));
                b[off + i] ^= 1;
            }
        }
    puts("same_bytes tests passed");
}
