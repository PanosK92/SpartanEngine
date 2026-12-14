// Compare open-loop steering replays on Mazda's recorded clock. See steering_trace.md.
import { readFile } from "node:fs/promises";
import { parse_csv } from "../mcp/spartan_engine/validation_csv.mjs";

const signals = ["speed_kmh", "yaw_deg_s", "lateral_g"];
const columns = ["time_s", "handwheel_deg", ...signals];
async function read(file, reference = false) {
  const runs = { 1: [], 2: [], 3: [] };
  for (const row of parse_csv(await readFile(file, "utf8"))) {
    if (!Object.hasOwn(runs, row.run) || !columns.every(key => Number.isFinite(row[key])))
      throw new Error("Unexpected run or missing channel in " + file);
    const run = runs[row.run];
    const dt = row.time_s - run.at(-1)?.time_s;
    if (!run.length ? row.time_s !== 0 : !(dt > 0 && dt <= 0.05001))
      throw new Error("Expected increasing times from zero without gaps in " + file);
    if (reference && (!Number.isFinite(row.roll_deg) || row.time_s !== run.length / 20))
      throw new Error("Expected Mazda samples at 20 Hz");
    if (!reference && (!(row.mass_kg > 0) || !(row.gear > 0) || !(row.throttle >= 0 && row.throttle <= 1) ||
        (run.length && ["throttle", "gear", "mass_kg"].some(key => row[key] !== run[0][key]))))
      throw new Error("Expected fixed gear, throttle and mass in " + file);
    run.push(row);
  }
  for (const rows of Object.values(runs)) {
    if (!rows.length || Math.abs(rows.at(-1).time_s - 12) > 0.00001)
      throw new Error("Expected all three complete 12 s turns in " + file);
    if (rows[0].mass_kg !== runs[1][0].mass_kg || rows[0].gear !== runs[1][0].gear)
      throw new Error("Use the same car mass and gear for all turns in " + file);
  }
  return runs;
}

function sample(rows, times) {
  let i = 1;
  const keys = "roll_deg" in rows[0] ? [...columns, "roll_deg"] : columns;
  return times.map(({ time_s }) => {
    while (i + 1 < rows.length && rows[i].time_s < time_s) ++i;
    const a = rows[i - 1], b = rows[i];
    const f = (time_s - a.time_s) / (b.time_s - a.time_s);
    return Object.fromEntries(keys.map(k => [k, a[k] + f * (b[k] - a[k])]));
  });
}

function describe(rows) {
  const peak = key => Math.max(...rows.map(r => r[key]));
  const heading_deg = rows.slice(1).reduce((sum, r, i) => sum + (r.time_s - rows[i].time_s) *
    (r.yaw_deg_s + rows[i].yaw_deg_s) / 2, 0);
  return { heading_deg, peak_yaw_deg_s: peak("yaw_deg_s"), peak_roll_deg: "roll_deg" in rows[0] ? peak("roll_deg") : null,
    peak_lateral_g: peak("lateral_g"), exit_kmh: rows.at(-1).speed_kmh };
}

// A single acceleration sample can alias wheel and solver oscillations.
// Also compare the lateral impulse in each complete 50 ms measurement interval.
function intervalAcceleration(rows, times) {
  let i = 0, area = 0;
  const integrals = times.map(({ time_s }) => {
    while (i + 1 < rows.length && rows[i + 1].time_s <= time_s) {
      const a = rows[i++], b = rows[i];
      area += (b.time_s - a.time_s) * (a.lateral_g + b.lateral_g) / 2;
    }
    if (i + 1 === rows.length) return area;
    const a = rows[i], b = rows[i + 1], dt = time_s - a.time_s;
    const slope = (b.lateral_g - a.lateral_g) / (b.time_s - a.time_s);
    return area + dt * (a.lateral_g + slope * dt / 2);
  });
  return integrals.slice(1).map((v, j) => (v - integrals[j]) / (times[j + 1].time_s - times[j].time_s));
}

function compare(measured, trace) {
  const command = sample(measured, trace);
  if (trace.some((r, i) => Math.abs(r.handwheel_deg - command[i].handwheel_deg) > 0.02))
    throw new Error("Handwheel input differs from the recorded run");
  const sim = sample(trace, measured);
  function rms(key, start = 0) {
    const errors = sim.map((r, i) => r[key] - measured[i][key]).slice(start * 20);
    return Math.sqrt(errors.reduce((sum, x) => sum + x * x, 0) / errors.length);
  }
  const target = describe(measured), predicted = describe(sim);
  const errors = Object.fromEntries(signals.map(key => ["rmse_" + key, rms(key)]));
  errors.rmse_roll_deg = predicted.peak_roll_deg === null ? null : rms("roll_deg");
  const actual = intervalAcceleration(trace, measured), expected = intervalAcceleration(measured, measured);
  errors.rmse_interval_lateral_g = Math.sqrt(actual.reduce((sum, x, i) => sum + (x - expected[i]) ** 2, 0) / actual.length);
  errors.unwind_rmse_yaw_deg_s = rms("yaw_deg_s", 7);
  for (const key in target) errors["abs_" + key] = predicted[key] === null ? null : Math.abs(predicted[key] - target[key]);
  const { gear, mass_kg, throttle } = trace[0];
  return { gear, mass_kg, throttle, target, predicted, errors };
}

const args = process.argv.slice(2);
const json = args[0] === "--json";
if (json) args.shift();
if (!args.length) throw new Error("Usage: node compare_turn.mjs [--json] steering_trace.csv [other.csv ...]");
const reference = await read(new URL("./mazda_turn.csv", import.meta.url), true);
const results = [];
for (const file of args) {
  const traces = await read(file);
  const runs = Object.entries(reference).map(([id, rows]) => ({ run: id, ...compare(rows, traces[id]) }));
  const mean = {};
  for (const key in runs[0].errors)
    mean[key] = runs.every(run => Number.isFinite(run.errors[key])) ?
      runs.reduce((sum, run) => sum + run.errors[key], 0) / runs.length : null;
  results.push({ file, mean, runs });
}
if (json) console.log(JSON.stringify(results, null, 2));
else for (const { file, mean } of results) {
  console.log(file);
  for (const [key, value] of Object.entries(mean)) console.log("  " + key.padEnd(27) + (value?.toFixed(5) ?? "unavailable"));
}
