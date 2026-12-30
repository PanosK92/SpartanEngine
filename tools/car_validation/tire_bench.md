# Reference tire comparisons

Each single-car validation returns a `tire_bench` object. To rescore an existing run, execute this from the repository root and pass the directory containing the CSV files.

```powershell
node --input-type=module -e "import { compare_tire_bench } from './tools/mcp/spartan_engine/tire_validation.mjs'; console.log(JSON.stringify(await compare_tire_bench(process.argv[1]), null, 2))" 'C:\path\to\results'
```

The C++ rig uses a separate 205/55 R17 brush tire at 2.4 bar based on [Bühler’s KIT dry drum data](https://doi.org/10.35097/p0rr2jc5wmf0drf8). The sliding tests change its dimensions, pressure and load to approximate two trailer setups. These checks run independently of the selected car. Count them once per model version.

## Radial stiffness and inflation

The default pressure response `K/K_ref = 0.35 + 0.65 p/p_ref` can be checked against [op het Veld's 225/50 R17 flat-plank test, Table 4.1](https://pure.tue.nl/ws/files/46975582/674114-1.pdf#page=37). For each of 3, 5 and 7 kN, divide the measured tangent stiffnesses at 1.9, 2.5, 2.7 and 3.0 bar by the same load's value at 2.2 bar. Across the 12 ratios, RMS error is 1.46 percentage points with the default fraction and 15.52 points with constant stiffness. This supports retaining the existing pressure slope. Normalizing separately at each load removes the underlying rise in tangent stiffness with load. That rise and each tire's absolute spring rate still require separate data. The [rolling resistance test](road_load.md#inflation-and-rolling-resistance) uses a different tire and checks energy loss.

## Peak lateral friction

`lateral_speed.csv` gives peak lateral force at each vertical load and speed. Divide by vertical load to obtain the peak friction coefficient. The [reference values](readme.md#component-checks) are approximate readings from the measurement panels of J. de Hoogh (2005).

* `lateral_speed.calibration` compares the Vredestein and Continental tires from [Figs. E.12 and E.13](https://pure.tue.nl/ws/files/72688199/598150.pdf#page=90). These supplied the model's speed slope.
* `lateral_speed.held_out` compares the Michelin from [Fig. 4.14](https://pure.tue.nl/ws/files/72688199/598150.pdf#page=45). For each tire at 2 and 6 kN, divide the 30 and 90 km/h coefficients by the same tire's 60 km/h coefficient at that load. The root mean square error uses the four endpoint ratios per tire. Multiply by 100 for percentage points. Constant grip predicts 1 at every endpoint.
* `lateral_load` compares the ratio of peak friction coefficients at 6 and 2 kN at 60 km/h. This checks load sensitivity using the same measurements that supply the denominators for the speed comparison.

## Braking

`reference_tire_sweep.csv` contains pure and combined slip. Use the front rows at zero camber and zero slip angle, with signed road slip from −1% to −25% in one percentage point steps. Compare the 4 and 6 kN curves to the passenger tire fit from [Wong, *Theory of Ground Vehicles*, Table 1.6](https://catalogimages.wiley.com/images/db/pdf/0471354619.pdf#page=59). Retain the vertical force offset in the fit. At 6 kN and −25% slip it gives −5433 N, as in [Example 1.2](https://catalogimages.wiley.com/images/db/pdf/0471354619.pdf#page=63).

The reported peak coefficient is the largest braking force magnitude in this sample divided by vertical load. Peak slip is signed. For `shape_rmse`, divide each force curve by its own signed sampled peak and take the root mean square difference at matched slip. A small error can coexist with different absolute grip. Wong's fit describes another tire, so these differences are diagnostics for comparing model variants.

## Sliding speed and wheel lock

`longitudinal_speed.csv` sweeps 1–100% braking slip in one percentage point increments at each speed. The second force column holds the kinetic scale at one. Each curve uses its own sampled peak. Ratios reduce the influence of construction and surface differences. Neither trailer test supplies all the tire coefficients needed to predict absolute force.

* [TRL PPR496, pp. 10–14](https://www.trl.co.uk/uploads/trl/documents/PPR496.pdf#page=14) tested a 195/55 R15 Pirelli P6 at 210 kPa, 494 kg per wheel, around 15 °C. Read the diamond markers in Figs. 6–9 at 32, 64 and 100 km/h. Use the plotted means, including about 0.754 locked friction at 100 km/h on hot rolled asphalt, where the text gives approximately 0.73. The dots in [Figs. A7–8](https://www.trl.co.uk/uploads/trl/documents/PPR496.pdf#page=30) show run-to-run variation. On hot rolled asphalt the ratio drops partly because the peak rises. On stone mastic asphalt locked grip falls. Only the first surface supplies the slope. The second tests transfer to another surface on the same tire.
* [de Hoogh, Fig. 4.16](https://pure.tue.nl/ws/files/72688199/598150.pdf#page=46) gives a conflicting trend. Read the forces at 90% slip, where all three traces are visible. The plotted 165/65 R15 tire uses 250 kPa according to Table 4.1. The caption and table disagree about the brand. The 6 kN load is inferred from the peak forces and Fig. 4.18. Treat these readings as approximate. As speed increases, this tire's measured near-lock fraction **rises**. Inspect `reference_change` and `simulated_change` alongside the ratio RMSE. A smaller error in level can still miss the direction.

The dry-asphalt brush uses the magnitude of tread speed relative to the road along the wheel's forward axis. At full lock this equals forward speed. In a pure turn it is zero. This follows the use of physical sliding speed in [VDrift CarTire3](https://github.com/VDrift/vdrift/blob/b4338c00ae8449385709e928deb873384cfef75f/src/physics/cartire3.cpp#L123-L176) with a separate longitudinal response. The relative slope from the hot rolled surface is approximately `(1 − 0.675/0.818) / 68 = 0.0026` per km/h. As a conservative modeling choice, give that slope and a flat response equal weight given the conflicting trailer results. Multiply only the longitudinal radius of the sliding friction ellipse by `1 − 0.0013 × clamp(speed_kmh − 32, 0, 68)`. This keeps the sticking stiffness and the pure lateral law. The effect fades with the dry fraction of the water-film model. Wheelspin uses the same magnitude as braking, an assumption to test with more drive data.

### Summer, all-season and winter tires at lock

`lockup.nhtsa_asphalt` compares the same 64 km/h simulated trailer sweep with three Bridgestone tires tested by NHTSA. [DOT HS 811 154, §2.8 and Table 8](https://downloads.regulations.gov/NHTSA-2008-0121-0035/attachment_1.pdf#page=36) describes the 40 mph (64.37 km/h) skid trailer, conditioning and reduced repeats on dry surfaces. In [Table 24](https://downloads.regulations.gov/NHTSA-2008-0121-0035/attachment_1.pdf#page=68), divide the raw sliding traction number by the raw peak for the same tire and surface. The E501 ratios use separate reference measurements and would distort this comparison.

| Bridgestone tire | Dry asphalt peak μ | Dry asphalt locked μ | Asphalt locked / peak | Concrete locked / peak |
| --- | ---: | ---: | ---: | ---: |
| B12 Potenza RE750, summer | 1.0390 | 0.5633 | 54.2% | 66.5% |
| B11 Potenza RE92 OWL, all-season | 0.9477 | 0.6073 | 64.1% | 73.6% |
| B10 Blizzak REVO1, winter | 0.9383 | 0.7765 | 82.8% | 89.8% |

The generic brush produced **83.7%** on dry asphalt, versus **87.3%** with the speed correction disabled. RMS errors against the three asphalt ratios were 20.5 and 23.5 percentage points respectively. These numbers describe the shared bench only. The NHTSA tires share a nominal 225/60 R16 size. The simulated 195/55 R15 uses the TRL load and pressure. The NHTSA table lacks individual load and inflation values. The concrete comparison shows how much the ratio can change with the surface. Each category here has a single example, so the results cannot set a universal summer or winter sliding coefficient.

## Matched steady force laws

`reference_tire_sweep.csv` adds the two local stiffnesses, two force limits, nominal `slide_ratio` before the speed correction, and drum speed in km/h. The Spartan force columns include the correction. At 80 km/h the threshold of 32 km/h relative speed corresponds to 40% road slip. Only 24 measured drive samples reach the affected region. None of the measured braking points tests the high-speed lock correction.

Download the [KIT tire dataset](https://radar.kit.edu/radar/en/dataset/p0rr2jc5wmf0drf8). Take `Determination of tire properties - Data.zip` from the archive's `data/dataset` folder and leave its internal paths intact. Use Python 3 and a single-car results directory from the same build.

```powershell
python tools/car_validation/combined_slip.py 'C:\path\to\Determination of tire properties - Data.zip' "$run/results"
```

The script reads 386 combined and 365 nominally straight samples. Both predictions and measurements use signed road slip. Interpolate all models between the same one-percent grid points. The combined test uses recorded slip angles and nominal zero camber. The 1,250 N combined sweep is available only in W coordinates. Other rows use H coordinates. On overlapping samples the force channels agreed within 3 N longitudinally and 1 N laterally. Nominal 80 km/h drum speed is inferred from wheel angular velocity, rolling radius and road slip. The fitted peak scales already correspond to the drum conditions.

The inputs are the brush's stiffness, force limits and slide fraction at each load. Spatial directions and force signs follow the KIT convention.

* [Chrono 9.0.1 TMsimple](https://github.com/projectchrono/chrono/blob/9.0.1/src/chrono_vehicle/wheeled_vehicle/tire/ChTMsimpleTire.cpp#L229-L263) uses its high-speed resultant force equation and a 0.01 m/s tread-speed regularizer.
* [TUM MF Simple Extended](https://github.com/TUMFTM/Open-Car-Dynamics/blob/d23c8b581d349379484ef448fdd0cbf626a1423d/lib/ocd_tire_models_cpp/src/mf_simple_extended.cpp#L10-L32) combines signed road slip and the tangent of the slip angle. The [pure Magic Formula curves](https://github.com/TUMFTM/Open-Car-Dynamics/blob/d23c8b581d349379484ef448fdd0cbf626a1423d/lib/ocd_tire_models_cpp/src/mf_simple.cpp#L10-L35) use zero curvature coefficient E, with B and C set from the slope and slide fraction.
* [VDrift's Beckman projection](https://github.com/VDrift/pacejka/blob/1a883b63c2a179daccc7ac3aa796823597d7676b/cartire.h#L217-L245) normalizes slip and angle by their respective peak locations. It uses the same pure curves as the TUM calculation here, so their straight-line predictions coincide.

Vector error is the root mean square of the force-error magnitude as a percentage of vertical load. The longitudinal test scores only Fx. Spartan's pure curves and cross-scrub coefficient were fitted using 4 kN data. The 6 kN combined set was previously inspected during development. The new 1,250 N combined set uses a load where lateral compliance was already fitted on a pure sweep. These are comparisons at shared inputs on one tire. Separate fits for each model could change the ordering, and these measurements do not rank whole vehicles or games.

## Comparing models

### What changed in the car tests

This historical test used speed-independent rolling resistance. Use `-ConstantRolling` with each contact-law build to reproduce it. For the subsequent change see [road load and straight-line comparisons](road_load.md).

This [contact-law experiment](readme.md#swap-the-tire-force-law) used the local presets, 200 Hz, dry asphalt, 20 °C, zero wind, fallback chassis, and no payload or pressure overrides. Production and ConstantSlide ran on 26 cars. The TMsimple variant ran on the 20 cars with references before the km77 addition. The following means use identical cars across the three columns. Each row is an absolute error against the corresponding road measurements in [references.json](references.json). The F40's suspected brake fault excludes its 70 mph stop. Distances at 200 km/h start at pedal application in a fresh run.

| Test | Cars | ConstantSlide | Production | TMsimple variant |
| --- | ---: | ---: | ---: | ---: |
| Staged 0–60 mph (s) | 15 | 0.467 | 0.461 | 0.394 |
| Staged 60–100 mph (s) | 15 | 0.480 | 0.480 | 0.486 |
| Quarter mile (s) | 15 | 0.319 | 0.314 | 0.271 |
| 50–70 mph from cruise (s) | 15 | 1.153 | 1.153 | 1.167 |
| 70–0 mph (m) | 14 | 2.067 | 1.967 | 2.139 |
| 200–0 km/h (m) | 3 | 9.004 | 4.522 | 11.236 |
| 300 ft skidpad (g) | 14 | 0.0320 | 0.0320 | 0.0276 |

The production change affects fast sliding. The 70 mph improvement comes entirely from Rubra. At 200 km/h both Rubra and the F40 improve while the Supra is unchanged. In contrast, the Peugeot 205's already long 120 km/h stop grows by about 1.2 m. The Lancia's 100 mph stop grows from 130.6 to 142.5 m without a matched target. In the direct handbrake test, the GT3's final slip changes from zero to nearly 180° at just 1.1 km/h, close to the angle cutoff. In the recovery test the count of cars travelling backwards remains two.

The TMsimple variant improves 11 of 15 launches but worsens eight of 14 stops from 70 mph. Across the four newer road tests with all three metrics, it reduces launch error from 0.512 to 0.400 s while increasing 70 mph stop error from 2.85 to 3.48 m and skidpad error from 0.0515 to 0.0564 g. This does not justify replacing the shared force law. Further tests need independently measured tires and transient maneuvers.

### Speed dependence

[Chrono Pac02](https://github.com/projectchrono/chrono/blob/9.0.1/src/chrono_vehicle/wheeled_vehicle/tire/ChPac02Tire.cpp#L149-L174) and [TUM Open Car Dynamics MF5.2](https://github.com/TUMFTM/Open-Car-Dynamics/blob/d23c8b581d349379484ef448fdd0cbf626a1423d/lib/ocd_tire_models_cpp/src/mf_52.cpp#L42-L63) provide useful analytical baselines. Hold load, pressure, road friction, temperature, camber and coefficients fixed and sweep pure slip angle in their steady lateral equations. No speed variable enters that peak, giving a speed ratio of one at each load. This is the `constant_grip_ratio_rmse` comparison. It evaluates one dependency in these equations. Whole-vehicle behavior also depends on transient response, other forces and control software.
