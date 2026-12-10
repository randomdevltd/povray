"""Stage 1 proof render: solve the field for demo-wall.pov4 and write its light as df3 files.

Voxelises the demo wall at 4 mm (bricks, missing bricks and the heart's cell as air, the core as an occluder),
averages the bricks into one medium (homogenise.py), injects the light that passes the first wall (the key
light and rim spot on the domain's faces, the buried heart light), solves each colour channel (field_solve.py)
and writes <out>/field-s<reach>-{r,g,b}.df3 plus the Declare arguments for each render.
Usage: proof_render.py <out-dir> [reach_scale ...]
"""
import json
import math
import os
import struct
import sys

import numpy as np

import field_solve as fs
import homogenise as hg

LO = np.array([-98.0, -1.0, -1.0])
HI = np.array([98.0, 111.0, 51.0])
H = 4.0
PIGMENT = np.array([0.92, 0.9, 0.86])
DIFFUSE = 0.9
TRANSLUCENCY = 0.1
HEART = np.array([1.0, 0.45, 0.3])
HEART_POWER = 0.05 / 0.001 ** 2 / math.pi  # scale_lumens(0.05, 0.001) lumens as radiance x area, POV units
KEY = (np.array([-900.0, 1400.0, -700.0]), 2.5)
RIM = (np.array([500.0, 260.0, 900.0]), 1.5, np.array([0.0, 50.0, 24.0]), 6.0, 12.0)


def present(x, y, z):
    return (x * 7 + y * 13 + z * 5) % 9 != 0


def core(x, y, z):
    return (z == 1) & (x >= 3) & (x <= 6) & (y >= 2) & (y <= 6)


def heart(x, y, z):
    return (z == 1) & (x == 9) & (y == 4)


def voxels():
    n = np.round((HI - LO) / H).astype(int)
    centres = [LO[a] + (np.arange(n[a]) + 0.5) * H for a in range(3)]
    X, Y, Z = np.meshgrid(*centres, indexing="ij")
    fx, fy, fz = np.floor((X + 96) / 16), np.floor(Y / 9.6), np.floor(Z / 16)
    inside = (fx >= 0) & (fx <= 11) & (fy >= 0) & (fy <= 9) & (fz >= 0) & (fz <= 2)
    cx = np.clip(fx, 0, 11).astype(int)
    cy = np.clip(fy, 0, 9).astype(int)
    cz = np.clip(fz, 0, 2).astype(int)
    is_core = inside & core(cx, cy, cz)
    is_heart = inside & heart(cx, cy, cz)
    brick = inside & present(cx, cy, cz) & ~is_core & ~is_heart
    return n, (X, Y, Z), brick, is_core, is_heart


def face_sources(n, pos, open_voxel, wall_t):
    """Irradiance (POV units: a white Lambertian face shows E) times first-wall transmission, per volume."""
    Q = np.zeros(tuple(n) + (3,))
    centre = 0.5 * (LO + HI)
    faces = [(0, -1), (0, 1), (1, -1), (1, 1), (2, -1), (2, 1)]
    for axis, side in faces:
        normal = np.zeros(3)
        normal[axis] = side
        sl = [slice(None)] * 3
        sl[axis] = 0 if side < 0 else n[axis] - 1
        sl = tuple(sl)
        p = np.stack([pos[a][sl] for a in range(3)], axis=-1)
        p = p + normal * (0.5 * H)
        for light in (KEY, RIM):
            to = light[0] - p
            dist = np.linalg.norm(to, axis=-1)
            cos = np.maximum(0.0, (to @ normal) / dist)
            spot = np.ones_like(cos)
            if len(light) > 2:
                axis_dir = (light[2] - light[0]) / np.linalg.norm(light[2] - light[0])
                angle = np.degrees(np.arccos(np.clip(((p - light[0]) @ axis_dir) / dist, -1, 1)))
                t = np.clip((np.cos(np.radians(angle)) - np.cos(np.radians(light[4]))) /
                            (np.cos(np.radians(light[3])) - np.cos(np.radians(light[4]))), 0.0, 1.0)
                spot = t * t * (3.0 - 2.0 * t)
            E = light[1] * cos * spot
            Q[sl] += (E * open_voxel[sl])[..., None] * wall_t[None, None, :] / H
    return Q


def main():
    out = sys.argv[1]
    scales = [float(v) for v in sys.argv[2:]] or [1.0, 4.0]
    os.makedirs(out, exist_ok=True)
    n, pos, brick, is_core, is_heart = voxels()
    geometry = hg.BrickGeometry(gap_y=0.0, bond=False, tube=True)
    stats = hg.splat(geometry)
    media, wall_t = [], np.zeros(3)
    for c in range(3):
        ss, sa = hg.flesh(PIGMENT[c] * DIFFUSE, TRANSLUCENCY)
        wall = hg.wall_response(ss, sa, stats["solid_m1"] / 2, photons=200000)
        media.append(hg.effective_medium(stats, wall))
        wall_t[c] = wall["T"]
    hole_D = 16.0 / 3.0
    Q = face_sources(n, pos, brick.astype(float), wall_t)
    heart_voxels = is_heart.sum()
    Q[is_heart] += HEART_POWER * HEART / float(HEART @ np.array([0.297, 0.589, 0.114])) * wall_t / (heart_voxels * H ** 3)
    report = {"grid": n.tolist(), "voxel_mm": H, "f": stats["f"], "media": media, "first_wall_T": wall_t.tolist(),
              "renders": {}}
    boundary = np.zeros(tuple(n), bool)
    for a in range(3):
        sl0 = [slice(None)] * 3
        sl1 = [slice(None)] * 3
        sl0[a], sl1[a] = 0, n[a] - 1
        boundary[tuple(sl0)] = True
        boundary[tuple(sl1)] = True
    for s in scales:
        maxima, ledgers = [], []
        for c in range(3):
            D = np.where(brick, media[c]["D"], np.where(is_core, 0.0, hole_D))
            sigma_a = np.where(brick, media[c]["sigma_a"] / s ** 2, 0.0)
            field = fs.Field(D, sigma_a, H, occluder_albedo=0.72)
            phi, ledger = field.solve(Q[..., c], tol=1e-10)
            ledgers.append(ledger)
            inner = np.where(brick, phi / (4.0 * (1.0 - stats["f"])), phi / 4.0)
            edge = phi / (2.0 + H / (2.0 * np.where(D > 0, D, 1.0)))
            B = np.where(D > 0, np.where(boundary, edge, inner), 0.0)
            top = float(B.max()) or 1.0
            maxima.append(top)
            data = np.round(np.clip(B / top, 0, 1) * 65535).astype(">u2")
            with open(os.path.join(out, "field-s%g-%s.df3" % (s, "rgb"[c])), "wb") as f:
                f.write(struct.pack(">HHH", *n))
                f.write(data.transpose(2, 1, 0).tobytes())
        args = ["Declare=Field=1", "Declare=FieldName=\"field-s%g\"" % s] + \
               ["Declare=Field%s=%.6g" % ("RGB"[c], maxima[c]) for c in range(3)]
        report["renders"]["reach_scale %g" % s] = {"declare": args, "ledgers": ledgers}
    with open(os.path.join(out, "field-zero-r.df3"), "wb") as f:
        f.write(struct.pack(">HHH", *n) + bytes(2 * int(np.prod(n))))
    for c in "gb":
        with open(os.path.join(out, "field-zero-%s.df3" % c), "wb") as f:
            f.write(struct.pack(">HHH", *n) + bytes(2 * int(np.prod(n))))
    with open(os.path.join(out, "field-report.json"), "w") as f:
        json.dump(report, f, indent=1)
    print(json.dumps({k: v for k, v in report.items() if k != "media"}, indent=1))


if __name__ == "__main__":
    main()
