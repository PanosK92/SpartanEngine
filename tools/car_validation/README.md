# Vehicle validation

Run `vehicle_validate` through the engine bridge on Windows with MSVC, the x64 PhysX libraries and the local car catalogue. It builds a standalone executable in a temporary directory, runs the registered driveable presets and returns a path to `summary.csv` and `report.json`. Traffic-only models are excluded. Default settings are 200 Hz and 20 Â°C initial tire temperature.

For full telemetry on one car, pass the optional `car` file stem to `vehicle_validate` or run these commands from the repository root. The optional final argument is the car file stem. Use a fresh output directory per run.

```powershell
$run = Join-Path $env:TEMP ([guid]::NewGuid().ToString())
pwsh -File tools/car_validation/build.ps1 -OutputDirectory "$run/build"
& "$run/build/car_validation.exe" binaries/project/game_resources/cars "$run/results" 200 20 rubra
```

## Reading the measurements

Each maneuver starts with a fresh production suspension and drivetrain on a horizontal plane. The rig uses the engine's TGS and CCD configuration, the fallback chassis box, dry asphalt, still air and 20 Â°C air and road temperatures. The car settles for one second. Preset brake and traction aids stay enabled where fitted. Results can differ from a loaded game world with imported collision hulls, weather and other actors.

- **Straight line.** Full pedal from idle with automatic shifting and no rollout. Crossing times use linear interpolation. At 130 km/h, lift for half a second in gear, then apply full brake. Integrate horizontal speed between downward crossings of 70 mph or 100 km/h and 0.1 km/h. Slower cars brake after 40 seconds without the lift measurement. The peak output columns use the simulation's steady full-load engine sweep. They exclude electric assistance.
- **Cornering.** A feedback driver requests a 45.72 m radius while increasing speed from 15 m/s by 0.65 m/s each second. Each direction reports the largest one-second mean speed times change of velocity heading per second, in g, among windows within 5% of radius. Transient grip, gear shifts and driver tracking affect this estimate. Compare cautiously with a full 300 ft skidpad lap. Check left and right separately.
- **Recovery.** Start near 80 km/h, release the throttle and request a 0.7 Hz sine with a 0.5 s hold at the second peak. Use 0.10 rad nominal steer after inverting the steering curve. Speed-sensitive steering assistance is disabled. The production rack and rate limit stay active. The residuals divide absolute yaw rate 1.00 and 1.75 s after command completion by the magnitude of the largest opposite yaw rate during reversal. Values above one indicate continuing rotation faster than the measured reversal peak.
- **Countersteer.** Single-car runs repeat the reversal. After 200 ms at neutral a feedback driver requests body slip angle minus 0.08 s times yaw rate, limited to 0.35 rad and 1 rad/s. This adds a steering input only. Compare `catch_*` columns with the neutral run. See [telemetry](telemetry.md) for traces.

The reversal borrows timing from [FMVSS 126, sections S5.2 and S7.9](https://www.law.cornell.edu/cfr/text/49/571.126). Its 0.35 and 0.20 residual limits can flag traces for review. This simplified test uses a fixed amplitude, a single direction, automatic gears and a different peak estimator. It cannot establish compliance.

## Reference data

[references.json](references.json) stores original test units, vehicle variants, limitations and a link to each instrumented road test. The report subtracts the reference from the simulation, converting feet to meters using 0.3048. Negative braking differences mean shorter stops. Inspect tire fitment, curb versus dry mass, launch technique, ABS and temperature before changing grip. A single tire multiplier can improve one metric while degrading another.

Missing measurements use -1 in the raw CSV. Missing reference comparisons are null. The completion flag means the rig obtained samples. No scores or tuning changes are inferred from that flag.
