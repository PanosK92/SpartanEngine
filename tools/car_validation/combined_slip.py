"""Compare steady tire force laws on KIT dry asphalt, using one Spartan reference sweep."""

import argparse
import csv
import json
import math
from pathlib import Path
from zipfile import BadZipFile, ZipFile

# Load in N -> (combined TYDEX system, combined count, longitudinal count).
# Only W (contact point) coordinates
# are available for the light-load combined sweeps in the KIT archive.
GROUPS = {4000: ("H", 132, 122), 6000: ("H", 82, 74), 1250: ("W", 172, 169)}


def measurements(archive):
    # Bühler (2025), https://doi.org/10.35097/p0rr2jc5wmf0drf8. Use the
    # recorded slip angle and TYDEX channel scales, including percent slip.
    samples = {load: [] for load in GROUPS}
    straight = {load: [] for load in GROUPS}
    with ZipFile(archive) as dataset:
        for name in dataset.namelist():
            longitudinal = "/KIT_LONG_" in name and "/TDX H/" in name
            if not (longitudinal or "/KIT_COMB_" in name) or not name.endswith((".TDA", ".TDB")):
                continue
            lines = dataset.read(name).decode("latin-1").splitlines()
            start = lines.index("**MEASURDATA")
            header = lines[lines.index("**MEASURCHANNELS") + 1:start]
            channels = [line.split() for line in header if line.strip() and not line.startswith("!")]
            axes = "H" if "/TDX H/" in name else "W"
            angle_channel = "SLIPANGL" if axes == "H" else "SLIPANG"
            for line in lines[start + 1:lines.index("**END")]:
                values = line.split()
                if len(values) != len(channels):
                    raise ValueError(f"Unexpected TYDEX channel count in {name}")
                row = {col[0]: float(value) * float(col[-1]) for col, value in zip(channels, values)}
                load = row["FZ" + axes]
                if longitudinal:
                    straight[load].append((0, row["LONGSLIP"], row["FXH"], 0))
                elif GROUPS[load][0] == axes:
                    angle = round(row[angle_channel], 2)
                    samples[load].append((angle, row["LONGSLIP"], row["FX" + axes], row["FY" + axes]))
    for load, (axes, count, pure_count) in GROUPS.items():
        if len(samples[load]) != count:
            raise ValueError(f"Expected {count} {axes} COMB samples at {load} N in the KIT tire properties data ZIP")
        if len(straight[load]) != pure_count:
            raise ValueError(f"Expected {pure_count} H LONG samples at {load} N in the KIT tire properties data ZIP")
    return samples, straight


def tmsimple(row, angle, slip):
    # High-speed TMcombinedForces with the bench's local slopes, limits and shared slide ratio.
    # https://github.com/projectchrono/chrono/blob/9.0.1/src/chrono_vehicle/wheeled_vehicle/tire/ChTMsimpleTire.cpp
    speed = float(row["speed_kmh"]) / 3.6
    if not math.isfinite(speed) or speed < 3:
        raise ValueError("TMsimple blends in a different low-speed law below 3 m/s")
    # Convert road slip to tread-relative slip, retaining Chrono's 0.01 m/s regularizer.
    transport = 1 + slip + 0.01 / speed
    sx = slip / transport
    sy = -math.tan(math.radians(angle)) / transport
    length = math.hypot(sx, sy)
    if length == 0:
        return 0.0, 0.0
    cx, cy = sx / length, sy / length
    peak = math.hypot(cx * float(row["limit_long_n"]), cy * float(row["limit_lat_n"]))
    slope = math.hypot(cx * float(row["stiffness_long_n"]), cy * float(row["stiffness_lat_n_rad"]))
    if not peak > 0 or not slope > 0:
        raise ValueError("TMsimple requires positive force and stiffness scales")
    shape = math.pi - math.asin(float(row["slide_ratio"]))
    force = peak * math.sin(shape * (1 - math.exp(-length * slope / (peak * shape))))
    return force * cx, force * cy


def directional_models(row, angle, slip):
    # Same symmetric Magic Formula pure curves for both projections. Set
    # E = 0, derive C from the sliding fraction and B from initial slope.
    # Limits already include load sensitivity at this wheel load.
    dx, dy = float(row["limit_long_n"]), float(row["limit_lat_n"])
    c = 2 * (math.pi - math.asin(float(row["slide_ratio"]))) / math.pi
    bx = float(row["stiffness_long_n"]) / (c * dx)
    by = float(row["stiffness_lat_n_rad"]) / (c * dy)

    def force(b, d, demand):
        return d * math.sin(c * math.atan(b * demand))

    # TUM Open Car Dynamics MF_Simple_Extended (d23c8b5), road slip
    # and tangent of slip angle share a combined demand.
    alpha = -math.radians(angle)
    tangent = math.tan(alpha)
    demand = math.hypot(slip, tangent)
    if demand == 0:
        return (0.0, 0.0), (0.0, 0.0)
    tum = (slip / demand * force(bx, dx, demand), tangent / demand * force(by, dy, demand))

    # VDrift/pacejka cartire.h (1a883b6), Beckman's projection in
    # units of slip at peak. Only the combination rule is reproduced.
    peak = math.tan(math.pi / (2 * c))
    slip_peak, angle_peak = peak / bx, math.atan(peak / by)
    x, y = slip / slip_peak, alpha / angle_peak
    radius = math.hypot(x, y)
    if radius * angle_peak >= math.pi / 2:
        raise ValueError("Beckman projection exceeds the pure lateral curve domain")
    beckman = (x / radius * force(bx, dx, radius * slip_peak),
               y / radius * force(by, dy, math.tan(radius * angle_peak)))
    return tum, beckman


def predictions(results, samples):
    required = {(load, angle, step) for load, rows in samples.items() for angle, percent, *_ in rows
                for step in (math.floor(percent), math.ceil(percent))}
    grid = {}
    with (results / "reference_tire_sweep.csv").open(newline="") as stream:
        for row in csv.DictReader(stream):
            load, angle = float(row["load_n"]), float(row["slip_angle_deg"])
            if row["axle"] != "front" or float(row["camber_deg"]) != 0:
                continue
            slip = float(row["road_slip"])
            key = load, angle, round(100 * slip)
            if key not in required:
                continue
            if abs(key[2] - 100 * slip) > 0.0001:
                raise ValueError(f"Expected 1% road-slip grid entries at {key}")
            tum, beckman = directional_models(row, angle, slip)
            forces = {"spartan": (float(row["fx_n"]), float(row["fy_n"])),
                      "tmsimple": tmsimple(row, angle, slip), "tum_mf_simple_extended": tum,
                      "beckman_projection": beckman}
            # The two pure sweeps share the unloaded shear point at the origin.
            if key in grid and (angle or slip or grid[key] != forces):
                raise ValueError(f"Unexpected duplicate at {key}")
            grid[key] = forces
    return grid


def score(grid, load, rows, longitudinal=False):
    squares = {}
    for angle, percent, fx, fy in rows:
        # Use identical interpolation between the bracketing slip percentages.
        lower = math.floor(percent)
        start = grid[load, angle, lower]
        end = grid[load, angle, math.ceil(percent)]
        for model, forces in start.items():
            total = squares.setdefault(model, [0.0, 0.0])
            for i, measured in enumerate((fx, fy)):
                predicted = forces[i] + (end[model][i] - forces[i]) * (percent - lower)
                total[i] += (predicted - measured) ** 2

    def errors(x, y):
        return {key: round(100 * math.sqrt(value / len(rows)) / load, 5)
                for key, value in (("fx", x), ("fy", y), ("vector", x + y))}

    if longitudinal:
        return {"load_n": load, "axes": "H", "samples": len(rows),
                **{name: errors(*values)["fx"] for name, values in squares.items()}}
    return {"load_n": load, "axes": GROUPS[load][0], "samples": len(rows),
            **{name: errors(*values) for name, values in squares.items()}}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="Determination of tire properties - Data.zip from KIT")
    parser.add_argument("results", type=Path, help="single-car validation results directory")
    args = parser.parse_args()
    try:
        samples, straight = measurements(args.archive)
        grid = predictions(args.results, {load: samples[load] + straight[load] for load in GROUPS})
        print(json.dumps({
            "combined_rmse_percent_fz": [score(grid, load, samples[load]) for load in GROUPS],
            "longitudinal_fx_rmse_percent_fz": [score(grid, load, straight[load], True) for load in GROUPS],
        }, allow_nan=False))
    except KeyError as error:
        parser.error(f"Missing channel, CSV column or sweep point {error}")
    except (BadZipFile, OSError, TypeError, ValueError) as error:
        parser.error(str(error))
