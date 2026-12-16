# Player motion capture

Install the standard Spartan project assets and build the engine with the
Animator Lua binding. From the repository root run
`python tools/animation/bake_motion.py` with Python 3, NumPy, SciPy and Git.
Reload the world after the bake. Repeat after replacing the project assets.

The baker checks the installed Human and Rubra scripts against the patches
before writing. It downloads the selected BVH takes to a temporary directory
and checks their SHA-256 hashes. To use a persistent source cache or supply
your own copies of these exact recordings, pass a directory as the first
argument. Files should have their original names, for example `35_01.bvh`.

The installed files under `resources/human_example` and `models` are ignored by Git. Package the
updated Lua files and both glTF models with their original and motion buffers.
The animation tool keeps the original clips for compatibility. It replaces
its own motion tracks on subsequent runs.

## Capture sources and credits

The data used in this project was obtained from [the CMU Graphics Lab Motion
Capture Database](https://mocap.cs.cmu.edu/). The database was created with
funding from NSF EIA-0196217. The BVH conversions are by Bruce Hahne, from
the [CMU mirror](https://github.com/una-dinosauria/cmu-mocap).
CMU allows use in commercial products and prohibits resale of the data itself,
including converted data.

[The 100STYLE Dataset - Ian Mason](https://www.ianxmason.com/100style/)
is licensed under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
Retain the credit, license link and modification notice when distributing.
These performances were trimmed, aligned, looped and retargeted to the
Spartan rig. The glTF asset metadata carries these credits too.

| Action | Recording |
| --- | --- |
| Forward walk and run | CMU 35_01 and 35_19 |
| Crouch idle, forward and backward | CMU 136_09 and 136_11 |
| Standing and moving jumps, impact and recovery | CMU 118_01 and 133_03 |
| Benches and chairs | CMU 114_05 with the installed model's palm orientations and prop contact fitting |
| Standing idle, backward and lateral travel | 100STYLE Neutral_ID, Neutral_BW, Neutral_BR, Neutral_SW and Neutral_SR |
| Lateral crouch | 100STYLE Crouched_SW |

The 36 output clips per model include reoriented diagonal strides, split
takeoffs and recoveries, and two seat fits. Frame ranges in the baker are
zero-based. The controller supplies travel and jump height. Match the
recorded speeds in PlayerMotion.h and the Human Lua script if replacing
a stride. The vehicle uses the model's existing car_enter, car_exit and
drive clips with the vehicle's seat anchors and runtime IK.

## Playback checks

- Human: W leaves portrait mode. Use Shift, left Ctrl, Space and Tab to
  check running, crouching, jumping and changing views. Use F near a
  bench or lounge chair to check the approach, hand placement and rise.
- Physics: hold right mouse and move. Check crouching, looking down and
  landing at rest and in motion.
- Car Playground: approach the Rubra from the driver's side, open the
  door with O, and use E to enter or exit.
