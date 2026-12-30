import fs from "node:fs/promises";
import path from "node:path";
import { parse_csv } from "./validation_csv.mjs";

// de Hoogh (2005), measurement panels E.12, E.13 and 4.14. Approximate
// peak lateral friction at 30, 60 and 90 km/h, read from the plots.
const lateral = {
  Vredestein:  { 2000: [1.11, 1.07, 1.06], 6000: [0.91, 0.88, 0.82] },
  Continental: { 2000: [1.07, 1.09, 1.07], 6000: [1.01, 0.94, 0.86] },
  Michelin:    { 2000: [1.18, 1.16, 1.05], 6000: [1.01, 0.94, 0.89] },
};

function rms(errors) {
  return Math.sqrt(errors.reduce((sum, e) => sum + e * e, 0) / errors.length);
}

function compare_lateral(rows) {
  function peak_mu(load, speed) {
    const matches = rows.filter(r => Number(r.load_n) === load && r.speed_kmh === speed);
    if (matches.length !== 1 || !(matches[0].peak_fy_n > 0))
      throw new Error(`Expected one positive lateral peak at ${load} N and ${speed} km/h`);
    return matches[0].peak_fy_n / load;
  }
  // Each construction has its own absolute grip. Compare changes within
  // each tire, and exclude the shared 60 km/h denominator from the score.
  function speed_comparison(tires) {
    const samples = [];
    for (const tire of tires) {
      for (const load_n of [2000, 6000]) {
        const measured = lateral[tire][load_n];
        for (const speed_kmh of [30, 90]) {
          samples.push({ tire, load_n, speed_kmh,
            reference_ratio: measured[speed_kmh === 30 ? 0 : 2] / measured[1],
            simulated_ratio: peak_mu(load_n, speed_kmh) / peak_mu(load_n, 60) });
        }
      }
    }
    return {
      ratio_rmse: rms(samples.map(s => s.simulated_ratio - s.reference_ratio)),
      constant_grip_ratio_rmse: rms(samples.map(s => 1 - s.reference_ratio)),
      samples,
    };
  }
  const simulated = peak_mu(6000, 60) / peak_mu(2000, 60);
  const loads = Object.entries(lateral).map(([tire, mu]) => ({
    tire, reference_ratio: mu[6000][1] / mu[2000][1], simulated_ratio: simulated,
  }));
  return {
    lateral_speed: {
      source: "https://pure.tue.nl/ws/files/72688199/598150.pdf#page=90",
      description: "Peak lateral friction relative to 60 km/h at each load. Approximate readings from de Hoogh, Figs. E.12, E.13 and 4.14.",
      calibration: speed_comparison(["Vredestein", "Continental"]),
      held_out: speed_comparison(["Michelin"]),
    },
    lateral_load: {
      description: "Peak friction at 6 kN divided by peak friction at 2 kN. Reuses the same three tires at 60 km/h.",
      ratio_rmse: rms(loads.map(s => s.simulated_ratio - s.reference_ratio)),
      samples: loads,
    },
  };
}

// Wong, Theory of Ground Vehicles, Table 1.6. Keep the vertical shift
// (N) and signed skid (%) as in Example 1.2, which gives -5433 N at
// -25% and 6 kN. Use only loads also available on the reference bench.
function compare_braking(rows) {
  function compare_load(load_n, b, c, d, e, sv) {
    const sweep = rows.filter(r => r.axle === "front" && r.load_n === load_n &&
      r.camber_deg === 0 && r.slip_angle_deg === 0 && r.road_slip < 0);
    const reference = [], simulated = [];
    const brakingForce = skid => {
      const matches = sweep.filter(r => r.road_slip === -skid / 100);
      if (matches.length !== 1 || !(matches[0].fx_n < 0))
        throw new Error(`Expected one braking force at ${load_n} N and -${skid}% slip`);
      return matches[0].fx_n;
    };
    for (let skid = 1; skid <= 25; ++skid) {
      const x = -skid * b;
      reference.push(d * Math.sin(c * Math.atan(x - e * (x - Math.atan(x)))) + sv);
      simulated.push(brakingForce(skid));
    }
    const reference_peak = Math.min(...reference), simulated_peak = Math.min(...simulated);
    return {
      load_n,
      reference: { peak_mu: -reference_peak / load_n,
        peak_slip_pct: -(reference.indexOf(reference_peak) + 1), fx_at_minus_25_pct_n: reference.at(-1) },
      simulated: { peak_mu: -simulated_peak / load_n,
        peak_slip_pct: -(simulated.indexOf(simulated_peak) + 1), fx_at_minus_25_pct_n: simulated.at(-1),
        locked_mu: -brakingForce(100) / load_n, locked_to_peak: brakingForce(100) / simulated_peak },
      shape_rmse: rms(simulated.map((fx, i) => fx / simulated_peak - reference[i] / reference_peak)),
    };
  }
  return {
    source: "https://catalogimages.wiley.com/images/db/pdf/0471354619.pdf#page=59",
    description: "Wong Table 1.6 passenger tire fit. Each curve normalized by its own sampled peak over -1% to -25% slip. Different tire constructions.",
    samples: [compare_load(4000, 0.171, 1.69, 4236, 0.619, 70.6),
              compare_load(6000, 0.210, 1.67, 6090, 0.686, 80.1)],
  };
}

function compare_sliding(rows, test, load, pressure, skid, speeds, peaks, forces) {
  const samples = speeds.map((speed_kmh, i) => {
    const sweep = rows.filter(r => r.test === test && Math.abs(r.load_n - load) < 0.01 &&
      r.pressure_kpa === pressure && r.speed_kmh === speed_kmh);
    if (sweep.length !== 100 || !sweep.every((r, i) => r.skid_pct === i + 1 && r.fx_n < 0 && r.constant_fx_n < 0))
      throw new Error(`Expected a full ${test} braking sweep at ${speed_kmh} km/h`);
    const peak = -Math.min(...sweep.map(r => r.fx_n));
    const sample = sweep[skid - 1];
    return { speed_kmh, reference_ratio: forces[i] / peaks[i], simulated_ratio: -sample.fx_n / peak,
      constant_ratio: sample.constant_fx_n / Math.min(...sweep.map(r => r.constant_fx_n)) };
  });
  return { skid_pct: skid, samples,
    ratio_rmse: rms(samples.map(s => s.simulated_ratio - s.reference_ratio)),
    constant_ratio_rmse: rms(samples.map(s => s.constant_ratio - s.reference_ratio)),
    reference_change: samples.at(-1).reference_ratio - samples[0].reference_ratio,
    simulated_change: samples.at(-1).simulated_ratio - samples[0].simulated_ratio };
}

// NHTSA DOT HS 811 154, Tables 8 and 24. Raw traction numbers are
// 100 * mu. Keep the E501-normalized columns out of the force ratio.
function compare_nhtsa_lockup(proxy) {
  function measurement(tire, peak, locked, concrete_peak, concrete_locked) {
    return { tire, peak_mu: peak / 100, locked_mu: locked / 100,
      reference_ratio: locked / peak, concrete_ratio: concrete_locked / concrete_peak };
  }
  const samples = [
    measurement("Bridgestone Potenza RE750 (summer)", 103.90, 56.33, 108.18, 71.95),
    measurement("Bridgestone Potenza RE92 OWL (all-season)", 94.77, 60.73, 101.12, 74.43),
    measurement("Bridgestone Blizzak REVO1 (winter)", 93.83, 77.65, 96.45, 86.63),
  ];
  return {
    source: "https://downloads.regulations.gov/NHTSA-2008-0121-0035/attachment_1.pdf#page=68",
    description: "Dry asphalt locked/peak at 40 mph for three 225/60 R16 tires. The same 195/55 R15 trailer simulation approximates all three. Concrete ratios are measured context only.",
    speed_kmh: proxy.speed_kmh, simulated_ratio: proxy.simulated_ratio, constant_ratio: proxy.constant_ratio,
    ratio_rmse: rms(samples.map(s => proxy.simulated_ratio - s.reference_ratio)),
    constant_ratio_rmse: rms(samples.map(s => proxy.constant_ratio - s.reference_ratio)),
    samples,
  };
}

function compare_lockup(rows) {
  // PPR496 Figs. 6–9. Each speed uses its own measured peak and lock
  // coefficients, including the peak increase on hot rolled asphalt.
  const trailer = (peak, locked) => compare_sliding(rows, "trailer", 494 * 9.80665, 210, 100, [32, 64, 100], peak, locked);
  const calibration = trailer([0.934, 0.979, 1.117], [0.764, 0.740, 0.754]);
  return {
    source: "https://www.trl.co.uk/uploads/trl/documents/PPR496.pdf#page=16",
    description: "Locked force divided by peak braking force. Approximate P6 averages at 494 kg per wheel, 210 kPa. Same tire across surfaces. The brush matches dimensions, load and pressure only.",
    calibration: { surface: "Dry hot rolled asphalt", ...calibration },
    held_out_surface: { surface: "Dry stone mastic asphalt", ...trailer([1.130, 1.156, 1.097], [0.837, 0.762, 0.650]) },
    nhtsa_asphalt: compare_nhtsa_lockup(calibration.samples.find(s => s.speed_kmh === 64)),
    // Use 90% slip where all three traces are still visible. Approximate
    // forces in kN. Compare the trend as well as the absolute ratios.
    near_lock: {
      source: "https://pure.tue.nl/ws/files/72688199/598150.pdf#page=46",
      description: "de Hoogh Fig. 4.16. Force at 90% braking slip divided by peak. Approximate 165/65 R15 measurement, brand inconsistent between caption and Table 4.1.",
      ...compare_sliding(rows, "near_lock", 6000, 250, 90, [30, 60, 90], [6.65, 6.25, 6.15], [4.40, 4.47, 4.68]),
    },
  };
}

export async function compare_tire_bench(directory) {
  const read = async file => parse_csv(await fs.readFile(path.join(directory, file), "utf8"));
  const braking = compare_braking(await read("reference_tire_sweep.csv"));
  return {
    description: "Shared brush law, independent of the selected vehicle. Reference 205/55 R17 at 2.4 bar, trailer 195/55 R15 at 2.1 bar.",
    ...compare_lateral(await read("lateral_speed.csv")),
    braking, lockup: compare_lockup(await read("longitudinal_speed.csv")),
  };
}
