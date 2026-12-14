"""Compare an MX-5 summary or replay Mazda's measured steering with SVJSim."""
import argparse
import csv
import hashlib
import json
import math
from pathlib import Path
import tempfile

import numpy as np
import svj
import svjsim
from svjsim.cli import load_vehicle
from svjsim.driver import SpeedController
from svjsim.maneuvers import Acceleration, Braking, simulate
from svjsim.solver import Controls, Environment, Road, VehicleDynamics, step_rk4
from svjsim.telemetry import Recorder


CAR = "mazda_mx5_nd_2_0"
FIXTURE_SHA256 = "32b6df57460c9e04bbb385bc9d72c788e72b95d27a084faf8ffe8bf6a237838f"
DT = 0.002


def model_at_mass(raw, mass):
    vehicle = json.loads(raw)
    if mass is not None:
        vehicle["chassis"]["mass_total"] = mass
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "mx5.svj.json"
        path.write_text(json.dumps(vehicle), encoding="utf-8")
        return VehicleDynamics(load_vehicle(str(path)), Environment(road=Road(friction=1)))


def cruise(model, gear, start, tolerance):
    """Return the settled state and throttle at the selected speed in km/h."""
    speed = start / 3.6
    state = model.trim(speed=speed, gear=gear, duration=1.5)
    driver = SpeedController(speed)
    hold = 0
    for _ in range(int(20 / DT)):
        gas, brake = driver.update(state.ground_speed, DT)
        commands = Controls(throttle=gas, brake=brake, gear=gear, clutch=1)
        state = step_rk4(model, state, commands, DT)
        hold = hold + DT if abs(state.ground_speed - speed) < tolerance and brake == 0 else 0
        if hold >= 0.5:
            return state, gas
    raise ValueError(f"Could not settle at {start} km/h in gear {gear}")


def passing(model, gear, start, ends):
    """Settle within 0.1 mph, then hold full pedal in one gear."""
    state, _ = cruise(model, gear, start, 0.044704)
    times = {}
    commands = Controls(throttle=1, gear=gear, clutch=1)
    for i in range(int(40 / DT)):
        previous = state.ground_speed
        state = step_rk4(model, state, commands, DT)
        end = ends[len(times)]
        if previous < end / 3.6 <= state.ground_speed:
            times[end] = DT * (i + (end / 3.6 - previous) / (state.ground_speed - previous))
            if len(times) == len(ends):
                break
    return times


def turn(model, output):
    """Replay the KPC-off handwheel histories at fixed throttle in third gear."""
    source = Path(__file__).with_name("mazda_turn.csv")
    inputs = np.genfromtxt(source, delimiter=",", names=True, usecols=("run", "time_s", "handwheel_deg"))
    if (not np.array_equal(inputs["run"], np.repeat([1, 2, 3], 241)) or
            not np.array_equal(inputs["time_s"], np.tile(np.arange(241) / 20, 3)) or
            not np.all(np.isfinite(inputs["handwheel_deg"]))):
        raise ValueError("Expected three complete 20 Hz steering histories")
    initial, gas = cruise(model, 3, 54, 0.0001)
    print(f"SVJSim {model.vehicle.total_mass:g} kg, {1 / DT:g} Hz, fixed throttle {gas:.6f}", flush=True)
    with output.open("x", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream)
        writer.writerow(["run", "time_s", "handwheel_deg", "speed_kmh", "yaw_deg_s", "lateral_g",
                         "roll_deg", "gear", "throttle", "mass_kg"])
        for run in (1, 2, 3):
            data = inputs[inputs["run"] == run]
            times, angles = data["time_s"], data["handwheel_deg"]

            def control(t, state, dt):
                angle = np.interp(t, times, angles)
                return Controls(steering=math.radians(angle), throttle=gas, gear=3, clutch=1)

            # Match Spartan's half-second lead-in to the first nonzero handwheel angle.
            state = initial.copy()
            lead = round(0.5 / DT)
            for i in range(lead):
                angle = math.radians(angles[0] * i / lead)
                state = step_rk4(model, state, Controls(steering=angle, throttle=gas, gear=3, clutch=1), DT)

            recorder = Recorder(model.vehicle.station_names)
            # SVJSim samples before stepping. Include the observation at 12.000 s.
            simulate(model, state, control, times[-1] + DT, DT, recorder)
            ch = recorder.finish()
            # SAE positive steering turns right. Outward body roll then has negative sign.
            for values in zip(ch["time"], np.degrees(ch["steering"]), ch["speed_kph"],
                              np.degrees(ch["yaw_rate"]), ch["ay_g"], np.degrees(initial.angles[0] - ch["roll"])):
                writer.writerow([run, *(f"{value:.6f}" for value in values), 3, f"{gas:.8f}", model.vehicle.total_mass])


def measure(model, reference):
    def kpi(run, key):
        item = run.kpi(key)
        return item.value if item else None

    standing = reference["standing"]
    speeds = tuple(map(int, standing["elapsed_s_by_kmh"]))
    marks = (400, 1000)
    launch = Acceleration(dt=DT, targets_kph=speeds, distance_marks=marks).run(model)
    for speed in speeds:
        yield (f"staged_{speed}kmh_s", standing["elapsed_s_by_kmh"][str(speed)],
               kpi(launch, f"accel_0_{speed}kph"))
    for mark in marks:
        elapsed = kpi(launch, f"standing_{mark}m")
        exit_speed = None
        if elapsed is not None:
            exit_speed = np.interp(mark, launch.channels["distance"], launch.channels["speed_kph"])
        yield f"staged_{mark}m_s", standing[f"{mark}m_s"], elapsed
        yield f"staged_{mark}m_kmh", standing[f"{mark}m_kmh"], exit_speed

    for gear, name, start, ends in [(3, "third", 30, [60]), (6, "sixth", 70, [90, 120, 140])]:
        times = passing(model, gear, start, ends)
        for end in ends:
            key = f"{name}_{start}_to_{end}kmh_s"
            yield key, reference["fixed_gear"][key], times.get(end)
    for speed, target in reference["braking_curve"]["distance_m_by_kmh"].items():
        stop = Braking(dt=DT, entry_speed_kph=int(speed)).run(model)
        distance = kpi(stop, f"braking_{speed}_0_distance")
        if stop.channels["speed"][-1] > 0.3:
            distance = None
        yield f"fresh_brake_{speed}_kmh_m", target, distance


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("summary", type=Path, nargs="?", help="Spartan summary for the straight-line tests")
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--turn", type=Path, metavar="OUTPUT.csv",
                        help="Write three steering replays to a new CSV instead of reading a summary")
    parser.add_argument("--turn-mass", type=float, metavar="KG",
                        help="Override total mass only for steering replays (default 1077 kg)")
    args = parser.parse_args()
    if (args.summary is None) == (args.turn is None):
        parser.error("Supply either a Spartan summary or --turn OUTPUT.csv")
    if args.turn_mass is not None and (not args.turn or not math.isfinite(args.turn_mass) or args.turn_mass <= 0):
        parser.error("--turn-mass requires --turn and a positive mass in kg")
    if (svjsim.__version__, svj.__version__) != ("0.5.0", "0.2.0"):
        parser.error("Use SVJSim 0.5.0 and svj 0.2.0 at the revisions in the README")
    raw = args.fixture.read_bytes().replace(b"\r\n", b"\n")
    if hashlib.sha256(raw).hexdigest() != FIXTURE_SHA256:
        parser.error("Supply the pinned legacy MX-5 fixture listed in the README")
    if args.turn:
        if args.turn.exists():
            parser.error("Choose a new file for --turn")
        turn(model_at_mass(raw, args.turn_mass), args.turn)
        return
    with args.summary.open(newline="", encoding="utf-8") as stream:
        rows = [r for r in csv.DictReader(stream) if r["car"] == CAR]
    if len(rows) != 1:
        parser.error("Expected exactly one MX-5 in the Spartan summary")
    row = rows[0]
    conditions = dict(air_c=20, road_c=20, tire_temperature_c=20, wind_x=0, wind_y=0, wind_z=0, pressure_pa=101325)
    if "hz" in row and any(float(row[key]) != value for key, value in conditions.items()):
        parser.error("Use the default weather and tire temperatures")
    mass = float(row["mass_kg"])
    if mass not in (1125, 1077) or any(float(row[f"cold_{axle}_kpa"]) != 200 for axle in ("front", "rear")):
        parser.error("Run Spartan at 1125 kg or 1077 kg and 200 kPa on both axles")
    model = model_at_mass(raw, mass)

    reference = json.loads(Path(__file__).with_name("references.json").read_text(encoding="utf-8"))[CAR]
    print(f"MX-5 Club proxy, {mass:g} kg, 200 kPa. Quattroruote tested the 30th Anniversary.")
    print(f"Spartan {row.get('hz', 'unknown')} Hz. SVJSim {1 / DT:g} Hz.")
    if "hz" not in row:
        print("This summary lacks weather and frequency metadata. Check the run settings separately.")
    print("Absolute errors use the unit in each row. Splits from one run are correlated.")
    print(f"{'Metric':27} {'Test':>9} {'Spartan':>9} {'SVJSim':>9} {'Err.Spart':>10} {'Err.SVJ':>10}")
    missing = []
    for key, target, simulated in measure(model, reference):
        values, errors = [], []
        for actual in [float(row[key]), simulated]:
            if actual is None or not math.isfinite(actual) or actual < 0:
                values.append("-")
                errors.append("-")
                missing.append(key)
            else:
                values.append(f"{actual:.3f}")
                errors.append(f"{abs(actual - target):.3f}")
        print(f"{key:27} {target:9.3f} {values[0]:>9} {values[1]:>9} {errors[0]:>10} {errors[1]:>10}", flush=True)
    if missing:
        raise SystemExit("Missing results for " + ", ".join(missing))


if __name__ == "__main__":
    main()
