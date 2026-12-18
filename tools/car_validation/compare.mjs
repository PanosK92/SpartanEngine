// Rescore standalone runs with exactly the same references, without rebuilding PhysX.
import fs from "node:fs/promises";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { parse_csv } from "../mcp/spartan_engine/validation_csv.mjs";
import { score_summary, summarize_fleet } from "../mcp/spartan_engine/vehicle_validation.mjs";

// Keep the catalogue and test sources outside the simulation. Match each
// publication's start clock on the same run before comparing times.
async function load_runs(directory) {
  const cars = new Map();
  for (const file of ["summary.csv", "speed.csv", "brakes.csv"]) {
    const rows = parse_csv(await fs.readFile(join(directory, file), "utf8"));
    const seen = new Set();
    for (const row of rows) {
      if (!row.car || seen.has(row.car)) throw new Error("Missing or duplicate car in " + file);
      seen.add(row.car);
      if (file === "summary.csv") {
        if (row.lap_left_g > 0 && row.lap_right_g > 0) row.skidpad_g = (row.lap_left_g + row.lap_right_g) / 2;
        cars.set(row.car, row);
      } else {
        const car = cars.get(row.car);
        if (!car || car.mass_kg !== row.mass_kg || (car.hz && car.hz !== row.hz))
          throw new Error("Inconsistent run for " + row.car + " in " + file);
        if (file === "speed.csv") {
          if (car.staged_100kmh_s !== row.staged_100kmh_s)
            throw new Error("Different launches in summary and speed for " + row.car);
          // The extended run keeps recording splits after 40 seconds.
          for (const [field, value] of Object.entries(row))
            if (field.startsWith("staged_")) car[field] = value;
          car.hz = row.hz;
          car.last_5s_kmh = row.converged === 1 ? row.last_5s_kmh : null;
        } else Object.assign(car, row);
      }
    }
  }
  return cars;
}

function observed(row, metric, start) {
  if (!row || !(row[metric] > 0)) return null;
  if (start === "release" || !/^staged_.*_s$/.test(metric)) return row[metric];
  const split = start === "1ft" ? row.staged_60mph_1ft_s : row.staged_3_to_60mph_s;
  const offset = row.staged_60mph_s - split;
  return split > 0 && offset >= 0 && row[metric] > offset ? row[metric] - offset : null;
}

async function compare_measurements(file, current, previous) {
  const references = JSON.parse(await fs.readFile(file, "utf8"));
  const candidate = await load_runs(current);
  const baseline = previous && await load_runs(previous);
  const results = [], groups = new Map();
  for (const { car, type, source, start, targets, context_only = [] } of references) {
    if (!["test", "claim"].includes(type) || !["release", "1ft", "3mph"].includes(start))
      throw new Error("Unknown reference type or start method for " + source);
    for (const [metric, target] of Object.entries(targets)) {
      if (!Number.isFinite(target) || target <= 0) throw new Error("Invalid target for " + source);
      const value = observed(candidate.get(car), metric, start);
      const before = baseline ? observed(baseline.get(car), metric, start) : null;
      const context = context_only.includes(metric);
      results.push({ car, type, source, metric, target, before, value, context });
      if (context) continue;
      const key = type + " " + metric;
      if (!groups.has(key)) groups.set(key, new Map());
      const cars = groups.get(key);
      if (!cars.has(car)) cars.set(car, []);
      cars.get(car).push({ value, before, target });
    }
  }
  // Average absolute errors within each car first. Six articles on a
  // popular car must not give it six votes. Keep missing pairs visible.
  const scores = {};
  for (const [key, cars] of groups) {
    const missing = [];
    let sum = 0, old = 0, closer = 0, further = 0;
    for (const [car, samples] of cars) {
      if (samples.some(r => r.value == null || (baseline && r.before == null))) {
        missing.push(car);
        continue;
      }
      const mae = field => samples.reduce((s, r) => s + Math.abs(r[field] - r.target), 0) / samples.length;
      const error = mae("value");
      sum += error;
      if (baseline) {
        const prior = mae("before");
        old += prior;
        if (error < prior) ++closer;
        if (error > prior) ++further;
      }
    }
    const count = cars.size - missing.length;
    scores[key] = { count, expected: cars.size, mae: count ? sum / count : null, missing };
    if (baseline) Object.assign(scores[key], { baseline_mae: count ? old / count : null, closer, further });
  }
  return { scores, results };
}

const args = process.argv.slice(2);
const json = args[0] === "--json";
if (json) args.shift();
if (args[0] === "--measurements") {
  if (args.length < 3 || args.length > 4)
    throw new Error("Usage: node compare.mjs [--json] --measurements references.json run_dir [baseline_dir]");
  const report = await compare_measurements(...args.slice(1));
  if (json) console.log(JSON.stringify(report, null, 2));
  else console.table(Object.entries(report.scores).map(([metric, row]) => ({
    metric, matched: row.count + "/" + row.expected, mae: row.mae?.toFixed(4),
    baseline: row.baseline_mae?.toFixed(4), closer: row.closer, further: row.further, missing: row.missing.join(", ")
  })));
} else {
  if (args.length < 1 || args.length > 2)
    throw new Error("Usage: node tools/car_validation/compare.mjs [--json] candidate.csv [baseline.csv] (summary, straight, road_load, full_load or launch_grid)");

  const root = fileURLToPath(new URL("../../", import.meta.url));
  const load = async filename => score_summary(await fs.readFile(filename, "utf8"), root);
  const results = await load(args[0]);
  const grid = results[0]?.table === "launch_grid";
  const baseline = args[1] ? await load(args[1]) : grid ? results.map(row => row.standard) : null;
  const scores = summarize_fleet(results, baseline);
  const incomplete = results.filter(r => !r.completed).map(r => r.car);
  const baseline_incomplete = baseline?.filter(r => !r.completed).map(r => r.car);
  if (json) {
    console.log(JSON.stringify({ scores, incomplete, baseline_incomplete, results }, null, 2));
  } else {
    const format = x => x == null ? "-" : x.toFixed(4);
    if (grid) {
      console.log(args[1] ? "Fastest simulated 0–100 km/h trial in each build" : "Fastest simulated 0–100 km/h trial versus standard staging");
      console.table(results.map(row => ({ car: row.car, valid: row.valid_attempts, release_rpm: row.release_rpm,
        standard_s: row.standard.staged_100kmh_s, selected_s: row.staged_100kmh_s, clutch_kj: row.clutch_heat_kj })));
    } else if (results[0]?.table && results[0].table !== "straight") {
      const before = new Map(baseline?.map(row => [row.car, row]));
      console.table(results.filter(row => row.reference).map(row => {
        const entry = { car: row.car, sample: row.reference.context_only ? "context" : row.reference.proxy ? "proxy" : "reference" };
        for (const key of row.table === "road_load" ? ["force_mae_n"] : ["torque_mae_nm", "shape_mae_pp"]) {
          entry[key] = format(row[key]);
          if (baseline) entry["baseline_" + key] = format(before.get(row.car)[key]);
        }
        return entry;
      }));
    }
    for (const [group, metrics] of Object.entries(scores)) {
      const rows = {};
      for (const [metric, score] of Object.entries(metrics)) {
        const row = rows[metric] = { matched: `${score.count}/${score.expected}`, mae: format(score.mae), bias: format(score.bias) };
        if (baseline) Object.assign(row, { baseline_mae: format(score.baseline_mae),
          improved: score.improved.length, regressed: score.regressed.length });
        const range = score.leave_one_out_delta_mae;
        if (range) row.omit_one_delta = `${format(range.min)} to ${format(range.max)}`;
        if (score.missing.length) row.missing = score.missing.join(", ");
        if (score.baseline_missing?.length) row.baseline_missing = score.baseline_missing.join(", ");
      }
      if (Object.keys(rows).length) {
        console.log(group);
        console.table(rows);
      }
    }
    if (incomplete.length) console.warn("Incomplete vehicle runs", incomplete);
    if (baseline_incomplete?.length) console.warn("Incomplete baseline vehicle runs", baseline_incomplete);
  }
}
