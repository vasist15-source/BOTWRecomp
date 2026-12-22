#!/usr/bin/env python3
"""Summarises an A/B of builds of the game code in one run (WWHD_GAMECODE_AB, tools/gamecode_ab.sh).

usage: tools/bench/gamecode_ab.py [LOG] [--min-draws N]   (default ~/Library/Logs/BotW/wwhd.log)

[perf] lines (runtime/src/perf_log.cpp) take turns in copy A (the executable's game code), B and C (the
bundles') every 10 s of gameplay. Each gameplay window (N draws a frame or more, default 1000, a full 10 s)
of copy X is compared with copy Y interpolated from Y's nearest windows before and after it in the same
stretch of gameplay: heat and scene drift cancel to first order. [load] lines (each loading screen runs in
one copy, in turn) are listed and averaged per copy.
"""
import argparse
import math
import os
import re
import statistics

PERF = re.compile(
    r"\[perf\] (?P<copy>[ABC]): CPU (?P<cpu>[\d.]+)%, guest threads (?P<guest>-?[\d.]+)% \((?P<guest_ms>-?[\d.]+) ms/frame\), "
    r"(?P<fps>[\d.]+) frames/s, display (?P<display_ms>[\d.]+) ms/frame, (?P<draws>\d+) draws/frame; per frame "
    r"(?P<instr>[\d.]+) M instructions, (?P<cycles>[\d.]+) M cycles \((?P<pshare>\d+)% on P cores\), (?P<mj>[\d.]+) mJ "
    r"\(CPU (?P<watts>[\d.]+) W\); longest frame (?P<longest>\d+) ms, (?P<over50>\d+) over 50 ms, (?P<mib>\d+) MiB read "
    r"\((?P<secs>[\d.]+) s, window (?P<window>\d+)\)")
LOAD = re.compile(r"\[load\] (?P<copy>[ABC]): gameplay after (?P<secs>[\d.]+) s of loading screen \((?P<how>[^)]*)\): "
                  r"(?P<mib>\d+) MiB read, process CPU (?P<cpu>[\d.]+) s \((?P<pct>\d+)%\), guest threads (?P<guest>-?[\d.]+) s, "
                  r"(?P<gcycles>[\d.]+) G cycles, (?P<joules>[\d.]+) J")
METRICS = [("cpu", "process CPU", "%"), ("guest", "guest threads", "%"), ("guest_ms", "guest threads", "ms/frame"),
           ("cycles", "cycles", "M/frame"), ("instr", "instructions", "M/frame"), ("mj", "CPU energy", "mJ/frame"),
           ("watts", "CPU power", "W"), ("fps", "game frames", "/s"), ("display_ms", "display", "ms/frame"),
           ("pshare", "cycles on P cores", "%")]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log", nargs="?", default=os.path.expanduser("~/Library/Logs/BotW/wwhd.log"))
    ap.add_argument("--min-draws", type=int, default=1000)
    ap.add_argument("--windows", help="only windows FIRST-LAST (their numbers in the [perf] lines)")
    a = ap.parse_args()
    first, last = (int(x) for x in a.windows.split("-")) if a.windows else (0, 1 << 30)
    perf, loads = [], []
    with open(a.log, errors="replace") as f:
        for line in f:
            if m := PERF.search(line):
                d = {k: (v if k == "copy" else float(v)) for k, v in m.groupdict().items()}
                d["ok"] = d["draws"] >= a.min_draws and d["secs"] >= 9.5 and first <= d["window"] <= last
                d["stretch"] = len(loads)  # a load between two windows separates them
                perf.append(d)
            elif m := LOAD.search(line):
                loads.append(m.groupdict())
    if not perf:
        raise SystemExit("no [perf] lines naming a copy in %s (was WWHD_GAMECODE_AB set?)" % a.log)
    def same_stretch(j, k):
        return (all(perf[i]["ok"] for i in range(j, k + 1)) and perf[k]["window"] - perf[j]["window"] == k - j
                and perf[j]["stretch"] == perf[k]["stretch"])

    good = [d for d in perf if d["ok"]]
    copies = sorted({d["copy"] for d in good})
    print("%d [perf] windows, %d of them gameplay (%s)" % (
        len(perf), len(good), ", ".join("%s %d" % (c, sum(d["copy"] == c for d in good)) for c in copies)))
    for x, y in [(x, y) for i, y in enumerate(copies) for x in copies[i + 1:]]:
        diffs = {k: [] for k, _, _ in METRICS}
        for i, w in enumerate(perf):
            if not w["ok"] or w["copy"] != x:
                continue
            j = next((j for j in range(i - 1, -1, -1) if perf[j]["copy"] == y), None)
            k = next((k for k in range(i + 1, len(perf)) if perf[k]["copy"] == y), None)
            if j is None or k is None or not same_stretch(j, k):
                continue
            for m in diffs:
                diffs[m].append(w[m] - (perf[j][m] + (perf[k][m] - perf[j][m]) * (i - j) / (k - j)))
        print("%s against %s: %d windows, each against %s interpolated from its neighbours" % (x, y, len(diffs["cpu"]), y))
        for k, name, unit in METRICS:
            vy = [d[k] for d in good if d["copy"] == y]
            vx = [d[k] for d in good if d["copy"] == x]
            ds = diffs[k]
            if not vx or not vy or not ds:
                continue
            se = statistics.stdev(ds) / math.sqrt(len(ds)) if len(ds) > 1 else float("nan")
            mean, base = statistics.mean(ds), statistics.mean(vy)
            print("  %-18s %s %8.2f  %s %8.2f %-9s  %s-%s %+7.2f  se %.2f  (%+.1f%%)" % (
                name, y, base, x, statistics.mean(vx), unit, x, y, mean, se, 100 * mean / base if base else 0))
    if loads:
        print("%d loads:" % len(loads))
        for l in loads:
            print("  %s %6.2f s  %4s MiB  CPU %5s s  guest %5s s  %6s G cycles  %5s J  (%s)" % (
                l["copy"], float(l["secs"]), l["mib"], l["cpu"], l["guest"], l["gcycles"], l["joules"], l["how"]))
        for copy in "ABC":
            s = [float(l["secs"]) for l in loads if l["copy"] == copy and int(l["mib"]) >= 32]
            if s:
                print("  %s: %d loads of 32 MiB or more, mean %.2f s (min %.2f, max %.2f)" % (copy, len(s), statistics.mean(s), min(s), max(s)))


if __name__ == "__main__":
    main()
