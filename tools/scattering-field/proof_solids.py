"""Stage 1 proof, solids: does an averaged medium carry light through a pile of hollow bricks as the bricks do?

Runs four checks and writes results JSON (path from argv[1], default results-solids.json):
  1. solver: point source in a uniform medium against the analytic Green's function, and its energy ledger;
  2. reach: decay length of the explicit pile (Monte Carlo through the real geometry) against the averaging rule;
  3. glow: a light buried in a cavity, absorbed power against distance, explicit pile against the averaged field;
  4. occluder: an opaque block inside the field, energy ledger with a reflective occluder.
"""
import json
import math
import sys

import numpy as np

import field_solve as fs
import homogenise as hg

MATERIALS = [("white ABS", 0.81, 0.1), ("translucent", 0.81, 1.0), ("clear-ish", 0.90, 2.0)]
STACKINGS = [("aligned, touching", dict(gap_y=0.0, bond=0, missing=0.0)),
             ("running bond, gaps", dict(gap_y=0.2, bond=1, missing=0.0)),
             ("running bond, gaps, 12% missing", dict(gap_y=0.2, bond=1, missing=0.12))]


def check_solver():
    n, h, D, L = 101, 1.0, 1.0, 10.0
    field = fs.Field(np.full((n, n, n), D), np.full((n, n, n), D / L ** 2), h)
    Q = np.zeros((n, n, n))
    c = n // 2
    Q[c, c, c] = 1.0 / h ** 3
    phi, ledger = field.solve(Q, tol=1e-9)
    worst = 0.0
    for r in range(5, 31):
        for i, j, k in ((c + r, c, c), (c + round(r / math.sqrt(3)),) * 3):
            rr = h * math.sqrt((i - c) ** 2 + (j - c) ** 2 + (k - c) ** 2)
            exact = math.exp(-rr / L) / (4 * math.pi * D * rr)
            worst = max(worst, abs(phi[i, j, k] / exact - 1.0))
    return {"max_relative_error_5_to_30mm": worst, "ledger": ledger}


def averaged(material, stacking, lines=1500):
    _, reflectance, translucency = material
    ss, sa = hg.flesh(reflectance, translucency)
    geometry = hg.BrickGeometry(gap_y=stacking["gap_y"], bond=bool(stacking["bond"]), missing=stacking["missing"])
    stats = hg.splat(geometry, lines=lines)
    wall = hg.wall_response(ss, sa, stats["solid_m1"] / 2, photons=100000)
    return ss, sa, stats, wall, hg.effective_medium(stats, wall)


def check_reach():
    rows = []
    for material in MATERIALS:
        for name, stacking in STACKINGS:
            ss, sa, stats, wall, eff = averaged(material, stacking)
            ref = hg.run_mc(mode="bulk", sigma_s=ss, sigma_a=sa, photons=20000, threads=6, **stacking)
            L_ref = math.sqrt(sum(ref["r2"]) / 6)
            rows.append({"material": material[0], "stacking": name, "sigma_s": ss, "sigma_a": sa,
                         "L_reference": L_ref, "L_reference_xyz": [math.sqrt(v / 2) for v in ref["r2"]],
                         "L_rule": eff["L"], "ratio": eff["L"] / L_ref, "f": stats["f"], "S_v": stats["S_v"],
                         "wall": wall, "medium": eff})
            print(json.dumps(rows[-1]), file=sys.stderr, flush=True)
    return rows


def check_glow(material, stacking_name="running bond, gaps"):
    stacking = dict(STACKINGS)[stacking_name]
    ss, sa, stats, wall, eff = averaged(material, stacking)
    scale = max(1, int(math.ceil(eff["L"] / 9.0)))
    h = 2.0 if scale == 1 else float(scale)
    nb, layers = 8 * scale, 14 * scale
    mid = layers // 2 | 1
    centre = 8.0 + 16.0 * (nb // 2) + 7.9
    src = (centre, mid * 9.6 + 4.2, centre)  # cavity centre of a brick in an odd (offset) layer, mid-tile
    width = 1.0 if scale == 1 else 2.0
    bins = int(min(60 * scale, 0.45 * nb * 16) / width)
    ref = hg.run_mc(mode="point", sigma_s=ss, sigma_a=sa, photons=200000, threads=6, nb=nb, layers=layers,
                    x=src[0], y=src[1], z=src[2], bins=bins, bin=width, **stacking)
    shells = np.array([4.0 / 3.0 * math.pi * (((k + 1) * width) ** 3 - (k * width) ** 3) for k in range(bins)])
    mc_density = np.array(ref["absorb"]) / shells
    # the averaged field over the same box: lateral faces closed (the reference is periodic), top and bottom open
    size = np.array([nb * 16.0, layers * 9.6, nb * 16.0])
    n = np.maximum(1, np.round(size / h).astype(int))
    field = fs.Field(np.full(n, eff["D"]), np.full(n, eff["sigma_a"]), h, closed=("-x", "+x", "-z", "+z"))
    Q = np.zeros(n)
    idx = tuple(int(v / h) for v in src)
    Q[idx] = 1.0 / h ** 3
    phi, ledger = field.solve(Q, tol=1e-9)
    centres = [(np.arange(n[a]) + 0.5) * h - src[a] for a in range(3)]
    r = np.sqrt(centres[0][:, None, None] ** 2 + centres[1][None, :, None] ** 2 + centres[2][None, None, :] ** 2)
    density = eff["sigma_a"] * phi
    field_density = np.array([density[(r >= k * width) & (r < (k + 1) * width)].mean()
                              if np.any((r >= k * width) & (r < (k + 1) * width)) else np.nan for k in range(bins)])
    rows = []
    for k in range(bins):
        rmid = (k + 0.5) * width
        rows.append({"r": rmid, "reference": mc_density[k], "field": field_density[k]})
    lo, hi = 1.5 * 9.6, min(6.0 * eff["L"], bins * width * 0.8)
    sel = [x for x in rows if lo <= x["r"] <= hi and x["reference"] > 0]
    log_ratio = [math.log(x["field"] / x["reference"]) for x in sel]
    return {"material": material[0], "stacking": stacking_name, "L_rule": eff["L"], "fit_range_mm": [lo, hi],
            "mean_field_over_reference": math.exp(float(np.mean(log_ratio))) if sel else None,
            "spread_field_over_reference": [math.exp(min(log_ratio)), math.exp(max(log_ratio))] if sel else None,
            "absorbed_in_pile_reference": ref["absorbed"], "absorbed_in_pile_field": ledger["absorbed"] / ledger["source"],
            "ledger": ledger, "profile": rows}


def check_occluder():
    material, stacking = MATERIALS[0], dict(STACKINGS)["running bond, gaps"]
    _, _, _, _, eff = averaged(material, stacking, lines=600)
    n, h = (60, 40, 30), 2.0
    D = np.full(n, eff["D"])
    D[20:35, 10:30, 10:20] = 0.0  # an opaque core inside the field
    field = fs.Field(D, np.full(n, eff["sigma_a"]), h, occluder_albedo=0.8)
    Q = np.zeros(n)
    Q[45, 20, 15] = 1.0 / h ** 3
    phi, ledger = field.solve(Q, tol=1e-10)
    return {"ledger": ledger}


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "results-solids.json"
    if "--glow" in sys.argv:
        with open(out) as f:
            results = json.load(f)
        results["glow"] = [check_glow(m) for m in MATERIALS[:2]]
        with open(out, "w") as f:
            json.dump(results, f, indent=1)
        return
    results = {"solver": check_solver(), "occluder": check_occluder()}
    print(json.dumps(results), file=sys.stderr, flush=True)
    results["reach"] = check_reach()
    results["glow"] = [check_glow(m) for m in MATERIALS[:2]]
    with open(out, "w") as f:
        json.dump(results, f, indent=1)


if __name__ == "__main__":
    main()
