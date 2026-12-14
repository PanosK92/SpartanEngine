// Rescore standalone runs with exactly the same references, without rebuilding PhysX.
import fs from "node:fs/promises";
import { fileURLToPath } from "node:url";
import { score_summary, summarize_fleet } from "../mcp/spartan_engine/vehicle_validation.mjs";

const args = process.argv.slice(2);
const json = args[0] === "--json";
if (json) args.shift();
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
