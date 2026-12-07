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


class BrickGeometry:
    """The hollow bricks of mc_bricks.cpp (shell, open bottom), periodic, as a vectorised inside test."""

    def __init__(self, wall=1.2, top=1.0, gap_x=0.2, gap_y=0.0, pitch_x=16.0, pitch_y=9.6, missing=0.0, nb=6,
                 layers=6, seed=1, bond=False):
        self.wall, self.top, self.gap_x, self.gap_y = wall, top, gap_x, gap_y
        self.px, self.py, self.nb, self.layers, self.bond = pitch_x, pitch_y, nb, layers, bond
        rng = np.random.default_rng(seed)
        self.present = rng.random((nb, layers, nb)) >= missing

    def solid(self, p):
        cy = np.floor(p[..., 1] / self.py).astype(int)
        off = (cy % 2) * (0.5 * self.px) if self.bond else 0.0
        x, z = p[..., 0] - off, p[..., 2] - off
        cx = np.floor(x / self.px).astype(int)
        cz = np.floor(z / self.px).astype(int)
        lx, ly, lz = x - cx * self.px, p[..., 1] - cy * self.py, z - cz * self.px
        here = self.present[cx % self.nb, cy % self.layers, cz % self.nb]
        span = self.px - self.gap_x
        h = self.py - self.gap_y
        inside = (lx < span) & (lz < span) & (ly < h)
        wall = (lx < self.wall) | (lx >= span - self.wall) | (lz < self.wall) | (lz >= span - self.wall)
        return here & inside & (wall | (ly >= h - self.top))


def splat(geometry, lines=4000, length=160.0, step=0.01, seed=2, origin=None, extent=None):
    """What the field's splat rays measure: solid fraction, interface area per volume, chord moments.

    Lines start uniformly in the box origin..origin+extent (default: the periodic tile) with isotropic
    directions and are sampled every `step` mm. Air chords are runs bounded by solid at both ends."""
    rng = np.random.default_rng(seed)
    if origin is None:
        origin = np.zeros(3)
        extent = np.array([geometry.nb * geometry.px, geometry.layers * geometry.py, geometry.nb * geometry.px])
    n = int(length / step)
    t = (np.arange(n) - n / 2) * step
    solid_len = 0.0
    total_len = 0.0
    crossings = 0
    air, sol = [], []
    for start in range(0, lines, 200):
        m = min(200, lines - start)
        o = origin + rng.random((m, 3)) * extent
        z = 2 * rng.random(m) - 1
        phi = 2 * math.pi * rng.random(m)
        s = np.sqrt(1 - z * z)
        d = np.stack([s * np.cos(phi), z, s * np.sin(phi)], axis=1)
        pts = o[:, None, :] + t[None, :, None] * d[:, None, :]
        occ = geometry.solid(pts)
        solid_len += occ.sum() * step
        total_len += occ.size * step
        edges = np.diff(occ.astype(np.int8), axis=1)
        crossings += np.count_nonzero(edges)
        for row, e in zip(occ, edges):
            idx = np.flatnonzero(e)
            if idx.size < 2:
                continue
            runs = np.diff(idx) * step
            first_solid = row[idx[0] + 1]
            # alternate runs between consecutive crossings: air runs start where solid ends
            kinds = np.arange(runs.size) % 2 == (0 if not first_solid else 1)
            air.extend(runs[kinds])
            sol.extend(runs[~kinds])
    air, sol = np.array(air), np.array(sol)
    return {
        "f": solid_len / total_len,
        "S_v": crossings / total_len * 2.0,
        "air_m1": float(air.mean()), "air_m2": float((air ** 2).mean()),
        "solid_m1": float(sol.mean()),
        "air_chords": int(air.size),
    }


def wall_response(sigma_s, sigma_a, thickness, eta=1.5, photons=400000):
    """Diffuse-incidence response of one flat wall: specular, diffuse reflection, transmission, absorption."""
    r = run_mc(mode="wall", thickness=thickness, sigma_s=sigma_s, sigma_a=sigma_a, eta=eta, photons=photons, threads=4)
    return {"R_F": r["specular"], "R_d": r["reflected"] - r["specular"], "T": r["transmitted"], "A": r["absorbed"],
            "rho2": r["rho2"], "cos_r": r["cos_r"], "cos_t": r["cos_t"]}


def effective_medium(stats, wall):
    """The averaging rule: per-voxel absorption and diffusion of the composite fluence phi_c.

    phi_c is the air path length per composite volume. Events happen once per air chord; an event keeps
    a = 1 - A of the light and turns it by the wall's measured mean cosine g between the directions in and out
    (a Lambertian wall: transmission +4/9, reflection -4/9; specular 0 on average); a diffuse exit also moves by the wall's lateral spread rho2."""
    a = 1.0 - wall["A"]
    g = (wall["T"] * wall.get("cos_t", 4.0 / 9.0) + wall["R_d"] * wall.get("cos_r", -4.0 / 9.0)) / a
    m1, m2 = stats["air_m1"], stats["air_m2"]
    sigma_a = (1.0 - a) / m1
    spread = (wall["R_d"] + wall["T"]) * wall.get("rho2", 0.0) / a
    diffusion = (m2 + 2.0 * m1 * m1 * g / (1.0 - g) + spread) / (6.0 * m1)
    return {"albedo": a, "g": g, "sigma_a": sigma_a, "D": diffusion, "L": math.sqrt(diffusion / sigma_a)}
