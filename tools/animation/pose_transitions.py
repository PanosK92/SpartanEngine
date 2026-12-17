"""Polish the split jump and seat captures while preserving their contact points."""

import numpy as np
from scipy.ndimage import gaussian_filter1d
from scipy.spatial.transform import Rotation as R

from locomotion import ease, local_rotations, open_shoulders, rotate, world_rotations


def match_pose(tracks, target, end, weight):
    # The divided takes have independent foot and heading calibrations. Spread
    # the offset over the approach, retaining the captured velocities.
    for key, x in tracks.items():
        anchor = target[key][0]
        if key[1] == "translation":
            x += weight[:, None] * (anchor - x[end])
        else:
            delta = R.from_quat(anchor) * R.from_quat(x[end]).inv()
            x[:] = (R.from_rotvec(weight[:, None] * delta.as_rotvec()) * R.from_quat(x)).as_quat()


def clear_floor(tracks, rig):
    # The heading correction at touchdown can put the toe below the floor.
    # Use the same sole samples as the retargeter, relative to the jump arc.
    root = tracks[rig.joints["pelvis"], "translation"]
    for s in (".l", ".r"):
        rot = R.from_quat(tracks[rig.joints["pelvis"], "rotation"])
        ankle = root.copy()
        for bone in ("thigh" + s, "calf" + s, "foot" + s):
            ankle += rot.apply(rig.offset[bone])
            rot = rot * R.from_quat(tracks[rig.joints[bone], "rotation"])
        shoe = rot * rig.rest["foot" + s].inv()
        bottom = np.minimum(*(shoe.apply([0, -.103, z])[:, 1] for z in (.16, -.045)))
        root[:, 1] -= np.minimum(0, ankle[:, 1] + bottom)


def jump(name, t, root, world, rig, fit_chain):
    moving = name.startswith("leap")
    if name.endswith("recover"):
        # Absorb the standing landing through both knees. The running leap
        # already has a deeper flexion and returns to a stride after 130 ms.
        if not moving:
            sink = .038 * ease(t / .105) * ease((.31 - t) / .205)
            root[:, 1] -= sink
            for s in (".l", ".r"):
                thigh, calf = "thigh" + s, "calf" + s
                upper = world[thigh].apply(rig.offset[calf])
                lower = world[calf].apply(rig.offset["foot" + s])
                goal = upper + lower
                goal[:, 1] += sink
                fit_chain(world, thigh, calf, upper, lower, goal)
        drive = .52 * ease(1 - t / (.17 if moving else .31))
    else:
        # The footage shows the hands leading the lift, then reaching forward
        # to balance the landing. Keep some reach across the clip boundary.
        drive = ease(t / .21) * (1 - .48 * ease((t - .23) / (t[-1] - .23)))
    drive = drive[:, None]
    swing = R.from_euler("x", (-32 if moving else -38) * drive, degrees=True)
    for side, s in ((1, ".l"), (-1, ".r")):
        world["clavicle" + s] = R.from_euler("z", side * 6 * drive, degrees=True) * world["clavicle" + s]
        world["upperarm" + s] = swing * world["upperarm" + s]
        world["lowerarm" + s] = swing * world["lowerarm" + s]
        world["hand" + s] = swing * world["hand" + s] * R.from_euler("x", -7 * drive, degrees=True)


def seat(name, t, tracks, rig):
    if name.endswith("rest"):
        # The 750 ms fragment includes the end of the descent and the next
        # forward lean. Repeating it rocks the head by 10 cm. Retain a small
        # amount of that motion at breathing pace, with a smooth loop seam.
        t *= 3.6 / t[-1]
        for key, x in tracks.items():
            motion = gaussian_filter1d(x[:-1], len(t) * .09, axis=0, mode="wrap")
            x[:-1] = x[0] + .12 * (motion - motion[0])
            if key[1] == "rotation":
                x[:] = R.from_quat(x).as_quat()
        return .65
    else:
        # The standing edges are already part-way through a deep forward
        # bend. Let the torso settle upright without moving the planted feet.
        edge = t if name.endswith("lower") else t[-1] - t
        lean = ease(edge[:, None] / .51)
        tilt = R.from_euler("x", -8 * (1 - lean), degrees=True)
        for bone in ("spine_01", "spine_02"):
            key = (rig.joints[bone], "rotation")
            parent = rig.rest[rig.parent[bone]]
            tracks[key][:] = (parent.inv() * tilt * parent * R.from_quat(tracks[key])).as_quat()
        return .65 * lean


def sit_tall(name, times, world, rig, fit_chain):
    # Keep the natural hinge over the feet during weight transfer, opening
    # the shoulders at both ends. Preserve the wrist targets on the cushion.
    amount = np.ones_like(times)
    if not name.endswith("rest"):
        edge = times if name.endswith("lower") else times[-1] - times
        amount = ease(1 - edge / .46) + ease(1 - (times[-1] - edge) / .42)

    def shoulder(side):
        return (world["spine_01"].apply(rig.offset["spine_02"]) +
                world["spine_02"].apply(rig.offset["clavicle"+side]) +
                world["clavicle"+side].apply(rig.offset["upperarm"+side]))

    previous = {s: shoulder(s) for s in (".l", ".r")}
    for bone in ("spine_01", "spine_02"):
        world[bone] = rotate("x", -6 * amount) * world[bone]
    open_shoulders(world, R.identity(), amount)
    for s in previous:
        upper, lower = "upperarm" + s, "lowerarm" + s
        arm = world[upper].apply(rig.offset[lower])
        forearm = world[lower].apply(rig.offset["hand" + s])
        fit_chain(world, upper, lower, arm, forearm, arm + forearm + previous[s] - shoulder(s))


def support_hands(name, height, world, rig, tracks):
    # Clear the front of the chair with bent elbows. Open the fingers before
    # the palms load the rails, and let the thumbs hang over the inner edge.
    chair = name.startswith("seat_chair")
    contact = ease((.79 - height) / .195)[:, None]
    reach = ease((.80 - height) / .12) * ease((height - .55) / .08)
    anchor = -1 if name.endswith("lower") else 0
    flex = R.from_euler("x", (-34 if chair else -14) * reach[:, None], degrees=True)
    for side, s in ((1, ".l"), (-1, ".r")):
        arm, hand = "lowerarm" + s, "hand" + s
        world[arm] = flex * world[arm]
        relax = R.from_euler("XY", [17, -24 * side] if chair else [8, -12 * side], degrees=True)
        delta = world[hand].inv() * world[hand][anchor] * relax
        world[hand] = world[hand] * R.from_rotvec(contact * delta.as_rotvec())

        # Pronation belongs mainly to the forearm. Rotate it about its long
        # axis so that the wrist position and the palm direction stay fixed.
        neutral = rig.rest[arm].inv() * rig.rest[hand]
        twist = (world[arm].inv() * world[hand] * neutral.inv()).as_quat()
        axis = rig.offset[hand] / np.linalg.norm(rig.offset[hand])
        twist[:, :3] = (twist[:, :3] @ axis)[:, None] * axis
        world[arm] = world[arm] * R.from_rotvec(.77 * R.from_quat(twist).as_rotvec())
    amount = contact if chair else .65 * contact
    for bone, i in rig.joints.items():
        if bone not in world:
            relaxed = R.from_quat(tracks[i, "rotation"])
            opened = R.from_quat(rig.doc["nodes"][i].get("rotation", [0, 0, 0, 1]))
            tracks[i, "rotation"][:] = (relaxed * R.from_rotvec(amount * (relaxed.inv() * opened).as_rotvec())).as_quat()


def refine_transitions(clips, rig, fit_chain):
    for name, (times, tracks) in clips.items():
        if not name.startswith(("jump_", "leap_", "seat_")):
            continue
        seated = name.startswith("seat_")
        glance = seat(name, times, tracks, rig) if seated else 1
        root = tracks[rig.joints["pelvis"], "translation"]
        world = world_rotations(tracks, rig)
        if seated:
            sit_tall(name, times, world, rig, fit_chain)
            support_hands(name, root[:, 1], world, rig, tracks)
        else:
            jump(name, times, root, world, rig, fit_chain)

        # Marker spacing in different takes can force the skull to counter
        # rotate against the neck by over 55 degrees. Share the bend.
        torso = world["spine_02"] * rig.rest["spine_02"].inv()
        gaze = world["head"] * rig.rest["head"].inv()
        if seated:
            gaze = R.from_rotvec(glance * gaze.as_rotvec())
        bend = (torso.inv() * gaze).as_rotvec()
        world["neck_01"] = torso * R.from_rotvec(.42 * bend) * rig.rest["neck_01"]
        world["head"] = torso * R.from_rotvec(.84 * bend) * rig.rest["head"]
        local_rotations(tracks, rig, world)

    for prefix in ("jump", "leap"):
        t, tracks = clips[prefix + "_flight"]
        recovery = clips[prefix + "_recover"][1]
        match_pose(tracks, recovery, -1, ease(1 - (t[-1] - t) / .12))
        clear_floor(tracks, rig)
        clear_floor(recovery, rig)
    for prefix in ("seat", "seat_chair"):
        rest = clips[prefix + "_rest"][1]
        t, tracks = clips[prefix + "_lower"]
        match_pose(tracks, rest, -1, ease(1 - (t[-1] - t) / .27))
        t, tracks = clips[prefix + "_rise"]
        match_pose(tracks, rest, 0, ease(1 - t / .23))
