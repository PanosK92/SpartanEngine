# Handling traces

For a [single-preset run](README.md), inspect `straight.csv`, `left.csv`, `right.csv`, `reversal.csv` and `countersteer.csv`. These use the engine's normal CSV writer with skeleton snapshots disabled. In the playground, `vehicle_maneuver` can include assembly snapshots in the final quoted `physics_skeleton_json` field. Parse by column name with a CSV reader.

- Time and dt use seconds. Speed uses km/h, body slip uses degrees, yaw rate uses rad/s, wheel slip angles use radians. Use forward speed to exclude near-zero-speed slip angles.
- The `fl`, `fr`, `rl` and `rr` prefixes identify front left, front right, rear left and rear right. Tire loads and suspension forces are in newtons. Shock lengths use meters.
- `front_arb_twist_rad` and `rear_arb_twist_rad` are relative joint angles. The corresponding `*_arb_torque_nm` values are solved torques on the left half about its local bearing axis. The front and rear levers point in opposite directions.
- `*_arb_arm_world_y_n` is the vertical link reaction on the lower suspension member in world coordinates. The skeleton stores its full vector as `arb_force_on_lower_arm_world`. A missing bar reports zero. Arm force includes link inertia. It differs from equivalent force at the tire.
- `*_patch_temp_c` samples tread at the contact phase. `*_surf_temp` is the surface mean and `*_core_temp` is the bulk temperature. A locked wheel can have a hot patch and a relatively cool bulk.
- Telemetry is written by the vehicle tick before the next scene solve. Joint reactions are from the last completed PhysX step. The validation summary samples chassis motion after each solve.
