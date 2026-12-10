"""The engine's scattering field against this proof, on the same pile.

Writes a running-bond pile of hollow bricks (homogenise.BrickGeometry's shells) as a scene with one scattering_field,
runs the renderer with Scattering_Field_Dump=<dir> so it writes its voxel grid there, and compares:

- the splat: the structure the engine's lines measured over the pile's interior voxels against homogenise.splat over
  the same pile's periodic tile (member fraction, face area per volume, air chord moments, member chord);
- the averaged medium: the engine's D and absorption in sample voxels against homogenise.effective_medium on those
  voxels' own pooled measurements, with the wall walked at their exact thickness;
- (stage 4) the solved field: given a source file, the engine's fluence against field_solve.Field on the engine's grid.

Usage: engine_check.py <povray command> <work dir> [flesh: white|translucent|clear|snow] [solve|couple|slab|gappair]
The povray command may be several words (a container run, or the render queue's `rq run --purpose "..." --rw <work dir>
--build <name> --`); the scene and dump live in the work dir, which the command must see under the same path. Prints a JSON report and exits 1 when a comparison is out of tolerance.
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

FLESH = {"white": (0.81, 0.1), "translucent": (0.81, 1.0), "clear": (0.90, 2.0), "snow": (0.9, 4.0)}
NB, LAYERS = 10, 12           # bricks across and layers: the pile is 160 x 115 x 160 mm
RESOLUTION = 8.0              # mm
SAMPLES = 16
MARGIN = 24.0                 # mm: voxels this close to the domain's faces see chords cut by it and are not compared
FIELDS = ["length", "solid", "opaque", "faces", "air", "air_inverse", "air_square", "open", "open_inverse",
          "open_square", "flesh", "flesh_inverse"]


CORE = ((64.0, 38.4, 64.0), (112.0, 76.8, 112.0), 0.72)  # an opaque box in the pile and its albedo, for the solve


def scene(path, pigment, translucency, core=False, light="light_source { <0, 1000, -1000> rgb 1 }"):
    g = hg.BrickGeometry(bond=True, gap_y=0.0)
    lines = ["#version 3.8;",
             "global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }",
             "camera { location <80, 300, -400> look_at <80, 50, 80> }",
             light,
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
    for name in ("field-0.json", "field-0.bin", "field-0.phi", "field-0.ledger.json", "field-0.src", "field-0.exit") + \
            (() if keep_source else ("field-0.q", "field-0.probe")):
        if os.path.exists(os.path.join(work, name)):
            os.remove(os.path.join(work, name))
    # the option, not the environment, so the command may be a render queue's (rq run --rw <work dir> -- ...)
    log = subprocess.run(povray + ["+I" + pov, "+O" + os.path.basename(pov)[:-4] + ".png", "+W8", "+H8", "+PR", "-A", "-D", "-P", "-GP",
                                   "Scattering_Field_Dump=" + work], capture_output=True, text=True, cwd=work)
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


def fresnel_t(cos, eta=1.5):
    """Trace::ComputeFt: unpolarised Fresnel transmission into the flesh at this cosine."""
    g = np.sqrt(np.maximum(eta * eta + cos * cos - 1.0, 0.0))
    F = 0.5 * (g - cos) ** 2 / (g + cos) ** 2 * (1.0 + (cos * (g + cos) - 1.0) ** 2 / (cos * (g - cos) + 1.0) ** 2)
    return 1.0 - np.clip(F, 0.0, 1.0)


def pile_boxes(g):
    """scene()'s bricks as outer and inner (cavity) boxes, each (n, 2, 3)."""
    span, h = g.px - g.gap_x, g.py - g.gap_y
    outer, inner = [], []
    for cy in range(LAYERS):
        off = (cy % 2) * 0.5 * g.px
        for cx in range(NB):
            for cz in range(NB):
                x, y, z = cx * g.px + off, cy * g.py, cz * g.px + off
                outer.append([[x, y, z], [x + span, y + h, z + span]])
                inner.append([[x + g.wall, y - 0.1, z + g.wall], [x + span - g.wall, y + h - g.top, z + span - g.wall]])
    return np.array(outer), np.array(inner)


def _slabs(o, d, box):
    with np.errstate(divide="ignore", invalid="ignore"):
        inv = 1.0 / d
        ta = (box[None, :, 0, :] - o[:, None, :]) * inv[:, None, :]
        tb = (box[None, :, 1, :] - o[:, None, :]) * inv[:, None, :]
    lo = np.nan_to_num(np.minimum(ta, tb), nan=-np.inf)
    hi = np.nan_to_num(np.maximum(ta, tb), nan=np.inf)
    return lo.max(-1), hi.min(-1), lo.argmax(-1), hi.argmin(-1)


def first_faces(o, d, outer, inner, chunk=256):
    """Each ray's first entry into a brick's shell: the cosine there (0 for a ray that meets none)."""
    cosines = np.zeros(len(o))
    for at in range(0, len(o), chunk):
        oo, dd = o[at:at + chunk], d[at:at + chunk]
        t0o, t1o, a0o, _ = _slabs(oo, dd, outer)
        t0i, t1i, _, a1i = _slabs(oo, dd, inner)
        hit, cavity = t0o < t1o, t0i < t1i
        opening = cavity & (t0i < t0o) & (t0o < t1i)
        c1 = np.where(hit & ~opening & (t0o > 1e-9), t0o, np.inf)
        c2 = np.where(hit & cavity & (t1i > t0o) & (t1i < t1o) & (t1i > 1e-9), t1i, np.inf)
        t = np.minimum(c1, c2)
        axis = np.where(c1 <= c2, a0o, a1i)
        best = t.argmin(axis=1)
        rows = np.arange(len(oo))
        found = np.isfinite(t[rows, best])
        cosines[at:at + chunk] = np.where(found, np.abs(dd[rows, axis[rows, best]]), 0.0)
    return cosines


def exitance(grid, c, point, normal):
    """scatteringfield.cpp ScatteringFieldGrid::Exitance, independently: phi/4 + J.n/2, trilinear between voxel
    centres, a corner off the medium mirroring its medium neighbours through their Robin faces."""
    meta = grid["meta"]
    n = meta["size"]
    lower, step, h = np.array(meta["lower"]), meta["step"], meta["step_mm"]
    phi, D, alb, kind = grid["phi"][c], grid["D"][c], grid["sigma_a"][c], grid["kind"]
    u = (np.asarray(point) - lower) / step - 0.5
    if np.any(u < -0.5) or np.any(u > np.array(n) - 0.5):
        return None
    base = np.floor(u).astype(int)
    t = u - base
    nn = np.asarray(normal) / np.linalg.norm(normal)

    def at(i):
        return (i[2], i[1], i[0])

    def inside(i):
        return all(0 <= i[a] < n[a] for a in range(3))

    def medium(i):
        return inside(i) and kind[at(i)] == 1

    def robin(dv, i):
        rho = alb[at(i)] if inside(i) and kind[at(i)] == 2 else 0.0
        A = np.inf if rho >= 1.0 else (1.0 + max(rho, 0.0)) / (1.0 - max(rho, 0.0))
        return A, (0.0 if np.isinf(A) else 1.0 / (2.0 * A + h / (2.0 * dv)))

    corners = []
    for q in range(8):
        i = [base[a] + ((q >> a) & 1) for a in range(3)]
        if not medium(i):
            corners.append((i, None))
            continue
        p0, dv = phi[at(i)], max(D[at(i)], 1e-30)
        J = np.zeros(3)
        for a in range(3):
            flux = 0.0
            for side in (-1, 1):
                j = list(i)
                j[a] += side
                if medium(j):
                    e = max(D[at(j)], 1e-30)
                    out = 2.0 * dv * e / (dv + e) / h * (p0 - phi[at(j)])
                else:
                    out = p0 * robin(dv, j)[1]
                flux += side * out
            J[a] = 0.5 * flux
        corners.append((i, (p0, J)))
    values = []
    for q in range(8):
        i, value = corners[q]
        if value is None:
            ghosts = []
            for a in range(3):
                pi, pv = corners[q ^ (1 << a)]
                if pv is None:
                    continue
                dv = max(D[at(pi)], 1e-30)
                A, g = robin(dv, i)
                out = pv[0] * g
                face = pv[0] if np.isinf(A) else pv[0] / (1.0 + h / (4.0 * A * dv))
                sign = 1.0 if i[a] > pi[a] else -1.0
                J = pv[1].copy()
                J[a] = 2.0 * sign * out - pv[1][a]
                ghosts.append((2.0 * face - pv[0], J))
            value = (np.mean([g[0] for g in ghosts]), np.mean([g[1] for g in ghosts], axis=0)) if ghosts else None
        values.append(value)
    weight, p, J = 0.0, 0.0, np.zeros(3)
    for q, value in enumerate(values):
        if value is None:
            continue
        w = np.prod([t[a] if (q >> a) & 1 else 1.0 - t[a] for a in range(3)])
        weight += w
        p += w * value[0]
        J += w * value[1]
    return max(0.0, (0.25 * p + 0.5 * J @ nn) / weight) if weight > 0 else None


def couple_check(povray, work, pigment, translucency):
    """Stage 5: the field's sources from real lights against a ray cast of the same pile, its solve on them against
    field_solve.Field, the light it hands back against an independent evaluation, and its energy at the envelope."""
    g = hg.BrickGeometry(bond=True, gap_y=0.0)
    outer, inner = pile_boxes(g)
    extent = NB * g.px + 0.5 * g.px - g.gap_x
    centre = (5 * g.px + 0.5 * (g.px - g.gap_x), 6 * g.py + 0.5 * (g.py - g.top - 0.1), 5 * g.px + 0.5 * (g.px - g.gap_x))
    cases = {
        "face-lit": "light_source { <%g, 1000, %g> rgb 1 parallel point_at <%g, 0, %g> }" % ((0.5 * extent,) * 4),
        "buried": "light_source { <%g, %g, %g> rgb 1 fade_power 2 }" % centre,
    }
    rng = np.random.default_rng(11)
    report = {"flesh": [pigment, translucency], "cases": {}}
    ok = True
    for name, light in cases.items():
        case = os.path.join(work, name)
        os.makedirs(case, exist_ok=True)
        pov = os.path.join(case, "pile.pov")
        scene(pov, pigment, translucency, light=light)
        run(povray, case, pov)
        grid = load(case)
        meta = grid["meta"]
        size, lower, step, h = meta["size"], np.array(meta["lower"]), meta["step"], meta["step_mm"]
        with open(os.path.join(case, "field-0.ledger.json")) as f:
            ledgers = json.load(f)
        entry = {"grid": size, "voxel_mm": h}
        # the light entering the shells, by a ray cast of the same bricks
        if name == "face-lit":
            rays = 400000
            o = np.column_stack([rng.uniform(-1, extent + 1, rays), np.full(rays, 200.0), rng.uniform(-1, extent + 1, rays)])
            d = np.tile([0.0, -1.0, 0.0], (rays, 1))
            cos = first_faces(o, d, outer, inner)
            reference = float((fresnel_t(cos) * (cos > 0)).sum() * (extent + 2) ** 2 / rays)
        else:
            rays = 200000
            d = rng.normal(size=(rays, 3))
            d /= np.linalg.norm(d, axis=1)[:, None]
            o = np.tile(centre, (rays, 1))
            cos = first_faces(o, d, outer, inner)
            reference = float((fresnel_t(cos) * (cos > 0)).sum() * 4.0 * np.pi / rays)
        entry["entering"] = [ledgers[0]["entering"], reference]
        # a light inside a cavity reads 3-5% low (16 to 256 lines per voxel); light from outside reads 1% low
        ok &= compare(name + " entering", ledgers[0]["entering"], reference, 0.03 if name == "face-lit" else 0.06, entry)
        entry["carried_share"] = ledgers[0]["carried"] / ledgers[0]["entering"]
        # the solve on the engine's own sources
        Q = np.fromfile(os.path.join(case, "field-0.src"), dtype=np.float64).reshape((3,) + tuple(size[::-1]))
        medium = grid["kind"] == 1
        outside = (grid["kind"] == 0).transpose(2, 1, 0)
        worst = 0.0
        for c in range(3):
            D = np.where(medium, grid["D"][c], 0.0).transpose(2, 1, 0)
            sa = np.where(medium, grid["sigma_a"][c], 0.0).transpose(2, 1, 0)
            phi, ledger = fs.Field(D, sa, h, outside=outside).solve(Q[c].transpose(2, 1, 0), tol=1e-10)
            m = medium.transpose(2, 1, 0)
            engine = grid["phi"][c].transpose(2, 1, 0)
            big = phi[m] > 1e-6 * phi[m].max()
            worst = max(worst, float((np.abs(engine[m] - phi[m]) / phi[m])[big].max()))
            if c == 0:
                entry["ledger"] = {k: ledgers[0][k] for k in ("source", "absorbed", "leaked", "occluded", "imbalance", "iterations")}
                entry["reference_leaked"] = ledger["leaked"]
        entry["solve_worst_relative"] = worst
        ok &= worst < 1e-5 and abs(ledgers[0]["imbalance"]) < 1e-7
        # probes: the grid's outer faces (open: what leaves there is what the solve lets out), the pile's own envelope,
        # and points anywhere with any normal
        probes, kinds, areas = [], [], []
        top = lower + np.array(size) * step
        for a in range(3):
            others = [b for b in range(3) if b != a]
            for side, plane in ((-1, lower[a]), (1, top[a])):
                for u in lower[others[0]] + (np.arange(size[others[0]]) + 0.5) * step:
                    for v in lower[others[1]] + (np.arange(size[others[1]]) + 0.5) * step:
                        p = np.zeros(3)
                        p[a], p[others[0]], p[others[1]] = plane, u, v
                        nrm = np.zeros(3)
                        nrm[a] = side
                        probes.append(np.concatenate([p, nrm]))
                        kinds.append(0)
                        areas.append(h * h)
        hi = np.array([extent, LAYERS * g.py, extent])
        fine = step / 2
        for a in range(3):
            others = [b for b in range(3) if b != a]
            for side, plane in ((-1, 0.0), (1, hi[a])):
                us = np.arange(fine / 2, hi[others[0]], fine)
                vs = np.arange(fine / 2, hi[others[1]], fine)
                for u in us:
                    for v in vs:
                        p = np.zeros(3)
                        p[a], p[others[0]], p[others[1]] = plane, u, v
                        nrm = np.zeros(3)
                        nrm[a] = side
                        probes.append(np.concatenate([p, nrm]))
                        kinds.append(1)
                        areas.append(fine * fine)
        for _ in range(1500):
            p = lower + rng.uniform(0.0, 1.0, 3) * (top - lower)
            nrm = rng.normal(size=3)
            probes.append(np.concatenate([p, nrm / np.linalg.norm(nrm)]))
            kinds.append(2)
            areas.append(0.0)
        probes, kinds, areas = np.array(probes), np.array(kinds), np.array(areas)
        probes.astype(np.float64).tofile(os.path.join(case, "field-0.probe"))
        run(povray, case, pov, keep_source=True)
        exits = np.fromfile(os.path.join(case, "field-0.exit"), dtype=np.float64).reshape(-1, 3)
        grid = load(case)
        python = np.array([exitance(grid, 0, pr[:3], pr[3:]) for pr in probes[kinds == 2]], dtype=float)
        engine = exits[kinds == 2, 0]
        scale = np.nanmax(python)
        entry["exitance_worst_abs_over_max"] = float(np.nanmax(np.abs(engine - python)) / scale)
        ok &= entry["exitance_worst_abs_over_max"] < 1e-4
        sides = [float((exits[kinds == k, 0] * areas[kinds == k]).sum()) for k in (0, 1)]
        entry["given_off_grid_faces"] = sides[0]
        entry["given_off_envelope"] = sides[1]
        entry["leaked"] = ledgers[0]["leaked"]
        ok &= compare(name + " grid faces give off what leaks", sides[0], ledgers[0]["leaked"], 1e-3, entry)
        # the medium reaches the grid's faces, past the pile, so the pile's own faces give off a little more than leaks
        entry["envelope_over_leaked"] = sides[1] / ledgers[0]["leaked"]
        report["cases"][name] = entry
    report["ok"] = bool(ok)
    print(json.dumps(report, indent=1))
    sys.exit(0 if ok else 1)


SLAB = (12.0, 160.0, 2.0, 4.0)  # a slab's thickness and width, the field's voxel edge, and the gap to a second slab, mm


def slab_check(povray, work, pigment, translucency):
    """A lone slab lit from behind at normal incidence: the light its two faces give off, without and with a field,
    against the proof's wall response at the same incidence, and the field's energy ledger.

    A field takes as its source the share of the entering light that crosses the member, so the member's method 2 must
    leave that share out; were both to draw it, the faces would give off more than entered (less absorption). The faces
    are seen square on by orthographic cameras over the slab's middle, in linear 16-bit output: for light of colour 1 a
    pixel reads the share of the entering light a Lambertian face gives off there."""
    width, voxel, gap = SLAB[1], SLAB[2], SLAB[3]
    w = SLAB[0]
    pov = os.path.join(work, "slab.pov")
    lines = ["#version 3.8;",
             "#ifndef (Field) #declare Field = 1; #end",
             "#ifndef (View) #declare View = 0; #end",
             "#ifndef (Pair) #declare Pair = 0; #end",
             "#declare Back = %g - Pair * %g;" % (-w / 2, gap + w),
             "global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }",
             "background { rgb 0 }",
             # View 0 looks at the far (shaded) face, 1 at the lit one; both square on over the slab's middle
             "camera { orthographic location <0, 0, (View = 0 ? -100 : 100)> look_at <0, 0, 0> right x * 40 up y * 40 }",
             # with Pair, a second slab of the same flesh a gap beyond the first, which no light reaches but across it
             "#if (Pair) box { <%g, %g, %g>, <%g, %g, %g> texture { pigment { rgb %g } finish { diffuse 1 ambient 0 emission 0 "
             "subsurface { translucency %g } } } interior { ior 1.5 } } #end" % (-width / 2, -width / 2, -w / 2 - gap - w, width / 2,
                                                                                width / 2, -w / 2 - gap, pigment, translucency),
             "light_source { <0, 0, 1000> rgb 1 parallel point_at <0, 0, 0> }",
             "box { <%g, %g, %g>, <%g, %g, %g> texture { pigment { rgb %g } finish { diffuse 1 ambient 0 emission 0 "
             "subsurface { translucency %g } } } interior { ior 1.5 } }" % (-width / 2, -width / 2, -w / 2, width / 2, width / 2,
                                                                             w / 2, pigment, translucency),
             "#if (Field)",
             "scattering_field { \"slab\" domain { box { <%g, %g, Back - 0.5>, <%g, %g, %g> } } resolution %g samples %d }" % (
                 -width / 2 - 0.5, -width / 2 - 0.5, width / 2 + 0.5, width / 2 + 0.5, w / 2 + 0.5, voxel, SAMPLES),
             "#end"]
    with open(pov, "w") as f:
        f.write("\n".join(lines) + "\n")
    from PIL import Image
    faces = {}
    for field, view, pair in ((0, 0, 0), (0, 1, 0), (1, 0, 0), (1, 1, 0), (0, 0, 1), (1, 0, 1)):
            name = "slab-f%d-v%d-p%d" % (field, view, pair)
            for old in ("field-0.json", "field-0.bin", "field-0.ledger.json", "field-0.src", "field-0.phi", "field-0.q",
                        "field-0.probe", "field-0.exit", "field-0.walls"):
                if os.path.exists(os.path.join(work, old)):
                    os.remove(os.path.join(work, old))
            log = subprocess.run(povray + ["+I" + pov, "+O" + name + ".png", "+W48", "+H48", "+PR", "-A", "-D", "-P", "+FN16",
                                           "Grayscale_Output=on", "File_Gamma=1.0", "Declare=Field=%d" % field, "Declare=View=%d" % view, "Declare=Pair=%d" % pair,
                                           "Scattering_Field_Dump=" + work], capture_output=True, text=True, cwd=work)
            with open(os.path.join(work, name + ".log"), "w") as f:
                f.write(log.stdout + log.stderr)
            if log.returncode != 0:
                print(log.stdout[-3000:] + log.stderr[-3000:])
                sys.exit(2)
            # grey 16-bit (the flesh and light are grey), which the imaging library reads at full depth
            image = np.asarray(Image.open(os.path.join(work, name + ".png")).convert("I")).astype(float) / 65535.0
            faces[(field, view, pair)] = np.full(3, image.mean())
            if field == 1 and view == 0:
                # a field that carries nothing writes no ledger
                path = os.path.join(work, "field-0.ledger.json")
                read = json.load(open(path)) if os.path.exists(path) else [dict.fromkeys(
                    ("entering", "carried", "source", "absorbed", "leaked", "occluded", "imbalance"), 0.0)]
                if pair == 0:
                    ledgers = read
                    grid = load(work)
                elif os.path.exists(path):
                    pairLedgers = read
                else:
                    print("the paired slabs' field carried nothing: no ledger")
                    sys.exit(1)
    material = [m for m in grid["meta"]["materials"] if m["member"]][0]
    sigma_s, sigma_a, eta = material["sigma_s"][0], material["sigma_a"][0], material["eta"]
    normal = hg.wall_response(sigma_s, sigma_a, w, eta=eta, photons=400000, collimated=True, track=True)
    whole = hg.wall_response(sigma_s, sigma_a, w, eta=eta, photons=400000, track=True)
    # the field's wall is half the member chord its lines measured (a finite slab's mean chord is under twice its
    # thickness: its edges cut lines short)
    medium = grid["kind"] == 1
    t = 0.5 * measure(grid["sums"][medium].sum(axis=0))["solid_m1"]
    diffuse = hg.wall_response(sigma_s, sigma_a, t, eta=eta, photons=400000, track=True)
    report = {"flesh": [pigment, translucency], "slab_mm": w, "field_wall_mm": t, "voxel_mm": voxel, "gap_mm": gap,
              "grid": grid["meta"]["size"],
              "proof_normal_incidence": {k: normal[k] for k in ("R_F", "R_d", "T", "A")},
              "proof_diffuse_incidence": {k: whole[k] for k in ("R_F", "R_d", "T", "A")}}
    lum = lambda c: float(c[0])
    far0, lit0, far1, lit1 = (lum(faces[k]) for k in ((0, 0, 0), (0, 1, 0), (1, 0, 0), (1, 1, 0)))
    back0, back1 = lum(faces[(0, 0, 1)]), lum(faces[(1, 0, 1)])
    report["no_field"] = {"far": far0, "lit": lit0, "given_off": far0 + lit0}
    report["field"] = {"far": far1, "lit": lit1, "given_off": far1 + lit1}
    ledger = ledgers[0]
    report["ledger"] = {k: ledger[k] for k in ("entering", "carried", "source", "absorbed", "leaked", "occluded", "imbalance")}
    ok = abs(ledger["imbalance"]) < 1e-7
    # alone, the light through the slab meets no other face: the field carries none of it, and the faces give off what
    # method 2 gives, against what enters and is not absorbed (the proof's R_d + T at normal incidence)
    ok &= ledger["carried"] == 0.0
    ok &= compare("no field: faces give off R_d + T", far0 + lit0, normal["R_d"] + normal["T"], 0.15, report)
    ok &= compare("field: faces give off R_d + T", far1 + lit1, normal["R_d"] + normal["T"], 0.15, report)
    ok &= compare("field: lone slab's far face gives off T", far1, normal["T"], 0.15, report)
    ok &= compare("field adds nothing to a lone slab's far face", far1, far0, 0.01, report)
    # a second slab across a closed gap: the field carries the share crossing the first slab (the wall's transmission
    # given entry, diffuse incidence at its wall as its table walks it), and the second slab's far face, lit only across
    # the gap, gives off T_n T / (1 - R R) by the slabs' responses (diffuse between them), all of it the field's
    entering = pairLedgers[0]["entering"]
    report["pair_carried_share"] = pairLedgers[0]["carried"] / entering if entering else 0.0
    ok &= abs(pairLedgers[0]["imbalance"]) < 1e-7
    ok &= (pairLedgers[0]["carried"] > 0.0) and abs(pairLedgers[0]["source"] / pairLedgers[0]["carried"] - 1.0) < 1e-6
    # informative: each voxel reads its own wall, thicker at the lit face than the slab's mean
    compare("pair: carried share against the proof's T / (1 - R_F) (informative)", report["pair_carried_share"],
            diffuse["T"] / (1.0 - diffuse["R_F"]), 0.20, report)
    R = whole["R_F"] + whole["R_d"]
    pair = normal["T"] * whole["T"] / (1.0 - R * R)
    report["pair"] = {"far_no_field": back0, "far_field": back1, "reference": pair,
                      "ledger": {k: pairLedgers[0][k] for k in ("entering", "carried", "source", "absorbed", "leaked", "imbalance")}}
    ok &= compare("pair: second slab's far face", back1, pair, 0.30, report)
    report["ok"] = bool(ok)
    print(json.dumps(report, indent=1))
    sys.exit(0 if ok else 1)


GAP_PAIR = (12.0, 160.0, 2.0, 0.2, 0.25)  # each slab's thickness, width, the field's voxel, the joint and the bridge, mm


def gap_pair_check(povray, work, pigment, translucency):
    """Two slabs a joint apart in one method 2 body, lit from behind at normal incidence, with and without the body's
    subsurface { bridge_gaps } and a field over both, against one solid slab as thick as the two and the joint.

    bridge_gaps makes the joint the body's material for its subsurface light, so method 2 alone carries light from the lit
    slab into the far one, as through the solid slab. A field over the bridged pair must then treat the joint as member
    material too: the light reaching the far slab is method 2's, and the field, which carries only what crosses closed air,
    has nothing to carry. Counting the joint as air in the field while method 2 bridges it carries the same light twice: the
    far face gives off method 2's share plus the field's, and the faces together more than the solid slab. Unbridged, the
    joint is air to both: the field alone carries the light across it."""
    w, width, voxel, gap, bridge = GAP_PAIR
    pov = os.path.join(work, "gap-pair.pov")
    lines = ["#version 3.8;",
             "#ifndef (Field) #declare Field = 1; #end",
             "#ifndef (View) #declare View = 0; #end",
             "#ifndef (Bridge) #declare Bridge = 0; #end",
             "#ifndef (Solid) #declare Solid = 0; #end",
             "#ifndef (Merge) #declare Merge = 0; #end",
             "global_settings { assumed_gamma 1 mm_per_unit 1 subsurface { method 2 } }",
             "background { rgb 0 }",
             # View 0 looks at the far slab's far (shaded) face, 1 at the lit one; both square on over the middle
             "camera { orthographic location <0, 0, (View = 0 ? -100 : 100)> look_at <0, 0, 0> right x * 40 up y * 40 }",
             "light_source { <0, 0, 1000> rgb 1 parallel point_at <0, 0, 0> }",
             "#declare Flesh = material { texture { pigment { rgb %g } finish { diffuse 1 ambient 0 emission 0 "
             "subsurface { translucency %g } } } interior { ior 1.5 } }" % (pigment, translucency),
             # the lit slab from z = 0 to w, the far one from -gap - w to -gap; Solid fills the joint
             "#if (Merge) merge { #else union { #end",
             "  box { <%g, %g, 0>, <%g, %g, %g> }" % (-width / 2, -width / 2, width / 2, width / 2, w),
             "  box { <%g, %g, %g>, <%g, %g, (Solid ? 0 : %g)> }" % (-width / 2, -width / 2, -gap - w, width / 2, width / 2, -gap),
             "  material { Flesh }",
             "  #if (Bridge > 0) subsurface { bridge_gaps Bridge } #elseif (Bridge < 0) subsurface { bridge_gaps on } #end",
             "}",
             "#if (Field)",
             "scattering_field { \"pair\" domain { box { <%g, %g, %g>, <%g, %g, %g> } } resolution %g samples %d }" % (
                 -width / 2 - 0.5, -width / 2 - 0.5, -gap - w - 0.5, width / 2 + 0.5, width / 2 + 0.5, w + 0.5, voxel, SAMPLES),
             "#end"]
    with open(pov, "w") as f:
        f.write("\n".join(lines) + "\n")
    from PIL import Image
    faces, ledgers = {}, {}
    # (field, bridge: 0 none, 1 the width, -1 on, solid, merge)
    cases = {"gapped": (0, 0, 0, 0), "gapped+field": (1, 0, 0, 0), "bridged": (0, 1, 0, 0), "bridged+field": (1, 1, 0, 0),
             "solid": (0, 0, 1, 0), "solid+field": (1, 0, 1, 0), "merge bridged": (0, 1, 0, 1), "merge bridged+field": (1, 1, 0, 1),
             "bridged on": (0, -1, 0, 0), "bridged on+field": (1, -1, 0, 0)}
    for case, (field, bridged, solid, merge) in cases.items():
        for view in (0, 1):
            name = "pair-%s-v%d" % (case.replace("+", "-").replace(" ", "-"), view)
            for old in ("field-0.json", "field-0.bin", "field-0.ledger.json", "field-0.src", "field-0.phi", "field-0.q",
                        "field-0.probe", "field-0.exit", "field-0.walls"):
                if os.path.exists(os.path.join(work, old)):
                    os.remove(os.path.join(work, old))
            log = subprocess.run(povray + ["+I" + pov, "+O" + name + ".png", "+W48", "+H48", "+PR", "-A", "-D", "-P", "+FN16",
                                           "Grayscale_Output=on", "File_Gamma=1.0", "Declare=Field=%d" % field,
                                           "Declare=View=%d" % view, "Declare=Bridge=%g" % (bridge * bridged if bridged >= 0 else -1),
                                           "Declare=Solid=%d" % solid, "Declare=Merge=%d" % merge, "Scattering_Field_Dump=" + work],
                                 capture_output=True, text=True, cwd=work)
            with open(os.path.join(work, name + ".log"), "w") as f:
                f.write(log.stdout + log.stderr)
            if log.returncode != 0:
                print(log.stdout[-3000:] + log.stderr[-3000:])
                sys.exit(2)
            image = np.asarray(Image.open(os.path.join(work, name + ".png")).convert("I")).astype(float) / 65535.0
            faces[(case, view)] = float(image.mean())
            if field and view == 0:
                path = os.path.join(work, "field-0.ledger.json")
                ledgers[case] = json.load(open(path))[0] if os.path.exists(path) else dict.fromkeys(
                    ("entering", "carried", "source", "absorbed", "leaked", "occluded", "imbalance"), 0.0)
    report = {"flesh": [pigment, translucency], "slab_mm": w, "joint_mm": gap, "bridge_mm": bridge, "voxel_mm": voxel}
    for case in cases:
        far, lit = faces[(case, 0)], faces[(case, 1)]
        report[case] = {"far": far, "lit": lit, "given_off": far + lit}
        if case in ledgers:
            report[case]["ledger"] = {k: ledgers[case][k] for k in ("entering", "carried", "source", "absorbed", "leaked",
                                                                     "occluded", "imbalance")}
    g = lambda case: report[case]["given_off"]
    far = lambda case: report[case]["far"]
    ok = all(abs(l["imbalance"]) < 1e-7 for l in ledgers.values())
    # the joint is air to both: the field carries light across it to the far slab
    ok &= ledgers["gapped+field"]["carried"] > 0.0
    ok &= far("gapped+field") > 2.0 * far("gapped")
    # bridged: method 2 carries the light across the joint as through the solid slab, and the field adds nothing
    ok &= compare("bridged far face against the solid slab's", far("bridged"), far("solid"), 0.15, report)
    ok &= compare("field adds nothing to the bridged pair's far face", far("bridged+field"), far("bridged"), 0.01, report)
    ok &= compare("field adds nothing to the bridged pair's faces", g("bridged+field"), g("bridged"), 0.01, report)
    ok &= ledgers["bridged+field"]["carried"] == 0.0
    # the same as a merge (its body is the merge, as its shading finds it) and with bridge_gaps on
    for body in ("merge bridged", "bridged on"):
        ok &= compare("field adds nothing to the %s pair's faces" % body, g(body + "+field"), g(body), 0.01, report)
        ok &= ledgers[body + "+field"]["carried"] == 0.0
    # energy: no arrangement gives off more than the solid slab does by more than the lit face's noise
    for case in ("gapped+field", "bridged", "bridged+field", "merge bridged+field", "bridged on+field"):
        ok &= g(case) <= 1.03 * g("solid")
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
    if len(sys.argv) > 4 and sys.argv[4] == "couple":
        couple_check(povray, work, pigment, translucency)
    if len(sys.argv) > 4 and sys.argv[4] == "slab":
        slab_check(povray, work, pigment, translucency)
    if len(sys.argv) > 4 and sys.argv[4] == "gappair":
        gap_pair_check(povray, work, pigment, translucency)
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
