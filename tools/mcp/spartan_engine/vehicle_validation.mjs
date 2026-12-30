import { execFile } from "node:child_process";
import { promisify } from "node:util";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { parse_csv } from "./validation_csv.mjs";
import { compare_tire_bench } from "./tire_validation.mjs";
import { compare_handwheel_dwell } from "./handwheel_dwell.mjs";
import { local_asset_path } from "./world_resources.mjs";

const execute = promisify(execFile);
let running = false;

export function parse_summary(csv) {
  const rows = parse_csv(csv);
  if (rows.some(row => typeof row.car !== "string" || !row.car.trim()))
    throw new Error("Expected summary.csv with a car identifier in the first column");
  return rows;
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

export function compare_measurements(result, reference = null, setup = null) {
  const lateral = result.left_g >= 0 && result.right_g >= 0 ? (result.left_g + result.right_g) / 2 : null;
  const lap = result.lap_left_g >= 0 && result.lap_right_g >= 0 ? (result.lap_left_g + result.lap_right_g) / 2 : null;
  const crossing = result.brake_70mph_to_0_1_m;
  const stop = result.brake_70mph_second_best_m;
  const stopDifference = reference?.brake_70mph_ft && stop >= 0 ? stop - reference.brake_70mph_ft * 0.3048 : null;
  const mt = reference?.motor_trend;
  const method = reference?.rollout_assumed ?? mt?.rollout_assumed;
  const staged = method === "3mph" ? result.staged_3_to_60mph_s :
    method === "1ft" ? result.staged_60mph_1ft_s : undefined;
  const rollout = staged >= 0 && result.staged_60mph_s >= staged ? result.staged_60mph_s - staged : null;
  const fromRollout = elapsed => rollout !== null && elapsed >= rollout ? elapsed - rollout : null;
  const hundred = fromRollout(result.staged_100mph_s);
  const quarter = fromRollout(result.staged_quarter_mile_s);
  const pull = result.staged_60mph_s >= 0 && result.staged_100mph_s > result.staged_60mph_s ?
    result.staged_100mph_s - result.staged_60mph_s : null;
  const difference = (value, target) => Number.isFinite(value) && value >= 0 && target > 0 ? value - target : null;
  const interval = (start, end) => Number.isFinite(start) && start >= 0 && end > start ? end - start : null;
  const pull40 = interval(result.staged_40kmh_s, result.staged_80kmh_s);
  const pull80 = interval(result.staged_80kmh_s, result.staged_120kmh_s);
  const km77 = reference?.km77;
  const inWindow = result.brake_entry_kmh >= 130 && result.brake_entry_kmh <= 140;
  const series = (targets, key) => targets ? Object.fromEntries(
    Object.entries(targets).map(([speed, measured]) => [speed, difference(result[key(speed)], measured)])) : null;
  const braking = reference?.braking_curve?.distance_m_by_kmh;
  const standing = reference?.standing;
  // The two magazines can use different starts on the same simulated pass.
  // Keep early splits on the same one-foot clock as the MotorTrend finish.
  const mtStart = mt?.rollout_assumed === "1ft" ? result.staged_60mph_1ft_s : undefined;
  const mtRollout = mtStart > 0 && result.staged_60mph_s >= mtStart ? result.staged_60mph_s - mtStart : null;
  const mtElapsed = elapsed => interval(mtRollout, elapsed);
  const mtSplits = mt?.elapsed_s_by_mph;
  const mtTimes = mtSplits ? Object.fromEntries(Object.keys(mtSplits).map(speed => {
    const raw = result[`staged_${speed}mph_s`];
    const inOrder = Number(speed) < 60 ? raw < result.staged_60mph_s : raw > result.staged_60mph_s;
    return [speed, inOrder ? mtElapsed(raw) : null];
  })) : null;
  const thirtyToSixty = interval(result.staged_30mph_s, result.staged_60mph_s);
  const mt60 = mtRollout !== null ? mtStart : null;
  const mt100 = pull !== null ? mtElapsed(result.staged_100mph_s) : null;
  const mtQuarter = result.staged_quarter_mile_s >= result.staged_60mph_s ? mtElapsed(result.staged_quarter_mile_s) : null;
  return { ...result, reference, setup,
    staged_60mph_upshifts_difference: result.staged_60mph_s > 0 && Number.isInteger(result.staged_60mph_upshifts) &&
      result.staged_60mph_upshifts >= 0 && Number.isInteger(reference?.upshifts_to_60mph) ?
      result.staged_60mph_upshifts - reference.upshifts_to_60mph : null,
    mt_elapsed_s_by_mph: mtTimes,
    mt_difference_s_by_mph: mtTimes && Object.fromEntries(Object.entries(mtTimes)
      .map(([speed, time]) => [speed, difference(time, mtSplits[speed])])),
    mt_30_to_60mph_s: thirtyToSixty,
    mt_30_to_60mph_difference_s: difference(thirtyToSixty, mt?.zero_to_60mph_s - mtSplits?.[30]),
    mt_60mph_s: mt60,
    mt_100mph_s: mt100,
    mt_quarter_mile_s: mtQuarter,
    mt_60mph_difference_s: difference(mt60, mt?.zero_to_60mph_s),
    mt_100mph_difference_s: difference(mt100, mt?.zero_to_100mph_s),
    mt_60_to_100mph_difference_s: difference(pull, mt?.zero_to_100mph_s - mt?.zero_to_60mph_s),
    mt_quarter_mile_difference_s: difference(mtQuarter, mt?.quarter_mile_s),
    mt_brake_60mph_difference_m: difference(result.brake_60mph_best_m, mt?.brake_60mph_ft * 0.3048),
    fixed_gear_difference_s: reference?.fixed_gear ? Object.fromEntries(Object.entries(reference.fixed_gear)
      .filter(([key]) => key.endsWith("_s")).map(([key, target]) => [key, difference(result[key], target)])) : null,
    cold_front_difference_kpa: setup?.front_kpa && result.cold_front_kpa >= 0 ? result.cold_front_kpa - setup.front_kpa : null,
    cold_rear_difference_kpa: setup?.rear_kpa && result.cold_rear_kpa >= 0 ? result.cold_rear_kpa - setup.rear_kpa : null,
    road_test_curb_mass_kg: reference?.curb_mass_lb ? reference.curb_mass_lb * 0.45359237 : null,
    front_load_difference_pp: setup?.front_mass_fraction && result.settled_front_fraction >= 0 ?
      100 * (result.settled_front_fraction - setup.front_mass_fraction) : null,
    staged_rollout_s: rollout,
    staged_100mph_after_rollout_s: hundred,
    staged_quarter_mile_after_rollout_s: quarter,
    staged_60_to_100mph_s: pull,
    staged_100mph_difference_s: reference?.zero_to_100mph_s && hundred !== null ? hundred - reference.zero_to_100mph_s : null,
    staged_60_to_100mph_difference_s: reference?.zero_to_100mph_s && reference.zero_to_60mph_s && pull !== null ?
      pull - (reference.zero_to_100mph_s - reference.zero_to_60mph_s) : null,
    staged_quarter_mile_difference_s: reference?.quarter_mile_s && quarter !== null ? quarter - reference.quarter_mile_s : null,
    manufacturer_100kmh_difference_s: reference?.manufacturer?.zero_to_100_kmh_s && result.staged_100kmh_s >= 0 ?
      result.staged_100kmh_s - reference.manufacturer.zero_to_100_kmh_s : null,
    brake_100mph_difference_m: reference?.brake_100mph_ft && result.brake_100mph_m >= 0 ?
      result.brake_100mph_m - reference.brake_100mph_ft * 0.3048 : null,
    completed: result.zero_to_100_s >= 0 && result.brake_100_to_0_1_m >= 0 && crossing >= 0 && stop >= 0 &&
      lateral !== null && lap !== null && result.rolling_5_to_60mph_s >= 0 && result.staged_60mph_s >= 0 &&
      result.passing_30_to_50mph_s >= 0 && result.passing_50_to_70mph_s >= 0 &&
      result.residual_1s >= 0 && result.residual_1_75s >= 0 &&
      result.handbrake_short_exit_kmh >= 0 && result.handbrake_long_exit_kmh >= 0 && result.handbrake_direct_exit_kmh >= 0 &&
      result.handbrake_recovery_exit_kmh >= 0 && result.handbrake_early_exit_kmh >= 0,
    zero_to_200_difference_s: reference?.braking_curve?.zero_to_200_s && result.zero_to_200_s >= 0 ?
      result.zero_to_200_s - reference.braking_curve.zero_to_200_s : null,
    braking_curve_difference_m_by_kmh: series(braking, speed => `curve_brake_${speed}_kmh_m`),
    fresh_brake_difference_m_by_kmh: series(braking, speed => `fresh_brake_${speed}_kmh_m`),
    standing_difference_s_by_kmh: series(standing?.elapsed_s_by_kmh, speed => `staged_${speed}kmh_s`),
    standing_60mph_difference_s: difference(result.staged_60mph_s, standing?.["60mph_s"]),
    standing_quarter_mile_difference_s: difference(result.staged_quarter_mile_s, standing?.quarter_mile_s),
    standing_400m_difference_s: difference(result.staged_400m_s, standing?.["400m_s"]),
    standing_400m_difference_kmh: difference(result.staged_400m_kmh, standing?.["400m_kmh"]),
    standing_1000m_difference_s: difference(result.staged_1000m_s, standing?.["1000m_s"]),
    standing_1000m_difference_kmh: difference(result.staged_1000m_kmh, standing?.["1000m_kmh"]),
    full_throttle_40_to_80kmh_s: pull40,
    full_throttle_80_to_120kmh_s: pull80,
    full_throttle_40_to_80kmh_difference_s: difference(pull40, km77?.pull_40_80_s),
    full_throttle_80_to_120kmh_difference_s: difference(pull80, km77?.pull_80_120_s),
    crossing_brake_60kmh_difference_m: inWindow ? difference(result.crossing_brake_60kmh_m, km77?.brake_60_m) : null,
    crossing_brake_120kmh_difference_m: inWindow ? difference(result.crossing_brake_120kmh_m, km77?.brake_120_m) : null,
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

// A missing crossing must not improve the score by dropping a difficult car.
// Keep unlike units separate and use only the same cars in direct A/B comparisons.
const metrics = {
  mt_60mph_difference_s: r => r.reference?.motor_trend?.zero_to_60mph_s,
  mt_100mph_difference_s: r => r.reference?.motor_trend?.zero_to_100mph_s,
  mt_60_to_100mph_difference_s: r => r.reference?.motor_trend?.zero_to_60mph_s && r.reference.motor_trend.zero_to_100mph_s,
  mt_quarter_mile_difference_s: r => r.reference?.motor_trend?.quarter_mile_s,
  mt_brake_60mph_difference_m: r => r.reference?.motor_trend?.brake_60mph_ft,
  staged_60mph_difference_s: r => r.reference?.zero_to_60mph_s,
  staged_60mph_upshifts_difference: r => Number.isInteger(r.reference?.upshifts_to_60mph),
  staged_100mph_difference_s: r => r.reference?.zero_to_100mph_s,
  staged_60_to_100mph_difference_s: r => r.reference?.zero_to_60mph_s && r.reference.zero_to_100mph_s,
  staged_quarter_mile_difference_s: r => r.reference?.quarter_mile_s,
  standing_400m_difference_s: r => r.reference?.standing?.["400m_s"],
  standing_60mph_difference_s: r => r.reference?.standing?.["60mph_s"],
  standing_quarter_mile_difference_s: r => r.reference?.standing?.quarter_mile_s,
  standing_400m_difference_kmh: r => r.reference?.standing?.["400m_kmh"],
  standing_1000m_difference_s: r => r.reference?.standing?.["1000m_s"],
  standing_1000m_difference_kmh: r => r.reference?.standing?.["1000m_kmh"],
  full_throttle_40_to_80kmh_difference_s: r => r.reference?.km77?.pull_40_80_s,
  full_throttle_80_to_120kmh_difference_s: r => r.reference?.km77?.pull_80_120_s,
  crossing_brake_60kmh_difference_m: r => r.reference?.km77?.brake_60_m,
  crossing_brake_120kmh_difference_m: r => r.reference?.km77?.brake_120_m,
  manufacturer_100kmh_difference_s: r => r.reference?.manufacturer?.zero_to_100_kmh_s,
  rolling_5_to_60mph_difference_s: r => r.reference?.rolling_5_to_60mph_s,
  passing_30_to_50mph_difference_s: r => r.reference?.passing_30_to_50mph_s,
  passing_50_to_70mph_difference_s: r => r.reference?.passing_50_to_70mph_s,
  brake_70mph_difference_m: r => r.reference?.brake_70mph_ft && !r.reference.brake_70mph_suspected_fault,
  brake_100mph_difference_m: r => r.reference?.brake_100mph_ft,
  skidpad_difference_g: r => r.reference?.skidpad_300ft_g,
  cold_front_difference_kpa: r => r.setup?.front_kpa,
  cold_rear_difference_kpa: r => r.setup?.rear_kpa,
  front_load_difference_pp: r => r.setup?.front_mass_fraction,
};

export function summarize_fleet(results, baseline = null) {
  if (baseline && results[0]?.table !== baseline[0]?.table)
    throw new Error("Compare the same type of vehicle measurements");
  const before = new Map(baseline?.map(row => [row.car, row]));
  const cars = new Set(results.map(row => row.car));
  if (cars.size !== results.length || (baseline && (before.size !== baseline.length ||
      before.size !== cars.size || results.some(row => !before.has(row.car)))))
    throw new Error("Use unique car names and identical fleets for an A/B comparison");
  const mean = values => values.length ? values.reduce((a, b) => a + b, 0) / values.length : null;
  function group(rows) {
    const scores = {};
    function add(metric, eligible, value = row => row[metric]) {
      const expected = rows.filter(eligible);
      if (!expected.length) return;
      const valid = expected.filter(row => Number.isFinite(value(row)) &&
        (!baseline || Number.isFinite(value(before.get(row.car)))));
      const errors = valid.map(value);
      const score = scores[metric] = {
        count: valid.length, expected: expected.length, missing: expected.filter(row => !Number.isFinite(value(row))).map(row => row.car),
        mae: mean(errors.map(Math.abs)), bias: mean(errors),
      };
      if (baseline) {
        score.baseline_missing = expected.filter(row => !Number.isFinite(value(before.get(row.car)))).map(row => row.car);
        score.baseline_mae = mean(valid.map(row => Math.abs(value(before.get(row.car)))));
        const change = row => Math.abs(value(row)) - Math.abs(value(before.get(row.car)));
        score.improved = valid.filter(row => change(row) < 0).map(row => row.car);
        score.regressed = valid.filter(row => change(row) > 0).map(row => row.car);
        // How much can any one test car change the result? Keep this separate
        // from measurement uncertainty, which most road tests don't publish.
        const changes = valid.map(change);
        const sum = changes.reduce((a, b) => a + b, 0);
        score.delta_mae = mean(changes);
        score.leave_one_out_delta_mae = changes.length > 1 ? {
          min: (sum - Math.max(...changes)) / (changes.length - 1),
          max: (sum - Math.min(...changes)) / (changes.length - 1),
        } : null;
      }
    }
    const grid = rows[0]?.table === "launch_grid";
    if (rows.some(r => "shaft_60mph_abs_gap_j" in r || r.trials?.some(t => "shaft_60mph_abs_gap_j" in t))) {
      // This is an internal work balance over a full launch. Its target is
      // zero and the absolute per-step discrepancies already lost their sign.
      add("shaft_60mph_abs_gap_j", () => true, r => r.staged_60mph_s > 0 && r.shaft_60mph_abs_gap_j >= 0 ?
        r.shaft_60mph_abs_gap_j : null);
      scores.shaft_60mph_abs_gap_j.bias = null;
    }
    if (rows.some(r => "staged_30mph_s" in r || r.trials?.some(t => "staged_30mph_s" in t))) {
      const targets = r => r.reference?.motor_trend?.elapsed_s_by_mph;
      for (const speed of new Set(rows.flatMap(r => Object.keys(targets(r) ?? {})))) {
        if (grid && Number(speed) > 60) continue;
        add(`mt_${speed}mph_difference_s`, r => targets(r)?.[speed], r => r.mt_difference_s_by_mph?.[speed]);
      }
      add("mt_30_to_60mph_difference_s", r => targets(r)?.[30] && r.reference.motor_trend.zero_to_60mph_s);
    }
    if (grid) {
      for (const key of ["staged_60mph_difference_s", "staged_60mph_upshifts_difference", "mt_60mph_difference_s", "manufacturer_100kmh_difference_s"])
        add(key, metrics[key]);
      return scores;
    }
    const straight = rows[0]?.table === "straight";
    if (rows[0]?.table && !straight) {
      // Per-car mean absolute errors weight cars equally, even when there
      // are more readings for one engine. Bias has no sign after this step.
      for (const key of rows[0].table === "road_load" ? ["force_mae_n"] : ["torque_mae_nm", "shape_mae_pp"]) {
        add(key, r => r.reference && !r.reference.context_only);
        if (scores[key]) scores[key].bias = null;
      }
      if (rows[0].table === "road_load")
        for (const speed of roadSpeeds)
          add(`force_${speed}mph_difference_n`, r => r.reference,
            r => r.samples.find(s => s.mph === speed)?.difference_n);
      return scores;
    }
    for (const [metric, eligible] of Object.entries(metrics))
      if (!straight || /^(mt_|staged_|standing_|manufacturer_|full_throttle_)/.test(metric)) add(metric, eligible);
    // Each speed gets a separate comparison. Never count points from
    // one car's published curve as independent vehicle observations.
    if (!straight) {
      for (const key of new Set(rows.flatMap(r => Object.keys(r.fixed_gear_difference_s ?? {}))))
        add(key.replace(/_s$/, "_difference_s"), r => r.reference?.fixed_gear?.[key], r => r.fixed_gear_difference_s[key]);
      for (const speed of new Set(rows.flatMap(r => Object.keys(r.reference?.braking_curve?.distance_m_by_kmh ?? {}))))
        add(`fresh_brake_${speed}kmh_difference_m`, r => r.reference?.braking_curve?.distance_m_by_kmh[speed],
          r => r.fresh_brake_difference_m_by_kmh?.[speed]);
    }
    for (const speed of new Set(rows.flatMap(r => Object.keys(r.reference?.standing?.elapsed_s_by_kmh ?? {}))))
      add(`standing_${speed}kmh_difference_s`, r => r.reference?.standing?.elapsed_s_by_kmh[speed],
        r => r.standing_difference_s_by_kmh?.[speed]);
    return scores;
  }
  const groups = { original: group(results.filter(row => !row.reference?.holdout)),
    holdout: group(results.filter(row => row.reference?.holdout)), all: group(results) };
  if (results[0]?.table === "road_load")
    groups.without_proxies = group(results.filter(row => row.reference && !row.reference.proxy));
  return groups;
}

async function load_references(project_root) {
  const load = async name => JSON.parse(await fs.readFile(path.join(project_root, "tools/car_validation", name), "utf8"));
  const references = await load("references.json");
  const setups = await load("setup_references.json");
  return { references, setups };
}

const roadSpeeds = [65, 60, 50, 40, 30, 20];

function compare_curves(rows, references, table) {
  const road = table === "road_load";
  const cars = new Map();
  for (const row of rows) {
    const key = road ? row.mph : row.rpm;
    if (road ? !roadSpeeds.includes(key) || !(row.mass_kg > 0) || !Number.isFinite(row.force_n) ||
      !Number.isFinite(row.elapsed_s) || !Number.isFinite(row.distance_m) :
      !(key > 0) || !(row.peak_nm > 0) || !Number.isFinite(row.torque_nm))
      throw new Error(`Invalid ${table} measurement for ${row.car}`);
    if (!cars.has(row.car)) cars.set(row.car, new Map());
    const points = cars.get(row.car);
    if (points.has(key)) throw new Error(`Duplicate ${table} measurement for ${row.car} at ${key}`);
    points.set(key, row);
  }
  return Array.from(cars, ([car, points]) => {
    const target = references[car]?.[table];
    const reference = target ? { ...target, holdout: !!references[car].holdout } : null;
    const mae = errors => errors.length && errors.every(Number.isFinite) ?
      errors.reduce((sum, e) => sum + Math.abs(e), 0) / errors.length : null;
    if (road) {
      const samples = roadSpeeds.map(mph => {
        const row = points.get(mph);
        const valid = row?.elapsed_s > 0 && row.distance_m > 0 && row.force_n >= 0;
        const expected_n = target ? 4.4482216152605 * (target.a_lbf + mph * (target.b_lbf_mph + mph * target.c_lbf_mph2)) : null;
        return { ...row, mph, valid, expected_n, difference_n: target && valid ? row.force_n - expected_n : null };
      });
      return { table, car, reference, samples, completed: samples.every(s => s.valid),
        force_mae_n: mae(samples.map(s => s.difference_n)) };
    }
    const rpms = target ? Object.keys(target.nm_by_rpm).map(Number) : [...points.keys()];
    const samples = rpms.map(rpm => {
      const row = points.get(rpm);
      const expected_nm = target?.nm_by_rpm[rpm] ?? null;
      const valid = row?.torque_nm >= 0;
      return { ...row, rpm, valid, expected_nm, difference_nm: valid && target ? row.torque_nm - expected_nm : null,
        shape_difference_pp: valid && target ? 100 * (row.torque_nm / row.peak_nm - expected_nm / target.peak_nm) : null };
    });
    return { table, car, reference, samples, completed: samples.every(s => s.valid),
      torque_mae_nm: mae(samples.map(s => s.difference_nm)), shape_mae_pp: mae(samples.map(s => s.shape_difference_pp)) };
  });
}

export async function score_summary(csv, project_root) {
  const { references, setups } = await load_references(project_root);
  const rows = parse_summary(csv);
  if ("mph" in rows[0]) return compare_curves(rows, references, "road_load");
  if ("rpm" in rows[0]) return compare_curves(rows, references, "full_load");
  if ("brake_60mph_best_m" in rows[0] && !("zero_to_60mph_s" in rows[0])) {
    return rows.map(row => ({ ...compare_measurements(row, references[row.car]), table: "straight",
      completed: row.staged_60mph_s > 0 && row.staged_100mph_s > 0 &&
        row.staged_quarter_mile_s > 0 && row.brake_60mph_best_m > 0 }));
  }
  if ("redline_fraction" in rows[0]) {
    const cars = new Map();
    for (const row of rows) {
      if (!cars.has(row.car)) cars.set(row.car, []);
      cars.get(row.car).push(row);
    }
    return Array.from(cars, ([car, trials]) => {
      const fractions = new Set(trials.map(t => t.redline_fraction));
      if (trials.length !== 6 || ![0, 0.55, 0.3, 0.42, 0.65, 0.75].every(f => fractions.has(f)))
        throw new Error("Incomplete or duplicate launch grid for " + car);
      // Select by simulated elapsed time from rest before looking up any road test.
      const valid = trials.filter(t => t.redline_fraction > 0 && t.staged_100kmh_s > 0);
      const fastest = valid.sort((a, b) => a.staged_100kmh_s - b.staged_100kmh_s)[0];
      const score = trial => {
        const row = compare_measurements(trial ?? { car }, references[car]);
        return { ...row, table: "launch_grid", completed: row.staged_100kmh_s > 0 && row.staged_60mph_s > 0 };
      };
      return { ...score(fastest), valid_attempts: valid.length, trials,
        standard: score(trials.find(t => t.redline_fraction === 0)) };
    });
  }
  return rows.map(row => compare_measurements(row, references[row.car], setups[row.car]));
}

// A physical test configuration, deliberately isolated from the measured outputs.
// A zero in the file preserves that part of the production preset.
export async function test_setup(project_root, { car, test_payload_kg, use_placard_pressures = false }) {
  if (test_payload_kg !== undefined && (!Number.isFinite(test_payload_kg) || test_payload_kg < 0 || test_payload_kg > 500))
    throw new Error("Specify a payload of 0 to 500 kg above published curb mass.");
  const { references, setups } = await load_references(project_root);
  const rows = [];
  for (const id of new Set([...Object.keys(references), ...Object.keys(setups)])) {
    if (car && car !== id) continue;
    const lb = references[id]?.curb_mass_lb;
    const mass = test_payload_kg !== undefined && lb ? lb * 0.45359237 + test_payload_kg : 0;
    const placard = use_placard_pressures && setups[id];
    if (mass || placard) rows.push([id, mass, placard?.front_kpa ?? 0, placard?.rear_kpa ?? 0].join(" "));
  }
  if (!rows.length) throw new Error("No matching test mass or placard pressures for this selection.");
  return rows.join("\n") + "\n";
}

// Validation is offline, so use the configured startup world. Without one,
// a project may have a shared fleet or a single world-specific catalogue.
export async function vehicle_catalogue(project_root, engine_root, start_world = null) {
  const shared = local_asset_path(project_root, "models/cars");
  if (!path.relative(engine_root, project_root)) return shared;

  const directory = async candidate => (await fs.stat(candidate)
    .catch(error => { if (error.code !== "ENOENT") throw error; }))?.isDirectory();
  const primary = local_asset_path(project_root, "cars");
  const resources = local_asset_path(project_root, "resources");
  if (start_world) {
    const name = path.parse(start_world).name;
    const local = name === "game" ? primary : local_asset_path(project_root, "resources/" + name + "/cars");
    if (await directory(local)) return local;
  }
  if (await directory(shared)) return shared;
  const catalogues = await directory(primary) ? [primary] : [];
  const entries = await directory(resources) ? await fs.readdir(resources, { withFileTypes: true }) : [];
  for (const entry of entries) {
    if (!entry.isDirectory() || entry.name.startsWith(".")) continue;
    const candidate = local_asset_path(project_root, "resources/" + entry.name + "/cars");
    if (await directory(candidate)) catalogues.push(candidate);
  }
  if (catalogues.length === 1) return catalogues[0];
  throw new Error(catalogues.length
    ? "Set SPARTAN_START_WORLD to select a world with a car catalogue."
    : "No car catalogue found under cars/, models/cars/ or resources/<world>/cars/.");
}

// Runs the actual C++ vehicle model. The renderer and live engine are not involved.
export async function run_vehicle_validation(project_root, {
  hz = 1000, tire_temperature_c = 20, car, use_exported_chassis = false, air_c = 20, road_c = 20, pressure_pa = 101325, wind_ms = [0, 0, 0],
  test_payload_kg, use_placard_pressures = false
} = {}, engine_root = project_root, start_world = null) {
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
    const cars = await vehicle_catalogue(project_root, engine_root, start_world);
    build = await fs.mkdtemp(path.join(os.tmpdir(), "spartan-vehicle-build-"));
    output = await fs.mkdtemp(path.join(os.tmpdir(), "spartan-vehicle-results-"));
    const chassisArgs = [];
    const setupArgs = [];
    if (test_payload_kg !== undefined || use_placard_pressures) {
      const filename = path.join(output, "setup.txt");
      await fs.writeFile(filename, await test_setup(engine_root, { car, test_payload_kg, use_placard_pressures }));
      setupArgs.push("--setup", filename);
    }
    if (use_exported_chassis) {
      const snapshot = path.join(output, "chassis.csv");
      const source = path.join(project_root, "car_validation_hulls.csv");
      await fs.copyFile(source, snapshot);
      const [header, first] = (await fs.readFile(snapshot, "utf8")).split(/\r?\n/, 2);
      if (header !== "hull,x,y,z,vertices,car" || first?.split(",")[5] !== car)
        throw new Error("Export the selected car with vehicle_export_hull before validating its chassis.");
      chassisArgs.push("--hulls", snapshot);
    }
    // PowerShell caches executable extensions at startup. MCP's standard stdio
    // environment can omit PATHEXT even on Windows, preventing native tools running.
    const options = { cwd: engine_root, windowsHide: true, timeout: 300000, maxBuffer: 4 * 1024 * 1024,
      env: { ...process.env, PATHEXT: process.env.PATHEXT || ".COM;.EXE;.BAT;.CMD" } };
    await execute("pwsh.exe", ["-NoProfile", "-File", path.join(engine_root, "tools/car_validation/build.ps1"), "-OutputDirectory", build], options);
    const { stderr } = await execute(path.join(build, "car_validation.exe"), [cars, output, String(hz), String(tire_temperature_c),
      car ?? "-", String(air_c), String(road_c), String(pressure_pa), ...wind_ms.map(String), ...setupArgs, ...chassisArgs],
      // The serial fleet includes up to nine independent stops per vehicle.
      { ...options, timeout: (car ? 1800000 : 7200000) * Math.max(1, hz / 200) });
    const csv = await fs.readFile(path.join(output, "summary.csv"), "utf8");
    const results = await score_summary(csv, engine_root);
    const reference = car ? results[0].reference : null;
    const curves = async table => {
      const rows = parse_csv(await fs.readFile(path.join(output, table + ".csv"), "utf8"), table === "full_load");
      return compare_curves(rows, { [car]: reference }, table)[0] ?? null;
    };
    const inertia = car ? parse_csv(await fs.readFile(path.join(output, "inertia.csv"), "utf8")) : null;
    const warnings = [stderr.trim()];
    if (setupArgs.length) warnings.push("Setup sensitivity run. Unavailable inputs retain preset values. Check setup.txt for overrides. Reproducing an input is not evidence of accuracy.");
    for (const row of results)
      if (row.assembled_roll > row.assembled_pitch)
        warnings.push(`${row.car} roll inertia exceeds pitch. Verify the supplied tensor uses X for pitch and Z for roll.`);
    const report = {
      ok: true,
      calibrated: false,
      conditions: { hz, tire_temperature_c, air_and_road_c: air_c === road_c ? air_c : null, air_c, road_c, pressure_pa, wind_ms,
        air_density_kg_m3: pressure_pa / (287.05 * (air_c + 273.15)), surface: "flat dry asphalt",
        launch: "full pedal from idle without rollout or launch control",
        staged: "70% brake, full throttle to 99% of configured launch rpm with TC or 75% throttle to the lower of peak torque rpm and half redline. Release at full throttle. Time from release for factory 100 km/h, from 3 mph or one foot for road tests.",
        setup: "Cold gauge pressure at 20 C and 101325 Pa. Front fraction of total tire load after one second at rest under test conditions.",
        test_payload_kg: test_payload_kg ?? null, use_placard_pressures,
        passing: "30 to 50 and 50 to 70 mph from steady cruise. Manuals stay in top gear, automatics may kick down. Gear numbers start at one. Speed loss is relative to entry speed.",
        fixed_gear: "Manuals only. Third gear from 30 to 60 km/h, sixth from 70 to 90, 120 and 140 km/h when available.",
        motor_trend: "Assume one foot of rollout. Shortest of five consecutive full stops measured from the descending 60 mph crossing.",
        road_load: "Single-car neutral coastdown, energy loss per metre in two mph bands. EPA reference conditions are calm air, 20 C and 98210 Pa.",
        rolling: "5 to 60 mph, full pedal at low-throttle 5 mph crossing",
        skidpad: "fastest uninterrupted revolution per direction with both axles straddling the 45.72 m radius circle",
        brakes: "Second shortest of six pedal-onset stops, entry corrected to 70 mph. Five successive stops then one after a mile of cooling. Median of three separate 100 mph stops. Stop threshold 0.1 km/h.",
        brake_crossing: "Separate stop after a 135 km/h approach. Near-lock seconds count loaded wheels below 5% road speed between 70 mph and 20 km/h.",
        braking_curve: "Separate pull to 215 km/h or 40 seconds, half-second lift, then one full stop. Distances share the same braking history. Unreached speeds are optional.",
        fresh_brake: "Independent full-pedal stops at 60 to 220 km/h, fresh car per speed, including pedal take-up.",
        standing: "Staged launch from pedal release to 1 km and 260 km/h, capped at 40 seconds. Metric times and exit speeds use no rollout correction.",
        km77: "Full-throttle intervals within the staged acceleration run with automatic gear selection. Score crossing distances only when brake application starts between 130 and 140 km/h.",
        cornering: "best one-second window per direction within 5% of 45.72 m radius",
        handbrake: "80 km/h approach with preset assists. 150 and 320 ms rear brake pulls, 530 ms opposite steer. Tail values are absolute maxima over the final half second.",
        reversal: "80 km/h entry, 0.10 rad mean front steer requested through the design linkage, 0.7 Hz with 0.5 s dwell, steering assist off",
        chassis: use_exported_chassis ? "exported collision hulls, full suspension assembly" : "production fallback box, full suspension assembly" },
      chassis_snapshot: use_exported_chassis ? path.join(output, "chassis.csv") : null,
      traces: car ? (await fs.readdir(output)).filter(file => file.endsWith(".csv") &&
        file !== "summary.csv" && file !== "chassis.csv").sort() : [],
      road_load: car ? await curves("road_load") : null,
      full_load: car ? await curves("full_load") : null,
      results,
      scores: summarize_fleet(results),
      tire_bench: car ? await compare_tire_bench(output) : null,
      handwheel_dwell: car ? compare_handwheel_dwell(await fs.readFile(path.join(output, "handwheel_dwell.csv"), "utf8"), reference) : null,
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
      crossing_stops: car ? parse_csv(await fs.readFile(path.join(output, "crossing_stops.csv"), "utf8"), true)
        .map(row => ({ ...row, stop: Number(row.stop) })) : null,
      individual_stops: car ? compare_individual_stops(
        await fs.readFile(path.join(output, "individual_stops.csv"), "utf8"), reference) : null,
      warnings: warnings.filter(Boolean).join("\n"),
      output_directory: output,
      limitations: ["A missing crossing or unusable window is recorded as -1.",
        "Road-test tires, launch procedure, payload and atmosphere can differ. Exported geometry reflects the vehicle at export time.",
        "Cornering windows estimate grip. The steering reversal is a diagnostic with a fixed amplitude.",
        "See tools/car_validation/readme.md for protocols and interpretation."]
    };
    if (car) report.steering_lock = compare_steering_lock(report.steering_geometry, reference);
    await fs.writeFile(path.join(output, "report.json"), JSON.stringify(report, null, 2) + "\n");
    completed = true;
    return report;
  } finally {
    if (build) await fs.rm(build, { recursive: true, force: true });
    if (output && !completed) await fs.rm(output, { recursive: true, force: true });
    running = false;
  }
}
