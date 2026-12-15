"""Bind MetaHuman groom curves to a Spartan glTF head using the authored root UVs."""
import argparse
import json
from pathlib import Path
import shutil
import struct

import numpy as np
from PIL import Image
from scipy.spatial import cKDTree


def face_mesh(path):
    doc = json.loads(path.read_text(encoding="utf8"))
    primitive = next(p for m in doc["meshes"] for p in m["primitives"]
                     if doc["materials"][p["material"]]["name"] == "mh_face")
    data = (path.parent / doc["buffers"][0]["uri"]).read_bytes()

    def read(index, columns):
        a = doc["accessors"][index]
        v = doc["bufferViews"][a["bufferView"]]
        dtype = {5123: "<u2", 5125: "<u4", 5126: "<f4"}[a["componentType"]]
        stride = v.get("byteStride", columns * np.dtype(dtype).itemsize)
        return np.ndarray((a["count"], columns), dtype, buffer=data,
                          offset=v.get("byteOffset", 0) + a.get("byteOffset", 0),
                          strides=(stride, np.dtype(dtype).itemsize))

    tri = read(primitive["indices"], 1).reshape(-1, 3)
    face = read(primitive["attributes"]["POSITION"], 3)
    uv = read(primitive["attributes"]["TEXCOORD_0"], 2)
    return face[tri].astype(float), uv[tri].astype(float)


def barycentric(points, t):
    a = t[:, :, 1] - t[:, :, 0]
    b = t[:, :, 2] - t[:, :, 0]
    d = points[:, None] - t[:, :, 0]

    def cross(l, r):
        return l[..., 0]*r[..., 1] - l[..., 1]*r[..., 0]

    det = cross(a, b)
    det[abs(det) < 1e-13] = np.nan
    u, v = cross(d, b)/det, cross(a, d)/det
    return np.stack([1-u-v, u, v], -1)


def bind_roots(roots, triangles, atlas):
    # A nearest vertex lookup leaves holes between roots. Find the containing
    # UV triangle and retain its barycentrics for animated facial attachments.
    tree = cKDTree(atlas.mean(axis=1))
    indices, weights = [], []
    roots = roots * [1, -1] + [0, 1]
    for start in range(0, len(roots), 2048):
        chunk = roots[start:start+2048]
        _, candidates = tree.query(chunk, k=24)
        t = atlas[candidates]
        w = barycentric(chunk, t)
        best = np.nanargmax(w.min(-1), axis=1)
        rows = np.arange(len(chunk))
        weights.append(w[rows, best])
        indices.append(candidates[rows, best])
    w = np.concatenate(weights).clip(0, 1)
    w /= w.sum(1, keepdims=True)
    return triangles[np.concatenate(indices)], w


def resample(path, nodes):
    raw = path.read_bytes()
    offset = 0
    curves, roots = [], []
    while offset < len(raw):
        n, u, v = struct.unpack_from("<Iff", raw, offset)
        curve = np.frombuffer(raw, "<f4", n*4, offset+12).reshape(n, 4)
        offset += 12 + 16*n
        if n >= 2:
            curves.append(curve)
            roots.append((u, v))
    out = np.empty((len(curves), nodes, 4))
    sizes = np.array([len(c) for c in curves])
    for size in np.unique(sizes):
        ids = np.flatnonzero(sizes == size)
        p = np.stack([curves[i] for i in ids]).astype(float)
        s = np.linalg.norm(np.diff(p[:, :, :3], axis=1), axis=2).cumsum(1)
        s = np.pad(s, ((0, 0), (1, 0)))
        row = np.arange(len(ids))
        for k, t in enumerate(np.linspace(0, 1, nodes)):
            target = t*s[:, -1]
            j = ((s < target[:, None]).sum(1)-1).clip(0, size-2)
            f = (target - s[row, j]) / np.maximum(s[row, j+1] - s[row, j], 1e-12)
            out[ids, k] = p[row, j] + f[:, None]*(p[row, j+1]-p[row, j])
    return np.array(roots), out


def lower_brows(triangles, roots):
    # Shape the resting brow on this head, keeping a separate surface attachment
    # for every hair. Intersect the shifted XY coordinates with the brow ridge.
    x = np.abs(roots[:, 0])
    target = roots[:, :2].copy()
    target[:, 1] -= 0.0018 + 0.0031 * np.exp(-((x - 0.039) / 0.015)**2)
    _, ids = cKDTree(triangles.mean(1)).query(roots, k=64)
    t = triangles[ids]
    weights = barycentric(target, t[:, :, :, :2])
    depth = (t[:, :, :, 2] * weights).sum(-1)
    score = np.where(weights.min(-1) >= -1e-6, abs(depth-roots[:, None, 2]), np.inf)
    if np.any(score.min(1) > 0.01):
        raise ValueError("Brow adjustment does not match this head")
    indices = np.arange(len(x)), score.argmin(1)
    return t[indices], weights[indices]


def convert(path, mesh, scalp):
    uv, raw = resample(path, 6 if scalp else 4)
    tri, weights = bind_roots(uv, *mesh)
    roots = (tri*weights[:, :, None]).sum(1)
    if path.stem == "Eyebrows_M_Natural":
        tri, weights = lower_brows(mesh[0], roots)
        roots = (tri*weights[:, :, None]).sum(1)
    # Unreal centimeters, Z up -> glTF meters, Y up.
    xyz = raw[:, :, [0, 2, 1]] * 0.01
    offset = roots - xyz[:, 0]
    # Discard mismatched shells and seams where UVs overlap unrelated geometry.
    delta = np.linalg.norm(offset - np.median(offset, axis=0), axis=1)
    valid = delta < (0.035 if scalp else 0.018)
    pos = xyz + offset[:, None]
    normals = np.cross(tri[:, 1]-tri[:, 0], tri[:, 2]-tri[:, 0])
    normals /= np.maximum(np.linalg.norm(normals, axis=1, keepdims=True), 1e-8)
    # Adapt near-root curvature to the new surface, preserving the authored flow.
    if scalp:
        tree = cKDTree(xyz[valid, 0])
        corrections = offset[valid]
        for k in range(1, pos.shape[1]):
            d, i = tree.query(xyz[:, k], k=8)
            local = corrections[i].mean(1)
            blend = np.exp(-np.square(d[:, 0] / 0.035))
            pos[:, k] += (local-offset)*blend[:, None]
        pos[:, 0] -= normals*0.00015
    else:
        distance = ((pos-roots[:, None])*normals[:, None]).sum(2)
        lift = np.maximum(0, np.linspace(0.00007, 0.00038, 4) - distance)
        pos += normals[:, None]*lift[:, :, None]
    # Spartan's model importer reflects glTF Z.
    pos[:, :, 2] *= -1
    tri[:, :, 2] *= -1
    fields = [pos.reshape(len(pos), -1), raw[:, :1, 3]*0.01]
    if not scalp:
        fields += [tri.reshape(len(pos), -1), weights]
    records = np.concatenate(fields, 1)[valid]
    print(path.stem, len(records), "curves", "normal", np.mean(normals,0).round(2),
          "median length", round(np.median(np.linalg.norm(pos[:, -1]-pos[:, 0], axis=1))*1000, 2), "mm")
    return records.astype("<f4")


def shape_crown(scalp):
    """Gather longer fibers into small locks while preserving their roots and lengths."""
    hair = scalp[:, :18].reshape(-1, 6, 3)
    segments = np.linalg.norm(np.diff(hair, axis=1), axis=2)
    length = segments.sum(1)
    selected = np.flatnonzero(length > 0.027)
    if len(selected) < 64:
        return
    curves = hair[selected].astype(float)
    rng = np.random.default_rng(3841)
    leaders = rng.permutation(len(curves))[::14]
    # Match roots, middles and tips together to avoid merging crossing locks.
    features = curves[:, [0, 2, 4]].reshape(len(curves), -1)
    distance, group = cKDTree(features[leaders]).query(features)
    axis = curves[:, 4] - curves[:, 0]
    axis /= np.maximum(np.linalg.norm(axis, axis=1, keepdims=True), 1e-8)
    flow = curves[leaders[group]] - curves
    flow -= axis[:, None] * (flow * axis[:, None]).sum(2, keepdims=True)
    strength = np.clip((length[selected] - 0.027) / 0.018, 0, 1)
    strength *= np.exp(-np.square(distance / 0.014))
    strength *= rng.uniform(0.72, 1.0, len(curves))
    wave = rng.normal(0, 0.00195, (len(leaders), 3)).clip(-0.004, 0.004)[group]
    wave -= axis * (wave * axis).sum(1, keepdims=True)
    t = np.linspace(0, 1, 6)[None, :, None]
    target = curves + strength[:, None, None] * (
        1.02 * flow * np.sin(t * 2.1) + wave[:, None] * np.sin(t * 4.2))
    # Project onto the original segment lengths from the root outwards.
    for k in range(1, 6):
        delta = target[:, k] - curves[:, k-1]
        delta *= segments[selected, k-1, None] / np.maximum(np.linalg.norm(delta, axis=1, keepdims=True), 1e-8)
        curves[:, k] = curves[:, k-1] + delta
    hair[selected] = curves


def fill_front(scalp):
    """Keep the swept crown, with a short underlayer behind the fine leading hairs."""
    roots = scalp[:, :3].astype(float)
    x, y, z = roots.T
    radius = np.percentile(abs(x), 99.95)
    top = np.percentile(y, 99.95)
    front = (y > top - 0.50*radius) & (z < 0) & (abs(x) < 0.57*radius)
    if front.sum() < 64:
        return scalp

    def fade(a, b, v):
        t = np.clip((v-a)/(b-a), 0, 1)
        return t*t*(3-2*t)

    # Distance behind the curved hairline, in head radii. Limit changes
    # to the fine frontal locks, leaving both temples and the part intact.
    arc = np.hypot(x, z)
    depth = (np.percentile(arc[front], 99.95) - arc) / radius
    weight = fade(0.65, 0.34, abs(x)/radius) * fade(0.49, 0.39, (top-y)/radius)
    weight *= fade(0.20, 0.80, -z/radius) * fade(0.36, 0.17, depth)
    weight *= fade(-0.008, 0.036, depth)
    selected = np.flatnonzero((weight > 0) & (scalp[:, -1] < 0.000070))
    if len(selected) < 16:
        return scalp

    rng = np.random.default_rng(5721)
    # The imported fine edge extends deep into the forelock. Restore a mix
    # of fine hairs and full-diameter fibers there, avoiding a hard border.
    w = weight[selected] * (rng.random(len(selected)) > 0.14)
    target = rng.uniform(0.000065, 0.000105, len(selected))
    scalp[selected, -1] += w * np.maximum(target - scalp[selected, -1], 0)

    # Interpolate nearby follicles only. Following a short section of each
    # source curve fills the gaps below the lifted locks without taller tips.
    hair = scalp[:, :18].reshape(-1, 6, 3)
    donors = selected[rng.random(len(selected)) < weight[selected] * 0.36]
    d, idx = cKDTree(roots[selected]).query(roots[donors], k=8)
    keep = (d[:, -1] < 0.002) & (d[:, -1] > 0.0001)
    donors = donors[keep]
    neighbors = selected[idx[keep, -1]]
    count = len(donors)
    blend = rng.uniform(0.27, 0.48, (count, 1, 1))
    curves = hair[donors].astype(float)
    offset = hair[neighbors] - curves
    curves += blend * (offset[:, :1] + 0.32 * (offset - offset[:, :1]))
    t = rng.uniform(1.35, 2.85, (count, 1)) * np.linspace(0, 1, 6)
    k = t.astype(int)
    rows = np.arange(count)[:, None]
    points = curves[rows, k] + (curves[rows, k+1] - curves[rows, k]) * (t-k)[..., None]
    width = rng.uniform(0.000061, 0.000094, (count, 1))
    fill = np.concatenate([points.reshape(count, 18), width], axis=1)
    return np.concatenate([scalp, fill.astype(scalp.dtype)])


def taper_nape(scalp):
    # Below the occipital ridge, let thinly populated areas transition to
    # fine hairs. Use rest-space neighbors, including across the UV seam.
    roots = scalp[:, :3]
    height = roots[:, 1] - np.percentile(roots[:, 1], 0.1)
    low = (height < 0.055) & (roots[:, 2] > 0.015)
    count = cKDTree(roots).query_ball_point(roots[low], 0.005, return_length=True)
    blend = np.clip((count - 7) / 50, 0, 1)
    blend = np.maximum(blend, np.clip((height[low] - 0.029) / 0.026, 0, 1))
    scalp[low, -1] *= 0.30 + 0.70 * blend**2 * (3 - 2*blend)


def bake_scalp(model, mesh, scalp, xml):
    """Bake the short-hair underlayer from follicle density in bind space."""
    name = "mh_scalp_density"
    path = model.with_name(name + ".png")
    relative = path.relative_to(next(p for p in model.parents if p.name.lower() == "project").parent)
    prefix = '<texture_1 texture_type="0" texture_slot="1" '
    empty = prefix + 'texture_name="" texture_path=""'
    binding = prefix + f'texture_name="{name}" texture_path="{relative.as_posix()}"'
    if binding not in xml.replace("\\", "/") and (empty not in xml or path.exists()):
        raise ValueError("Face color layer 1 or scalp texture is already in use")

    # The back of the neck straddles U=0. Query both sides in 3D so the
    # shadow is continuous across the seam and unaffected by UV stretching.
    size = 1024
    layer = np.zeros((size, size, 4), np.uint8)
    tree = cKDTree(scalp[:, :3] * [1, 1, -1])

    def deposit(x, y, weight, base, radius, absorption):
        uv = (np.stack([x.ravel() % size, y.ravel()], 1) + 0.5) / size
        tri, w = bind_roots(uv * [1, -1] + [0, 1], *mesh)
        points = (tri * w[:, :, None]).sum(1)
        distances = tree.query(points, k=64)[0]
        density = np.exp(-0.5 * (distances / radius)**2).sum(1).reshape(x.shape)
        root = np.array([43, 30, 24])
        pigment = root + (base - root) * np.exp(-density[:, :, None] * absorption)
        t = weight.clip(0, 1)
        layer[y, x, :3] = pigment.round()
        layer[y, x, 3] = (255 * t*t*(3-2*t)).round()

    # The neck fades over a broader area than the short frontal hairline.
    y, x = np.mgrid[500:796, -166:166]
    edge = 116 + 49 * np.clip((y - 549) / 54, 0, 1)
    t = np.minimum.reduce([(y-500)/80, (795-y)/48, (edge-abs(x))/19])
    deposit(x, y, t, [150, 105, 81], 0.003, 0.055)
    y, x = np.mgrid[108:192, 338:686]
    t = np.minimum.reduce([(y-108)/24, (191-y)/28, (173-abs(x-512))/42])
    deposit(x, y, t, [160, 105, 84], 0.00095, 0.073)
    Image.fromarray(layer).save(path)
    return xml.replace(empty, binding)


def install_skin(folder, model, mesh, scalp):
    """Attach the optional detail layers to the existing Human example material."""
    material = model.with_name("mh_face.xml")
    if not material.exists():
        return
    textures = ["T_SkinMicro3_N", "T_Pores_Nose_Normal3C", "T_Pores_PoreMask"]
    if not all((folder / (t + ".png")).is_file() for t in textures):
        raise FileNotFoundError("Run the StrandExport commandlet to export the skin layers")
    project = next(p for p in model.resolve().parents if p.name.lower() == "project")
    xml = material.read_bytes().decode("utf8")
    for slot, name in enumerate(textures, 1):
        path = model.with_name(name + ".png")
        relative = path.resolve().relative_to(project.parent).as_posix()
        prefix = f'<texture_{12+slot} texture_type="3" texture_slot="{slot}" '
        if slot == 3:
            # Retain all three mask channels. A normal texture is BC5 and
            # drops the orbital mask. Migrate only a binding we authored.
            old = prefix + f'texture_name="{name}" texture_path="{relative}"'
            xml = xml.replace(old, prefix + 'texture_name="" texture_path=""')
            prefix = '<texture_3 texture_type="0" texture_slot="3" '
        empty = prefix + 'texture_name="" texture_path=""'
        binding = prefix + f'texture_name="{name}" texture_path="{relative}"'
        if empty not in xml and binding not in xml.replace("\\", "/"):
            raise ValueError(f"Cannot replace existing texture binding for {name} in {material}")
        if empty in xml and path.exists() and path.read_bytes() != (folder / path.name).read_bytes():
            raise FileExistsError(f"Refusing to replace unrelated texture {path}")
        xml = xml.replace(empty, binding)
    xml = bake_scalp(model, mesh, scalp, xml)
    for name in textures:
        shutil.copyfile(folder / (name + ".png"), model.with_name(name + ".png"))
    material.write_bytes(xml.encode("utf8"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("model", type=Path)
    parser.add_argument("--hair", default="Hair_S_Messy")
    parser.add_argument("--brows", default="Eyebrows_M_Natural")
    args = parser.parse_args()
    mesh = face_mesh(args.model)
    parts = [convert(args.folder/(name+".curves"), mesh, index == 0) for index, name in
             enumerate([args.hair, args.brows, "Beard_S_Stubble", "Mustache_S_Stubble", "Eyelashes_S_Fine"])]
    # Keep a stable subset over the existing beard shadow in the face albedo.
    parts[2] = parts[2][::2]
    if args.hair == "Hair_S_Messy":
        shape_crown(parts[0])
    taper_nape(parts[0])
    install_skin(args.folder, args.model, mesh, parts[0])
    if args.hair == "Hair_S_Messy":
        parts[0] = fill_front(parts[0])
    with args.model.with_suffix(".groom").open("wb") as f:
        f.write(struct.pack("<8sIIII", b"SPGROOM1", len(parts[0]), len(parts[1]),
                            len(parts[2])+len(parts[3]), len(parts[4])))
        for part in parts:
            f.write(part.tobytes())


if __name__ == "__main__":
    main()
