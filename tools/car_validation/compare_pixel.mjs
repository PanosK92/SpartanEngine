// Measurements from the pinned Pixel Powertrain build. See road_load.md.
// Each simulator keeps its own vehicle inputs. No target goes into a simulation.
import fs from "node:fs/promises";
import { fileURLToPath } from "node:url";
import { parse_summary, score_summary } from "../mcp/spartan_engine/vehicle_validation.mjs";

const args = process.argv.slice(2);
const json = args[0] === "--json";
if (json) args.shift();
if (args.length !== 1) throw new Error("Usage: node tools/car_validation/compare_pixel.mjs [--json] summary.csv|straight.csv");
const root = fileURLToPath(new URL("../../", import.meta.url));
const results = await score_summary(await fs.readFile(args[0], "utf8"), root);
const pixel = parse_summary(await fs.readFile(new URL("./pixel_powertrain.csv", import.meta.url), "utf8"));
const fleet = new Map(results.map(row => [row.car, row]));
if (fleet.size !== results.length || new Set(pixel.map(row => row.car)).size !== pixel.length)
  throw new Error("Duplicate vehicle");

const measurements = {};
for (const p of pixel) {
  const s = fleet.get(p.car);
  if (!s?.reference || (s.table && s.table !== "straight")) throw new Error("Missing Spartan summary or reference for " + p.car);
  const r = s.reference;
  const valid = x => Number.isFinite(x) && x >= 0;
  function add(metric, target, spartan, other) {
    if (!(target > 0)) return;
    const matched = valid(spartan) && valid(other);
    (measurements[metric] ??= []).push({
      car: p.car, target, spartan, pixel: other, spartan_kg: s.mass_kg, pixel_kg: p.mass_kg,
      spartan_error: matched ? Math.abs(spartan - target) : null,
      pixel_error: matched ? Math.abs(other - target) : null,
    });
  }
  // Keep the same publication and rollout convention as the primary road test.
  const test = r.zero_to_60mph_s ? r : (r.motor_trend ?? r);
  const rollout = test.rollout_assumed === "1ft" ? p.one_foot_s : test.rollout_assumed === "3mph" ? p.three_mph_s : null;
  if (test.zero_to_60mph_s && rollout === null) throw new Error("Missing rollout for " + p.car);
  const launch = test.rollout_assumed === "1ft" ? s.staged_60mph_1ft_s : s.staged_3_to_60mph_s;
  add("road_60mph_s", test.zero_to_60mph_s, launch, p.zero_60mph_s - rollout);
  add("road_100mph_s", test.zero_to_100mph_s, s.staged_100mph_after_rollout_s, p.zero_100mph_s - rollout);
  add("road_60_to_100mph_s", test.zero_to_100mph_s - test.zero_to_60mph_s,
    s.staged_60_to_100mph_s, p.zero_100mph_s - p.zero_60mph_s);
  add("road_quarter_mile_s", test.quarter_mile_s, s.staged_quarter_mile_after_rollout_s, p.quarter_mile_s - rollout);
  // Score a second publication separately. The Evo contributes to both
  // tables because MotorTrend is also its only primary launch reference.
  const mt = r.motor_trend;
  if (mt?.rollout_assumed === "1ft") {
    add("mt_60mph_s", mt.zero_to_60mph_s, s.mt_60mph_s, p.zero_60mph_s - p.one_foot_s);
    add("mt_100mph_s", mt.zero_to_100mph_s, s.mt_100mph_s, p.zero_100mph_s - p.one_foot_s);
    add("mt_60_to_100mph_s", mt.zero_to_100mph_s - mt.zero_to_60mph_s,
      s.staged_60_to_100mph_s, p.zero_100mph_s - p.zero_60mph_s);
    add("mt_quarter_mile_s", mt.quarter_mile_s, s.mt_quarter_mile_s, p.quarter_mile_s - p.one_foot_s);
  }
  add("factory_100kmh_s", r.manufacturer?.zero_to_100_kmh_s, s.staged_100kmh_s, p.zero_100kmh_s);
  add("standing_400m_s", r.standing?.["400m_s"], s.staged_400m_s, p.standing_400m_s);
  add("standing_1000m_s", r.standing?.["1000m_s"], s.staged_1000m_s, p.standing_1000m_s);
  if (s.table === "straight") continue;
  if (!r.brake_70mph_suspected_fault)
    add("first_stop_70mph_m", r.brake_70mph_ft * 0.3048, s.brake_70mph_run_1_m, p.stop_70mph_m);
  add("left_lap_300ft_g", r.skidpad_300ft_g, s.lap_left_g, p.skidpad_300ft_g);
}

const scores = {};
for (const [key, rows] of Object.entries(measurements)) {
  const pairs = rows.filter(r => r.spartan_error !== null);
  const average = values => values.length ? values.reduce((a, b) => a + b) / values.length : null;
  const delta = pairs.map(r => r.spartan_error - r.pixel_error);
  const omitted = delta.length > 1 ? delta.map((_, i) => average(delta.filter((_, j) => i !== j))) : [];
  scores[key] = {
    matched: pairs.length, expected: rows.length,
    spartan_mae: average(pairs.map(r => r.spartan_error)), pixel_mae: average(pairs.map(r => r.pixel_error)),
    omit_one_min: omitted.length ? Math.min(...omitted) : null,
    omit_one_max: omitted.length ? Math.max(...omitted) : null,
  };
}
if (json) {
  console.log(JSON.stringify({ scores, measurements }, null, 2));
} else {
  console.log("Native presets. Different launch controllers, brake procedures and skidpad drivers. See road_load.md.");
  console.table(Object.fromEntries(Object.entries(scores).map(([key, score]) =>
    [key, Object.fromEntries(Object.entries(score).map(([name, n]) => [name, n == null ? "-" : +n.toFixed(4)]))])));
  for (const [key, rows] of Object.entries(measurements))
    for (const row of rows) if (row.spartan_error === null) console.warn("Missing", key, row.car);
}
