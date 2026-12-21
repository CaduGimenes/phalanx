#!/usr/bin/env python3
"""Reads the function histogram written with STW_FNTRACE=hist (runtime/fnhist.c) and finds the code behind an action.

  fnhist.py <log> events                    the time line: pad changes per port, callers of XInputGetState
  fnhist.py <log> diff <A> <B> [-n 40]      functions that run (much) more in time range B than in A, e.g. diff 10-15 20-25
  fnhist.py <log> top <A> [-n 40]           the busiest functions in a time range

Ranges are seconds since the start (as printed by `events`). Rates are calls per second, so ranges of different lengths compare.
Typical use: stand still for a few seconds, then repeat one action (attack, jump, move the camera); `diff` of the two ranges lists the
functions that only that action runs. tools/gdis.py <addr> disassembles one of them."""
import argparse
import collections
import sys


def load(path):
    windows = []          # (start, end, {fn: count})
    events = []           # (t, text)
    prev = 0.0
    cur = None
    with open(path) as f:
        for line in f:
            kind, _, rest = line.rstrip("\n").partition(" ")
            if kind == "W":
                t = float(rest)
                cur = (prev, t, {})
                windows.append(cur)
                prev = t
            elif kind == "F" and cur is not None:
                a, n = rest.split()
                cur[2][int(a, 16)] = int(n)
            elif kind == "E":
                t, _, text = rest.partition(" ")
                events.append((float(t), text))
    # the counts listed after a "W t" line were gathered in the window that ended at t
    return windows, events


def parse_range(s):
    a, _, b = s.partition("-")
    return float(a), float(b)


def rates(windows, rng):
    lo, hi = rng
    total = collections.Counter()
    span = 0.0
    for start, end, counts in windows:
        if end <= lo or start >= hi:
            continue
        overlap = min(end, hi) - max(start, lo)
        frac = overlap / (end - start) if end > start else 0
        span += overlap
        for fn, n in counts.items():
            total[fn] += n * frac
    if span <= 0:
        sys.exit(f"no data in {lo}-{hi} s")
    return {fn: n / span for fn, n in total.items()}, span


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("cmd", choices=["events", "diff", "top"])
    ap.add_argument("ranges", nargs="*")
    ap.add_argument("-n", type=int, default=40, help="rows to print")
    args = ap.parse_args()
    windows, events = load(args.log)
    if args.cmd == "events":
        for t, text in events:
            print(f"{t:9.3f}  {text}")
        return
    if args.cmd == "top":
        if len(args.ranges) != 1:
            ap.error("top needs one range")
        r, span = rates(windows, parse_range(args.ranges[0]))
        print(f"busiest functions over {span:.1f} s (calls per second)")
        for fn, v in sorted(r.items(), key=lambda kv: -kv[1])[: args.n]:
            print(f"  {fn:8x}  {v:12.1f}")
        return
    if len(args.ranges) != 2:
        ap.error("diff needs two ranges")
    ra, sa = rates(windows, parse_range(args.ranges[0]))
    rb, sb = rates(windows, parse_range(args.ranges[1]))
    only_b = [(fn, v) for fn, v in rb.items() if fn not in ra]
    more_b = [(fn, v, ra[fn]) for fn, v in rb.items() if fn in ra and v > 2 * ra[fn] and v - ra[fn] > 1]
    print(f"A = {args.ranges[0]} s ({sa:.1f} s), B = {args.ranges[1]} s ({sb:.1f} s); calls per second")
    print(f"\nonly in B ({len(only_b)}):")
    for fn, v in sorted(only_b, key=lambda kv: -kv[1])[: args.n]:
        print(f"  {fn:8x}  {v:12.1f}")
    print(f"\nat least twice as often in B ({len(more_b)}):")
    for fn, v, a in sorted(more_b, key=lambda kv: -(kv[1] / kv[2]))[: args.n]:
        print(f"  {fn:8x}  {v:12.1f}  (A {a:.1f}, x{v / a:.1f})")


if __name__ == "__main__":
    main()
