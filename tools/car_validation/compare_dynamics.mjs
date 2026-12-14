// Replay Mazda's measured handwheel angles through DynamicsLab's stock MX-5.
// Node 22.18+ imports its two TypeScript modules without a package install.
import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { existsSync } from "node:fs";
import { readFile, writeFile } from "node:fs/promises";
import { resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { parse_csv } from "../mcp/spartan_engine/validation_csv.mjs";

const [root, output] = process.argv.slice(2);
if (process.argv.length !== 4)
  throw new Error("Usage: node tools/car_validation/compare_dynamics.mjs path/to/DynamicsLab output.csv");

const commit = "e2bae60ec1ae9c20bcf18477a29d585894271d17";
if (existsSync(resolve(root, ".git")) &&
    execFileSync("git", ["-C", root, "rev-parse", "HEAD"], { encoding: "utf8" }).trim() !== commit)
  throw new Error("Expected rohanadepu/DynamicsLab at " + commit);

// Check the actual files too, including for source archives without Git metadata.
async function load(name, hash) {
  const file = resolve(root, "src/physics", name);
  const source = (await readFile(file, "utf8")).replaceAll("\r\n", "\n");
  if (createHash("sha256").update(source).digest("hex") !== hash)
    throw new Error("Expected unmodified " + name + " from rohanadepu/DynamicsLab at " + commit);
  return import(pathToFileURL(file).href);
}
const { spawn, step, DT, G } = await load("model.ts", "359585a97a04145d5986fb135ed633dd62a234a7177c1b386981669196ffa85b");
const { presets } = await load("presets.ts", "b6a32ff7f6840d3d0056d850db31d591929f267899594d7c6504c242842b59ce");
const vehicle = presets.find(p => p.id === "miata").vehicle;
const data = parse_csv(await readFile(new URL("./mazda_turn.csv", import.meta.url), "utf8"));
if (data.length !== 3 * 241 || data.some((r, i) => r.run !== String(1 + Math.floor(i / 241)) ||
    r.time_s !== (i % 241) / 20 || !Number.isFinite(r.handwheel_deg)))
  throw new Error("Expected three complete 20 Hz Mazda steering traces");

const degrees = 180 / Math.PI;
const start = spawn({ x: 0, y: 0, yaw: 0 }, 15, 2); // 54 km/h, zero-based third gear
function advance(car, throttle, handwheel) {
  // The model expects a central road-wheel angle in radians. Mazda quotes 15.5:1.
  const steer = handwheel / 15.5 / degrees;
  return step(vehicle, car, { throttle, brake: 0, manual: true, steer }, [1, 1, 1, 1]);
}

// Balance resistance on the straight. Keep this pedal position through every turn.
let low = 0, high = 1;
for (let i = 0; i < 55; ++i) {
  const gas = (low + high) / 2;
  if (advance(start, gas, 0).ax < 0) low = gas;
  else high = gas;
}
const throttle = (low + high) / 2;
if (!(Math.abs(advance(start, throttle, 0).ax) < 1e-8)) throw new Error("Could not hold entry speed");

// No roll state in this planar model. Sample velocity and yaw before the step
// together with the lateral acceleration computed for that same state.
const csv = ["run,time_s,handwheel_deg,speed_kmh,yaw_deg_s,lateral_g,gear,throttle,mass_kg"];
const lead = Math.round(0.5 / DT), stride = Math.round(0.05 / DT);
for (const run of [1, 2, 3]) {
  const angles = data.filter(r => Number(r.run) === run).map(r => r.handwheel_deg);
  let car = start;
  for (let i = -lead; i <= (angles.length - 1) * stride; ++i) {
    const j = Math.min(angles.length - 2, Math.floor(i / stride));
    const handwheel = i < 0 ? angles[0] * (i + lead) / lead :
      angles[j] + (angles[j + 1] - angles[j]) * (i / stride - j);
    const frame = advance(car, throttle, handwheel);
    if (frame.car.gear !== 2 || !(Math.abs(frame.car.steering * 15.5 * degrees - handwheel) < 1e-6))
      throw new Error("Gear changed or steering rate exceeded");
    if (i >= 0) {
      const row = [run, i / (20 * stride), handwheel, Math.hypot(car.u, car.v) * 3.6,
        car.yawRate * degrees, frame.ay / G, car.gear + 1, throttle, vehicle.mass];
      if (!row.every(Number.isFinite)) throw new Error("Non-finite simulation output");
      csv.push(row.join(","));
    }
    car = frame.car;
  }
}
await writeFile(output, csv.join("\n") + "\n", { flag: "wx" });
