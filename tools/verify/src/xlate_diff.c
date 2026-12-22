/* Translator differential test (tools/verify/xlate_diff.py): two translations of the same guest
 * function, A (old translator) and B (new), run from the same state and must agree.
 *
 * The functions are the generated C exactly as the game build compiles it (ppc.h's own loads, stores
 * and helpers), so the code tested is the code that ships (only strict FP exceptions are added, see NaN
 * payloads). Guest memory is the real 4 GiB window at PPC_MEM_BASE, reserved without access; the first
 * touch of a page faults and fills it with deterministic data from the input's seed and the address
 * (zeros, small integers, pointers into a 4 MiB heap, floats, -1, random bits), so any pointer the code
 * follows is valid and both sides see the same contents (see the memory section for what counts as a
 * change).
 *
 * Every call out of the function (direct calls, imports, ppc_dispatch, tail calls, the fall-through
 * into the next function) is a mock. At each one the target, the whole Cpu (every GPR, FPR, CR bit, XER,
 * LR, CTR, FPSCR, GQR) and the memory the function changed must be the same in A and B. The mock then
 * rewrites all registers and some memory (deterministic per seed, call number and address), as a callee
 * might, so a translation that keeps a value it should reload, or reloads one it should keep, differs at
 * the next event. At the return only what a caller may see under the PowerPC EABI is compared (r1-r4,
 * r13-r31, f1, f2, f14-f31, cr2-cr4; the register passes write back only those) plus memory.
 *
 * A run ends at the return, at a trap or unimplemented instruction, after 64 calls, or after 50 ms of
 * CPU (a loop over random data). If only one copy timed out, both run again with 2 s; an input where both
 * time out is skipped.
 *
 * NaN payloads: which NaN an operation on two NaNs returns, and its sign, depends on the order in which the
 * host compiler puts the operands, and a float load/store round trip keeps or changes a NaN depending on
 * whether the compiler folds (float)(double)x. C leaves both open (the translator never modelled
 * Espresso's rule), so two correct translations could differ there, and the difference spreads (a NaN word
 * read back as an integer or as half of a double). So both copies are compiled with
 * -ffp-exception-behavior=strict (xlate_diff.py: every conversion stays) and run with the host FPU in
 * default-NaN mode (FPCR.DN: every NaN an operation or conversion makes is the one default NaN). NaN
 * results are then the same whatever the operand order, and every bit is compared. -strictnan runs without
 * default-NaN mode (expect NaN payload differences then). */
#include "ppc.h"

#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

typedef struct { const char* name; PpcFunc a, b; } XdFunc;
extern const XdFunc xd_funcs[];
extern const unsigned xd_func_count;

/* ---- what the generated code links against ---- */
int g_ppc_trace = 0;
volatile int g_core_preempt[3];
void ppc_trace_enter(uint32_t a) { (void)a; }
void ppc_preempt(Cpu* c) { (void)c; }
uint64_t ppc_timebase(void) { return 0x123456789ull; }
double ppc_fres(double x) { return (double)(float)(1.0 / x); }
double ppc_frsqrte(double x) { return 1.0 / sqrt(x); }

/* ---- memory ----
 * A page's contents are a pure function of the seed, its address and the number of calls made so far (the
 * epoch): its first-touch data, then every mock call's rewrite of some of its words (clobber_page). A page is
 * built that way when it is first touched, mapped read-only, and becomes dirty (writable) at the first
 * store. Only dirty pages whose contents differ from that model count as the function's effect on memory, so
 * the two copies may touch different pages for reading (the C compiler drops loads whose value is unused,
 * and a store of the value just loaded from the same address) and still agree. */
#define MAX_PAGES 8192
static size_t g_page;
static uint64_t g_seed;
static uint32_t g_pages[MAX_PAGES];  /* mapped pages, as page numbers (the one past 4 GiB too) */
static unsigned g_npages;
static uint8_t* g_state;  /* per page: 0 not mapped, 1 read-only (as the model), 2 written */
static unsigned g_epoch;  /* mock calls so far in this run */
static uint8_t* g_tmp;    /* one page, for the model */

static uint64_t mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
static uint32_t gen_word(uint64_t h) {
    unsigned k = (unsigned)(h % 100);
    uint32_t v = (uint32_t)(h >> 20);
    if (k < 30) return 0;
    if (k < 48) return v & 15;
    if (k < 70) return 0x10000000u + ((v % 0x400000u) & ~3u);
    if (k < 85) { float f = (float)((int)(v & 0xFFF) - 2048) / 64.0f; uint32_t u; memcpy(&u, &f, 4); return u; }
    if (k < 90) return 0xFFFFFFFFu - (v & 3);
    if (k < 94) return 0x3F800000u;
    return (uint32_t)(h >> 32);
}
#define PG(n) (PPC_MEM_BASE + (size_t)(n) * g_page)
/* mock call k's rewrite of page pn: half the pages get 8 words, as a callee may have written them */
static void clobber_page(uint32_t pn, unsigned k, uint8_t* dst) {
    uint64_t p = mix(g_seed ^ (0xC0FFEEull + k * 0x10001ull) ^ ((uint64_t)pn << 20));
    if (p & 1) return;
    for (int j = 0; j < 8; j++) {
        p = mix(p);
        uint32_t off = (uint32_t)(p % (g_page / 4)) * 4, w = __builtin_bswap32(gen_word(mix(p)));
        memcpy(dst + off, &w, 4);
    }
}
static void model_page(uint32_t pn, unsigned epoch, uint8_t* dst) {
    uint64_t ga = (uint64_t)pn * g_page;
    for (size_t i = 0; i < g_page; i += 4) {
        uint32_t w = __builtin_bswap32(gen_word(mix(g_seed * 0x100000001B3ull ^ (ga + i))));
        memcpy(dst + i, &w, 4);
    }
    for (unsigned k = 0; k < epoch; k++) clobber_page(pn, k, dst);
}

static sigjmp_buf g_jmp;
static volatile int g_in_run;
enum { END_RETURN, END_TRAP, END_CALLS, END_TIMEOUT, END_FAULT, END_PAGES };
static const uint64_t kLastPage = 0x100000000ull;  /* index of the page past 4 GiB, in pages (set in main) */
static uint64_t g_last_pn;

static void on_fault(int sig, siginfo_t* si, void* uc) {
    (void)uc;
    uint8_t* p = (uint8_t*)si->si_addr;
    if (g_in_run && p >= PPC_MEM_BASE && p < PPC_MEM_BASE + kLastPage + g_page) {
        /* an access that straddles two pages can report its start, in a page that is already there, so the
           next page is a candidate too; a page not mapped comes first (a read), then a read-only one (a write) */
        uint64_t pn = (uint64_t)(p - PPC_MEM_BASE) / g_page, cand[2] = {pn, pn + 1};
        int nc = ((uint64_t)(p - PPC_MEM_BASE) % g_page) + 64 >= g_page && pn + 1 <= g_last_pn ? 2 : 1;
        for (int i = 0; i < nc; i++)
            if (g_state[cand[i]] == 0) {
                if (g_npages == MAX_PAGES) siglongjmp(g_jmp, 1 + END_PAGES);
                mprotect(PG(cand[i]), g_page, PROT_READ | PROT_WRITE);
                model_page((uint32_t)cand[i], g_epoch, PG(cand[i]));
                mprotect(PG(cand[i]), g_page, PROT_READ);
                g_state[cand[i]] = 1;
                g_pages[g_npages++] = (uint32_t)cand[i];
                return;
            }
        for (int i = 0; i < nc; i++)
            if (g_state[cand[i]] == 1) {
                mprotect(PG(cand[i]), g_page, PROT_READ | PROT_WRITE);
                g_state[cand[i]] = 2;
                return;
            }
        siglongjmp(g_jmp, 1 + END_FAULT);
    }
    if (g_in_run) siglongjmp(g_jmp, 1 + END_FAULT);
    signal(sig, SIG_DFL);
}
static void on_timer(int sig) { (void)sig; if (g_in_run) siglongjmp(g_jmp, 1 + END_TIMEOUT); }

static void mem_reset(void) {
    for (unsigned i = 0; i < g_npages; i++) {
        mprotect(PG(g_pages[i]), g_page, PROT_NONE);
        g_state[g_pages[i]] = 0;
    }
    g_npages = 0;
    g_epoch = 0;
}
static void mem_clobber(unsigned k) {
    for (unsigned i = 0; i < g_npages; i++) {
        uint32_t pn = g_pages[i];
        if (g_state[pn] == 1) mprotect(PG(pn), g_page, PROT_READ | PROT_WRITE);
        clobber_page(pn, k, PG(pn));
        if (g_state[pn] == 1) mprotect(PG(pn), g_page, PROT_READ);
    }
    g_epoch = k + 1;
}
static int g_strictnan;

static int cmp_u32(const void* a, const void* b) { uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b; return x < y ? -1 : x > y; }
/* the written pages that differ from the model, in address order */
static unsigned changed_pages(uint32_t* out) {
    qsort(g_pages, g_npages, 4, cmp_u32);
    unsigned n = 0;
    for (unsigned i = 0; i < g_npages; i++) {
        if (g_state[g_pages[i]] != 2) continue;
        model_page(g_pages[i], g_epoch, g_tmp);
        if (memcmp(g_tmp, PG(g_pages[i]), g_page)) out[n++] = g_pages[i];
    }
    return n;
}
static uint64_t mem_hash(void) {
    static uint32_t ch[MAX_PAGES];
    unsigned n = changed_pages(ch);
    uint64_t h = n;
    for (unsigned i = 0; i < n; i++) {
        const uint64_t* q = (const uint64_t*)PG(ch[i]);
        h = mix(h ^ ch[i]);
        for (size_t j = 0; j < g_page / 8; j++) h = (h ^ q[j]) * 0x100000001B3ull;
    }
    return h;
}

/* ---- events ---- */
#define MAX_EVENTS 64
typedef struct { uint32_t id; Cpu cpu; uint64_t mem; } Event;
static Event g_ev[2][MAX_EVENTS + 1];
static unsigned g_nev[2];
static int g_side;
/* A's changed pages at the end of the run, to name the first differing address */
static uint8_t* g_snap;
static uint32_t g_snap_pages[MAX_PAGES];
static unsigned g_snap_n, g_snap_epoch;

static void clobber(Cpu* c, unsigned k) {
    uint64_t h = mix(g_seed ^ (0xC0FFEEull + k * 0x10001ull));
    for (int i = 0; i < 32; i++) c->r[i] = gen_word(h = mix(h));
    c->r[1] = 0x40100000u - 16 * (unsigned)(mix(h) & 63);
    for (int i = 0; i < 32; i++) {
        float a = (float)((int)(mix(h = mix(h)) & 0xFFF) - 2048) / 16.0f, b = (float)((int)(h >> 40 & 0xFFF) - 2048) / 16.0f;
        c->f[i].ps0 = a; c->f[i].ps1 = b;
    }
    for (int i = 0; i < 32; i++) c->cr[i] = (uint8_t)((h = mix(h)) & 1);
    c->xer_ca = (uint8_t)(mix(h) & 1);
    c->lr = gen_word(h = mix(h));
    c->ctr = (uint32_t)(mix(h) & 31);
    mem_clobber(k);  /* and memory, as a callee may have written it */
}

static void event(Cpu* c, uint32_t id, int end) {
    unsigned n = g_nev[g_side];
    Event* e = &g_ev[g_side][n];
    e->id = id;
    e->cpu = *c;
    e->mem = mem_hash();
    g_nev[g_side] = n + 1;
    if (end) siglongjmp(g_jmp, 1 + END_TRAP);
    if (n + 1 >= MAX_EVENTS) siglongjmp(g_jmp, 1 + END_CALLS);
    clobber(c, n);
}
void xd_call(Cpu* c, uint32_t id) { event(c, id, 0); }
/* --trace builds: every instruction first calls this; it records the address and a hash of memory */
#define MAX_STEPS 200000
static uint32_t g_step_addr[2][MAX_STEPS];
static uint64_t g_step_mem[2][MAX_STEPS];
static unsigned g_nstep[2];
void xd_step(uint32_t addr) {
    unsigned n = g_nstep[g_side];
    if (n < MAX_STEPS) { g_step_addr[g_side][n] = addr; g_step_mem[g_side][n] = mem_hash(); g_nstep[g_side] = n + 1; }
}
static void trace_report(void) {
    if (!g_nstep[0]) return;
    unsigned n = g_nstep[0] < g_nstep[1] ? g_nstep[0] : g_nstep[1];
    for (unsigned i = 0; i < n; i++)
        if (g_step_addr[0][i] != g_step_addr[1][i] || g_step_mem[0][i] != g_step_mem[1][i]) {
            printf("trace: step %u: A at %08X, B at %08X%s; the instruction before: A %08X, B %08X\n", i,
                   g_step_addr[0][i], g_step_addr[1][i], g_step_mem[0][i] != g_step_mem[1][i] ? ", memory differs" : "",
                   i ? g_step_addr[0][i - 1] : 0, i ? g_step_addr[1][i - 1] : 0);
            return;
        }
    printf("trace: %u and %u steps, the same addresses and memory\n", g_nstep[0], g_nstep[1]);
}
void ppc_dispatch(Cpu* c) { event(c, 0xD0000000u ^ c->pc, 0); }
void ppc_host_call(Cpu* c, PpcFunc fn) { (void)fn; event(c, 0xE0000000u, 0); }
void ppc_unimplemented(Cpu* c, uint32_t addr, uint32_t insn) { (void)insn; event(c, 0xF0000000u ^ addr, 1); }
void ppc_trap(Cpu* c, uint32_t addr) { event(c, 0xF1000000u ^ addr, 1); }

/* ---- inputs ---- */
static void init_cpu(Cpu* c) {
    memset(c, 0, sizeof *c);
    uint64_t h = mix(g_seed ^ 0xABCDEFull);
    for (int i = 0; i < 32; i++) c->r[i] = gen_word(h = mix(h));
    c->r[1] = 0x40100000u - 16 * (unsigned)(mix(h) & 63);
    c->r[2] = 0x10600000u; c->r[13] = 0x10700000u;
    for (int i = 0; i < 32; i++) {
        h = mix(h);
        unsigned k = (unsigned)(h % 10);
        float a = k < 2 ? 0.0f : k < 3 ? 1.0f : (float)((int)(h >> 16 & 0xFFFF) - 32768) / 256.0f;
        float b = (float)((int)(h >> 40 & 0xFFFF) - 32768) / 256.0f;
        c->f[i].ps0 = a; c->f[i].ps1 = (k & 1) ? a : b;
    }
    for (int i = 0; i < 32; i++) c->cr[i] = (uint8_t)((h = mix(h)) & 1);
    c->xer_ca = (uint8_t)(mix(h) & 1);
    c->lr = 0x02000000u + (uint32_t)(mix(h) & 0xFFFFFC);
    c->ctr = (uint32_t)(mix(h ^ 1) & 31);
    c->fpscr = (mix(h ^ 2) & 3) == 0 ? 4u : 0u;  /* NI on for a quarter of the inputs */
    c->gqr[2] = 0x40004; c->gqr[3] = 0x50005; c->gqr[4] = 0x60006; c->gqr[5] = 0x70007;  /* as threads.cpp */
}

static long g_budget_us = 50000;
static int run(PpcFunc fn, int side, uint64_t seed, Cpu* out) {
    static Cpu cpu;
    g_side = side;
    g_seed = seed;
    g_nev[side] = 0;
    g_nstep[side] = 0;
    mem_reset();
    init_cpu(&cpu);
    struct itimerval it = {{0, 0}, {g_budget_us / 1000000, g_budget_us % 1000000}};
    int why = sigsetjmp(g_jmp, 1);
    if (why == 0) {
        g_in_run = 1;
        setitimer(ITIMER_VIRTUAL, &it, NULL);
        fn(&cpu);
        why = 1 + END_RETURN;
    }
    g_in_run = 0;
    struct itimerval off = {{0, 0}, {0, 0}};
    setitimer(ITIMER_VIRTUAL, &off, NULL);
    if (why - 1 == END_TIMEOUT) {  /* it may have hit a mock in the middle of its memory rewrite: start clean */
        mprotect(PPC_MEM_BASE, kLastPage + g_page, PROT_NONE);
        memset(g_state, 0, g_last_pn + 2);
        g_npages = 0;
    }
    *out = cpu;
    if (why - 1 == END_RETURN) {  /* the end state as an event, for the memory comparison */
        Event* e = &g_ev[side][g_nev[side]];
        e->id = 0xFFFFFFFFu; e->cpu = cpu; e->mem = mem_hash();
    }
    return why - 1;
}

static int same_f(double a, double b) {
    uint64_t x, y;
    memcpy(&x, &a, 8); memcpy(&y, &b, 8);
    return x == y;
}
/* first difference between two Cpu states, written to buf; 0 if none. ret_only: only the EABI's
   caller-visible registers */
static int cpu_diff(const Cpu* a, const Cpu* b, int ret_only, char* buf, size_t n) {
    static const int ret_gpr[] = {1, 2, 3, 4, 13};
    for (int i = 0; i < 32; i++) {
        int vis = !ret_only || i >= 14;
        for (unsigned k = 0; k < 5; k++) vis |= ret_gpr[k] == i;
        if (vis && a->r[i] != b->r[i]) return snprintf(buf, n, "r%d %08X vs %08X", i, a->r[i], b->r[i]);
    }
    for (int i = 0; i < 32; i++) {
        if (ret_only && !(i == 1 || i == 2 || i >= 14)) continue;
        if (!same_f(a->f[i].ps0, b->f[i].ps0)) return snprintf(buf, n, "f%d.ps0 %a vs %a", i, a->f[i].ps0, b->f[i].ps0);
        if (!same_f(a->f[i].ps1, b->f[i].ps1)) return snprintf(buf, n, "f%d.ps1 %a vs %a", i, a->f[i].ps1, b->f[i].ps1);
    }
    for (int i = 0; i < 32; i++)
        if ((!ret_only || (i >= 8 && i < 20)) && a->cr[i] != b->cr[i]) return snprintf(buf, n, "cr bit %d %d vs %d", i, a->cr[i], b->cr[i]);
    if (ret_only) return 0;
    if (a->lr != b->lr) return snprintf(buf, n, "lr %08X vs %08X", a->lr, b->lr);
    if (a->ctr != b->ctr) return snprintf(buf, n, "ctr %08X vs %08X", a->ctr, b->ctr);
    if (a->xer_ca != b->xer_ca || a->xer_so != b->xer_so || a->xer_ov != b->xer_ov) return snprintf(buf, n, "xer differs");
    if (a->fpscr != b->fpscr) return snprintf(buf, n, "fpscr %08X vs %08X", a->fpscr, b->fpscr);
    if (memcmp(a->gqr, b->gqr, sizeof a->gqr)) return snprintf(buf, n, "gqr differs");
    if (a->res_addr != b->res_addr || a->res_val != b->res_val) return snprintf(buf, n, "reservation differs");
    if (a->pc != b->pc) return snprintf(buf, n, "pc %08X vs %08X", a->pc, b->pc);
    return 0;
}

static void snap_mem(void) {
    g_snap_n = changed_pages(g_snap_pages);
    g_snap_epoch = g_epoch;
    for (unsigned i = 0; i < g_snap_n; i++) memcpy(g_snap + (size_t)i * g_page, PG(g_snap_pages[i]), g_page);
}
/* B's memory (now) against A's (snap_mem): each page as A or B left it, or as the model if it did not change */
static int mem_first_diff(char* buf, size_t n) {
    static uint32_t ch[MAX_PAGES];
    static uint8_t* other;
    if (!other) other = malloc(g_page);
    unsigned nb = changed_pages(ch), i = 0, j = 0;
    while (i < g_snap_n || j < nb) {
        uint32_t pn = j >= nb || (i < g_snap_n && g_snap_pages[i] < ch[j]) ? g_snap_pages[i] : ch[j];
        const uint8_t* x;
        if (i < g_snap_n && g_snap_pages[i] == pn) x = g_snap + (size_t)i++ * g_page;
        else { model_page(pn, g_snap_epoch, other); x = other; }
        const uint8_t* y;
        if (j < nb && ch[j] == pn) y = PG(ch[j++]);
        else { model_page(pn, g_epoch, g_tmp); y = g_tmp; }
        for (size_t k = 0; k < g_page; k += 4)
            if (memcmp(x + k, y + k, 4)) {
                uint32_t u, v;
                memcpy(&u, x + k, 4); memcpy(&v, y + k, 4);
                return snprintf(buf, n, "memory %08llX: %08X vs %08X", (unsigned long long)pn * g_page + k,
                                __builtin_bswap32(u), __builtin_bswap32(v));
            }
    }
    return 0;
}

static const char* END_NAME[] = {"return", "trap", "call limit", "timeout", "fault", "page limit"};

int main(int argc, char** argv) {
    int n = 200, verbose = 0;
    uint64_t seed0 = 1;
    const char* only = NULL;
    uint64_t input = 0;
    int have_input = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) n = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-seed") && i + 1 < argc) seed0 = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "-input") && i + 1 < argc) { input = strtoull(argv[++i], NULL, 0); have_input = 1; n = 1; }
        else if (!strcmp(argv[i], "-strictnan")) g_strictnan = 1;
        else { fprintf(stderr, "usage: %s [-n N] [-seed S] [-only f_XXXXXXXX] [-input SEED] [-v] [-strictnan]\n", argv[0]); return 2; }
    }
    g_page = (size_t)getpagesize();
#if defined(__aarch64__)
    if (!g_strictnan) {
        uint64_t fpcr;
        __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
        fpcr |= 1ull << 25;  /* DN: default NaN */
        __asm__ volatile("msr fpcr, %0" ::"r"(fpcr));
    }
#endif

    if (mmap(PPC_MEM_BASE, 0x100000000ull + g_page, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != PPC_MEM_BASE) {
        perror("mmap guest window");
        return 2;
    }
    g_snap = malloc((size_t)MAX_PAGES * g_page);
    g_last_pn = kLastPage / g_page;
    g_state = calloc(g_last_pn + 2, 1);
    g_tmp = malloc(g_page);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGVTALRM);  /* the timeout must not jump out of a page being filled */
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    signal(SIGVTALRM, on_timer);
    unsigned bad = 0, tested = 0;
    uint64_t total_events = 0, total_inputs = 0, total_skipped = 0;
    for (unsigned f = 0; f < xd_func_count; f++) {
        const XdFunc* fn = &xd_funcs[f];
        if (only && strcmp(only, fn->name)) continue;
        tested++;
        int ok = 0, skipped = 0, failed = 0;
        unsigned ends[6] = {0};
        char why[256] = "";
        for (int k = 0; k < n && !failed; k++) {
            uint64_t seed = have_input ? input : mix(seed0 * 1000003ull + (uint64_t)k * 7919ull + f);
            Cpu ca, cb;
            int ea = run(fn->a, 0, seed, &ca);
            snap_mem();
            int eb = run(fn->b, 1, seed, &cb);
            if ((ea == END_TIMEOUT) != (eb == END_TIMEOUT)) {  /* one just made it in time: again, with 2 s */
                g_budget_us = 2000000;
                ea = run(fn->a, 0, seed, &ca);
                snap_mem();
                eb = run(fn->b, 1, seed, &cb);
                g_budget_us = 50000;
            }
            if (ea == END_TIMEOUT && eb == END_TIMEOUT) { skipped++; continue; }
            char d[200] = "";
            unsigned na = g_nev[0], nb = g_nev[1];
            if (ea != eb) snprintf(d, sizeof d, "ends: %s vs %s", END_NAME[ea], END_NAME[eb]);
            for (unsigned e = 0; !d[0] && e < na && e < nb; e++) {
                const Event *x = &g_ev[0][e], *y = &g_ev[1][e];
                if (x->id != y->id) snprintf(d, sizeof d, "event %u: call %08X vs %08X", e, x->id, y->id);
                else if (cpu_diff(&x->cpu, &y->cpu, 0, d, sizeof d)) {
                    char t[200]; snprintf(t, sizeof t, "event %u (call %08X): %s", e, x->id, d); strcpy(d, t);
                } else if (x->mem != y->mem) snprintf(d, sizeof d, "event %u (call %08X): memory differs", e, x->id);
            }
            if (!d[0] && na != nb) snprintf(d, sizeof d, "%u vs %u calls", na, nb);
            if (!d[0] && ea == END_RETURN) {
                if (cpu_diff(&ca, &cb, 1, d, sizeof d)) { char t[200]; snprintf(t, sizeof t, "at the return: %s", d); strcpy(d, t); }
                else mem_first_diff(d, sizeof d);
            }
            if (have_input) trace_report();
            if (d[0]) {
                failed = 1;
                snprintf(why, sizeof why, "input %d (seed 0x%" PRIx64 "): %s", k, seed, d);
            } else {
                ok++;
                ends[ea]++;
                total_events += na;
            }
        }
        total_inputs += ok;
        total_skipped += skipped;
        if (failed) bad++;
        if (failed || verbose)
            printf("%s %s %d/%d ok, %d both timed out; ends: %u return, %u trap, %u call limit%s%s\n", fn->name,
                   failed ? "FAIL" : "ok", ok, n - skipped, skipped, ends[END_RETURN], ends[END_TRAP], ends[END_CALLS],
                   failed ? "; " : "", why);
        fflush(stdout);
    }
    printf("%u functions, %u with a difference; %" PRIu64 " inputs agreed (%" PRIu64 " calls compared), %" PRIu64
           " skipped (both timed out)\n", tested, bad, total_inputs, total_events, total_skipped);
    return bad ? 1 : 0;
}
