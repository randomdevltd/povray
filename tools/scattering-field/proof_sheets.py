"""Stage 1 proof, sheets: discrete ordinates on 26 directions against explicit random leaves.

A slab of bi-Lambertian leaves (spherical leaf-angle distribution, G = 1/2) lit by the sun. The reference is
mc_leaves.cpp (explicit leaf squares). The model carries the sun's beam exactly (Beer-Lambert, as real shadow
rays do) and solves the scattered light order by order with 26 ordinates. Writes results JSON (argv[1]).
"""
import json
import math
import os
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))


def ordinates(samples=2_000_000, seed=3):
    """The 26 directions to the cube's faces, edges and corners, with their Voronoi solid angles."""
    dirs = np.array([(i, j, k) for i in (-1, 0, 1) for j in (-1, 0, 1) for k in (-1, 0, 1) if (i, j, k) != (0, 0, 0)],
                    float)
    dirs /= np.linalg.norm(dirs, axis=1)[:, None]
    rng = np.random.default_rng(seed)
    pts = rng.normal(size=(samples, 3))
    pts /= np.linalg.norm(pts, axis=1)[:, None]
    cell = np.argmax(pts @ dirs.T, axis=1)
    weights = np.bincount(cell, minlength=26) * (4 * math.pi / samples)
    return dirs, weights, pts, cell


def kernel(dirs, rho, tau, pts, cell, normals=1_000_000, seed=4):
    """Scattering from each ordinate (and any extra direction) into each ordinate's solid angle per unit
    interaction path: E_n[|w'.n| (rho or tau) |w.n| / pi], rows scaled to (rho + tau) G exactly."""
    rng = np.random.default_rng(seed)
    pick = rng.integers(0, pts.shape[0], normals)
    omega, into = pts[pick], cell[pick]
    n = rng.normal(size=(normals, 3))
    n /= np.linalg.norm(n, axis=1)[:, None]
    on = np.einsum("ij,ij->i", omega, n)
    K = np.zeros((dirs.shape[0], 26))
    for m, d in enumerate(dirs):
        dn = n @ d
        reflected = np.sign(on) == -np.sign(dn)
        value = np.abs(dn) * np.where(reflected, rho, tau) * np.abs(on) / math.pi
        K[m] = np.bincount(into, weights=value, minlength=26) * (4 * math.pi / normals)
        total = K[m].sum()
        if total > 0.0:
            K[m] *= (rho + tau) * 0.5 / total
    return K


def solve(lai, height, rho, tau, sun_deg, cells=200, orders=60, residual_tol=1e-6):
    dirs, w, pts, cell = ordinates()
    mu_s = math.cos(math.radians(sun_deg))
    sun = np.array([math.sin(math.radians(sun_deg)), 0.0, mu_s])
    K = kernel(np.vstack([dirs, sun]), rho, tau, pts, cell)
    K_sun, K = K[26], K[:26]
    u = lai / height
    dz = height / cells
    z = (np.arange(cells) + 0.5) * dz
    sigma = 0.5 * u
    mu = dirs[:, 2]
    if sigma == 0.0:
        return {"top": [0.0], "bottom": [1.0], "absorbed": 0.0, "residual": 0.0}
    # order 1: the sun's beam, exact; each cell's collisions are the beam lost across it, so escape, scattering and
    # absorption share the incident power exactly
    lost = np.exp(-sigma * (z - 0.5 * dz) / mu_s) * -np.expm1(-sigma * dz / mu_s)
    j = (lost / (sigma * dz))[:, None] * u * (K_sun / w)[None, :]
    top, bottom, absorbed = [0.0], [math.exp(-sigma * height / mu_s)], []
    absorbed.append(float((1 - rho - tau) * lost.sum()))
    residual = 0.0
    for order in range(1, orders + 1):
        I = np.zeros((cells, 26))
        out_top = np.zeros(26)
        out_bottom = np.zeros(26)
        for m in range(26):
            if abs(mu[m]) < 1e-12:
                I[:, m] = j[:, m] / sigma
                continue
            ds = dz / abs(mu[m])
            att = math.exp(-sigma * ds)
            frac = (1 - att) / (sigma * ds)
            inc = 0.0
            rng = range(cells) if mu[m] > 0 else range(cells - 1, -1, -1)
            for c in rng:
                eq = j[c, m] / sigma
                I[c, m] = eq + (inc - eq) * frac
                inc = inc * att + eq * (1 - att)
            if mu[m] > 0:
                out_bottom[m] = inc
            else:
                out_top[m] = inc
        top.append(float(np.sum(out_top * np.abs(mu) * w)))
        bottom.append(float(np.sum(out_bottom * np.abs(mu) * w)))
        absorbed.append(float((1 - rho - tau) * sigma * np.sum(I * w) * dz))
        j = u * (I * w) @ K / w
        residual = float(np.sum(j * w) * dz)
        if residual < residual_tol:
            break
    # light still scattering after the last order, uncounted
    return {"top": top, "bottom": bottom, "absorbed": float(sum(absorbed)), "residual": residual}


def reference(**kw):
    path = os.path.join(os.environ.get("TMPDIR", HERE), "sf-bin", "mc_leaves")
    src = os.path.join(HERE, "mc_leaves.cpp")
    if not os.path.exists(path) or os.path.getmtime(path) < os.path.getmtime(src):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        subprocess.run(["g++", "-O2", "-fopenmp", "-o", path, src], check=True)
    args = [path] + ["%s=%s" % (k, v) for k, v in kw.items()]
    return json.loads(subprocess.run(args, check=True, capture_output=True, text=True).stdout)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "results-sheets.json"
    rows = []
    for rho, tau in ((0.45, 0.45), (0.10, 0.08)):
        for lai in (2, 4, 6):
            for sun in (30, 60):
                ref = reference(lai=lai, height=10, width=10, side=0.25, rho=rho, tau=tau, sun=sun, photons=1000000,
                                threads=6)
                model = solve(lai, 10.0, rho, tau, sun)
                row = {"rho": rho, "tau": tau, "lai": lai, "sun": sun,
                       "direct_reference": ref["bottom"][0], "direct_beer_lambert": model["bottom"][0]}
                for side in ("top", "bottom"):
                    r, m = ref[side], model[side]
                    row[side] = {"order1": [r[1], m[1]], "order2": [r[2], m[2]], "orders2plus": [sum(r[2:]), sum(m[2:])]}
                row["energy_model"] = sum(model["top"]) + sum(model["bottom"]) + model["absorbed"]
                rows.append(row)
                print(json.dumps(row), file=sys.stderr, flush=True)
    with open(out, "w") as f:
        json.dump(rows, f, indent=1)


if __name__ == "__main__":
    main()
