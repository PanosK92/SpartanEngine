"""Character-space corrections for the shared player's motion captures."""

import numpy as np
from scipy.ndimage import gaussian_filter1d
from scipy.spatial.transform import Rotation as R


SIDES = ((1, ".l"), (-1, ".r"))


def world_rotations(tracks, rig):
    world = {}
    for bone, i in rig.joints.items():
        if bone.startswith(("index_", "middle_", "ring_", "pinky_", "thumb_")):
            continue  # Fingers follow the palm in its local frame.
        parent = world.get(rig.parent.get(bone), R.identity())
        world[bone] = parent * R.from_quat(tracks[i, "rotation"])
    return world


def local_rotations(tracks, rig, world):
    for bone in world:
        parent = world.get(rig.parent.get(bone))
        rotation = parent.inv() * world[bone] if parent is not None else world[bone]
        tracks[rig.joints[bone], "rotation"][:] = rotation.as_quat()


def rotate(axis, degrees):
    return R.from_euler(axis, np.asarray(degrees).reshape(-1, 1), degrees=True)


def smooth_loop(values, width):
    filtered = gaussian_filter1d(values[:-1], len(values) * width, axis=0, mode="wrap")
    return np.concatenate((filtered, filtered[:1]))


def ease(t):
    u = np.clip(t, 0, 1)
    return u * u * (3 - 2 * u)


def open_shoulders(world, facing, amount):
    # Tilt the collarbones about the sternum. A small elevation and retraction
    # opens the chest without widening the skeleton or shrugging the arms.
    for sign, side in SIDES:
        name = "clavicle" + side
        adjust = rotate("z", sign * 5 * amount) * rotate("y", sign * 3 * amount)
        world[name] = facing * adjust * facing.inv() * world[name]


def posture(world, rig, facing, standing, running):
    # Separate the cranial markers from the base of the neck. The source
    # neck vector already includes the forward offset in the target bind.
    chest = "spine_02"
    if standing:
        for name, pitch in (("spine_01", -5), (chest, -7)):
            world[name] = rotate("x", pitch) * world[name]
    torso = world[chest] * rig.rest[chest].inv()
    gaze = rotate("x", -1 if running else -3) * world["head"] * rig.rest["head"].inv()
    neck = torso * R.from_rotvec(.42 * (torso.inv() * gaze).as_rotvec())
    world["neck_01"] = facing * rotate("x", -7) * facing.inv() * neck * rig.rest["neck_01"]
    world["head"] = gaze * rig.rest["head"]
    open_shoulders(world, facing, .65 if running else 1)


def relaxed_arms(world, facing, standing):
    # Let the humerus hang out from the rib cage. Most of the clearance
    # comes from the elbow, leaving the forearm close to vertical at rest.
    for sign, s in SIDES:
        upper = rotate("z", sign * (8 if standing else 6)) * rotate("x", 6 if standing else 2)
        lower = rotate("z", sign * (5 if standing else 4)) * rotate("x", -6 if standing else -3)
        world["upperarm"+s] = facing * upper * facing.inv() * world["upperarm"+s]
        world["lowerarm"+s] = facing * lower * facing.inv() * world["lowerarm"+s]
        world["hand"+s] = facing * rotate("x", -2) * facing.inv() * world["hand"+s]


def arm_swing(world, rig, facing, running):
    # Drive the extra arc from the opposite leg. Preserve the capture's
    # asymmetry, forearm flexion and timing, including across diagonal steps.
    feet = []
    for _, s in SIDES:
        foot = sum(world[a+s].apply(rig.offset[b+s])
                   for a, b in (("thigh", "calf"), ("calf", "foot")))
        feet.append(foot + world["pelvis"].apply(rig.offset["thigh" + s]))
    separation = facing.inv().apply(feet[1] - feet[0])[:, 2]
    swing = smooth_loop(separation, .045)
    swing /= np.max(np.abs(swing))
    velocity = np.gradient(smooth_loop(swing, .04))
    velocity[[0, -1]] = (velocity[0] + velocity[-1]) * .5
    velocity /= np.max(np.abs(velocity))
    for sign, s in SIDES:
        reach = sign * swing
        # Elbows clear the ribs on the backswing and draw inward on the drive.
        arc = rotate("x", 1 - 20 * reach if running else 4 - 13 * reach)
        spread = rotate("z", sign * ((10 - 8 * reach) if running else -4 * reach))
        shoulder = rotate("y", -4 * swing) * rotate("z", 1.5 * swing)
        world["clavicle"+s] = facing * shoulder * facing.inv() * world["clavicle"+s]
        upper = facing * spread * arc * facing.inv()
        lower = facing * arc * facing.inv()
        world["upperarm"+s] = upper * world["upperarm"+s]
        world["lowerarm"+s] = lower * world["lowerarm"+s]
        follow = facing * rotate("x", sign * (6 if running else 3) * velocity) * facing.inv()
        world["hand"+s] = follow * lower * world["hand"+s]
        if running:
            # Turn the bent arm outward as the elbow passes behind the
            # shoulder. Rotating about the humerus keeps the elbow on its
            # captured path while the hand clears the waist.
            axis = world["upperarm"+s].apply(rig.offset["lowerarm"+s])
            axis /= np.linalg.norm(axis, axis=1, keepdims=True)
            back = smooth_loop(ease(-facing.inv().apply(axis)[:, 2] / .55), .02)
            twist = R.from_rotvec(axis * np.deg2rad(-sign * 18 * back[:, None]))
            for joint in ("upperarm", "lowerarm", "hand"):
                world[joint+s] = twist * world[joint+s]


def stance(world, rig, root, fit_chain):
    # The captured pose locks the left knee. Lower the hips just enough to
    # relax both knees, keeping the front-to-back stagger and sole heights.
    sink = .007
    root[:, 1] -= sink
    for sign, s in SIDES:
        thigh, shin, foot = "thigh"+s, "calf"+s, "foot"+s
        hip = root + world["pelvis"].apply(rig.offset[thigh])
        upper = world[thigh].apply(rig.offset[shin])
        lower = world[shin].apply(rig.offset[foot])
        goal = upper + lower
        width = np.linalg.norm(rig.rest["clavicle"+s].apply(rig.offset["upperarm"+s]))
        goal[:, 0] = sign * .94 * width - hip[:, 0]
        goal[:, 1] += sink
        pole = np.array([sign * .19, 0, 1])
        fit_chain(world, thigh, shin, upper, lower, goal, pole)
        yaw = np.arctan2(*(world[foot] * rig.rest[foot].inv()).apply([0, 0, 1]).mean(0)[::2])
        turn = R.from_euler("y", np.deg2rad(sign * 7) - yaw)
        for joint in (foot, "ball"+s):
            world[joint] = turn * world[joint]


def foot_roll(world, rig, root, phase, facing, running, fit_chain):
    # Calibrate each shoe at mid-stance. The lowest ankle sample can be a
    # heel strike, particularly in the walk, leaving the heel up for a step.
    contacts = []
    for sign, s in SIDES:
        foot, toe = "foot" + s, "ball" + s
        shoe = world[foot] * rig.rest[foot].inv()
        u = (phase + (0 if sign > 0 else .5)) % 1
        flat = (u > .11) & (u < (.21 if running else .36))
        pitch = np.arcsin(-shoe.apply([0, 0, 1])[:, 1])
        shoe = shoe * R.from_euler("x", -np.median(pitch[flat]))
        # Center the two boots on their own tracks, with a little toe-out.
        forward = facing.inv().apply(shoe[flat].apply([0, 0, 1])).mean(0)
        yaw = np.arctan2(forward[0], forward[2])
        shoe = R.from_euler("y", np.deg2rad(sign * (3 if running else 5)) - yaw) * shoe
        if running:
            plant = ease((u - .04) / .07) * ease((.31 - u) / .08)
        else:
            plant = ease((u - .03) / .11) * ease((.48 - u) / .12)
            shoe = shoe * rotate("x", .78 * plant * np.degrees(np.arcsin(shoe.apply([0, 0, 1])[:, 1])))
        pitch = np.degrees(np.arcsin(-shoe.apply([0, 0, 1])[:, 1]))
        # Keep the toe pad on the ground as the heel rolls up, then let
        # the toes straighten as the foot clears the floor.
        release = .44 if running else .68
        flex = np.clip(pitch, 0, 32) * ease((release - u) / .13)
        ball = shoe * rotate("x", -smooth_loop(flex, .014))
        world[foot] = shoe * rig.rest[foot]
        world[toe] = ball * rig.rest[toe]
        toe_base = world[foot].apply(rig.offset[toe])
        bottom = np.minimum.reduce([shoe.apply([0, -.103, -.045])[:, 1],
                                    toe_base[:, 1] + ball.apply([0, -.023, 0])[:, 1],
                                    toe_base[:, 1] + ball.apply([0, -.012, .055])[:, 1]])
        thigh, shin = "thigh" + s, "calf" + s
        upper = world[thigh].apply(rig.offset[shin])
        lower = world[shin].apply(rig.offset[foot])
        ankle = root + world["pelvis"].apply(rig.offset[thigh]) + upper + lower
        # Keep the sole still through the weight transfer. Scale foot spacing
        # to the pelvis and guide each knee along its own line of travel.
        step = facing.inv().apply(ankle)
        width = abs(rig.rest["pelvis"].apply(rig.offset[thigh])[0])
        track = step.copy()
        if running:
            # The source runner lands across the centreline. Keep the heel
            # under the raised knee during recovery and narrow on touchdown.
            sweep = ease((u - .24) / .28) * ease((.99 - u) / .23)
            track[:, 0] = sign * width * (.83 + .20 * sweep)
            # Preserve the two different strike times, removing stance drift.
            advance = step[:, 2] + u * 2.42  # metres per complete running stride
            track[:, 2] += plant * (np.mean(advance[flat]) - advance)
            pole = facing.apply([.025 * sign, 0, 1])
        else:
            track[:, 0] = sign * width + .35 * (1 - plant) * (step[:, 0] - np.mean(step[flat, 0]))
            track[:, 2] += plant * ((.24 - u) * 1.50 - step[:, 2])
            pole = facing.apply([-.035 * sign, 0, 1])
        goal = upper + lower + facing.apply(track - step)
        contacts.append((thigh, shin, upper, lower, goal, pole, ankle[:, 1] + bottom))

    floor = np.minimum(contacts[0][-1], contacts[1][-1])
    # Preserve the float phase between running contacts. Transfer most of
    # the remaining error to the pelvis so the planted knee can stay soft.
    correction = smooth_loop(floor, .022)
    if running:
        correction *= ease((.055 - floor) / .045)
    root[:, 1] -= correction
    for _, _, _, _, goal, _, height in contacts:
        error = height - correction
        goal[:, 1] -= error * ease((.014 - error) / .014)

    if not running:
        # Matching the source hip height leaves the support leg bent by 30
        # degrees throughout mid-stance on this rig. Rise over the support
        # foot, allowing the knee to yield during loading, then extend.
        available = []
        for i, (_, _, upper, lower, goal, _, _) in enumerate(contacts):
            u = (phase + .5 * i) % 1
            load = np.exp(-((u - .105) / .08)**2)
            flexion = np.deg2rad(10 + 7 * load)
            a, b = np.linalg.norm(upper[0]), np.linalg.norm(lower[0])
            span_sq = a*a + b*b + 2*a*b*np.cos(flexion)
            rise = np.sqrt(span_sq - goal[:, 0]**2 - goal[:, 2]**2) + goal[:, 1]
            available.append(rise)
        lift = smooth_loop(np.maximum(0, np.minimum(*available)), .027)
        root[:, 1] += lift
        for _, _, _, _, goal, _, _ in contacts:
            goal[:, 1] -= lift

    for thigh, shin, upper, lower, goal, pole, _ in contacts:
        fit_chain(world, thigh, shin, upper, lower, goal, pole)


def align_run(world, rig, travel):
    # Retain the sagittal lean and shoulder counter-swing. Correct the
    # performer's lateral bias relative to travel, including on diagonals.
    for name, keep in (("pelvis", .52), ("spine_01", .65), ("spine_02", .72)):
        frame = travel.inv() * world[name] * rig.rest[name].inv()
        forward = frame.apply([0, 0, 1])
        yaw = np.arctan2(forward[:, 0], forward[:, 2])
        correction = keep * (yaw - yaw[:-1].mean()) - yaw
        world[name] = R.from_euler("y", correction[:, None]) * world[name]


def refine_locomotion(clips, rig, fit_chain):
    for name, (times, tracks) in clips.items():
        standing = name == "stand_idle"
        if not standing and not name.startswith(("stride_walk", "stride_run")):
            continue
        world = world_rotations(tracks, rig)
        running = name.startswith("stride_run")
        torso = world["spine_02"] * rig.rest["spine_02"].inv()
        forward = torso.apply([0, 0, 1]).mean(0)
        facing = R.from_euler("y", np.arctan2(forward[0], forward[2]))
        # The chest carries a few degrees of yaw bias relative to actual travel.
        travel = R.from_euler("y", round(np.arctan2(forward[0], forward[2]) * 4/np.pi) * np.pi/4)
        forward_stride = name in ("stride_walk", "stride_run") or name.endswith(("_fr", "_fl"))
        if running and forward_stride:
            align_run(world, rig, travel)
        posture(world, rig, facing, standing, running)
        if not running:
            relaxed_arms(world, facing, standing)
        root = tracks[rig.joints["pelvis"], "translation"]
        if standing:
            stance(world, rig, root, fit_chain)
        elif forward_stride:
            if not running:
                # A 1.50 m stride in 0.97 s at the controller's walking pace.
                times *= .97 / times[-1]
                world["spine_02"] = facing * rotate("x", 2) * facing.inv() * world["spine_02"]
            arm_swing(world, rig, facing, running)
            foot_roll(world, rig, root, times / times[-1], travel, running, fit_chain)
        local_rotations(tracks, rig, world)
