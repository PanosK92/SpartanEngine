import { parse_csv } from "./validation_csv.mjs";

// Sixth-order Butterworth in both directions. Compensate the cutoff
// for two passes. The rig records straight running and a recovery tail
// so the endpoints lie outside the time windows being measured.
function lowpass(values, hz, cutoff) {
  const k = Math.tan(Math.PI * cutoff / hz) / (Math.SQRT2 - 1) ** (1 / 12);
  for (let pass = 0; pass < 2; ++pass) {
    for (let stage = 0; stage < 3; ++stage) {
      const damping = 2 * k * Math.sin((2 * stage + 1) * Math.PI / 12);
      const a = 1 + damping + k * k;
      let x1 = values[0], x2 = x1, y1 = x1, y2 = x1;
      for (let i = 0; i < values.length; ++i) {
        const x = values[i];
        const y = (k * k * (x + 2 * x1 + x2) + 2 * (1 - k * k) * y1 - (1 - damping + k * k) * y2) / a;
        x2 = x1; x1 = x; y2 = y1; y1 = y;
        values[i] = y;
      }
    }
    values.reverse();
  }
  return values;
}

function measure(direction, rows) {
  const sign = direction === "right" ? 1 : -1;
  const missing = reason => ({ direction, reason });
  if (!rows.length) return missing("Entry speed not reached");
  const time = rows.map(r => r.time_s);
  const hz = (rows.length - 1) / (time.at(-1) - time[0]);
  if (!(hz > 99 && time[0] <= -1.2 && time.at(-1) >= 4.3) ||
      time.some((t, i) => i && Math.abs((t - time[i - 1]) * hz - 1) > 0.02))
    throw new Error("Expected a complete, uniformly sampled handwheel trace");
  const zero = rows.filter(r => r.time_s >= -1.2 && r.time_s < -0.2);
  function channel(name, cutoff) {
    const offset = zero.reduce((sum, r) => sum + r[name], 0) / zero.length;
    return lowpass(rows.map(r => sign * (r[name] - offset)), hz, cutoff);
  }
  const angle = channel("handwheel_deg", 10);
  const yaw = channel("yaw_rad_s", 6);
  const at = (data, t) => {
    const i = time.findIndex(x => x >= t);
    if (i <= 0) throw new Error("Event outside handwheel trace");
    return data[i - 1] + (data[i] - data[i - 1]) * (t - time[i - 1]) / (time[i] - time[i - 1]);
  };
  function crossing(after, threshold, polarity) {
    const i = angle.findIndex((a, j) => j > 0 && time[j] > after &&
      polarity * (a - threshold) >= 0 && polarity * (angle[j - 1] - threshold) < 0);
    if (i < 0) return null;
    return time[i - 1] + (time[i] - time[i - 1]) * (threshold - angle[i - 1]) / (angle[i] - angle[i - 1]);
  }
  const begin = crossing(-0.1, 5, 1);
  const reversal = crossing(0.4, 0, -1);
  const end = crossing(1.55, 0, 1);
  if (begin === null || reversal === null || end === null || !(begin < reversal && reversal < end && end < 2.5))
    return missing("No complete steering reversal and return to zero");
  const peak = yaw.findIndex((y, i) => time[i] > reversal && time[i] < end && y < -0.01 &&
    y < yaw[i - 1] && y <= yaw[i + 1]);
  if (peak < 0) return missing("No distinct opposite yaw peak");
  const displacement = rows.map(r => sign * r.lateral_m);
  const entry = at(rows.map(r => r.speed_kmh), begin);
  let heading = 0, peakSlip = 0;
  for (let i = 1; i < rows.length; ++i) {
    if (time[i] < begin) continue;
    heading += 0.5 * (yaw[i - 1] + yaw[i]) * (time[i] - time[i - 1]);
    peakSlip = Math.max(peakSlip, Math.abs(rows[i].body_slip_deg));
  }
  return { direction, entry_kmh: entry, entry_in_range: Math.abs(entry - 80) <= 2,
    heading_change_deg: sign * heading * 180 / Math.PI, peak_body_slip_deg: peakSlip,
    stability_request_s: rows.filter(r => r.time_s >= begin && r.active).length / hz,
    begin_s: begin, end_s: end, peak_handwheel_deg: Math.max(...angle.map(Math.abs)),
    opposite_peak_rad_s: -yaw[peak], lateral_1_07s_m: at(displacement, begin + 1.07) - at(displacement, begin),
    residual_1s: Math.abs(at(yaw, end + 1) / yaw[peak]), residual_1_75s: Math.abs(at(yaw, end + 1.75) / yaw[peak]) };
}

export function compare_handwheel_dwell(csv, reference) {
  const rows = parse_csv(csv, true);
  if (rows.some(r => !["left", "right"].includes(r.direction) ||
      ![0, 1].includes(r.yaw_control) || ![0, 1].includes(r.matches_preset) ||
      ![r.handwheel_deg, r.speed_kmh, r.yaw_rad_s, r.lateral_m, r.body_slip_deg, r.active].every(Number.isFinite)))
    throw new Error("Unexpected handwheel trace columns or direction");
  return {
    protocol: "https://cdn.euroncap.com/cars/assets/euro_ncap_esc_testing_protocol_v12_8959452fa7.pdf",
    description: "Paired 270 degree inputs with yaw control off and on. Fixed amplitude and approach. Published results are context only.",
    reference: reference?.handwheel_dwell ?? null,
    runs: [0, 1].flatMap(control => ["right", "left"].map(direction => {
      const samples = rows.filter(r => r.direction === direction && r.yaw_control === control);
      return { yaw_control: Boolean(control), matches_preset: samples.length ? Boolean(samples[0].matches_preset) : null,
        ...measure(direction, samples) };
    })),
  };
}
