import { execFile } from "node:child_process";
import { promisify } from "node:util";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";

const execute = promisify(execFile);
let running = false;

function parse_csv(csv, allowEmpty = false) {
  const records = []; let row = [], field = "", quoted = false;
  for (let i = 0; i < csv.length; ++i) {
    const c = csv[i];
    if (c === '"') {
      if (quoted && csv[i + 1] === '"') { field += '"'; ++i; }
      else quoted = !quoted;
    } else if (!quoted && (c === "," || c === "\n")) {
      row.push(field.replace(/\r$/, "")); field = "";
      if (c === "\n") { records.push(row); row = []; }
    } else field += c;
  }
  if (quoted) throw new Error("Unterminated CSV field");
  if (field || row.length) { row.push(field.replace(/\r$/, "")); records.push(row); }
  const [keys, ...rows] = records;
  if (!keys || (!allowEmpty && !rows.length)) throw new Error("Empty vehicle summary");
  return rows.map(values => {
    if (values.length !== keys.length) throw new Error("Invalid vehicle summary row");
    return Object.fromEntries(values.map((value, i) => {
      if (i && (value === "" || !Number.isFinite(Number(value)))) throw new Error("Non-finite vehicle measurement");
      return [keys[i], i === 0 ? value : Number(value)];
    }));
  });
}

export function parse_summary(csv) {
  return parse_csv(csv);
}

export function compare_steering_lock(rows, reference = null) {
  const measured = reference?.steering_lock;
  const directions = [-1, 1].map(sign => {
    const row = rows.find(r => Number(r.fraction) === sign);
    if (!row) throw new Error("Missing full rack travel");
    const inner = sign * (sign > 0 ? row.right_rad : row.left_rad) * 180 / Math.PI;
    const outer = sign * (sign > 0 ? row.left_rad : row.right_rad) * 180 / Math.PI;
    return { turn: sign > 0 ? "right" : "left", inner_deg: inner, outer_deg: outer,
      split_deg: inner - outer,
      inner_difference_deg: measured ? inner - measured.inner_deg : null,
      outer_difference_deg: measured ? outer - measured.outer_deg : null };
  });
  return { reference: measured ?? null, directions };
}

export function compare_individual_stops(csv, reference = null) {
  return parse_csv(csv, true).map(row => {
    const speed = Number(row.target_kmh);
    if (!Number.isFinite(speed) || speed <= 0) throw new Error("Invalid brake entry speed");
    const measured = reference?.braking_curve?.distance_m_by_kmh[speed];
    return { ...row, target_kmh: speed, reference_m: measured ?? null,
      difference_m: measured != null && row.distance_m >= 0 ? row.distance_m - measured : null };
  });
}

// One published passenger tire, not a target for every compound. Remove
// horizontal and vertical offsets to isolate the symmetric slip response.
// J.Y. Wong, Theory of Ground Vehicles, table 1.6. B, C, D, E in degrees,
// newtons and newton metres. Reverse the moment sign for positive trail.
export function compare_lateral_response(csv) {
  const samples = parse_csv(csv).map(row => {
    const load_n = Number(row.load_n);
    if (!(load_n > 0 && row.speed_kmh > 0 && row.reference_stiffness_n_rad > 0))
      throw new Error("Invalid lateral response operating point");
    return { ...row, load_n,
      length_error_m: row.length_m - row.reference_fit_m,
      stiffness_error_n_rad: row.stiffness_n_rad - row.reference_stiffness_n_rad };
  });
  const rms = key => Math.sqrt(samples.reduce((sum, row) => sum + row[key] ** 2, 0) / samples.length);
  return {
    source: "https://www.mdpi.com/1424-8220/22/17/6380",
    description: "Austone Athena SP-6 205/65 R15, fitted equations 6 and 7 at 1 Hz. Other tires may differ.",
    length_rmse_m: rms("length_error_m"),
    stiffness_rmse_n_rad: rms("stiffness_error_n_rad"),
    samples,
  };
}

export function compare_trail(csv) {
  const fits = new Map([
    [2000, [[0.244, 1.50, 1936, -0.132], [0.247, 2.56,  15.53, -3.92]]],
    [4000, [[0.239, 1.19, 3650, -0.678], [0.234, 2.68,  48.56, -0.46]]],
    [6000, [[0.164, 1.27, 5237, -1.610], [0.164, 2.46, 112.50, -2.04]]],
    [8000, [[0.112, 1.36, 6677, -2.160], [0.127, 2.41, 191.30, -3.21]]],
  ]);
  const curve = (angle, [b, c, d, e]) => {
    const x = b * angle;
    return d * Math.sin(c * Math.atan(x - e * (x - Math.atan(x))));
  };
  const samples = new Map();
  for (const row of parse_csv(csv)) {
    const angle = row.slip_angle_deg;
    const fit = fits.get(row.load_n);
    if (!fit || row.camber_deg !== 0 || row.road_slip !== 0 || angle <= 0) continue;
    const reference = 1000 * curve(angle, fit[1]) / curve(angle, fit[0]);
    // The longitudinal sweep repeats the 1 and 5 degree samples.
    samples.set([row.axle, row.load_n, angle].join("/"), {
      axle: row.axle, load_n: row.load_n, slip_angle_deg: angle,
      reference_mm: reference, simulated_mm: 1000 * row.trail_m,
      difference_mm: 1000 * row.trail_m - reference,
    });
  }
  return {
    source: "https://catalogimages.wiley.com/images/db/pdf/0471354619.pdf#page=59",
    description: "Centered empirical passenger-tire fit, zero camber and longitudinal slip. A shape comparison only.",
    samples: Array.from(samples.values()),
  };
}

export function compare_measurements(result, reference = null) {
  const lateral = result.left_g >= 0 && result.right_g >= 0 ? (result.left_g + result.right_g) / 2 : null;
  const lap = result.lap_left_g >= 0 && result.lap_right_g >= 0 ? (result.lap_left_g + result.lap_right_g) / 2 : null;
  const crossing = result.brake_70mph_to_0_1_m;
  const stop = result.brake_70mph_second_best_m;
  const stopDifference = reference?.brake_70mph_ft && stop >= 0 ? stop - reference.brake_70mph_ft * 0.3048 : null;
  const staged = reference?.rollout_assumed === "3mph" ? result.staged_3_to_60mph_s :
    reference?.rollout_assumed === "1ft" ? result.staged_60mph_1ft_s : undefined;
  return { ...result, reference,
    completed: result.zero_to_100_s >= 0 && result.brake_100_to_0_1_m >= 0 && crossing >= 0 && stop >= 0 &&
      lateral !== null && lap !== null && result.rolling_5_to_60mph_s >= 0 && result.staged_60mph_s >= 0 &&
      result.passing_30_to_50mph_s >= 0 && result.passing_50_to_70mph_s >= 0 &&
      result.residual_1s >= 0 && result.residual_1_75s >= 0 &&
      result.handbrake_short_exit_kmh >= 0 && result.handbrake_long_exit_kmh >= 0 && result.handbrake_direct_exit_kmh >= 0 &&
      result.handbrake_recovery_exit_kmh >= 0 && result.handbrake_early_exit_kmh >= 0,
    zero_to_200_difference_s: reference?.braking_curve?.zero_to_200_s && result.zero_to_200_s >= 0 ?
      result.zero_to_200_s - reference.braking_curve.zero_to_200_s : null,
    braking_curve_difference_m_by_kmh: reference?.braking_curve ? Object.fromEntries(
      Object.entries(reference.braking_curve.distance_m_by_kmh).map(([speed, measured]) => {
        const simulated = result[`curve_brake_${speed}_kmh_m`];
        return [speed, simulated >= 0 ? simulated - measured : null];
      })) : null,
    overall_gear_difference_pct: reference?.overall_gears?.map((ratio, index) => {
      const measured = result[`overall_gear_${index + 1}`];
      return measured > 0 ? 100 * (measured / ratio - 1) : null;
    }) ?? null,
    mean_cornering_g: lateral,
    mean_skidpad_g: lap,
    skidpad_difference_g: reference?.skidpad_300ft_g && lap !== null ? lap - reference.skidpad_300ft_g : null,
    brake_70mph_crossing_difference_m: reference?.brake_70mph_ft && crossing >= 0 ? crossing - reference.brake_70mph_ft * 0.3048 : null,
    brake_70mph_raw_difference_m: stopDifference,
    brake_70mph_difference_m: reference?.brake_70mph_suspected_fault ? null : stopDifference,
    cornering_difference_g: reference?.skidpad_300ft_g && lateral !== null ? lateral - reference.skidpad_300ft_g : null,
    passing_30_to_50mph_difference_s: reference?.passing_30_to_50mph_s && result.passing_30_to_50mph_s >= 0 ?
      result.passing_30_to_50mph_s - reference.passing_30_to_50mph_s : null,
    passing_50_to_70mph_difference_s: reference?.passing_50_to_70mph_s && result.passing_50_to_70mph_s >= 0 ?
      result.passing_50_to_70mph_s - reference.passing_50_to_70mph_s : null,
    rolling_5_to_60mph_difference_s: reference?.rolling_5_to_60mph_s && result.rolling_5_to_60mph_s >= 0 ?
      result.rolling_5_to_60mph_s - reference.rolling_5_to_60mph_s : null,
    staged_60mph_difference_s: reference?.zero_to_60mph_s && staged >= 0 ? staged - reference.zero_to_60mph_s : null,
    zero_to_60mph_difference_s: reference?.zero_to_60mph_s && result.zero_to_60mph_s >= 0 ?
      result.zero_to_60mph_s - reference.zero_to_60mph_s : null,
  };
}

// Runs the actual C++ vehicle model. The renderer and live engine are not involved.
export async function run_vehicle_validation(project_root, {
  hz = 200, tire_temperature_c = 20, car, use_exported_chassis = false, air_c = 20, road_c = 20, pressure_pa = 101325, wind_ms = [0, 0, 0]
} = {}) {
  if (running) throw new Error("A vehicle validation run is already active.");
  if (process.platform !== "win32") throw new Error("The supplied PhysX/MSVC libraries require Windows.");
  if (!Number.isInteger(hz) || hz < 100 || hz > 1000 || !Number.isFinite(tire_temperature_c) || tire_temperature_c < -20 || tire_temperature_c > 120)
    throw new Error("Invalid frequency or tire temperature.");
  if (!Number.isFinite(air_c) || air_c < -90 || air_c > 60 || !Number.isFinite(road_c) || road_c < -90 || road_c > 120 ||
      !Number.isFinite(pressure_pa) || pressure_pa < 30000 || pressure_pa > 120000 ||
      !Array.isArray(wind_ms) || wind_ms.length !== 3 || !wind_ms.every(Number.isFinite) || Math.hypot(...wind_ms) > 100)
    throw new Error("Invalid air or road temperature, pressure or wind.");
  if (car !== undefined && (typeof car !== "string" || !/^[a-z0-9_]+$/.test(car)))
    throw new Error("Use a car file stem such as rubra.");
  if (use_exported_chassis && !car) throw new Error("An exported chassis requires a single car.");
  running = true;
  let build, output, completed = false;
  try {
    build = await fs.mkdtemp(path.join(os.tmpdir(), "spartan-vehicle-build-"));
    output = await fs.mkdtemp(path.join(os.tmpdir(), "spartan-vehicle-results-"));
    const chassisArgs = [];
    if (use_exported_chassis) {
      const snapshot = path.join(output, "chassis.csv");
      const source = path.join(project_root, "binaries", "car_validation_hulls.csv");
      await fs.copyFile(source, snapshot);
      const [header, first] = (await fs.readFile(snapshot, "utf8")).split(/\r?\n/, 2);
      if (header !== "hull,x,y,z,vertices,car" || first?.split(",")[5] !== car)
        throw new Error("Export the selected car with vehicle_export_hull before validating its chassis.");
      chassisArgs.push("--hulls", snapshot);
    }
    // PowerShell caches executable extensions at startup. MCP's standard stdio
    // environment can omit PATHEXT even on Windows, preventing native tools running.
    const options = { cwd: project_root, windowsHide: true, timeout: 300000, maxBuffer: 4 * 1024 * 1024,
      env: { ...process.env, PATHEXT: process.env.PATHEXT || ".COM;.EXE;.BAT;.CMD" } };
    await execute("pwsh.exe", ["-NoProfile", "-File", path.join(project_root, "tools/car_validation/build.ps1"), "-OutputDirectory", build], options);
    const { stderr } = await execute(path.join(build, "car_validation.exe"), [path.join(project_root, "binaries/project/game_resources/cars"), output, String(hz), String(tire_temperature_c),
      car ?? "-", String(air_c), String(road_c), String(pressure_pa), ...wind_ms.map(String), ...chassisArgs],
      { ...options, timeout: 1800000 * Math.max(1, hz / 200) });
    const csv = await fs.readFile(path.join(output, "summary.csv"), "utf8");
    const results = parse_summary(csv);
    const references = JSON.parse(await fs.readFile(path.join(project_root, "tools/car_validation/references.json"), "utf8"));
    const inertia = car ? parse_csv(await fs.readFile(path.join(output, "inertia.csv"), "utf8")) : null;
    const warnings = [stderr.trim()];
    if (inertia?.some(row => row.length_m > row.width_m && row.assembled_roll > row.assembled_pitch))
      warnings.push("Roll inertia exceeds pitch on a long chassis. Verify the supplied tensor uses X for pitch and Z for roll.");
    const report = {
      ok: true,
      calibrated: false,
      conditions: { hz, tire_temperature_c, air_and_road_c: air_c === road_c ? air_c : null, air_c, road_c, pressure_pa, wind_ms,
        air_density_kg_m3: pressure_pa / (287.05 * (air_c + 273.15)), surface: "flat dry asphalt",
        launch: "full pedal from idle without rollout or launch control",
        staged: "70% brake, full throttle to 99% of configured launch rpm with TC or 75% throttle to the lower of peak torque rpm and half redline. Release brake at full throttle. Both no rollout and one-foot rollout.",
        passing: "30 to 50 and 50 to 70 mph from steady cruise. Manuals stay in top gear, automatics may kick down. Gear numbers start at one. Speed loss is relative to entry speed.",
        rolling: "5 to 60 mph, full pedal at low-throttle 5 mph crossing",
        skidpad: "fastest uninterrupted revolution per direction with both axles straddling the 45.72 m radius circle",
        brakes: "Second shortest of six pedal-onset stops, entry corrected to 70 mph. Five successive stops then one after a mile of cooling. Stop threshold 0.1 km/h.",
        brake_crossing: "Separate stop after a 130 km/h approach. Near-lock seconds count loaded wheels below 5% road speed between 70 mph and 20 km/h.",
        braking_curve: "Separate pull to 215 km/h or 40 seconds, half-second lift, then one full stop. Distances share the same braking history. Unreached speeds are optional.",
        cornering: "best one-second window per direction within 5% of 45.72 m radius",
        handbrake: "80 km/h approach with preset assists. 150 and 320 ms rear brake pulls, 530 ms opposite steer. Tail values are absolute maxima over the final half second.",
        reversal: "80 km/h entry, 0.10 rad mean front steer requested through the design linkage, 0.7 Hz with 0.5 s dwell, steering assist off",
        chassis: use_exported_chassis ? "exported collision hulls, full suspension assembly" : "production fallback box, full suspension assembly" },
      chassis_snapshot: use_exported_chassis ? path.join(output, "chassis.csv") : null,
      traces: car ? ["straight.csv", "rolling.csv", "passing_30.csv", "passing_50.csv", "staged.csv", "launch_sweep.csv", "launch_hold.csv", "left.csv", "right.csv", "lap_left.csv", "lap_right.csv",
        "reversal.csv", "countersteer.csv", "recovery.csv", "wind_sweep.csv", "wind_rotation.csv", "handbrake_short.csv", "handbrake_long.csv", "handbrake_direct.csv", "handbrake_recovery.csv", "handbrake_early.csv", "tire_sweep.csv", "reference_tire_sweep.csv", "lateral_response.csv", "reference_lateral_response.csv", "longitudinal_response.csv", "tread_response.csv", "braking_curve.csv", "individual_stops.csv", "repeated_stops.csv", "grade_hold.csv", "parking_steer.csv", "steering_geometry.csv", "inertia.csv", "static_ride.csv"] : [],
      results: results.map(result => compare_measurements(result, references[result.car])),
      lateral_response: car ? compare_lateral_response(await fs.readFile(path.join(output, "lateral_response.csv"), "utf8")) : null,
      reference_lateral_response: car ? compare_lateral_response(await fs.readFile(path.join(output, "reference_lateral_response.csv"), "utf8")) : null,
      pneumatic_trail: car ? compare_trail(await fs.readFile(path.join(output, "tire_sweep.csv"), "utf8")) : null,
      recovery: car ? parse_csv(await fs.readFile(path.join(output, "recovery.csv"), "utf8"), true) : null,
      launch_sweep: car ? parse_csv(await fs.readFile(path.join(output, "launch_sweep.csv"), "utf8"))
        .map(row => ({ ...row, release_rpm: Number(row.release_rpm) })) : null,
      steering_geometry: car ? parse_csv(await fs.readFile(path.join(output, "steering_geometry.csv"), "utf8"))
        .map(row => ({ ...row, fraction: Number(row.fraction) })) : null,
      inertia,
      static_ride: car ? parse_csv(await fs.readFile(path.join(output, "static_ride.csv"), "utf8")) : null,
      grade_hold: car ? parse_csv(await fs.readFile(path.join(output, "grade_hold.csv"), "utf8"))
        .map(row => ({ ...row, grade_x: Number(row.grade_x) })) : null,
      repeated_stops: car ? parse_csv(await fs.readFile(path.join(output, "repeated_stops.csv"), "utf8"), true)
        .map(row => ({ ...row, stop: Number(row.stop) })) : null,
      individual_stops: car ? compare_individual_stops(
        await fs.readFile(path.join(output, "individual_stops.csv"), "utf8"), references[car]) : null,
      warnings: warnings.filter(Boolean).join("\n"),
      output_directory: output,
      limitations: ["A missing crossing or unusable window is recorded as -1.",
        "Road-test tires, launch procedure, payload and atmosphere can differ. Exported geometry reflects the vehicle at export time.",
        "Cornering windows estimate grip. The steering reversal is a diagnostic with a fixed amplitude.",
        "See tools/car_validation/README.md for protocols and interpretation."]
    };
    if (car) report.steering_lock = compare_steering_lock(report.steering_geometry, references[car]);
    await fs.writeFile(path.join(output, "report.json"), JSON.stringify(report, null, 2) + "\n");
    completed = true;
    return report;
  } finally {
    if (build) await fs.rm(build, { recursive: true, force: true });
    if (output && !completed) await fs.rm(output, { recursive: true, force: true });
    running = false;
  }
}
