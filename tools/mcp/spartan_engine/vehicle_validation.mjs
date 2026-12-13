import { execFile } from "node:child_process";
import { promisify } from "node:util";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";

const execute = promisify(execFile);
let running = false;

export function parse_summary(csv) {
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
  if (!keys || !rows.length) throw new Error("Empty vehicle summary");
  return rows.map(values => {
    if (values.length !== keys.length) throw new Error("Invalid vehicle summary row");
    return Object.fromEntries(values.map((value, i) => {
      if (i && (value === "" || !Number.isFinite(Number(value)))) throw new Error("Non-finite vehicle measurement");
      return [keys[i], i === 0 ? value : Number(value)];
    }));
  });
}

export function compare_measurements(result, reference = null) {
  const lateral = result.left_g >= 0 && result.right_g >= 0 ? (result.left_g + result.right_g) / 2 : null;
  const stop = result.brake_70mph_to_0_1_m;
  return { ...result, reference,
    completed: result.zero_to_100_s >= 0 && result.brake_100_to_0_1_m >= 0 && stop >= 0 &&
      lateral !== null && result.residual_1s >= 0 && result.residual_1_75s >= 0,
    mean_cornering_g: lateral,
    brake_70mph_difference_m: reference?.brake_70mph_ft && stop >= 0 ? stop - reference.brake_70mph_ft * 0.3048 : null,
    cornering_difference_g: reference?.skidpad_300ft_g && lateral !== null ? lateral - reference.skidpad_300ft_g : null,
    zero_to_60mph_difference_s: reference?.zero_to_60mph_s && result.zero_to_60mph_s >= 0 ?
      result.zero_to_60mph_s - reference.zero_to_60mph_s : null,
  };
}

// Runs the actual C++ vehicle model. The renderer and live engine are not involved.
export async function run_vehicle_validation(project_root, { hz = 200, tire_temperature_c = 20, car } = {}) {
  if (running) throw new Error("A vehicle validation run is already active.");
  if (process.platform !== "win32") throw new Error("The supplied PhysX/MSVC libraries require Windows.");
  if (!Number.isInteger(hz) || hz < 100 || hz > 1000 || !Number.isFinite(tire_temperature_c) || tire_temperature_c < -20 || tire_temperature_c > 120)
    throw new Error("Invalid frequency or tire temperature.");
  if (car !== undefined && (typeof car !== "string" || !/^[a-z0-9_]+$/.test(car)))
    throw new Error("Use a car file stem such as rubra.");
  running = true;
  let build, output, completed = false;
  try {
    build = await fs.mkdtemp(path.join(os.tmpdir(), "spartan-vehicle-build-"));
    output = await fs.mkdtemp(path.join(os.tmpdir(), "spartan-vehicle-results-"));
    // PowerShell caches executable extensions at startup. MCP's standard stdio
    // environment can omit PATHEXT even on Windows, preventing native tools running.
    const options = { cwd: project_root, windowsHide: true, timeout: 300000, maxBuffer: 4 * 1024 * 1024,
      env: { ...process.env, PATHEXT: process.env.PATHEXT || ".COM;.EXE;.BAT;.CMD" } };
    await execute("pwsh.exe", ["-NoProfile", "-File", path.join(project_root, "tools/car_validation/build.ps1"), "-OutputDirectory", build], options);
    const { stderr } = await execute(path.join(build, "car_validation.exe"), [path.join(project_root, "binaries/project/game_resources/cars"), output, String(hz), String(tire_temperature_c), ...(car ? [car] : [])],
      { ...options, timeout: 900000 * Math.max(1, hz / 200) });
    const csv = await fs.readFile(path.join(output, "summary.csv"), "utf8");
    const results = parse_summary(csv);
    const references = JSON.parse(await fs.readFile(path.join(project_root, "tools/car_validation/references.json"), "utf8"));
    const report = {
      ok: true,
      calibrated: false,
      conditions: { hz, tire_temperature_c, air_and_road_c: 20, surface: "flat dry asphalt",
        launch: "full pedal from idle without rollout or launch control",
        brakes: "full pedal after acceleration and lift, measured on descent to 0.1 km/h",
        cornering: "best one-second window per direction within 5% of 45.72 m radius",
        reversal: "80 km/h entry, 0.10 rad nominal steer, 0.7 Hz with 0.5 s dwell, steering assist off",
        chassis: "production fallback box, full suspension assembly" },
      traces: car ? ["straight.csv", "left.csv", "right.csv", "reversal.csv", "countersteer.csv"] : [],
      results: results.map(result => compare_measurements(result, references[result.car])),
      warnings: stderr.trim(),
      output_directory: output,
      limitations: ["A missing crossing or unusable window is recorded as -1.",
        "Road-test tires, launch procedure, payload and atmosphere differ. Imported visual hulls are excluded.",
        "Cornering windows estimate grip. The steering reversal is a diagnostic with a fixed amplitude.",
        "See tools/car_validation/README.md for protocols and interpretation."]
    };
    await fs.writeFile(path.join(output, "report.json"), JSON.stringify(report, null, 2) + "\n");
    completed = true;
    return report;
  } finally {
    if (build) await fs.rm(build, { recursive: true, force: true });
    if (output && !completed) await fs.rm(output, { recursive: true, force: true });
    running = false;
  }
}
