# Road load and straight-line comparisons

## Neutral coastdown

Use separate temporary build directories for the current model and the previous speed-independent rolling resistance. Both runs use the same PhysX fixture and production car files.

```powershell
$run = Join-Path $env:TEMP ([guid]::NewGuid().ToString())
$cars = 'models/cars'
pwsh -File tools/car_validation/build.ps1 -OutputDirectory "$run/current"
pwsh -File tools/car_validation/build.ps1 -OutputDirectory "$run/constant" -ConstantRolling
foreach ($mode in 'current','constant') {
    & "$run/$mode/car_validation.exe" $cars "$run/$mode/results" 200 20 - 20 20 98210 0 0 0 --road-load
    if ($LASTEXITCODE) { throw "Coastdown failed for $mode" }
}
node tools/car_validation/compare.mjs "$run/current/results/road_load.csv" "$run/constant/results/road_load.csv"
node tools/car_validation/compare.mjs --json "$run/current/results/full_load.csv"
```

Replace `-` with a preset stem for one vehicle. Put `--road-load` before `--setup` or `--hulls`. It runs the two component tests only. A normal single-car run also writes both files under its own weather settings. The bridge reports the curves as `road_load` and `full_load`. Use `pressure_pa: 98210` in the bridge to match the example.

* After settling at rest, select neutral, set all bodies to 75 mph, and spin each wheel at its free rolling speed. Measure an unpowered, unbraked coast to 19 mph or 150 s. Each result covers ±1 mph around its centre. Force is the decrease in horizontal translational energy plus wheel spin energy divided by distance. It includes losses beyond the reported aerodynamic drag and tire rolling terms. Body rotation, vertical motion and internal shaft inertia are omitted from the energy estimate.
* [EPA test car lists](https://www.epa.gov/compliance-and-fuel-economy-data/data-cars-used-testing-fuel-economy) give target road load. For speed v in mph, the reference in newtons is `4.4482216152605 × (A + Bv + Cv²)`. [references.json](references.json) records source files, rows, identifiers, coefficients, and known differences in trim. The dynamometer inertia class in pounds is separate from vehicle mass. We use calm air, 20 °C and 98.21 kPa from [40 CFR 1066.305](https://www.law.cornell.edu/cfr/text/40/1066.305). This diagnostic omits the certification procedure's track, preparation and repeat requirements.
* Per-car MAE requires all six bands. The fleet averages cars equally and reports signed errors separately by speed. Missing bands reduce coverage. `without_proxies` excludes five comparisons with known differences in market, model year or gearbox. Remaining cars can still differ in load, equipment and tires.

### Rolling resistance experiment

[VDrift](https://github.com/VDrift/pacejka/blob/1a883b63c2a179daccc7ac3aa796823597d7676b/cartire.h) uses speed-dependent rolling resistance. Spartan keeps the preset as a low-speed intercept and adds the example [radial-tire speed terms, equation 13](https://x-engineer.org/rolling-resistance/), `5e-7 v + 2e-7 v²`. Here v is absolute tread rotation speed relative to the supporting surface in km/h. This approximates road speed in free rolling. The original comparison below used a 115 km/h cap. [Michelin, The tyre and rolling resistance, p. 84](https://docenti.ing.unipi.it/guiggiani-m/Michelin_Tire_Rolling_Resistance.pdf#page=86) describes how deformation and vibration increase losses above 100–120 km/h. [Continental drum curves in Reimpell et al., Fig. 2.31](https://api.ziyonet.uz/uploads/books/456901/5b68420907445.pdf?wOqxasTJdsVr_jyAGlU75=#page=134) show how the rise depends on speed rating. The current model extends the same polynomial to 210 km/h and bounds it above that speed. The bound and extension to slip are engineering choices. The coastdown bands stay below the original cap. A disabled rolling coefficient stays disabled. The same moment drives wheel deceleration, the pressure-centre shift and rolling work. The validation build switch preserves the old calculation.

The paired 200 Hz run used the fallback box chassis and the local presets. It predates the [inflation calibration](#inflation-and-rolling-resistance) below. A second run used published curb mass plus 300 lb as a payload sensitivity check. All figures below are mean absolute errors in newtons. The two test masses use the same references. These cars were used in model selection.

| Model | Preset, 11 cars | Preset, 6 closer matches | Added payload, 11 cars | Added payload, 6 closer matches |
| --- | ---: | ---: | ---: | ---: |
| Constant with speed | 49.02 | 41.11 | 36.23 | 22.87 |
| Scale the whole radial curve by the preset intercept | 37.33 | 24.07 | 33.43 | 22.63 |
| Relative T40 speed, pressure and load factors | 36.01 | 22.77 | 36.51 | 27.44 |
| Add radial speed terms to each preset | 39.21 | 26.46 | 32.97 | 21.02 |

The two middle rows were exploratory builds. The scaled variant multiplies the existing coefficient by `1 + 5e-5 v + 2e-5 v²`. The T40 experiment used [equation 15 and the 205/75 R15 example](https://x-engineer.org/rolling-resistance/) normalized at zero speed and nominal load and pressure. For a coefficient, subtract one from the force equation's load exponent. The additive version improved nine preset cars and worsened the Mustang and MINI. Omitting any one car still reduced mean error by 8.54 to 13.07 N. Under added payload the six closer matches improved less. These results do not isolate the tire from errors in drag or driveline losses.

### Effect on other maneuvers

Both variants completed the 26-car catalogue at 200 Hz with default atmosphere and unmodified masses and pressures. Run the two builds above with `200 20 -` and compare their `summary.csv` files. Use a fresh directory for each run. All entries are mean absolute errors.

| Test | Cars | Constant | Speed dependent |
| --- | ---: | ---: | ---: |
| Passing 30–50 mph (s) | 15 | 0.858 | 0.839 |
| Passing 50–70 mph (s) | 15 | 1.153 | 1.093 |
| Staged 0–60 mph (s) | 15 | 0.461 | 0.462 |
| Staged 60–100 mph (s) | 15 | 0.480 | 0.460 |
| Quarter mile (s) | 15 | 0.314 | 0.318 |
| Standing 1000 m (s) | 5 | 0.761 | 0.714 |
| Factory 0–100 km/h (s) | 15 | 0.546 | 0.554 |
| Repeated 70 mph stops (m) | 14 | 1.967 | 2.007 |
| Fresh 200 km/h stop (m) | 3 | 4.522 | 5.213 |
| Skidpad, both directions (g) | 14 | 0.0320 | 0.0313 |

All 15 cars improved at 50–70 mph, including four additions to the earlier development set. Those four went from 1.053 to 0.991 s. The same four worsened from 2.85 to 2.91 m in 70 mph braking. Most of the high-speed stop regression came from Rubra, already stopping too short. It undershot the 200 km/h test by 7.62 m, up from 5.58 m. The Evo IX is a separate MotorTrend comparison. Its 0–60 mph time went from 5.829 to 5.841 s versus 4.7 s measured.

### Inflation and rolling resistance

At fixed wheel load and speed, multiply the rolling coefficient by `(p / p_ref)^−0.4`. [Michelin, *The tyre and rolling resistance*, pp. 82–83](https://www.dimnp.unipi.it/guiggiani-m/Michelin_Tire_Rolling_Resistance.pdf#page=84) gives this exponent for average passenger tires. Its worked example uses **gauge** pressures of 1.1 and 2.1 bar and predicts a 29.5% increase. Spartan uses current gauge pressure after temperature, ambient pressure and damage, with `tire_pressure_optimal` as the reference. At that pressure the preset and speed correction are unchanged. Clamp the ratio to 1.1/2.1 through 3/2 to bound extrapolation, including at a puncture. These limits are modeling choices. The old `-ConstantRolling` path retains its historical linear multiplier.

Every validation run checks the worked example and a separate set of [Grover and Bordelon measurements](https://doi.org/10.4271/1999-01-0787) as tabulated in [op het Veld, Table D.1](https://pure.tue.nl/ws/files/46975582/674114-1.pdf#page=116). For the 195/70 R14 at 5360 N, divide the rolling force at 2 bar by the force at 3 bar for each speed. The four ratios are 41/35, 43/37, 46/39 and 59/48 at 5.6, 9.7, 15.3 and 30.6 m/s respectively. Compare to the ratio of `rolling_coefficient` at the same pressures with a 2.3 bar reference. The speed curve and base coefficient cancel.

| Pressure factor | Predicted ratio | RMS error, percentage points |
| --- | ---: | ---: |
| Previous linear `1 + 0.3 (1 − p / p_ref)` | 1.144 | 4.94 |
| Michelin exponent | 1.176 | 2.76 |

The 3 percentage point regression limit checks transfer to this tire. The previous model depends on the chosen reference pressure and at a 2.0 bar reference would score 2.75 points. The power law gives the same ratio across references within the bounds. The largest miss is at 30.6 m/s, where the measured ratio is 1.229. The model omits interactions with speed and construction. As a second scale check, dropping from 30 to 29 psi increases resistance by 1.37%, close to the [Transportation Research Board's estimate of 1.4% per psi over 24–36 psi](https://www.nationalacademies.org/read/11620/chapter/5). These checks concern relative rolling loss at fixed load. They do not establish absolute road load or tire-specific friction.

## Engine and transmission

`full_load.csv` samples net crank torque every 250 rpm from 1000 rpm to redline before transient boost or driveline effects. Gross maps are ineligible. For each published point compare absolute torque and the percentage of the corresponding peak in each curve. A missing RPM point invalidates that car's mean. On five published curves the mean absolute errors were 14.15 Nm and 3.93 percentage points. See the approximate chart reading uncertainties and market differences in [references.json](references.json). The F40 chassis dyno is shown separately because the setup and transient boost are uncertain.

The [US NSX specifications](https://acuranews.com/en-US/releases/1991-acura-nsx-specifications) and [Honda Japan](https://www.honda.co.jp/factbook/auto/NSX/19900913/ns90-036.html) both give a fifth ratio of 0.771. A local 1365 kg car had 0.858 with the same 4.062 final drive. Changing only fifth on a temporary copy moved 30–50 mph from 7.09 to 8.39 s and 50–70 mph from 6.40 to 7.63 s against [8.3 and 8.0 s measured](https://www.caranddriver.com/reviews/comparison-test/a28930414/2019-honda-civic-type-r-vs-1991-acura-nsx/). Inspect `overall_gear_difference_pct` before drawing conclusions about engine torque. These inputs are external to the engine.

An input sensitivity check replaced only the points between idle and peak torque on five temporary copies. Normalize the published readings by their own peak and multiply by the preset peak. Preserve the original idle, peak and higher points, omitting the NSX 1750 rpm reading to stay within 16 points. At preset mass and gearing, average 30–50 mph error grew from 1.11 to 1.97 s and 50–70 mph error from 1.45 to 1.63 s. More accurate engine curves can expose compensating errors in the rest of the powertrain. These changes were discarded.

## MotorTrend

Eleven instrumented tests, including the [Evo IX GSR](https://www.motortrend.com/reviews/mitsubishi-lancer-evolution-comparison) and [MX-5 Club](https://www.motortrend.com/news/mazda-mx-5-miata-2018-best-drivers-car-contender), have separate `mt_*` scores. [References](references.json) list the exact variants, sources, measured curb weights and differences from the presets. The current [MotorTrend method](https://www.motortrend.com/about-us/how-motortrend-tests-cars) informs the assumed start and stopping procedures. Historic tests may differ. Keep the original Car and Driver clock for that publication and the Pixel comparison.

```powershell
& "$run/current/car_validation.exe" $cars "$run/pass" 200 20 - --straight
node tools/car_validation/compare.mjs "$run/pass/straight.csv"
node tools/car_validation/compare.mjs --json "$run/pass/straight.csv"
```

A single staged pass records elapsed time from release, interpolating every 10 mph from 30 to 100 mph. The scorer subtracts the simulated time to one foot from each cumulative mark and the quarter mile. The 30–60 and 60–100 mph differences cancel rollout. Points on one curve share the same launch. In the JSON, `mt_elapsed_s_by_mph` and `mt_difference_s_by_mph` hold the extra marks, alongside the 60 and 100 mph fields. The grid stops at 100 km/h, so only 30, 40 and 50 mph are added there. Earlier summaries without the new columns still score on the original measures. Failed crossings are missing.

A fresh car makes five consecutive stops, applying full brake just above 63 mph and measuring from the descending 60 mph crossing to 0.1 km/h. The shortest distance is scored only if all five stops finish. Single-car runs write `crossing_stops.csv`. Trap speeds, figure-eight results and lateral acceleration from a different circle are context only.

Mean absolute errors with the revised launch clutch at 200 Hz and 20 °C are below. Each preset ran in its own process with catalogue mass and pressure. The groups follow the original development split. The four additional cars are the M3, Mustang, 720S and Evo IX. These labels describe prior usage and do not establish a blind test of every change. The data include different trims and test masses, and published times often resolve only tenths of a second.

| Test | Original 7 | Additional 4 | All 11 | Signed mean, all 11 |
| --- | ---: | ---: | ---: | ---: |
| 0–30 mph (s) | 0.180 | 0.290 | 0.220 | +0.219 |
| 30–60 mph (s) | 0.178 | 0.469 | 0.284 | +0.284 |
| 0–60 mph (s) | 0.357 | 0.759 | 0.503 | +0.503 |
| 60–100 mph (s) | 0.249 | 0.270 | 0.256 | −0.042 |
| 0–100 mph (s) | 0.287 | 0.942 | 0.525 | +0.461 |
| Quarter mile (s) | 0.253 | 0.540 | 0.358 | +0.303 |
| 60 mph stop (m) | 2.029 | 1.064 | 1.678 | +1.265 |

All 11 cars lost time from 30 to 60 mph. Choosing the quickest simulated 0–100 km/h trial from the launch grid reduced 0–30 error to 0.194 s and 30–60 error to 0.283 s. The Evo IX still lost about 0.68 s from 30 to 60 mph. Separate shifting, torque delivery and tire slip when investigating this segment.

## Staged clutch comparison

A driver can reduce clutch pressure when the engine bogs even if the car has no traction control. The older controller scaled that correction by TC authority. In the Delta, revs fell from about 3250 to 504 rpm. The revised controller uses the drop from release rpm and the slip between crank and gearbox input. Each factor rises from zero to one over one idle speed. The product eases pressure toward the torque the engine can supply while recovering speed. Recovery aims at the lowest of release rpm, peak torque rpm and half redline, bounded below by idle. The controller cannot increase clutch capacity, set crank speed directly or cut engine torque through TC when TC is disabled. Burnouts bypass this correction. [Kim and Choi](https://acl.kaist.ac.kr/wp-content/uploads/2021/10/2010_acc_kim.pdf) describe the engine torque balance and engagement tradeoff. The feedback rule is Spartan's approximation.

Build both variants and run one preset per process. Replace the single preset with the full catalogue and `-` for a quick fleet check. The table uses isolated runs at 200 Hz on the fallback chassis. Compare identical process layouts.

```powershell
$run = Join-Path $env:TEMP ([guid]::NewGuid().ToString())
$cars = 'models/cars'
$car = 'porsche_911_gt3'
pwsh -File tools/car_validation/build.ps1 -OutputDirectory "$run/current"
pwsh -File tools/car_validation/build.ps1 -OutputDirectory "$run/previous" -LegacyLaunchClutch
foreach ($mode in 'current','previous') {
    $exe = "$run/$mode/car_validation.exe"
    & $exe "$cars/$car" "$run/$mode/pass" 200 20 $car --straight
    & $exe "$cars/$car" "$run/$mode/grid" 200 20 $car --launch-grid
}
node tools/car_validation/compare.mjs "$run/current/pass/straight.csv" "$run/previous/pass/straight.csv"
node tools/car_validation/compare.mjs "$run/current/grid/launch_grid.csv" "$run/previous/grid/launch_grid.csv"
```

Mean absolute errors in seconds, with preset masses and pressures. The last column gives the range of changes in mean absolute error when omitting each car in turn. A negative change is an improvement. Multiple tests can use the same car.

| Test | Cars | Previous | Revised | Omit one, revised minus previous |
| --- | ---: | ---: | ---: | ---: |
| Standing 0–100 km/h | 11 | 0.7341 | 0.6635 | −0.0791 to −0.0172 |
| Standing 400 m | 9 | 0.7056 | 0.6260 | −0.0900 to −0.0212 |
| Standing 1000 m | 10 | 0.9894 | 0.9159 | −0.0820 to −0.0196 |
| MotorTrend 0–60 mph | 11 | 0.5133 | 0.5031 | −0.0112 to −0.0014 |
| MotorTrend 30–60 mph | 11 | 0.2848 | 0.2839 | −0.0011 to +0.0001 |
| Car and Driver 0–60 mph | 15 | 0.4626 | 0.4608 | −0.0019 to −0.0009 |

Five standing 0–100 km/h errors fell, five rose and one stayed unchanged. The largest regression was 0.014 s on the Peugeot 205. The Delta (9.07 to 8.47 s versus 6.1) and Jimny (14.57 to 14.40 s versus 12.2) account for most of the gain. The 15 factory comparisons barely changed (0.5591 to 0.5590 s). The MotorTrend 60–100 mph error rose from 0.2555 to 0.2565 s. All 26 cars reached 60 mph and completed the five stops. The Jimny and Maverick missed 100 mph within 40 s in both builds. The Evo IX, Delta and Jimny had identical non-launch results in the full fixture, including skidpad, braking and recovery.

Across 156 paired starts at 200 Hz, median clutch dissipation to 30 mph rose from 36.5 to 43.0 kJ. The maximum stayed at 188.6 kJ. In the standard start the Delta rose from 12.1 to 38.9 kJ and the Evo IX from 15.7 to 47.0 kJ. Their minimum crank speeds rose to 1640 and 2429 rpm. Actual clutch temperatures and durability remain unverified. Holding release rpm more aggressively raised dissipation to roughly 65 and 75 kJ and was rejected. Repeating the six launches at 100 and 400 Hz on these two cars, the Jimny, Huracán, MX-5, Cayman and 205 gave 84 additional paired runs. The standard Delta gain ranged from 0.61 to 0.63 s across the three rates.

### Independent checks and limitations

[Quattroruote's Delta](https://www.quattroruote.it/prove/premium/2022/lancia_delta_hf_integrale_16_valvole_rally_campione_del_mondo_prova_quattroruote.html) had optional ABS. Its stops stay outside the score. With the reported 1442 kg, 13.5 °C air and 102400 Pa, 0–100 km/h changed from 9.63 to 8.97 s. To repeat, put `lancia_delta_hf_integrale_evo 1442 0 0` in a setup file and append `13.5 20 102400 0 0 0 --straight --setup FILE` after the car identifier. The test keeps calm air, 20 °C road and stock shift settings. The [Jimny](https://www.quattroruote.it/prove/2018/suzuki_la_prova_su_strada_della_jimny_1_5.html) stopped in 47.15 m from 100 km/h against 51.6 m measured. Tire and drive mode differences matter. The [Panda](https://www.quattroruote.it/prove/2007/cittadine_poco_urbane_fiat_panda_1_4_100_hp_e_citro%C3%ABn_c2_1_6_vts.html) and [E30 M3](https://www.quattroruote.it/news/qstories/2022/05/20/bmw_m_timeline.html) have separate magazine and manufacturer targets.

The [Huracán](https://www.quattroruote.it/prove/2014/lamborghini_hurac_n_la_prova_della_lamborghini_hurac_n.html) and [AE86](https://www.curbsideclassic.com/vintage-reviews/1980s-vintage-reviews/asian-brands-1980s-vintage-reviews/vintage-review-1984-toyota-corolla-gt-ae86-uk/) road tests were added after selecting the controller. Both presets had already run. Changes in their 0–100 km/h times were smaller than 0.02 s. The Huracán stopped in 35.55 m against 35.8 m. Motor's AE86 standing quarter uses 402.336 m and elapsed time from rest. Its 60 mph and quarter-mile errors stay separate from rollout-corrected results. With 6 °C air, 98200 Pa, 20 °C road and calm wind, setting both axles to 179.3 or 206.8 kPa changed the simulated quarter by just 0.011 s. The actual test reported strong wind.

### Shift experiments

The [MX-5](https://www.caranddriver.com/reviews/a22678665/2019-mazda-mx-5-miata-engine-more-power/) and [Cayman GT4](https://www.caranddriver.com/reviews/a32417763/2020-porsche-718-cayman-gt4-by-the-numbers/) tests each report one upshift through 60 mph. Spartan selects third around 59 mph in the MX-5 and reaches 60 in second in the Cayman. No shift thresholds were changed.

On the original seven MotorTrend cars, starting automated manual clutch take-up halfway through a shift, inspired by [VDrift](https://github.com/VDrift/vdrift/blob/master/src/physics/cardynamics.cpp#L1532-L1591), reduced 30–60 mph error from 0.1795 to 0.1554 s but increased 60–100 error from 0.2487 to 0.2995 s. A full-load efficiency estimate using [JRC gearbox loss coefficients](https://github.com/JRCSTU/CO2MPAS-TA/blob/b946f2555411c3eb3efc9bad94cef55e733d4194/co2mpas/defaults.py#L864-L887) moved the same errors to 0.0955 and 0.5115 s. This sensitivity test used peak-map torque at current rpm and assumed final drive efficiencies of 1.0 for front drive, 0.962 for rear drive and 0.962 × 0.98 for AWD. It cannot establish measured installed efficiency.

Allowing the full crank deceleration torque through the clutch on automatic shifts increased wheel slip and worsened 30–60 mph error to 0.2046 s. Ramping the extra request down from the preceding shaft torque helped some times but increased the largest 50 ms acceleration change on several first upshifts. [DCT testing](https://www.mdpi.com/2075-1702/12/4/239) explains the tradeoff between speed and driveline oscillation. The production gearbox keeps its original shift strategy.

## Work transferred to the PhysX wheels

The old shaft solve held wheel speed fixed through every engine substep. PhysX then advanced the wheels for a whole frame. This allowed the same shaft impulse to do different work on the two sides. [PhysX Vehicle's drivetrain solver](https://github.com/NVIDIA-Omniverse/PhysX/blob/main/physx/source/physxvehicle/src/drivetrain/VhDrivetrainFunctions.cpp#L674-L745) provides a useful comparison for coupling engine and wheel speeds. Spartan retains its elastic shaft and clutch.

For differential shares p and wheel inertias I, inverse output inertia is the sum of p²/I. The solver estimates external wheel acceleration from the previous observed speed change less the previous shaft contribution. It advances the predicted axle speed with that acceleration and solves for shaft torque and wheel response together. Only PhysX integrates the physical wheels. Tire, brake and differential reactions are still lagged by one outer step. The first step after reset and a prescribed dyno speed use zero output mobility.

Repeat the previous command with a second build and compare both files.

```powershell
pwsh -File tools/car_validation/build.ps1 -OutputDirectory "$run/fixed" -FixedShaftSpeed
& "$run/fixed/car_validation.exe" $cars "$run/old" 200 20 - --straight
node tools/car_validation/compare.mjs "$run/pass/straight.csv" "$run/old/straight.csv"
```

In each step from brake release through the first 60 mph crossing, multiply the shaft impulse by the average of the pre- and post-step differential-weighted wheel speeds. Subtract the sum of substep impulses times their modeled end speeds. The CSV reports summed wheel work, signed discrepancy and sum of absolute discrepancies in joules. The motor and synchronizer impulses are excluded. A coasting automatic downshift can still rescale the preselected rotor without accounting for the source of the kinetic energy. An experiment using the manual synchronizer on these changes gave mixed stop distances across eight cars. The work check cannot establish energy balance for that shift. The built-in free-rotor test also checks momentum, twist and energy balance in forward and reverse under both drive and backdrive.

At 200 Hz with one process per preset, mean absolute accumulated discrepancy fell from 659.67 to 110.56 J. Mean wheel work was about 558 kJ. All 26 improved, including the 11 development cars (873.52 to 141.08 J) and the 15 other presets (502.84 to 88.18 J). That second group includes four without road references. The development split here uses the 11 cars with original road references. The CLI includes the four unreferenced presets in its original group for this internal metric. The signed mean changed from +571.50 to −74.96 J. This checks numerical consistency. The magnitude of the change does not translate directly to road-test accuracy.

| Mean absolute road-test error | Comparisons | Fixed wheel speed | Coupled | Closer |
| --- | ---: | ---: | ---: | ---: |
| MotorTrend 60 mph stop (m) | 11 | 1.6840 | 1.6778 | 6 |
| MotorTrend 0–60 mph (s) | 11 | 0.5108 | 0.5133 | 2 |
| MotorTrend 60–100 mph (s) | 11 | 0.2573 | 0.2555 | 8 |
| MotorTrend 0–100 mph (s) | 11 | 0.5277 | 0.5343 | 1 |
| Car and Driver 0–60 mph (s) | 15 | 0.4618 | 0.4626 | 5 |
| Factory 0–100 km/h (s) | 15 | 0.5536 | 0.5591 | 2 |

The Jimny and Maverick missed 100 mph within the 40 s window in both builds. Both completed the 60 mph work and stop tests. The timing changes are smaller than typical published precision. A separate 11-car check at 100 and 200 Hz found the same number of backward spins across the four longer handbrake maneuvers in each build (7 of 44), with individual peak slip differences up to 8.36° at 100 Hz. These stress tests have no measured recovery targets.

## Compare Pixel Powertrain

Run `node tools/car_validation/compare_pixel.mjs "$run/fleet/summary.csv"` on a normal fleet run at 200 Hz. Add `--json` before the filename for each target, simulated result, mass and absolute error. The comparator uses [recorded simulation outputs](pixel_powertrain.csv) from [Pixel Powertrain at 412ded4](https://github.com/ipaliog-a11y/Engine_simulator/tree/412ded47d33bfc7d34f5cbfd4de6a9d18fc3db40). The following paired mean absolute errors cover the intersection of ten native presets with measured tests. Omission limits in the CLI are Spartan MAE minus Pixel MAE, recalculated after leaving out each car once.

For timing comparisons alone, use `node tools/car_validation/compare_pixel.mjs "$run/pass/straight.csv"`. Times below use the revised clutch and coupled shaft, with one preset per process. Braking and lateral results use isolated calls to the fixture's 70 mph stop series and left-hand lap. A whole-fleet process can have small numerical differences. The primary road scores use Car and Driver where available and MotorTrend for the Evo. The MotorTrend subset includes the Evo, Mustang, Huracán, 720S, GT-R and Cayman. These overlapping scores must stay separate. On the MotorTrend 60–100 mph interval, omitting one car at a time gives a difference ranging from −0.163 to −0.0009 s. The upper end is smaller than a single Pixel integration step.

| Test | Cars | Spartan | Pixel |
| --- | ---: | ---: | ---: |
| Primary 0–60 mph (s) | 8 | 0.488 | 0.279 |
| Primary 0–100 mph (s) | 8 | 0.765 | 0.712 |
| Primary 60–100 mph (s) | 8 | 0.287 | 0.478 |
| Primary quarter mile (s) | 8 | 0.407 | 0.325 |
| MotorTrend 0–60 mph (s) | 6 | 0.478 | 0.211 |
| MotorTrend 0–100 mph (s) | 6 | 0.572 | 0.357 |
| MotorTrend 60–100 mph (s) | 6 | 0.196 | 0.304 |
| MotorTrend quarter mile (s) | 6 | 0.341 | 0.190 |
| Factory 0–100 km/h (s) | 6 | 0.555 | 0.338 |
| Standing 400 m (s) | 3 | 0.352 | 0.640 |
| Standing 1000 m (s) | 3 | 0.567 | 1.143 |
| First stop from 70 mph (m) | 6 | 2.444 | 3.190 |
| Left skidpad lap (g) | 7 | 0.0320 | 0.1166 |

To repeat the external measurements, open a fresh copy of the pinned project's built `index.html` per car, with `tracks/real-circuits.js` in its expected location. Use default 20 °C, no wind, sea level and stock setups. Load the corresponding `FACTORY_CARS` entry with `loadVehiclePreset`. Match the year, trim, mass and gear count in the CSV. In particular select the 2017 GT-R R35, 2018 Mustang GT and 2020 Cayman GT4. Record the following in the page's JavaScript context.

1. Read `perf.t60`, `perf.t100`, `perf.rollout`, `perf.q400.t`, `perf.q1000.t`, `perf.t200` and `perf.launchRpm`. [Pixel's acceleration run](https://github.com/ipaliog-a11y/Engine_simulator/blob/412ded47d33bfc7d34f5cbfd4de6a9d18fc3db40/src/js/vehicle-accel.js) selects the fastest to 100 km/h from five launch speeds. Use raw time from rest. In a temporary instrumented build also record the first 5 ms tick reaching 3 and 100 mph, and 402.336 m, alongside the existing 100 km/h crossing. Return the extra marks with the selected run. All common results were unchanged in this repeat. Apply the same 3 mph or one-foot deduction to each simulator for the road tests. The six factory figures are visible in Pixel's preset data. Changing the stored targets left simulated times unchanged in a separate check.
2. Record `simulateBraking(70 * 0.44704).dist` in metres. This cold stop uses a 0.2 s pressure rise, ABS and a 0.15 m/s threshold. Use Spartan's first corrected stop to compare cold brakes. The F40's suspected fault excludes that stop.
3. Record `simulateSkidpadChallenge().gLap`. The [default course](https://github.com/ipaliog-a11y/Engine_simulator/blob/412ded47d33bfc7d34f5cbfd4de6a9d18fc3db40/src/js/skidpad-run.js) has a 60.96 m diameter. Change only `SKID_D` to 91.44 m in the instrumented course. Use the fastest successful counterclockwise timed lap after warmup, with the default ±1 m tolerance. Compare with Spartan's left lap at the same nominal radius. Road tests generally average both directions.

These are comparisons of complete presets and simulated drivers. Pixel and Spartan differ in mass, gearsets, engines, tires, assists, launch strategy and path tolerances. The road tests include a later GT-R Track Edition and a Mustang Performance Package. Treat those as approximate matches. The standing-distance subset has just the F40 and 205 GTI. There is no combined ranking across correlated metrics or claim about transient steering.

### Vary the launch driver independently

Use the current build from the first example. This run keeps normal play, the standard fleet summary and the Pixel comparison above unchanged.

```powershell
& "$run/current/car_validation.exe" $cars "$run/launch" 200 20 - --launch-grid
node tools/car_validation/compare.mjs "$run/launch/launch_grid.csv"
node tools/car_validation/compare.mjs --json "$run/launch/launch_grid.csv"
```

The zero-fraction row is the standard staged launch. Five fresh cars try the same fractions of redline used in Pixel's launch search, 55%, 30%, 42%, 65% and 75%. Spartan caps the request at the active launch governor, so several attempts can be identical. Each uses the standard pedal and hold rules. The tool selects the fastest successful 0–100 km/h run from the five before comparing it with measured data. It reports the same trial's 60 mph result with the appropriate rollout. A second grid filename compares the selected launches between builds. Inspect the raw rows for actual release rpm, peak body slip through 60 mph and clutch energy dissipated from release through 100 km/h. A timeout or failure to stage produces a missing time.

At 200 Hz all 26 cars completed the standard launch and the five alternatives. Across 15 Car and Driver 0–60 mph comparisons the error changed from 0.461 to 0.459 s. For 15 factory 0–100 km/h comparisons it went from 0.559 to 0.545 s. Releasing the Evo IX clutch at 5257 rpm instead of 3520 rpm reduced the one-foot 0–60 mph time from 5.75 to 5.32 s while clutch heat through 100 km/h rose from 52.4 to 78.7 kJ. Neither launch reproduced 4.7 s. These figures test driver strategy. The engine and clutch model are identical across attempts.

Whole-catalogue and isolated runs agreed within 0.006 s on the launch grid. Four cars showed timing differences, largest on the Jimny. Repeating them with one preset per process reproduced the isolated 0–100 km/h times at CSV precision. Use the same process layout for both builds and avoid interpreting millisecond differences as physical gains.

## Reproduce the MX-5 comparison with SVJSim

Set `$cars` to a catalogue containing `mazda_mx5_nd_2_0` for this comparison. Use separate checkouts outside Spartan of [SVJSim 0.5.0](https://github.com/RFloEng/SVJSim/tree/8b81a5f07a08388816ed6920b63f6754302f6b84) and [SVJ 0.2.0](https://github.com/RFloEng/SVJ-standard-vehicle-json/tree/3ef8d7bef241ba6d94ec6f548f3155d371763e73). Set `$sim` and `$standard` to those checkout directories. Use Python with NumPy and the current build above. The comparator verifies the pinned fixture and edits only a temporary copy.

```powershell
$env:PYTHONPATH = "$sim;$standard/svj-py"
'mazda_mx5_nd_2_0 1125 200 200' | Set-Content -Encoding ascii "$run/setup.txt"
& "$run/current/car_validation.exe" $cars "$run/mx5" 500 20 mazda_mx5_nd_2_0 --setup "$run/setup.txt"
python -B tools/car_validation/compare_svj.py "$run/mx5/summary.csv" "$standard/svj-py/tests/fixtures/legacy_mazda_mx5.svj.json"
```

[Quattroruote, August 2019, p. 123](https://www.quattroruote.it/prove/2019/spider_e_cabrio_bmw_serie_8_ford_mustang_mazda_mx_5_e_porsche_911/_jcr_content/summaryParsys/article_attachment/file.res/Centro-prove-cabrio.pdf#page=1) tested a 30th Anniversary soft top with forged wheels and Brembo front calipers. The two model inputs approximate the 2.0 six-speed Club. Both use the reported 1125 kg test mass and 200 kPa cold pressures from the SVJ fixture. Substitute 1077 kg in both models via the setup line for a sensitivity check. Mass overrides leave inertia distribution and suspension assumptions specific to each simulator.

| Measurement | Road | Spartan, 500 Hz | SVJSim, 500 Hz |
| --- | ---: | ---: | ---: |
| 0–60 km/h (s) | 3.1 | 3.758 | 3.021 |
| 0–100 km/h (s) | 6.8 | 7.393 | 6.201 |
| 0–130 km/h (s) | 10.8 | 11.096 | 9.621 |
| Standing 400 m (s) | 14.8 | 15.309 | 14.376 |
| Exit speed (km/h) | 149.1 | 153.51 | 158.89 |
| Standing 1000 m (s) | 27.5 | 27.514 | 26.190 |
| Exit speed (km/h) | 184.7 | 193.36 | 201.77 |
| Third, 30–60 km/h (s) | 4.2 | 3.911 | 3.186 |
| Sixth, 70–90 km/h (s) | 6.4 | 6.620 | 4.839 |
| Sixth, 70–120 km/h (s) | 16.0 | 16.127 | 11.909 |
| Sixth, 70–140 km/h (s) | 23.3 | 21.994 | 16.877 |
| Stop from 100 km/h (m) | 39.0 | 43.36 | 34.67 |
| Stop from 160 km/h (m) | 98.7 | 103.56 | 88.00 |

Both launches use elapsed time from rest. Spartan stages the engine before release. SVJSim ramps clutch engagement over 0.8 s. For fixed-gear tests both cruise within 0.1 mph for half a second before full throttle. Spartan's 70–140 km/h time changed to 23.076 s at 200 Hz, so keep frequency fixed. Both use fresh stops. SVJSim coasts in neutral for 0.25 s before application and stops measuring near 1.08 km/h. Spartan includes pedal take-up from the target and measures to 0.1 km/h. The 100 km/h launch and brake error margins are smaller than the precision of the published results. Splits from a single run are correlated. This comparison covers one car and provides no evidence about steering or recovery.
