"""Homogenised medium of a pile of translucent members: the scattering field's averaging rule.

A voxel of the pile is described by what random lines through it measure (the field's splat): the solid
fraction f, the interface area per volume S_v and the first two moments of the air chords between solid
faces, plus the mean solid chord. Light in the pile is a random walk of "wall events": a flight across air,
then a wall that reflects (Fresnel and diffuse), transmits or absorbs. The walk's diffusion coefficient and
absorption follow from the chord moments and the wall response (see README.md, "Averaging rule").
Units are mm.
"""
import json
import math
import os
import subprocess

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))


def fresnel_diffuse_reflectance(eta):
    return -1.44 / eta ** 2 + 0.71 / eta + 0.668 + 0.0636 * eta


def dipole_rd(albedo, eta=1.5):
    fdr = fresnel_diffuse_reflectance(eta)
    a = (1 + fdr) / (1 - fdr)
    s = math.sqrt(3 * (1 - albedo))
    return albedo / 2 * (1 + math.exp(-4 / 3 * a * s)) * math.exp(-s)


def reduced_albedo(reflectance, eta=1.5):
    """Inverts the dipole's total diffuse reflectance, as method 2 inverts a pigment into an albedo."""
    lo, hi = 0.0, 1.0
    for _ in range(80):
        mid = 0.5 * (lo + hi)
        if dipole_rd(mid, eta) < reflectance:
            lo = mid
        else:
            hi = mid
    return lo


def flesh(reflectance, translucency, eta=1.5):
    """sigma_s', sigma_a in 1/mm of a method 2 flesh from its reflectance and translucency (mm)."""
    alpha = reduced_albedo(reflectance, eta)
    sigma_s = 1.0 / translucency
    return sigma_s, sigma_s * (1.0 / alpha - 1.0)


def mc_binary():
    path = os.path.join(os.environ.get("TMPDIR", HERE), "sf-bin", "mc_bricks")
    src = os.path.join(HERE, "mc_bricks.cpp")
    if not os.path.exists(path) or os.path.getmtime(path) < os.path.getmtime(src):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        subprocess.run(["g++", "-O2", "-fopenmp", "-o", path, src], check=True)
    return path


def run_mc(**kw):
    args = [mc_binary()] + ["%s=%s" % (k, v) for k, v in kw.items()]
    return json.loads(subprocess.run(args, check=True, capture_output=True, text=True).stdout)


MASK64 = (1 << 64) - 1


def _mix(z):
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & MASK64
    return z ^ (z >> 31)


def splitmix_uniforms(seed, count):
    """The same stream as mc_bricks.cpp's Rng(seed), so both sides build one pile."""
    state = _mix(_mix((seed + 0x632BE59BD9B4E019) & MASK64))
    out = np.empty(count)
    for k in range(count):
        state = (state + 0x9E3779B97F4A7C15) & MASK64
        out[k] = ((_mix(state) >> 11) + 0.5) * (1.0 / 9007199254740992.0)
    return out


class BrickGeometry:
    """The hollow bricks of mc_bricks.cpp (shell, open bottom), periodic, as a vectorised inside test.

    tube=True adds the demo brick's centre tube and the studs that stand into the brick above."""

    def __init__(self, wall=1.2, top=1.0, gap_x=0.2, gap_y=0.0, pitch_x=16.0, pitch_y=9.6, missing=0.0, nb=6,
                 layers=6, seed=1, bond=False, tube=False):
        self.wall, self.top, self.gap_x, self.gap_y = wall, top, gap_x, gap_y
        self.px, self.py, self.nb, self.layers, self.bond, self.tube = pitch_x, pitch_y, nb, layers, bond, tube
        u = splitmix_uniforms(seed * 7919 + 17, nb * layers * nb)
        self.present = (u >= missing).reshape(nb, layers, nb)

    def _cell(self, p, cy):
        off = (cy % 2) * (0.5 * self.px) if self.bond else 0.0
        x, z = p[..., 0] - off, p[..., 2] - off
        cx = np.floor(x / self.px).astype(int)
        cz = np.floor(z / self.px).astype(int)
        return cx, cz, x - cx * self.px, z - cz * self.px

    def solid(self, p):
        cy = np.floor(p[..., 1] / self.py).astype(int)
        cx, cz, lx, lz = self._cell(p, cy)
        ly = p[..., 1] - cy * self.py
        here = self.present[cx % self.nb, cy % self.layers, cz % self.nb]
        span = self.px - self.gap_x
        h = self.py - self.gap_y
        inside = (lx < span) & (lz < span) & (ly < h)
        wall = (lx < self.wall) | (lx >= span - self.wall) | (lz < self.wall) | (lz >= span - self.wall)
        out = here & inside & (wall | (ly >= h - self.top))
        if self.tube:
            r2 = (lx - 7.9) ** 2 + (lz - 7.9) ** 2
            out |= here & (ly < h) & (r2 <= 3.255 ** 2) & (r2 >= 2.4 ** 2)
            below = cy - 1
            bx, bz, blx, blz = self._cell(p, below)
            stud_y = p[..., 1] - below * self.py
            studs = np.zeros(out.shape, bool)
            for sx in (3.9, 11.9):
                for sz in (3.9, 11.9):
                    studs |= (blx - sx) ** 2 + (blz - sz) ** 2 <= 2.4 ** 2
            out |= self.present[bx % self.nb, below % self.layers, bz % self.nb] & studs & (stud_y >= 9.5) & (stud_y < 11.3)
        return out


def splat(geometry, lines=1500, length=640.0, step=0.02, seed=2, origin=None, extent=None, batch=25):
    """What the field's splat rays measure: solid fraction, interface area per volume, chord moments.

    Lines start uniformly in the box origin..origin+extent (default: the periodic tile) with isotropic
    directions and are sampled every `step` mm; long lines keep the bias against long chords small.
    Air chords are runs bounded by solid at both ends."""
    rng = np.random.default_rng(seed)
    if origin is None:
        origin = np.zeros(3)
        extent = np.array([geometry.nb * geometry.px, geometry.layers * geometry.py, geometry.nb * geometry.px])
    n = int(length / step)
    t = (np.arange(n) - n / 2) * step
    solid_len = 0.0
    total_len = 0.0
    crossings = 0
    a1 = a2 = s1 = 0.0
    na = ns = 0
    for start in range(0, lines, batch):
        m = min(batch, lines - start)
        o = origin + rng.random((m, 3)) * extent
        z = 2 * rng.random(m) - 1
        phi = 2 * math.pi * rng.random(m)
        s = np.sqrt(1 - z * z)
        d = np.stack([s * np.cos(phi), z, s * np.sin(phi)], axis=1)
        occ = geometry.solid(o[:, None, :] + t[None, :, None] * d[:, None, :])
        solid_len += occ.sum() * step
        total_len += occ.size * step
        edges = np.diff(occ.astype(np.int8), axis=1)
        crossings += np.count_nonzero(edges)
        for row, e in zip(occ, edges):
            idx = np.flatnonzero(e)
            if idx.size < 2:
                continue
            runs = np.diff(idx) * step
            air = np.arange(runs.size) % 2 == (1 if row[idx[0] + 1] else 0)
            a1 += runs[air].sum()
            a2 += (runs[air] ** 2).sum()
            na += int(air.sum())
            s1 += runs[~air].sum()
            ns += int((~air).sum())
    f = solid_len / total_len
    S_v = crossings / total_len * 2.0
    return {"f": f, "S_v": S_v, "air_m1": a1 / na, "air_m2": a2 / na, "solid_m1": s1 / ns, "air_chords": na,
            "air_m1_cauchy": 4.0 * (1.0 - f) / S_v}


def wall_response(sigma_s, sigma_a, thickness, eta=1.5, photons=400000, seed=1, track=False, collimated=False):
    """Diffuse-incidence (or with collimated, normal-incidence) response of one flat wall: specular, diffuse
    reflection, transmission, absorption.

    track=True takes the absorption as sigma_a times the path walked inside (the renderer's estimate: the same
    expectation as counting absorbed photons, with far less noise in clear flesh, which absorbs little)."""
    r = run_mc(mode="wall", thickness=thickness, sigma_s=sigma_s, sigma_a=sigma_a, eta=eta, photons=photons, seed=seed,
               collimated=int(collimated))
    return {"R_F": r["specular"], "R_d": r["reflected"] - r["specular"], "T": r["transmitted"],
            "A": r["absorbed_track"] if track else r["absorbed"],
            "rho2": r["rho2"], "cos_r": r["cos_r"], "cos_t": r["cos_t"], "cos_s": r["cos_s"], "thickness": thickness}


def effective_medium(stats, wall):
    """The averaging rule: per-voxel absorption and diffusion of the composite fluence phi_c.

    phi_c is the air path length per composite volume. Events happen once per air chord; an event keeps
    a = 1 - A of the light and turns it by the wall's measured mean cosine g between the directions in and out
    (specular, diffuse reflection and transmission each with its own); a diffuse exit also moves by the wall's
    lateral spread rho2, and a transmission by the wall's thickness."""
    a = 1.0 - wall["A"]
    if not 0.0 < a <= 1.0:
        raise ValueError("a wall that absorbs everything carries no light")
    g = (wall["T"] * wall["cos_t"] + wall["R_d"] * wall["cos_r"] + wall["R_F"] * wall.get("cos_s", 0.0)) / a
    m1, m2 = stats["air_m1"], stats["air_m2"]
    spread = ((wall["R_d"] + wall["T"]) * wall.get("rho2", 0.0) + wall["T"] * wall.get("thickness", 0.0) ** 2) / a
    # a turn is correlated with the k-th one after it as g^k, counted only while the light survives: (a g)^k
    diffusion = (m2 + 2.0 * m1 * m1 * a * g / (1.0 - a * g) + spread) / (6.0 * m1)
    sigma_a = (1.0 - a) / m1
    reach = math.sqrt(diffusion / sigma_a) if sigma_a > 0.0 else math.inf
    return {"albedo": a, "g": g, "sigma_a": sigma_a, "D": diffusion, "L": reach}
