#!/usr/bin/env python3
"""Translator differential test: the same guest functions from two translations run side by side.

usage: tools/verify/xlate_diff.py [--a DIR] [--b DIR] [--funcs ADDR,...] [--sample N] [--hot FILE]
                                  [-n INPUTS] [-j JOBS] [--out DIR] [--mutate] [-- HARNESS ARGS]

A (default build/gen) and B (default build/gen_b) are two outputs of the translator for the same game,
e.g. without and with a new code-quality pass (docs/translator-plan.md). Every function whose C differs
between them (or the ones --funcs names) is compiled twice with the game code's own flags and ppc.h,
then run from the same random register file and guest memory with mocked callees; src/xlate_diff.c says
what is compared. A function that differs is reported with the first difference and the input's seed
(`-- -only f_XXXXXXXX -seed S -v` reruns it).

--sample N   test N of the changed functions (evenly spread), not all
--hot FILE   test the functions FILE lists (one f_XXXXXXXX or XXXXXXXX per line, e.g. a profile's top)
--mutate     checks the checker: B's text is broken on purpose (the first write-back before each call is
             dropped), and nearly every function must then fail
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FUNC = re.compile(r"^void (f_[0-9A-F]{8})\(Cpu\* __restrict c\) \{\n.*?^\}\n", re.S | re.M)
CALLEE = re.compile(r"\b(f_[0-9A-F]{8}(?:_orig)?|imp_\w+)\(c\)")
# the game code's flags (CMakeLists.txt gamecode), plus strict FP exceptions: the compiler then keeps every
# float conversion, so NaN results do not depend on how it optimised each copy (src/xlate_diff.c)
CFLAGS = ["-O3", "-ffp-contract=off", "-fno-strict-aliasing", "-w", "-mcpu=apple-m1", "-ffp-exception-behavior=strict"]


def functions(gen):
    out = {}
    for path in sorted(glob.glob(os.path.join(gen, "code_*.c"))):
        with open(path, encoding="utf-8") as f:
            text = f.read()
        for m in FUNC.finditer(text):
            out[m.group(1)] = m.group(0)
    return out


def mutate(text):
    """B broken on purpose: the first register write-back in front of each call is dropped."""
    return re.sub(r"\{ c->(r\[\d+\] = r\d+|f\[\d+\]\.ps0 = f\d+_0); ", "{ ", text)


def main():
    ap = argparse.ArgumentParser(usage=__doc__.split("\n\n")[1])
    ap.add_argument("--a", default=os.path.join(ROOT, "build/gen"))
    ap.add_argument("--b", default=os.path.join(ROOT, "build/gen_b"))
    ap.add_argument("--funcs")
    ap.add_argument("--sample", type=int)
    ap.add_argument("--hot")
    ap.add_argument("-n", type=int, default=200)
    ap.add_argument("-j", type=int, default=os.cpu_count())
    ap.add_argument("--out", default=os.path.join(ROOT, "build/xlate_diff"))
    ap.add_argument("--per-file", type=int, default=25, help="functions per compiled file")
    ap.add_argument("--mutate", action="store_true")
    ap.add_argument("--trace", action="store_true", help="with -- -only F -input SEED: name the first instruction "
                    "after which A and B differ in control flow or memory")
    ap.add_argument("harness", nargs="*")
    a = ap.parse_args()

    fa, fb = functions(a.a), functions(a.b)
    if set(fa) != set(fb):
        sys.exit("A and B do not have the same functions (%d vs %d)" % (len(fa), len(fb)))
    if a.funcs or a.hot:
        names = []
        if a.funcs:
            names += a.funcs.split(",")
        if a.hot:
            names += [l.split()[0] for l in open(a.hot) if l.strip() and not l.startswith("#")]
        names = ["f_" + n.upper() if not n.startswith("f_") else n for n in names]
        names = [n for n in dict.fromkeys(names) if n in fa]
    else:
        names = sorted(n for n in fa if fa[n] != fb[n])
        if a.sample and a.sample < len(names):
            step = len(names) / a.sample
            names = [names[int(i * step)] for i in range(a.sample)]
    # functions whose C has file-level context of its own (probe_recomp.py's play report wrappers, the
    # cheat/distance headers' helpers) stay out: they are plain in both
    names = [n for n in names if "botw_" not in fa[n] and "_report" not in fa[n]]
    changed = sum(1 for n in names if fa[n] != fb[n])
    print("%d functions (%d differ between A and B)%s" % (len(names), changed, ", B mutated" if a.mutate else ""))
    if not names:
        return 0

    out = a.out
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    jobs, callees = [], set()
    for k in range(0, len(names), a.per_file):
        chunk = names[k:k + a.per_file]
        for side, funcs, gen in (("a", fa, a.a), ("b", fb, a.b)):
            path = os.path.join(out, "%s_%03d.c" % (side, k // a.per_file))
            with open(path, "w") as f:
                f.write('#include "funcs.h"\nvoid xd_call(Cpu* c, uint32_t id);\nvoid xd_step(uint32_t addr);\n\n')
                for n in chunk:
                    text = funcs[n]
                    if side == "b" and a.mutate:
                        text = mutate(text)
                    if a.trace:
                        text = re.sub(r"^(    )(.*/\* ([0-9A-F]{8}): [0-9A-F]{8} \*/)$", r"\1xd_step(0x\3u); \2", text, flags=re.M)
                    callees.update(CALLEE.findall(text))
                    f.write(text.replace("void %s(" % n, "void x%s_%s(" % (side, n), 1) + "\n")
            jobs.append((path, gen))
    with open(os.path.join(out, "mocks.c"), "w") as f:
        f.write('#include "ppc.h"\nvoid xd_call(Cpu* c, uint32_t id);\n')
        for i, n in enumerate(sorted(callees)):
            ident = int(n[2:10], 16) if n.startswith("f_") else 0xC0000000 + i
            f.write("void %s(Cpu* c) { xd_call(c, 0x%08Xu); }\n" % (n, ident))
        f.write('typedef struct { const char* name; PpcFunc a, b; } XdFunc;\n')
        for n in names:
            f.write("void xa_%s(Cpu*); void xb_%s(Cpu*);\n" % (n, n))
        f.write("const XdFunc xd_funcs[] = {\n%s};\nconst unsigned xd_func_count = %d;\n" % (
            "".join('    {"%s", xa_%s, xb_%s},\n' % (n, n, n) for n in names), len(names)))
    inc = os.path.join(ROOT, "runtime/include")
    jobs.append((os.path.join(out, "mocks.c"), None))
    jobs.append((os.path.join(ROOT, "tools/verify/src/xlate_diff.c"), None))

    def compile_one(job):
        src, gen = job
        obj = os.path.join(out, os.path.basename(src)[:-2] + ".o")
        cmd = ["clang", "-c", src, "-o", obj, "-I" + inc] + (["-I" + gen] if gen else []) + CFLAGS
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            sys.exit("compile failed: %s\n%s" % (" ".join(cmd), r.stderr[-3000:]))
        return obj

    with ThreadPoolExecutor(a.j) as pool:
        objs = list(pool.map(compile_one, jobs))
    exe = os.path.join(out, "xlate_diff")
    subprocess.run(["clang", "-o", exe] + objs + ["-lm"], check=True)
    return subprocess.run([exe, "-n", str(a.n)] + a.harness).returncode


if __name__ == "__main__":
    sys.exit(main())
