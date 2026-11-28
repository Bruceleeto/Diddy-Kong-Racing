#!/usr/bin/env python3
"""Compare the DRIFT lines of two runs (DRIFT_TRACE=1 builds, dreamcast/drift_trace.c).

usage: drift_compare.py <log A> <log B>

Races are matched in the order they were played. For each race it prints the
first second whose state hash differs, how far apart the racers drifted (the
largest distance between the same racer in the two runs), and whether the
places differ at the last second both runs reached.
"""
import math
import sys


def races(path):
    """[(level, [(frame, hash, [(x, y, z, yaw, speed, lap, place)])])] in play order."""
    out = []
    last_frame = None
    with open(path, errors="replace") as f:
        for line in f:
            at = line.find("DRIFT ")
            if at < 0:
                continue
            parts = line[at:].rstrip("\n").split(" | ")
            head = parts[0].split()
            if len(head) != 4:
                continue
            level, frame, digest = int(head[1]), int(head[2]), head[3]
            racers = []
            for p in parts[1:]:
                v = p.split()
                if len(v) != 7:
                    break
                racers.append(tuple(map(float, v[:5])) + (int(v[5]), int(v[6])))
            if not out or frame <= last_frame or out[-1][0] != level:
                out.append((level, []))
            out[-1][1].append((frame, digest, racers))
            last_frame = frame
    return out


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    a, b = races(sys.argv[1]), races(sys.argv[2])
    print(f"{len(a)} and {len(b)} races")
    print("race level seconds first-diff-s max-drift worst-racer places-at-end")
    for n, ((la, ra), (lb, rb)) in enumerate(zip(a, b)):
        if la != lb:
            print(f"{n:4} level {la} vs {lb}: the runs went different ways here; stopping")
            break
        first = None
        worst = (0.0, -1, 0)
        common = 0
        for (fa, ha, xa), (fb, hb, xb) in zip(ra, rb):
            if fa != fb or len(xa) != len(xb):
                break
            common += 1
            if first is None and ha != hb:
                first = fa
            for i, (pa, pb) in enumerate(zip(xa, xb)):
                d = math.dist(pa[:3], pb[:3])
                if d > worst[0]:
                    worst = (d, i, fa)
        if common == 0:
            print(f"{n:4} {la:5} nothing in common")
            continue
        end_a = [r[6] for r in ra[common - 1][2]]
        end_b = [r[6] for r in rb[common - 1][2]]
        places = "same" if end_a == end_b else f"{end_a} vs {end_b}"
        first_s = "-" if first is None else f"{first / 60:.0f}"
        print(f"{n:4} {la:5} {ra[common - 1][0] / 60:7.0f} {first_s:>12} {worst[0]:9.2f} "
              f"{worst[1]:>6}@{worst[2] / 60:.0f}s {places}")


if __name__ == "__main__":
    main()
