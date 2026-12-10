"""The scattering field's volume diffusion solve on a voxel grid, with an exact energy ledger.

-div(D grad phi) + sigma_a phi = Q, cell-centred finite volumes, harmonic-mean D on faces. A face between a
medium voxel and an opaque voxel (an occluder, D = 0) is a Robin face at the occluder's albedo; the domain's
outer faces are Robin faces at the boundary's A (1 = open to air) or, if listed as closed, carry no flux.
Units are mm; Q is power per mm^3, phi the composite fluence (homogenise.py).
"""
import numpy as np


def _robin(D, h, A):
    """Flux per area per unit phi through a Robin face half a voxel from the voxel centre."""
    with np.errstate(divide="ignore", invalid="ignore"):
        return np.where(D > 0, 1.0 / (2.0 * A + h / (2.0 * np.where(D > 0, D, 1.0))), 0.0)


class Field:
    def __init__(self, D, sigma_a, h, boundary_A=1.0, occluder_albedo=None, closed=(), outside=None):
        """D, sigma_a: arrays (nx, ny, nz); D == 0 marks an opaque voxel. closed: faces like ("-x", "+y").

        outside: optional bool array of voxels past the domain's edge (D must be 0 there); a medium voxel's face
        against one is open to air like the grid's own faces (the renderer's grid over a domain that is not a box)."""
        self.D = np.asarray(D, float)
        outside = np.zeros(self.D.shape, bool) if outside is None else np.asarray(outside, bool)
        self.sigma_a = np.asarray(sigma_a, float)
        self.h = float(h)
        medium = self.D > 0
        self.medium = medium
        self.G = []          # per axis: conductance per volume between voxel and its + neighbour
        self.leak = np.zeros_like(self.D)   # per volume: flux out through open domain faces, per unit phi
        self.occluded = np.zeros_like(self.D)  # per volume: flux into occluders, per unit phi
        h2 = self.h * self.h
        rho = 0.0 if occluder_albedo is None else occluder_albedo
        A_occ = np.inf if rho >= 1.0 else (1.0 + rho) / (1.0 - rho)
        for axis in range(3):
            a = np.moveaxis(self.D, axis, 0)
            lo, hi = a[:-1], a[1:]
            both = (lo > 0) & (hi > 0)
            with np.errstate(divide="ignore", invalid="ignore"):
                g = np.where(both, 2.0 * lo * hi / np.where(both, lo + hi, 1.0), 0.0) / h2
            self.G.append(np.moveaxis(g, 0, axis))
            # faces between a medium voxel and an occluder
            out = np.moveaxis(outside, axis, 0)
            out_lo, out_hi = out[:-1], out[1:]
            occ = np.zeros_like(a)
            occ[:-1] += np.where((lo > 0) & (hi <= 0) & ~out_hi, _robin(lo, self.h, A_occ), 0.0)
            occ[1:] += np.where((hi > 0) & (lo <= 0) & ~out_lo, _robin(hi, self.h, A_occ), 0.0)
            self.occluded += np.moveaxis(occ, 0, axis) / self.h
            # the domain's own faces, and faces against voxels outside it
            name = "xyz"[axis]
            edge = np.zeros_like(a)
            edge[:-1] += np.where((lo > 0) & out_hi, _robin(lo, self.h, boundary_A), 0.0)
            edge[1:] += np.where((hi > 0) & out_lo, _robin(hi, self.h, boundary_A), 0.0)
            if "-" + name not in closed:
                edge[0] += _robin(a[0], self.h, boundary_A)
            if "+" + name not in closed:
                edge[-1] += _robin(a[-1], self.h, boundary_A)
            self.leak += np.moveaxis(edge, 0, axis) / self.h
        self.diag = self.sigma_a + self.leak + self.occluded
        for axis in range(3):
            g = self.G[axis]
            pad_lo = [(0, 0)] * 3
            pad_hi = [(0, 0)] * 3
            pad_lo[axis] = (1, 0)
            pad_hi[axis] = (0, 1)
            self.diag = self.diag + np.pad(g, pad_hi) + np.pad(g, pad_lo)
        self.diag = np.where(medium, self.diag, 1.0)

    def apply(self, phi):
        out = self.diag * phi
        for axis in range(3):
            g = self.G[axis]
            sl_lo = [slice(None)] * 3
            sl_hi = [slice(None)] * 3
            sl_lo[axis] = slice(0, -1)
            sl_hi[axis] = slice(1, None)
            out[tuple(sl_lo)] -= g * phi[tuple(sl_hi)]
            out[tuple(sl_hi)] -= g * phi[tuple(sl_lo)]
        return out

    def solve(self, Q, tol=1e-10, max_iter=20000):
        """Preconditioned conjugate gradients; returns phi and the energy ledger."""
        Q = np.where(self.medium, Q, 0.0)
        phi = np.zeros_like(Q)
        norm = float(np.sqrt(np.vdot(Q, Q)))
        if norm == 0.0:
            return phi, dict(self.ledger(Q, phi, 0), converged=True, residual=0.0)
        r = Q.copy()
        z = r / self.diag
        p = z.copy()
        rz = np.vdot(r, z)
        it, residual = 0, 1.0
        for it in range(1, max_iter + 1):
            Ap = self.apply(p)
            pAp = np.vdot(p, Ap)
            if not pAp > 0.0:
                raise ArithmeticError("the field's system is singular: a closed region with no absorption or exit")
            alpha = rz / pAp
            phi += alpha * p
            r -= alpha * Ap
            residual = float(np.sqrt(np.vdot(r, r))) / norm
            if residual < tol:
                break
            z = r / self.diag
            rz_new = np.vdot(r, z)
            p = z + (rz_new / rz) * p
            rz = rz_new
        ledger = self.ledger(Q, phi, it)
        ledger.update(converged=residual < tol, residual=residual)
        if residual >= tol:
            raise ArithmeticError("the field's solve stopped at residual %g after %d iterations" % (residual, it))
        return phi, ledger

    def ledger(self, Q, phi, iterations=0):
        v = self.h ** 3
        source = float(Q.sum() * v)
        absorbed = float((self.sigma_a * phi)[self.medium].sum() * v)
        leaked = float((self.leak * phi)[self.medium].sum() * v)
        occluded = float((self.occluded * phi)[self.medium].sum() * v)
        return {"source": source, "absorbed": absorbed, "leaked": leaked, "into_occluders": occluded,
                "imbalance": (source - absorbed - leaked - occluded) / source if source else 0.0,
                "iterations": iterations}
