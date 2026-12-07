"""The engine's scattering field against this proof, on the same pile.

Writes a running-bond pile of hollow bricks (homogenise.BrickGeometry's shells) as a scene with one scattering_field,
runs the renderer with POV_SCATTERING_FIELD_DUMP so it writes its voxel grid, and compares:

- the splat: the structure the engine's lines measured over the pile's interior voxels against homogenise.splat over
  the same pile's periodic tile (member fraction, face area per volume, air chord moments, member chord);
- the averaged medium: the engine's D and absorption in sample voxels against homogenise.effective_medium on those
  voxels' own pooled measurements, with the wall walked at their exact thickness;
- (stage 4) the solved field: given a source file, the engine's fluence against field_solve.Field on the engine's grid.

Usage: engine_check.py <povray command> <work dir> [flesh: white|translucent|clear] [solve]
The povray command may be several words (a container run); the scene and dump live in the work dir, which the command
must see under the same path. Prints a JSON report and exits 1 when a comparison is out of tolerance.
"""
import json
import math
import os
import shlex
import subprocess
import sys

import numpy as np

import field_solve as fs
import homogenise as hg

FLESH = {"white": (0.81, 0.1), "translucent": (0.81, 1.0), "clear": (0.90, 2.0)}
NB, LAYERS = 10, 12           # bricks across and layers: the pile is 160 x 115 x 160 mm
RESOLUTION = 8.0              # mm
SAMPLES = 16
MARGIN = 24.0                 # mm: voxels this close to the domain's faces see chords cut by it and are not compared
FIELDS = ["length", "solid", "opaque", "faces", "air", "air_inverse", "air_square", "open", "open_inverse",
          "open_square", "flesh", "flesh_inverse"]


CORE = ((64.0, 38.4, 64.0), (112.0, 76.8, 112.0), 0.72)  # an opaque box in the pile and its albedo, for the solve


def scene(path, pigment, translucency, core=False):
    g = hg.BrickGeometry(bond=True, gap_y=0.0)
    lines = ["#version 3.8;",
             "global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }",
             "camera { location <80, 300, -400> look_at <80, 50, 80> }",
             "light_source { <0, 1000, -1000> rgb 1 }",
             "#declare Flesh = material { texture { pigment { rgb %g } finish { diffuse 1 subsurface { translucency %g } } } "
             "interior { ior 1.5 } }" % (pigment, translucency),
             "union {"]
    span, h = g.px - g.gap_x, g.py - g.gap_y
    for cy in range(LAYERS):
        off = (cy % 2) * 0.5 * g.px
        for cx in range(NB):
            for cz in range(NB):
                x, y, z = cx * g.px + off, cy * g.py, cz * g.px + off
                lines.append("  difference { box { <%g, %g, %g>, <%g, %g, %g> } box { <%g, %g, %g>, <%g, %g, %g> } }" % (
                    x, y, z, x + span, y + h, z + span,
                    x + g.wall, y - 0.1, z + g.wall, x + span - g.wall, y + h - g.top, z + span - g.wall))
    lines.append("  material { Flesh }")
    lines.append("}")
    if core:
        lo, hi, albedo = CORE
        lines.append("box { <%g, %g, %g>, <%g, %g, %g> pigment { rgb %g } finish { diffuse 1 } }" % (lo + hi + (albedo,)))
    hi = (NB * g.px + 0.5 * g.px, LAYERS * g.py, NB * g.px + 0.5 * g.px)
    lines.append("scattering_field { \"pile\" domain { box { <-0.01, -0.01, -0.01>, <%g, %g, %g> } } resolution %g samples %d }"
                 % (hi[0] + 0.01, hi[1] + 0.01, hi[2] + 0.01, RESOLUTION, SAMPLES))
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")
    return g


def load(dump, index=0):
    base = os.path.join(dump, "field-%d" % index)
    with open(base + ".json") as f:
        meta = json.load(f)
    n = tuple(meta["size"])
    count = n[0] * n[1] * n[2]
    raw = np.fromfile(base + ".bin", dtype=np.uint8)
    at = 0

    def take(dtype, items):
        nonlocal at
        size = np.dtype(dtype).itemsize * items
        out = raw[at:at + size].view(dtype)
        at += size
        return out

    sums = take(np.float32, 12 * count).reshape(count, 12).astype(float)
    kind = take(np.uint8, count)
    material = take(np.int16, count)
    D = take(np.float32, 3 * count).reshape(3, count).astype(float)
    sigma_a = take(np.float32, 3 * count).reshape(3, count).astype(float)
    shape = (n[2], n[1], n[0])  # z slowest
    grid = {"meta": meta, "sums": sums.reshape(shape + (12,)), "kind": kind.reshape(shape),
            "material": material.reshape(shape), "D": D.reshape((3,) + shape), "sigma_a": sigma_a.reshape((3,) + shape)}
    extra = base + ".phi"
    if os.path.exists(extra):
        grid["phi"] = np.fromfile(extra, dtype=np.float64).reshape((3,) + shape)
    return grid


def measure(s):
    """scatteringmedium.h Measure on one row of sums."""
    v = dict(zip(FIELDS, s))
    out = {"f": v["solid"] / v["length"], "S_v": 2 * v["faces"] / v["length"]}
    if v["air"] > 0 and v["air_inverse"] > 0:
        out["air_m1"] = v["air"] / v["air_inverse"]
        out["air_m2"] = out["air_m1"] * v["air_square"] / v["air"]
    else:
        out["air_m1"] = v["open"] / v["open_inverse"]
        out["air_m2"] = out["air_m1"] * v["open_square"] / v["open"]
    out["solid_m1"] = v["flesh"] / v["flesh_inverse"] if v["flesh_inverse"] > 0 else 0.0
    return out


def pooled(sums, k, j, i):
    lo = [max(0, x - 1) for x in (k, j, i)]
    return sums[lo[0]:k + 2, lo[1]:j + 2, lo[2]:i + 2].reshape(-1, 12).sum(axis=0)


def interior(grid):
    meta = grid["meta"]
    n = meta["size"]
    centres = [meta["lower"][a] + (np.arange(n[a]) + 0.5) * meta["step"] for a in range(3)]
    lo = np.array([-0.01, -0.01, -0.01])
    hi = np.array([c[-1] + 0.5 * meta["step"] for c in centres])
    keep = [(c > lo[a] + MARGIN) & (c < hi[a] - MARGIN) for a, c in enumerate(centres)]
    mask = keep[2][:, None, None] & keep[1][None, :, None] & keep[0][None, None, :]
    return mask & (grid["kind"] == 1)


def compare(name, got, want, tolerance, report):
    ratio = got / want if want else float("inf")
    ok = bool(abs(ratio - 1.0) <= tolerance)
    report.setdefault("checks", []).append({"what": name, "engine": float(got), "reference": float(want), "ratio": float(ratio),
                                            "tolerance": tolerance, "ok": ok})
    return ok


def run(povray, work, pov, keep_source=False):
    """One render (no antialiasing) that dumps the field's grid; earlier dumps are removed first."""
    for name in ("field-0.json", "field-0.bin", "field-0.phi", "field-0.ledger.json") + (() if keep_source else ("field-0.q",)):
        if os.path.exists(os.path.join(work, name)):
            os.remove(os.path.join(work, name))
    env = dict(os.environ, POV_SCATTERING_FIELD_DUMP=work)
    log = subprocess.run(povray + ["+I" + pov, "+O" + pov[:-4] + ".png", "+W8", "+H8", "-A", "-D", "-P", "-GP"],
                         env=env, capture_output=True, text=True, cwd=work)
    with open(pov[:-4] + ".log", "w") as f:
        f.write(log.stdout + log.stderr)
    if log.returncode != 0:
        print(log.stdout[-3000:] + log.stderr[-3000:])
        sys.exit(2)


def solve_check(povray, work, pigment, translucency):
    """The engine's diffusion solve on its own grid (with an occluder) against field_solve.Field on the same grid."""
    pov = os.path.join(work, "core.pov")
    scene(pov, pigment, translucency, core=True)
    run(povray, work, pov)
    grid = load(work)
    shape = grid["kind"].shape
    h = grid["meta"]["step_mm"]
    medium = grid["kind"] == 1
    # one source well inside the medium and one against the core's face, a different power per channel
    Q = np.zeros((3,) + shape)
    lower, step = np.array(grid["meta"]["lower"]), grid["meta"]["step"]
    for point, power in (((30.0, 60.0, 140.0), 1.0), ((CORE[0][0] - 5.0, 57.0, 88.0), 0.5)):
        i, j, k = (np.floor((np.array(point) - lower) / step)).astype(int)
        assert medium[k, j, i], "source voxel is not medium"
        for c in range(3):
            Q[c, k, j, i] += power * (1.0 + 0.5 * c) / h ** 3
    Q.astype(np.float64).tofile(os.path.join(work, "field-0.q"))
    run(povray, work, pov, keep_source=True)
    grid = load(work)
    with open(os.path.join(work, "field-0.ledger.json")) as f:
        ledgers = json.load(f)
    report = {"grid": grid["meta"]["size"], "voxel_mm": h, "opaque_voxels": int((grid["kind"] == 2).sum()), "channels": []}
    ok = True
    for c in range(3):
        # the reference in x, y, z order
        D = np.where(medium, grid["D"][c], 0.0).transpose(2, 1, 0)
        sa = np.where(medium, grid["sigma_a"][c], 0.0).transpose(2, 1, 0)
        outside = (grid["kind"] == 0).transpose(2, 1, 0)
        field = fs.Field(D, sa, h, occluder_albedo=CORE[2], outside=outside)
        phi, ledger = field.solve(Q[c].transpose(2, 1, 0), tol=1e-10)
        engine = grid["phi"][c].transpose(2, 1, 0)
        m = medium.transpose(2, 1, 0)
        rel = np.abs(engine[m] - phi[m]) / np.maximum(phi[m], 1e-300)
        big = phi[m] > 1e-6 * phi[m].max()
        entry = {"channel": c, "max_relative": float(rel[big].max()), "median_relative": float(np.median(rel[big])),
                 "engine_ledger": ledgers[c], "reference_ledger": ledger,
                 "absorbed": [ledgers[c]["absorbed"], ledger["absorbed"]],
                 "leaked": [ledgers[c]["leaked"], ledger["leaked"]],
                 "occluded": [ledgers[c]["occluded"], ledger["into_occluders"]]}
        ok &= bool(np.all(np.isfinite(engine[m]))) and ledgers[c]["converged"] and ledger["converged"]
        ok &= entry["max_relative"] < 1e-5 and abs(ledgers[c]["imbalance"]) < 1e-7
        for key in ("absorbed", "leaked", "occluded"):
            ok &= abs(entry[key][0] / entry[key][1] - 1.0) < 1e-6 if entry[key][1] else entry[key][0] == 0.0
        report["channels"].append(entry)
    report["ok"] = bool(ok)
    print(json.dumps(report, indent=1))
    sys.exit(0 if ok else 1)


def main():
    povray = shlex.split(sys.argv[1])
    work = os.path.abspath(sys.argv[2])
    flesh = sys.argv[3] if len(sys.argv) > 3 else "white"
    pigment, translucency = FLESH[flesh]
    os.makedirs(work, exist_ok=True)
    if len(sys.argv) > 4 and sys.argv[4] == "solve":
        solve_check(povray, work, pigment, translucency)
    pov = os.path.join(work, "pile.pov")
    geometry = scene(pov, pigment, translucency)
    run(povray, work, pov)
    grid = load(work)
    report = {"flesh": flesh, "grid": grid["meta"]["size"], "voxel_mm": grid["meta"]["step_mm"]}
    mask = interior(grid)
    report["interior_voxels"] = int(mask.sum())
    engine = measure(grid["sums"][mask].sum(axis=0))
    reference = hg.splat(geometry, lines=3000)
    ok = True
    for key, tol in (("f", 0.03), ("S_v", 0.03), ("air_m1", 0.04), ("air_m2", 0.06), ("solid_m1", 0.04)):
        ok &= compare("splat " + key, engine[key], reference[key], tol, report)

    # the medium in sample voxels: the engine's against the rule on the same pooled sums, walls at the exact thickness
    material = [m for m in grid["meta"]["materials"] if m["member"]][0]
    rng = np.random.default_rng(5)
    picks = np.argwhere(mask)
    picks = picks[rng.choice(len(picks), size=min(12, len(picks)), replace=False)]
    worst = 0.0
    for k, j, i in picks:
        s = measure(pooled(grid["sums"], k, j, i))
        t = s["solid_m1"] / 2
        for c in range(3):
            wall = hg.wall_response(material["sigma_s"][c], material["sigma_a"][c], t, eta=material["eta"], photons=40000, track=True)
            rule = hg.effective_medium(s, wall)
            errors = [abs(grid["D"][c, k, j, i] / rule["D"] - 1), abs(grid["sigma_a"][c, k, j, i] / rule["sigma_a"] - 1)]
            worst = max([worst] + [e if np.isfinite(e) else np.inf for e in errors])
            if c == 0:
                report.setdefault("voxels", []).append({"at": [int(i), int(j), int(k)], "thickness": t,
                                                        "D": [float(grid["D"][c, k, j, i]), rule["D"]],
                                                        "sigma_a": [float(grid["sigma_a"][c, k, j, i]), rule["sigma_a"]]})
    report["medium_worst_relative"] = float(worst)
    ok &= worst <= 0.03

    # the pile as a whole: the rule on the engine's interior measurements and on the proof's own splat
    t = engine["solid_m1"] / 2
    wall = hg.wall_response(material["sigma_s"][0], material["sigma_a"][0], t, eta=material["eta"], photons=100000, track=True)
    report["reach_engine_structure_mm"] = hg.effective_medium(engine, wall)["L"]
    wall = hg.wall_response(material["sigma_s"][0], material["sigma_a"][0], reference["solid_m1"] / 2, eta=material["eta"],
                            photons=100000, track=True)
    report["reach_proof_structure_mm"] = hg.effective_medium(reference, wall)["L"]
    ok &= compare("reach", report["reach_engine_structure_mm"], report["reach_proof_structure_mm"], 0.03, report)
    report["ok"] = bool(ok)
    print(json.dumps(report, indent=1))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
