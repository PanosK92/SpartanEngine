"""Retarget selected CMU and 100STYLE BVH takes to Spartan's human rigs."""
import hashlib
import json
import subprocess
import sys
import tempfile
import urllib.request
from functools import lru_cache
from pathlib import Path

import numpy as np
from scipy.ndimage import gaussian_filter1d
from scipy.spatial.transform import Rotation as R

PROJECT = Path(__file__).resolve().parents[2] / "binaries/project"
CMU = "https://raw.githubusercontent.com/una-dinosauria/cmu-mocap/master/data/"
STYLE = "https://drive.usercontent.google.com/download?export=download&confirm=t&id="
# Source identifiers and checksums pin both the skeleton and the frame selections.
SOURCES = {
    "35_01": (CMU + "035/35_01.bvh",
        "91d947f840845d00054dd331cb7e5c6a0195ee56406dc43273dbdc26467bc066"),
    "35_19": (CMU + "035/35_19.bvh",
        "5bd0b9ba5989adf696e0b3d67c3fdb8d394d1ace52eea4755d405fa344ffc8d5"),
    "136_09": (CMU + "136/136_09.bvh",
        "f958ad4cfc516b025da94eb1085b7ded2f34e0fad2c0520fb554a29794b28c33"),
    "136_11": (CMU + "136/136_11.bvh",
        "8c8880998ff96a272e0b90e849fa2343d327cc5165efc7fbbf3388136e7c6706"),
    "118_01": (CMU + "118/118_01.bvh",
        "ff858993d4d2a0e755cd758e9588db90ab4b8ea42f5ddcad1b7bbef6b357326f"),
    "133_03": (CMU + "133/133_03.bvh",
        "e9b4f8c00a5cf26595167d87269b577703aea7f34b51a8a2bbcf6e820189fc36"),
    "114_05": (CMU + "114/114_05.bvh",
        "55e702a0a1e212202bf273b83cd107becd6a536059f0bb305899ccfa02e9c38d"),
    "Neutral_ID": (STYLE + "1Vnz5wnFmOztNzaSBHjSt9v6y0pl0FK8X",
        "71aead2e3246bdb47a5b839cb3e60e0574e9a1a046c071cc147e2922a35f259f"),
    "Neutral_BW": (STYLE + "1pmJ3GAceoi04kCmXsHvC56TJzKDEHh02",
        "cfa225ff3a29a38d11ecd1b72fa0d917ca6c3dc3b24b3d09a4cb5c28ee9dc5b9"),
    "Neutral_BR": (STYLE + "1eCSLTiE0jAjVxM2A8Ln15iM3rieSkp1v",
        "5661951058a5ec50e02a6708a5f9d3ccd09ff768051584cac9611aee8402ea13"),
    "Neutral_SW": (STYLE + "1HzUccloKCjQgpObQ0ZXTEDW7-RllNwHX",
        "07225ded6df11c4eb97a7b42e6121a9e985ae7e8d0f56f9ca971429f9c507ad9"),
    "Neutral_SR": (STYLE + "1emz3b6EVwKskWyG4Fv8eDHPWRGv3Trbn",
        "804046d4d29109515fa3f6268f85873bab1dc3d08b87dabbe644eddbf00aec71"),
    "Crouched_SW": (STYLE + "1KFo6eDIqQyaCgsxL09SsaPxdW003rhEx",
        "e23e286f6b8479535f021460825fc7a8981b658935ea118501c1c59a0b8059cf"),
}


def unit(v):
    return v / np.linalg.norm(v, axis=-1, keepdims=True)


def aim(source, target):
    a, b = unit(source), unit(target)
    return R.from_quat(np.column_stack((np.cross(a, b), 1 + (a*b).sum(axis=-1))))


class Rig:
    def __init__(self, path):
        self.path = path
        self.doc = doc = json.loads(path.read_text(encoding="utf8"))
        self.buffer = path.with_suffix(".motion.bin")
        self.data = bytearray()
        if len(doc["buffers"]) == 2 and doc["buffers"][1]["uri"] == self.buffer.name:
            # Generated views are contiguous at the end of the file.
            views = doc["bufferViews"]
            first = next(i for i, view in enumerate(views) if view["buffer"] == 1)
            cut = next(i for i, acc in enumerate(doc["accessors"]) if acc["bufferView"] >= first)
            if any(v["buffer"] != 1 for v in views[first:]) or any(
                    a["bufferView"] < first for a in doc["accessors"][cut:]):
                raise ValueError("Unexpected data after the motion buffer")
            doc["animations"] = [a for a in doc["animations"] if a["samplers"][0]["input"] < cut]
            del views[first:], doc["accessors"][cut:], doc["buffers"][1:]
        if len(doc["buffers"]) != 1:
            raise ValueError("Expected the original single-buffer human rig")
        self.source = (path.parent / doc["buffers"][0]["uri"]).read_bytes()
        nodes = doc["nodes"]
        self.joints = {nodes[i]["name"]: i for i in doc["skins"][0]["joints"]}
        self.parent = {nodes[c]["name"]: name for name, i in self.joints.items()
                       for c in nodes[i].get("children", [])}
        self.offset = {}
        self.rest = {}
        idle = self.read("idle")
        for name, i in self.joints.items():
            self.offset[name] = idle[i, "translation"][0]
            self.rest[name] = self.rest.get(self.parent.get(name), R.identity()) * R.from_quat(
                idle[i, "rotation"][0])

    def read(self, name):
        clip = next(a for a in self.doc["animations"] if a["name"] == name)
        tracks = {}
        for channel in clip["channels"]:
            sampler = clip["samplers"][channel["sampler"]]
            acc = self.doc["accessors"][sampler["output"]]
            view = self.doc["bufferViews"][acc["bufferView"]]
            offset = view.get("byteOffset", 0) + acc.get("byteOffset", 0)
            width = {"VEC3": 3, "VEC4": 4}[acc["type"]]
            target = channel["target"]
            tracks[target["node"], target["path"]] = np.frombuffer(
                self.source, "<f", acc["count"] * width, offset).reshape(-1, width)
        return tracks

    def accessor(self, values, kind):
        if not np.isfinite(values).all():
            raise ValueError("Invalid motion sample")
        data = np.asarray(values, dtype="<f").tobytes()
        views, acc = self.doc["bufferViews"], self.doc["accessors"]
        views.append(dict(buffer=1, byteOffset=len(self.data), byteLength=len(data)))
        self.data.extend(data)
        acc.append(dict(bufferView=len(views)-1, componentType=5126, count=len(values), type=kind))
        if kind == "SCALAR":
            acc[-1].update(min=[0], max=[float(np.float32(values[-1]))])
        return len(acc)-1

    def write(self, name, duration, tracks, loop=False):
        if any(a["name"] == name for a in self.doc["animations"]):
            raise ValueError(f"Clip already exists: {name}")
        channels, samplers = [], []
        count = len(next(iter(tracks.values())))
        times = self.accessor(np.linspace(0, duration, count), "SCALAR")
        for (node, path), values in tracks.items():
            values = values.copy()
            if path == "rotation":
                # Avoid long arcs between equivalent quaternion representations.
                flip = (values[1:] * values[:-1]).sum(axis=1) < 0
                values[1:] *= np.cumprod(np.where(flip, -1, 1))[:, None]
            if loop:
                np.testing.assert_allclose(values[0], values[-1], atol=1e-5)
            channels.append(dict(sampler=len(samplers), target=dict(node=node, path=path)))
            output = self.accessor(values, "VEC4" if path == "rotation" else "VEC3")
            samplers.append(dict(input=times, output=output, interpolation="LINEAR"))
        self.doc["animations"].append(dict(name=name, channels=channels, samplers=samplers))

    def save(self):
        credits = ("Mocap: CMU Graphics Lab, NSF EIA-0196217, mocap.cs.cmu.edu; "
                   "The 100STYLE Dataset - Ian Mason, https://www.ianxmason.com/100style/ "
                   "CC BY 4.0 https://creativecommons.org/licenses/by/4.0/ (trimmed and retargeted)")
        original = self.doc["asset"].get("copyright", "").split("Mocap: CMU Graphics Lab")[0].rstrip(" |")
        self.doc["asset"]["copyright"] = " | ".join(filter(None, (original, credits)))
        self.doc["buffers"].append(dict(uri=self.buffer.name, byteLength=len(self.data)))
        self.buffer.write_bytes(self.data)
        temp = self.path.with_suffix(".gltf.tmp")
        temp.write_text(json.dumps(self.doc, separators=(",", ":")), encoding="utf8")
        temp.replace(self.path)
        print(self.path, len(self.data), "motion bytes")


@lru_cache(maxsize=2)
def capture(directory, name):
    path = directory / (name + ".bvh")
    url, digest = SOURCES[name]
    if path.exists():
        data = path.read_bytes()
    else:
        with urllib.request.urlopen(url, timeout=60) as response:
            data = response.read()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"Unexpected recording for {name} from {url}")

    if not path.exists():
        path.write_bytes(data)

    # Both archives use root XYZ translation and intrinsic Euler joints, but
    # with different channel orders, rest orientations, lengths and sample rates.
    header, motion = data.decode("ascii").split("MOTION")
    stack, joints = [], []
    for line in header.splitlines():
        token = line.split()
        if not token:
            continue
        if token[0] in ("ROOT", "JOINT", "End"):
            joint = token[1]
        elif token[0] == "{":
            stack.append(joint)
        elif token[0] == "}":
            stack.pop()
        elif token[0] == "OFFSET":
            offset = np.array(token[1:], float)
        elif token[0] == "CHANNELS":
            order = "".join(axis[0] for axis in token[-3:])
            joints.append((joint, stack[-2] if len(stack) > 1 else None, offset, order))

    size, interval, samples = motion.strip().split("\n", 2)
    frames = int(size.split()[-1])
    fps = round(1 / float(interval.split()[-1]))
    samples = np.fromstring(samples, sep=" ").reshape(frames, len(joints)*3 + 3)
    pos, rot = {}, {}
    for i, (joint, parent, offset, order) in enumerate(joints):
        local = R.from_euler(order, samples[:, 3*i+3:3*i+6], degrees=True)
        pos[joint] = pos[parent] + rot[parent].apply(offset) if parent else samples[:, :3]
        rot[joint] = rot[parent]*local if parent else local
    return pos, rot, fps


def frame(up, across):
    y = unit(up)
    z = unit(np.cross(across, y))
    return R.from_matrix(np.stack((np.cross(y, z), y, z), axis=-1))


def fit_chain(world, first, second, upper, lower, goal):
    """Keep the captured bend plane and both bone lengths at a changed contact."""
    axis = unit(goal)
    bend = unit(upper-axis*(axis*upper).sum(1)[:, None])
    a, b = np.linalg.norm(upper[0]), np.linalg.norm(lower[0])
    dist = np.clip(np.linalg.norm(goal, axis=1), abs(a-b)+.001, a+b-.001)
    along = (a*a-b*b+dist**2)/(2*dist)
    adjusted = axis*along[:, None]+bend*np.sqrt(np.maximum(0, a*a-along**2))[:, None]
    world[first] = aim(upper, adjusted)*world[first]
    world[second] = aim(lower, axis*dist[:, None]-adjusted)*world[second]


def fit_palms(rig, world, root, armrests, reference):
    # The actor is seated on an armchair. Adapt only the contact portion
    # to the two props, reusing the model's palm orientation on each surface.
    pose = reference.read("sit_chair_idle" if armrests else "sit_idle")
    contact = {}
    for bone, i in reference.joints.items():
        contact[bone] = contact.get(reference.parent.get(bone), R.identity()) * R.from_quat(pose[i, "rotation"][0])
    weight = np.clip((.74-root[:, 1])/.17, 0, 1)
    weight = (weight*weight*(3-2*weight))[:, None]
    for sign, suffix in ((1, ".l"), (-1, ".r")):
        upper, fore, hand = (name+suffix for name in ("upperarm", "lowerarm", "hand"))
        clavicle = "clavicle"+suffix
        shoulder = root.copy()
        for parent, child in (("pelvis","spine_01"), ("spine_01","spine_02"), ("spine_02",clavicle)):
            shoulder += world[parent].apply(rig.offset[child])
        collar = world["spine_02"]*rig.rest["spine_02"].inv()*rig.rest[clavicle]
        shoulder += collar.apply(rig.offset[upper])
        arm = world[upper].apply(rig.offset[fore])
        radius = world[fore].apply(rig.offset[hand])
        target = [sign*.38, .665, -.24] if armrests else [sign*.17, .625, -.06]
        goal = (arm+radius)*(1-weight) + (target-shoulder)*weight
        fit_chain(world, upper, fore, arm, radius, goal)
        relaxed = world[fore]*rig.rest[fore].inv()*rig.rest[hand]
        world[hand] = relaxed*R.from_rotvec((relaxed.inv()*contact[hand]).as_rotvec()*weight)


def take(rig, directory, name, first, last, kind, direction=0, reference=None):
    pos, rot, fps = capture(directory, name)
    cmu = name[0].isdigit()
    sl = slice(first, last+1)
    hip, knee, foot, toe, arm, elbow, wrist = (
        ("UpLeg", "Leg", "Foot", "ToeBase", "Arm", "ForeArm", "Hand") if cmu else
        ("Hip", "Knee", "Ankle", "Toe", "Shoulder", "Elbow", "Wrist"))
    pelvis = (pos["Left"+hip] + pos["Right"+hip]) * .5
    length = sum(np.linalg.norm(pos["Left"+a][first]-pos["Left"+b][first])
                 for a, b in ((hip, knee), (knee, foot)))
    scale = sum(np.linalg.norm(rig.offset[k]) for k in ("calf.l", "foot.l")) / length
    forward = rot["Hips"][sl].apply([0, 0, 1]).mean(0)
    delta = pelvis[last] - pelvis[first]
    if kind == "stride":
        heading = np.arctan2(delta[0], delta[2]) + np.deg2rad(direction)
    else:
        heading = np.arctan2(forward[0], forward[2])
    facing = R.from_euler("y", -heading)
    p = {k: facing.apply(v[sl]-pelvis[sl])*scale for k, v in pos.items()}
    hips = facing.apply(pelvis[sl])*scale
    root = hips - hips.mean(0)
    if kind == "stride":
        root[:, [0, 2]] -= np.linspace(-.5, .5, len(root))[:, None]*(root[-1]-root[0])[[0, 2]]
    elif kind in ("flight", "landing"):
        root[:, [0, 2]] = 0  # horizontal travel belongs to the controller

    rest = rig.rest
    world = {}
    # Reconstruct anatomical frames from markers instead of transferring local
    # Euler angles between incompatible reference poses.
    shoulders = p["Left"+arm] - p["Right"+arm]
    chest = (p["Left"+arm] + p["Right"+arm])*.5
    lateral = p["Left"+hip] - p["Right"+hip]
    spine = p["Spine" if cmu else "Chest2"]
    torso = frame(chest-spine if not kind.startswith("seat") else chest, shoulders)
    lower = frame(spine, lateral)
    world["pelvis"] = lower*rest["pelvis"]
    world["spine_01"] = frame(chest, lateral+shoulders)*rest["spine_01"]
    world["spine_02"] = torso*rest["spine_02"]
    world["neck_01"] = frame(p["Head"]-chest, shoulders)*rest["neck_01"]
    head = facing*rot["Head"][sl]
    # The markers report the skull frame, with a different neutral pitch
    # per performer. Retain the recorded head movement about the mean gaze.
    world["head"] = head*head.mean().inv()*rest["head"]

    def vector(bone, child):
        return rest[bone].apply(rig.offset[child])

    soles = []
    ankles = []
    for side, suffix in (("Left", ".l"), ("Right", ".r")):
        for joint, end, bone, child, parent in (
                (hip, knee, "thigh", "calf", lower),
                (knee, foot, "calf", "foot", lower),
                (arm, elbow, "upperarm", "lowerarm", torso),
                (elbow, wrist, "lowerarm", "hand", torso)):
            target = p[side+end]-p[side+joint]
            source = parent.apply(vector(bone+suffix, child+suffix))
            world[bone+suffix] = aim(source, target)*parent*rest[bone+suffix]

        # Match the direction of the shoe and calibrate sole pitch from
        # the lowest (weight-bearing) samples of this performer's ankle.
        shoe = p[side+toe]-p[side+foot]
        ankle_y = pos[side+foot][sl, 1]
        contact = ankle_y <= np.percentile(ankle_y, 25)
        # Keep the recorded 3D ankle rotation even as the toe passes
        # through vertical. Projecting its heading there flips the shoe.
        sole = facing*rot[side+foot][sl]
        axis = shoe[contact].mean(0)
        neutral = R.from_euler("y", np.arctan2(axis[0], axis[2]))
        shoe_rot = sole*sole[contact].mean().inv()*neutral
        world["foot"+suffix] = shoe_rot*rest["foot"+suffix]
        ankle = sum(world[a+suffix].apply(rig.offset[b+suffix])
                    for a, b in (("thigh", "calf"), ("calf", "foot")))
        ankle += world["pelvis"].apply(rig.offset["thigh"+suffix])
        ankles.append(ankle)
        soles.append(ankle[:, 1] + shoe_rot.apply([0, -.103, .16])[:, 1])
        soles.append(ankle[:, 1] + shoe_rot.apply([0, -.103, -.045])[:, 1])

    floor = np.min(soles, axis=0)
    if kind == "flight":
        # The controller supplies the jump arc. Keep the supporting shoe relative to that arc.
        root[:, 1] = -gaussian_filter1d(floor, fps*.025)
    elif kind == "stride":
        if np.linalg.norm(delta)*scale*fps/(last-first) > 1.35:
            # A running stride has a flight interval. Only use the support
            # samples to recover the floor, preserving recorded vertical travel.
            root[:, 1] -= np.percentile(root[:, 1]+floor, 10)
        else:
            root[:, 1] = -gaussian_filter1d(floor, fps*.024)
    else:
        root[:, 1] = -gaussian_filter1d(floor, fps*.018)
    if kind.startswith("seat"):
        # Keep both shoes anchored while the recorded hips travel back to
        # the cushion. The entity stays at the seat throughout the take.
        root[:, [0, 2]] = -(ankles[0]+ankles[1])[:, [0, 2]]*.5
        root[:, 2] += .035  # entity origin at the approach point, 37 cm ahead of the cushion
        # Fit the capture chair to the 46 cm cushion. Rotate the thighs
        # toward the measured seat while preserving both ankle contacts.
        lower_by = .05*np.clip((.94-root[:, 1])/.34, 0, 1)
    elif name == "Crouched_SW":
        # This actor uses a higher crouch. Match CMU 136's median hip
        # height without changing the captured shoe paths or step timing.
        lower_by = np.median(root[:, 1]) - .79
    else:
        lower_by = None
    if lower_by is not None:
        for suffix in (".l", ".r"):
            thigh, shin = "thigh"+suffix, "calf"+suffix
            femur = world[thigh].apply(rig.offset[shin])
            tibia = world[shin].apply(rig.offset["foot"+suffix])
            goal = femur + tibia
            goal[:, 1] += lower_by
            fit_chain(world, thigh, shin, femur, tibia, goal)
        root[:, 1] -= lower_by
    if kind.startswith("seat"):
        fit_palms(rig, world, root, kind == "seat_chair", reference)

    tracks = {(rig.joints["pelvis"], "translation"): root}
    for bone, i in rig.joints.items():
        parent = rig.parent.get(bone)
        if bone in world:
            local = world[parent].inv()*world[bone] if parent else world[bone]
            tracks[i, "rotation"] = local.as_quat()
        else:
            # Keep the character's relaxed fingers, wrist and toe bind offsets.
            offset = rest[parent].inv()*rest[bone]
            world[bone] = world[parent]*offset
            tracks[i, "rotation"] = np.tile(offset.as_quat(), (len(root), 1))
    return tracks, fps


def emit(rig, label, clip, start=0, stop=None, loop=False, shift=0):
    tracks, fps = clip
    samples = {}
    for key, data in tracks.items():
        x = data[start:stop].copy()
        if key[1] == "rotation":
            x[1:] *= np.cumprod(np.where(np.sum(x[1:]*x[:-1], axis=1) < 0, -1, 1))[:, None]
        if loop:
            # Close small pose drift between corresponding foot contacts
            # and smooth the velocity across the wrap.
            x -= np.linspace(-.5, .5, len(x))[:, None]*(x[-1]-x[0])
            x = gaussian_filter1d(x[:-1], fps*.016, axis=0, mode="wrap")
            x = np.roll(x, shift, axis=0)
            x = np.vstack((x, x[0]))
        if key[1] == "rotation":
            x = unit(x)
        samples[key] = x
    duration = (len(next(iter(samples.values())))-1)/fps
    rig.write(label, duration, samples, loop)


def bake(path, directory, reference):
    rig = Rig(path)
    # Zero-based BVH frame ranges, inclusive. Diagonal travel reorients the
    # captured forward/backward take; side steps use separate performances.
    for gait, front, back, right, left in (
        ("walk", ("35_01",148,284), ("Neutral_BW",6089,6158), ("Neutral_SW",5545,5617), ("Neutral_SW",833,911)),
        ("run", ("35_19",27,114), ("Neutral_BR",4615,4654), ("Neutral_SR",2696,2735), ("Neutral_SR",552,595)),
        ("low", ("136_09",590,741), ("136_11",414,594), ("Crouched_SW",4948,5017), ("Crouched_SW",4557,4626))):
        for suffix, source, direction, shift in (
                ("", front, 0, 0), ("_fr", front, 45, 0), ("_fl", front, -45, 0),
                ("_b", back, 180, .5), ("_br", back, 135, .5), ("_bl", back, -135, .5),
                ("_r", right, 90, .5), ("_l", left, -90, 0)):
            clip = take(rig, directory, *source, "stride", direction)
            emit(rig, "stride_"+gait+suffix, clip, loop=True, shift=round((source[2]-source[1])*shift))
    emit(rig, "stand_idle", take(rig, directory, "Neutral_ID", 590, 1070, "idle"), loop=True)
    emit(rig, "crouch_idle", take(rig, directory, "136_09", 174, 274, "idle"), loop=True)
    for prefix, name, begin, contact, end in (("jump", "118_01", 398, 469, 551),
                                              ("leap", "133_03", 727, 797, 847)):
        emit(rig, prefix+"_flight", take(rig, directory, name, begin, contact, "flight"))
        emit(rig, prefix+"_recover", take(rig, directory, name, contact, end, "landing"))
    for prefix in ("seat", "seat_chair"):
        chair = take(rig, directory, "114_05", 1910, 2460, prefix, reference=reference)
        emit(rig, prefix+"_lower", chair, 0, 268)
        emit(rig, prefix+"_rest", chair, 267, 358, loop=True)
        emit(rig, prefix+"_rise", chair, 357)
    return rig


def main():
    pending = []
    for filename in ("human_example.patch", "rubra.patch"):
        patch = Path(__file__).with_name(filename).resolve()
        apply = ["git", "apply", "--ignore-space-change", str(patch)]
        installed = subprocess.run(apply + ["--reverse", "--check"], cwd=PROJECT.parents[1],
                                   stderr=subprocess.DEVNULL).returncode == 0
        if not installed:
            subprocess.run(apply + ["--check"], cwd=PROJECT.parents[1], check=True)
            pending.append(apply)
    human = PROJECT / "human_example_resources/models/metahuman/metahuman.gltf"
    player = PROJECT / "models/human_male/human_male.gltf"
    reference = Rig(human)
    with tempfile.TemporaryDirectory() as tmp:
        sources = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(tmp)
        sources.mkdir(parents=True, exist_ok=True)
        rigs = [bake(path, sources, reference) for path in (player, human)]
        for rig in rigs:
            rig.save()
    for command in pending:
        subprocess.run(command, cwd=PROJECT.parents[1], check=True)


if __name__ == "__main__":
    main()
