# Faster game code from the translator

Game code is 46 % of the process's CPU in a town (Time Profiler, 2026-11-10, 1.5x, 195 % CPU in all),
and it is flat: the top 100 of 4,830 sampled functions hold 37 % of it. So only changes to the whole
translator (`tools/recomp/`) can move it. The render- and encoding-thread trims since then lowered their
own times but not CPU % or heat. This plan is a list of translator steps, each with a check and a gain to
measure. One step goes in at a time, behind a switch, and is A/B'd in one run before the next.

Rules for every step:

- **Same results.** Float semantics don't change (bit-exact float changes were declined, 2026-11-06).
- **Checked side by side.** `tools/verify/xlate_diff.py` runs the old and new C of every changed
  function from the same state and compares them (see "The check"). A step ships only after it passes on
  every changed function, and after a broken copy (`--mutate`) fails.
- **Measured in one run.** The executable's game code is A and a bundle of the new game code is B
  (`WWHD_GAMECODE_AB`, `tools/gamecode_ab.sh`). They take turns every 10 s of gameplay and
  `tools/bench/gamecode_ab.py` compares them, giving cycles, mJ and guest-thread ms per frame, CPU %, and
  display frame time. Cycles and mJ per frame drift much less with heat than CPU % does. Stand still in a
  town, at 1.5x, for 20+ windows.

## What the translator emits today

`ppc2c.py` turns each instruction into C on `Cpu* __restrict c` (`runtime/include/ppc.h`):

- **Registers.** GPRs are `c->r[N]` and FPRs are `c->f[N].ps0/.ps1`: two doubles, because paired
  singles are two lanes. CR is one byte per bit, `c->cr[32]`. XER is `xer_so/ov/ca` bytes. LR, CTR,
  FPSCR and GQR are struct fields.
- **Memory.** `ld32(ea)` is `memcpy` from `PPC_MEM_BASE + ea` (a constant base, 0x200000000000), then
  `bswap`: one add, `ldr` and `rev`. Stores work the same way. Floats go through `ldf32`/`stf32`.
  Paired-single loads/stores through GQRs the game never writes skip the GQR check (`PPC_GQR_STATIC_FLOAT`).
- **Calls.** `bl` is `c->lr = ret; f_X(c);`, a direct C call. A branch to another function is
  `MUSTTAIL return f_X(c);`. `blr` is `return;`, which never looks at LR. `bctrl` sets `c->pc` and calls
  `ppc_dispatch(c)`, which looks the target up in a direct table (`core.cpp dispatch::lookup`). Jump
  tables become `switch (c->ctr)`. Every function starts with `PPC_ENTER`, which checks the trace flag
  and core preemption.
- **Passes on top** (14adebe, ported from upstream ZeldaWWHDRecomp):
  - `crlive.py`: a compare stores only the CR bits that are read later.
  - `leaflocal.transform`, for leaf functions: guest registers and CR bits are C locals, and a return
    writes back only what a caller can see under the EABI.
  - `leaflocal.transform_nonleaf`, for functions with calls: registers are locals between calls. The
    ones assigned since the last sync are written back before each call, every used register is read
    again after it, and a return writes back the dirty caller-visible ones. CR stays in the struct.

Counts in the generated code: 654,190 direct calls, 223,803 tail calls, 122,646 `ppc_dispatch`,
633,720 CR writers, 109,848 `xer_ca` stores against 10,068 reads, 127,945 paired-single arithmetic ops.

**What the C compiler gets.** In the struct form, `c` is restrict, so values can stay in host registers
between calls. But each register the function writes must be stored to the struct before every call and
at every exit, because the compiler cannot know that callers ignore f0–f13 and r5–r12. In a paired-single
function, every instruction that writes an FPR then costs two double stores, plus a store for each CR
byte. That is what the locals passes remove.

**What we found.** `ppc_to_single(c, x)`, the FPSCR.NI rounding added in 104a2aa, came after the
non-leaf pass. It only reads `c->fpscr`, but it was not on the pass's list of helpers that may take `c`.
So every function with calls that does single-precision arithmetic kept the struct form: 9,059 functions,
4.5 % of all of them, holding **46 % of the game code's samples** and 28 of the 40 hottest functions in the
2026-11-10 profile.

## The steps, in order

### 1. Register caching in every function with calls (done here)

Allow `ppc_to_single` in `transform_nonleaf`. The pass stays as it is: locals within the function,
everything dirty written back at every call and exit, everything reloaded after a call. It now reaches
the 9,059 functions it missed.

- **Switch:** `WWHD_RECOMP_NONLEAF_FP=0` when generating turns it off (on by default since 2026-12-22;
  `WWHD_RECOMP_PLAIN=1` turns it off too). Exactly the 9,059 functions change, nothing else. Functions
  with calls in locals go from 68,984 to 78,028.
- **Check:** `xlate_diff.py` on all 9,059 functions, 200 inputs each.
- **Measured offline:** `__TEXT` of those functions 57.1 → 51.0 MB (−11 %).
- **Expected:** 10–20 % fewer cycles in those functions, so 5–10 % of game code. That is about 2–4
  points of process CPU, if the gain follows the code size the way 14adebe's 210 → 140 MB did.
- **Measure:** A = `build/gen` (switch off), B = `build/gen_b` (on).

### 2. CR bits and XER carry in locals in functions with calls

CR in the non-leaf form is 32 struct bytes. Every compare stores 1–4 of them, and the compiler cannot
drop those stores, because a callee could read them. Keep CR bits as locals like the leaf form does
(`localize_cr`). Before a call, write back only the bits a callee may read: cr1.eq (bit 6, varargs),
plus the callee-saved cr2–cr4 if dirty. After a call, reload cr2–cr4. The other bits pass through,
which is crlive's existing rule.

XER carry is the same pattern. `srawi`, `addic` and `subfic` store `xer_ca` 109,848 times, but only
10,068 instructions (`adde`, `addze`, `subfe`…) read it. Carry liveness, a smaller crlive, drops the dead
stores. A live carry becomes a local, written back only where it is live across a call, which the EABI
says never happens.

- **Check:**
  - `xlate_diff.py` with CR and carry compared at calls only where a callee may read them: a harness
    option giving the mask of bits per call. All bits are still compared at tail calls and dispatch.
  - A play session with the checking build `WWHD_RECOMP_CR_CHECK=1`, which aborts if a dropped bit is
    ever read.
- **Expected:** 2–4 % of game code. Compares are everywhere, but each removed store is cheap.

### 3. Trust the PowerPC EABI at calls (non-volatile r14–r31, f14–f31, r1, r2, r13, cr2–cr4)

After a call, keep the locals of callee-saved registers instead of reloading them. Later, also skip
writing them back before the call. A callee only reads them to save them on its stack, and restores the
same values before it returns.

This is the "ABI-trusting translator" on the paused risky list. XenonRecomp's `non_volatile_as_local`
and Unleashed Recompiled ship the same idea. It is only safe for callees that really preserve these
registers, so it needs a whole-program analysis:

- **Clean callees.** A function is *clean* for register R if every return restores R (GHS saves with
  `stmw`/`lmw` and `stfd`/`lfd` pairs; BotW has no `_savegpr`/`_restgpr` helpers), or if it never
  writes R and all its callees are clean for R. This is a fixpoint over the call graph.
- **Not clean by default:**
  - indirect calls (`ppc_dispatch`), until step 4 resolves them;
  - imports, unless listed as clean. `OSSwitchStack`, `OSSwitchFiber`, context loads and the HLE
    `longjmp` family change r1 and the non-volatile registers. Most coreinit calls are clean.
- **Save states** were the other reason for reloading (`leaflocal.py`'s comment). They were removed
  on 2026-11-06.
- **Extension: volatile registers.** GHS keeps live values in volatile registers across a call to a
  callee that doesn't touch them (`tools/verify/README.md`). So reload only the callee's may-def set
  (`funcdb.py` already computes it) instead of every volatile register.

Checks:

- `xlate_diff.py -abi`: mocks behave like EABI callees. They clobber volatiles and restore
  non-volatiles. At calls, only argument and volatile registers plus memory are compared.
- A runtime checking build, `WWHD_RECOMP_ABI_CHECK=1`. After each trusted call it compares the kept
  locals with the struct and aborts with the call site on a mismatch. Play several areas with it. This
  catches a callee the analysis got wrong.

**Expected:** fewer loads after every call, and the compiler keeps guest non-volatile registers in
host callee-saved registers across calls. C++ game code is call-heavy (654k direct calls), so maybe
3–8 % of game code. Gate: count the reloads after calls in the hottest 100 functions first.

### 4. Paired singles to NEON

An FPR holds two doubles. Every `ps_*` op is two scalar double ops, then two `ppc_to_single`, then two
stores. Keep a paired FPR in a `float64x2_t` local instead and do each op as one NEON op on both lanes:
`vaddq_f64` and friends, `vcvt_f32_f64`/`vcvt_f64_f32` for the rounding to single, and lane-wise
integer ops on the bits for `round25` and the FPSCR.NI flush. Each lane does exactly the scalar
operation it does today, so results stay bit-exact. A paired load or store becomes one 64-bit access,
`rev32`, then a widen.

- **Check:**
  - `xlate_diff.py -strictnan`, so NaN payloads are compared too.
  - A unit test of every `ps_*` form, NEON against scalar, over special values: ±0, denormals with NI
    on and off, ±inf, quiet and signalling NaN, values just below FLT_MIN.
- **Expected:** largest on the hot paired-single functions (46 % of samples after step 1, though not
  all of their work is `ps_*` arithmetic). Gate: the op mix of the top 40 functions after step 1. This
  comes after steps 1–3 because it builds on the locals form.

### 5. Devirtualise known indirect calls

`ppc_dispatch` plus `dispatch::lookup` cost 0.88 ms a frame on game threads.

- **Static:** a `mtctr`/`bctrl` whose target is a constant (built with `lis`/`addi`, or loaded from a
  constant address in `.rodata` or a vtable that is never written) becomes a direct call.
- **Guarded:** at the hottest call sites in a profile, emit
  `if (c->ctr == T) f_T(c); else ppc_dispatch(c);`. The guard keeps it exact.

Devirtualised calls no longer switch between A/B copies, which is fine: direct calls already stay in
their copy.

- **Check:**
  - `xlate_diff.py` with dispatch events normalised to their target, so the direct call and
    `ppc_dispatch` to the same address count as equal.
  - A checking build that asserts `c->ctr == T` at each static site.
- **Expected:** at most ~0.3–0.5 ms a frame of game-thread time. It also lets step 3 trust more calls.

### Smaller items, when a profile asks for them

- `c->lr = ret` before every call. LR is only data: `blr` is `return`. The store can go when no callee
  reads it, but stack walks and crash reports use it, so keep it unless it shows up in a profile.
- `PPC_ENTER`'s two loads and branches at 203k function entries: one combined flag per core.

## The check: `tools/verify/xlate_diff.py`

```
tools/verify/xlate_diff.py [--a build/gen] [--b build/gen_b] [-n 200] [--sample N | --funcs A,B | --hot FILE]
tools/verify/xlate_diff.py --mutate --sample 60         # the checker must fail a broken B
tools/verify/xlate_diff.py --funcs 041521E8 -- -only f_041521E8 -seed 0x... -v   # one function, one input
```

1. Every function whose C differs between the two translations is compiled twice, with the game code's
   flags and `ppc.h`, so the code tested is the code that ships.
2. Both copies run from the same random registers (GPRs, both lanes of every FPR, CR, carry, LR, CTR,
   FPSCR.NI on for a quarter of the inputs). Guest memory is the real 4 GiB window, filled page by page
   on first touch with data from the seed and the address: zeros, small integers, pointers into a 4 MiB
   heap, floats, −1, random bits. Any pointer the code follows is valid, and both copies see the same
   bytes.
3. Every call out of the function is a mock: direct calls, imports, `ppc_dispatch`, tail calls, the
   fall-through. At each one, the target, the whole Cpu and every touched page must match. Then the mock
   rewrites every register and some memory the same way on both sides, so a value that is wrongly kept
   or wrongly reloaded shows up at the next event.
4. At the return, the EABI-visible registers and all memory must match. Runs end at the return, a trap,
   64 calls, or 50 ms; inputs where both copies time out are skipped.

Its limits: random inputs reach only part of a big function's paths, and a result that depends on
callers' real behaviour isn't covered. The play-session checking builds (`CR_CHECK`, `LEAF_POISON`, the
planned `ABI_CHECK`) cover what it can't.

## Log

- **2026-11-29, step 1** built.
- **2026-12-22, step 1** checked: `xlate_diff` on all 9,059 changed functions, 200 inputs each: no difference in
  1,732,082 inputs and 13.9 million calls (79,718 inputs, 4 %, skipped: both copies timed out). With `--mutate`, 59 of 60
  broken functions were caught. On by default.
  In-run A/B in a town at 1.5x, standing still, 13 pairs of windows: guest threads -1.42 ms/frame (-8 %), cycles -5.5 %,
  process CPU 158 -> 146 % (-10.6 points), CPU energy -4.6 %/frame, CPU power -0.32 W; frame rate 51.9 -> 51.0 (-0.8 paired,
  se 0.3; cause unknown). Walking at 60 fps: too few windows, same direction. More than the 2-4 points expected.
