"""Summarize binaries/ai_driver_trace.csv (written by a verbose AiDriver): where a lap loses time and why.

usage: python tools/ai_driver/analyze_trace.py [trace.csv] [--lap N] [--bin 50] [--from M] [--to M]
"""
import argparse
import csv
import math
from collections import defaultdict


def load(path):
    with open(path, newline="") as f:
        # the engine may be mid-write, a partial last row is skipped
        return [{k: float(v) for k, v in row.items()} for row in csv.DictReader(f) if None not in row.values()]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", nargs="?", default="binaries/ai_driver_trace.csv")
    parser.add_argument("--lap", type=int)
    parser.add_argument("--bin", type=float, default=50.0, dest="bin_size")
    parser.add_argument("--from", type=float, default=-math.inf, dest="start")
    parser.add_argument("--to", type=float, default=math.inf, dest="end")
    args = parser.parse_args()
    bin_size = args.bin_size
    if not math.isfinite(bin_size) or bin_size <= 0 or args.start > args.end:
        parser.error("use a positive bin width and increasing distances")

    rows = load(args.path)
    laps = sorted({int(r["lap"]) for r in rows})
    lap = args.lap
    if lap is None and laps:
        lap = laps[-2] if len(laps) > 1 else laps[-1]
    rows = [r for r in rows if int(r["lap"]) == lap and args.start <= r["distance"] <= args.end]
    if not rows:
        parser.error("no samples in the requested range")

    print(f"lap {lap}: {len(rows)} samples, {rows[0]['distance']:.1f} to {rows[-1]['distance']:.1f} m, "
          f"{rows[-1]['time'] - rows[0]['time']:.2f} s")
    errors = [abs(r["line_error"]) for r in rows]
    peak_slip = math.degrees(max(abs(r["body_slip"]) for r in rows))
    print(f"tracking error: mean {sum(errors)/len(errors):.2f} m, peak {max(errors):.2f} m, peak body slip {peak_slip:.2f} deg")
    if "clearance" in rows[0]:
        outside = [r["clearance"] < 0 for r in rows]
        excursions = int(outside[0]) + sum(b and not a for a, b in zip(outside, outside[1:]))
        guard = sum(b["time"] - a["time"] for a, b in zip(rows, rows[1:]) if a["edge"])
        print(f"minimum clearance {min(r['clearance'] for r in rows):.2f} m, excursions {excursions}, edge guard {guard:.2f} s")
        first = next((r for r in rows if r["edge"]), None)
        if first:
            speed = "road_lateral_speed" if "road_lateral_speed" in first else "lateral_speed"
            print(f"first edge guard at {first['distance']:.1f} m, {speed} {first[speed]:.2f} m/s")

    bins = defaultdict(list)
    for r in rows:
        bins[int(r["distance"] // bin_size)].append(r)

    print(f"{'from':>6} {'speed':>6} {'target':>6} {'plan':>6} {'deficit':>7} {'|err|':>5} {'maxerr':>6} {'curv':>7} {'thr':>5} {'brk':>5} {'fuse':>5} {'ruse':>5} {'slip':>6} {'over%':>5} {'lat g':>5}")
    for key in sorted(bins):
        b = bins[key]
        n = len(b)
        avg = lambda name: sum(r[name] for r in b) / n
        speed = avg("speed") * 3.6
        target = avg("target") * 3.6
        plan = avg("plan") * 3.6
        err = sum(abs(r["line_error"]) for r in b) / n
        maxerr = max(abs(r["line_error"]) for r in b)
        over = 100.0 * sum(r["oversteer"] for r in b) / n
        print(f"{key * bin_size:6.0f} {speed:6.0f} {target:6.0f} {plan:6.0f} {plan - speed:7.0f} {err:5.2f} {maxerr:6.2f} {avg('curvature'):7.4f} {avg('throttle'):5.2f} {avg('brake'):5.2f} {avg('front_use'):5.2f} {avg('rear_use'):5.2f} {avg('body_slip'):6.3f} {over:5.0f} {abs(avg('lateral_accel')) / 9.81:5.2f}")


if __name__ == "__main__":
    main()
