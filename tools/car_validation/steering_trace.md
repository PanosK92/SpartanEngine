# Mazda Roadster steering replay

Spartan followed the measured yaw rate more closely than the two other simulators in this turn. It lost too little speed and rolled too little. Three repeats of one maneuver on one car cannot establish a general ranking.

## Reproduce the test

From the repository root, use a new output directory and the local production catalogue. The first run uses the unmodified 2.0 MX-5. The other two runs match the comparison cars' masses and physics rates.

```powershell
$run = Join-Path $env:TEMP ([guid]::NewGuid().ToString())
pwsh -File tools/car_validation/build.ps1 -OutputDirectory "$run/build"
$exe = "$run/build/car_validation.exe"
$cars = 'binaries/project/game_resources/cars'
$car = 'mazda_mx5_nd_2_0'
$trace = 'tools/car_validation/mazda_turn.csv'
& $exe $cars "$run/stock" 200 20 $car --turn $trace 54 3
"$car 1077 200 200" | Set-Content -Encoding ascii "$run/svj.txt"
& $exe $cars "$run/a" 500 20 $car --turn $trace 54 3 --setup "$run/svj.txt"
"$car 1062 0 0" | Set-Content -Encoding ascii "$run/dynamics.txt"
& $exe $cars "$run/b" 100 20 $car --turn $trace 54 3 --setup "$run/dynamics.txt"
node tools/car_validation/compare_turn.mjs --json "$run/stock/steering_trace.csv"
```

Use the two [SVJSim and SVJ checkouts](road_load.md#reproduce-the-mx-5-comparison-with-svjsim) and set `$dynamics` to a separate checkout of [DynamicsLab at e2bae60](https://github.com/rohanadepu/DynamicsLab/tree/e2bae60ec1ae9c20bcf18477a29d585894271d17). The runners use local source files. The DynamicsLab runner was tested with Node 26.

```powershell
$env:PYTHONPATH = "$sim;$standard/svj-py"
$fixture = "$standard/svj-py/tests/fixtures/legacy_mazda_mx5.svj.json"
python -B tools/car_validation/compare_svj.py --turn "$run/svj.csv" $fixture
node tools/car_validation/compare_dynamics.mjs $dynamics "$run/dynamics.csv"
node tools/car_validation/compare_turn.mjs "$run/a/steering_trace.csv" "$run/svj.csv"
node tools/car_validation/compare_turn.mjs "$run/b/steering_trace.csv" "$run/dynamics.csv"
```

## What the comparison measures

[Mazda Technical Review 39 (2022), §4.2, Fig. 11](https://www.mazda.com/content/dam/mazda/corporate/mazda-com/ja/pdf/innovation/monozukuri/technology/tech-review/2022/2022_no031.pdf#page=5) shows three measured U-turns with Kinematic Posture Control off. The [data](mazda_turn.csv) contain 241 samples per run at 20 Hz. The measured peak yaw rates were 26.82–27.03°/s, peak roll 3.427–3.448°, integrated yaw 181.29–182.07°. Mazda lists 990 kg and a 2.310 m wheelbase for the test vehicle in Table 1. Actual loaded mass, tire condition, throttle opening and gear for these traces are uncertain. KPC off does not imply every stability system was off.

Only run number, time and handwheel angle drive the replay. Replacing all measured response columns with zeros produced byte-identical Spartan traces. Each simulator establishes 54 km/h in third and holds its own balancing throttle. Steering rises to the first command over 0.5 s before the recorded window, then follows linear interpolation with no path or yaw correction. DynamicsLab accepts road-wheel steering, so the runner uses [Mazda's 15.5 to 1 overall ratio](https://www.mazdausa.com/siteassets/pdf/owners-optimized/2019/mx-5-miata-st/2019_mazda_mx5_features_specs.pdf#page=3). The models retain their own gearing, tire laws, steering geometry and weight distribution. The 1,077 kg pair uses 200 kPa. DynamicsLab has no inflation or roll model.

The scorer verifies all three commands, times, gear, fixed throttle and mass. It resamples each trace on the recorded clock without shifting peaks. Entries below are means of three separate run RMSEs, except the final column, which averages absolute differences between trapezoidal yaw integrals. Unwind covers 7–12 s. The driver still holds steering at the end. This measures steering return during a corner and cannot validate recovery after a spin.

| Model and setup | Speed (km/h) | Yaw (°/s) | Unwind yaw (°/s) | Roll (°) | Lateral (g) | 50 ms lateral (g) | Integrated yaw (°) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Spartan stock, 1,060 kg, 200 Hz | 1.657 | 0.465 | 0.186 | 1.377 | 0.029 | 0.029 | 4.13 |
| Spartan, 1,077 kg, 500 Hz | 1.539 | 0.479 | 0.230 | 1.351 | 0.116 | 0.029 | 3.93 |
| SVJSim, 1,077 kg, 500 Hz | 0.443 | 1.391 | 1.065 | 0.459 | 0.058 | 0.058 | 13.99 |
| Spartan, 1,062 kg, 100 Hz | 1.660 | 0.544 | 0.209 | 1.374 | 0.029 | 0.029 | 5.05 |
| DynamicsLab, 1,062 kg, 100 Hz | 1.444 | 2.539 | 1.873 | — | 0.069 | 0.069 | 27.02 |

Spartan uses vertical-axis angular speed and the horizontal lateral component of the chassis velocity change. SVJSim reports body-axis channels. Sensor orientation and filtering in the test vehicle are uncertain. The 50 ms column integrates the native lateral signal and the measured curve over each complete sample interval, then compares the averages. At 1,077 kg Spartan's raw lateral RMSE was 0.031 g at 200 Hz and 0.116 g at 500 Hz. Its peak error at 500 Hz was 0.430 g. The smoother interval averages mask those fluctuations. Keep both metrics. Pitch and heave are context only. Mazda used four height gauges, while Spartan records chassis-origin height change.

For a mass sensitivity check use `"$car 990 200 200"` in the first setup file and add `--turn-mass 990` to the SVJSim call. Choose new output paths for both runs. At 500 Hz the yaw RMSEs were 0.459 and 1.473°/s, roll RMSEs 1.384 and 0.598°, speed RMSEs 1.389 and 0.343 km/h respectively. With the stock Spartan preset at 200 Hz, fourth gear instead of third gave 0.450°/s yaw RMSE and 1.376° roll RMSE.

## Test the suspension inputs

The default car assigns 2.3/2.2 Hz to the front/rear springs and 12,700/11,400 N/m to the anti-roll bars. At 1,060 kg this implies about 47.9/42.8 kN/m wheel rates. [AutoExe's table](https://www.autoexe.co.jp/?page_id=4429) gives production ND5RC spring rates of 22.1/11.6 N/mm in parentheses on the MND7000A line. [HKS, ND5RC, English p. 17](https://www.hks-power.co.jp/product_search/product/download/4154/ja_en/80230-AZ003A.pdf#page=36) gives lever ratios of 1.40/1.10. Dividing coil stiffness by squared leverage gives about 11.28/9.59 kN/m. These inputs approximate the lighter Japanese variant. They do not establish the rates of a US 2.0 Club.

Use `sqrt(wheel_rate / supported_corner_mass) / (2π)` for each frequency. Here the supported masses in kg are one quarter of total mass less 35.8333 front and 41.1 rear, per `supported_corner_mass`. Changing frequency at constant damping ratio also changes damping. Recompute frequency when changing mass to preserve physical wheel stiffness.

The bar inputs are estimates. [Cusco's stock bar dimensions and stiffness ratios](https://www.cusco.co.jp/products/i/cusco_coiloverkit/99_nd5rc.html) imply torsional section moments near 1.48×10⁻⁸ m⁴ front and 1.44×10⁻⁹ m⁴ rear, assuming the 11 mm rear bar is fitted. With [Fat Cat Motorsports geometry](https://www.fatcatmotorsports.com/FCM_Ride_Harmony_ND_Mazda_Miata_Online/FCM_Ride_Harmony_ND_Mazda_Miata_Online.htm), use `G J / length × (pickup ratio / arm)²` for force per left-right displacement. The inputs are G = 79 GPa, lengths 0.900/0.815 m, arms 0.242/0.150 m, ratios 0.567/0.502. Ignoring arm and bushing compliance gives about 7,100/1,560 N/m.

```powershell
"$car 990 0 0" | Set-Content -Encoding ascii "$run/light.txt"
& $exe $cars "$run/light" 200 20 $car --turn $trace 54 3 --setup "$run/light.txt"
& $exe $cars "$run/rates" 200 20 $car --turn $trace 54 3 --suspension 1.16161443 1.08467991 7100 1560 --setup "$run/light.txt"
node tools/car_validation/compare_turn.mjs "$run/light/steering_trace.csv" "$run/rates/steering_trace.csv"
```

| 990 kg, 200 Hz, 230 kPa | Yaw RMSE (°/s) | Roll RMSE (°) | Speed RMSE (km/h) |
| --- | ---: | ---: | ---: |
| Preset frequencies and bars | 0.448 | 1.402 | 1.588 |
| Estimated bars only | 0.548 | 1.231 | 1.571 |
| Derived frequencies only | 0.605 | 0.835 | 1.816 |
| Both | 1.060 | 0.234 | 1.814 |

The roll improvement comes with larger yaw and speed errors. The overrides apply only to a test copy. Avoid using this one trace to select production suspension or grip.

## Reconstruct the reference

The source PDF SHA-256 is `a7962ed886fe176baec99252c9637fce2b38764ae46ac1be8a6e00179381213e`. In PyMuPDF 1.27.2.3 use `g = doc[4].get_drawings()`. For each run 1–3 and sample j = 0, 10, …, 2400, read `g[first + run - 1]["items"][j][1].y` on the black paths. Map that y value linearly between the bottom and top grid paths' `rect.y0` at the listed limits. The sample index times 0.005 s matches the plot within 0.224 ms.

| Channel | First | Bottom | Top | Limits | Decimals | Approximate half stroke |
| --- | ---: | ---: | ---: | --- | ---: | ---: |
| Handwheel | 55 | 9 | 12 | 0–90 | 2 | 0.33° |
| Speed | 112 | 66 | 69 | 0–60 | 2 | 0.22 km/h |
| Yaw rate | 229 | 184 | 187 | 0–30 | 2 | 0.11°/s |
| Lateral | 173 | 123 | 127 | 0–0.8 | 4 | 0.003 g |
| Roll | 337 | 288 | 292 | 0–4 | 3 | 0.015° |
| Pitch | 393 | 348 | 351 | −0.1–0.2 | 4 | 0.0011° |
| Heave | 458 | 404 | 409 | −2–8 | 3 | 0.037 mm |

Half the plotted line width corresponds to about 9 ms horizontally. These estimates describe reading precision alone. They exclude sensor accuracy and differences between cars.
