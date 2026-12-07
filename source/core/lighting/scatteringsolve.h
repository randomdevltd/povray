//******************************************************************************
///
/// @file core/lighting/scatteringsolve.h
///
/// The scattering field's diffusion solve on its voxel grid: -div(D grad phi) + sigma_a phi = Q by cell-centred finite
/// volumes, harmonic-mean D on the faces between medium voxels, Robin faces against occluders (at their albedo) and at
/// the domain's edge (open to air), solved by Jacobi-preconditioned conjugate gradients with an exact energy ledger.
/// tools/scattering-field/field_solve.py is the reference. Pure numerics with no scene types; lengths in mm.
///
/// @copyright
/// @parblock
///
/// Persistence of Vision Ray Tracer ('POV-Ray') version 3.8.
/// Copyright 1991-2019 Persistence of Vision Raytracer Pty. Ltd.
///
/// POV-Ray is free software: you can redistribute it and/or modify
/// it under the terms of the GNU Affero General Public License as
/// published by the Free Software Foundation, either version 3 of the
/// License, or (at your option) any later version.
///
/// POV-Ray is distributed in the hope that it will be useful,
/// but WITHOUT ANY WARRANTY; without even the implied warranty of
/// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
/// GNU Affero General Public License for more details.
///
/// You should have received a copy of the GNU Affero General Public License
/// along with this program.  If not, see <http://www.gnu.org/licenses/>.
///
/// @endparblock
///
//******************************************************************************

#ifndef POVRAY_CORE_LIGHTING_SCATTERINGSOLVE_H
#define POVRAY_CORE_LIGHTING_SCATTERINGSOLVE_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace pov
{
namespace scattering
{

/// Flux per face area per unit fluence through a Robin face half a voxel of edge h from a voxel centre of diffusion
/// coefficient D, against a boundary of constant A: 1 / (2 A + h / (2 D)); A is infinite for a face that reflects all.
inline double RobinFace(double D, double h, double A)
{
    if (!(D > 0.0) || std::isinf(A))
        return 0.0;
    return 1.0 / (2.0 * A + h / (2.0 * D));
}

/// A Robin face's A against a reflecting surface of albedo rho: (1 + rho) / (1 - rho); 1 for open air.
inline double RobinConstant(double rho)
{
    return (rho >= 1.0) ? HUGE_VAL : (1.0 + std::max(0.0, rho)) / (1.0 - std::max(0.0, rho));
}

/// Outgoing flux phi/4 + J.n/2 per channel at grid position u (voxels), through a plane facing n; kind 0 outside, 1 medium,
/// 2 opaque. False off the grid. why: tools/scattering-field/README.md#the-light-handed-back
template<int Channels>
bool Exitance(const int size[3], double h, const std::uint8_t* kind, const float* const D[Channels], const float* const albedo[Channels],
              const float* const phi[Channels], const double u[3], const double normal[3], double light[Channels])
{
    int base[3];
    double t[3];
    for (int a = 0; a < 3; a++)
    {
        const double c = u[a] - 0.5;
        if (!(c >= -0.5) || !(c <= size[a] - 0.5))
            return false;
        base[a] = int(std::floor(c));
        t[a] = c - base[a];
    }
    const double length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
    if (!(length > 0.0))
        return false;
    const auto index = [&](const int at[3]) -> std::ptrdiff_t
    {
        for (int a = 0; a < 3; a++)
            if ((at[a] < 0) || (at[a] >= size[a]))
                return -1;
        return std::ptrdiff_t((std::size_t(at[2]) * size[1] + at[1]) * size[0] + at[0]);
    };
    // the corners, their weights, and each one's neighbour on either side along each axis (-1 off the grid)
    std::ptrdiff_t at[8], next[8][3][2];
    bool medium[8];
    double weight[8];
    int cell[8][3];
    for (int q = 0; q < 8; q++)
    {
        weight[q] = 1.0;
        for (int a = 0; a < 3; a++)
        {
            cell[q][a] = base[a] + ((q >> a) & 1);
            weight[q] *= ((q >> a) & 1) ? t[a] : 1.0 - t[a];
        }
        at[q] = index(cell[q]);
        medium[q] = (at[q] >= 0) && (kind[at[q]] == 1);
        for (int a = 0; a < 3; a++)
            for (int side = 0; side < 2; side++)
            {
                int n[3] = { cell[q][0], cell[q][1], cell[q][2] };
                n[a] += side ? 1 : -1;
                next[q][a][side] = medium[q] ? index(n) : -1;
            }
    }
    struct Value { bool valid; double phi, J[3]; };
    for (int c = 0; c < Channels; c++)
    {
        // the A of a face toward voxel w (-1: off the grid), and the flux per area through it per unit fluence
        const auto face = [&](std::ptrdiff_t w, double d, double& A)
        {
            A = RobinConstant(((w >= 0) && (kind[w] == 2)) ? double(albedo[c][w]) : 0.0);
            return RobinFace(d, h, A);
        };
        Value corner[8];
        for (int q = 0; q < 8; q++)
        {
            Value& out = corner[q];
            out.valid = medium[q];
            if (!out.valid)
                continue;
            out.phi = phi[c][at[q]];
            const double d = std::max(double(D[c][at[q]]), 1e-30);
            for (int a = 0; a < 3; a++)
            {
                double flux = 0.0;
                for (int side = 0; side < 2; side++)
                {
                    const std::ptrdiff_t w = next[q][a][side];
                    double outward, A;
                    if ((w >= 0) && (kind[w] == 1))
                    {
                        const double e = std::max(double(D[c][w]), 1e-30);
                        outward = 2.0 * d * e / (d + e) / h * (out.phi - double(phi[c][w]));
                    }
                    else
                        outward = out.phi * face(w, d, A);
                    flux += side ? outward : -outward;
                }
                out.J[a] = 0.5 * flux;
            }
        }
        double total = 0.0, sum = 0.0, J[3] = { 0.0, 0.0, 0.0 };
        for (int q = 0; q < 8; q++)
        {
            if (!(weight[q] > 0.0))
                continue;
            Value value = corner[q];
            if (!value.valid)
            {
                value.phi = value.J[0] = value.J[1] = value.J[2] = 0.0;
                int found = 0;
                for (int a = 0; a < 3; a++)
                {
                    const int p = q ^ (1 << a);
                    const Value& m = corner[p];
                    if (!m.valid)
                        continue;
                    const double d = std::max(double(D[c][at[p]]), 1e-30);
                    double A;
                    const double outward = m.phi * face(at[q], d, A);
                    const double onFace = std::isinf(A) ? m.phi : m.phi / (1.0 + h / (4.0 * A * d));
                    const double sign = ((q >> a) & 1) ? 1.0 : -1.0;
                    value.phi += 2.0 * onFace - m.phi;
                    for (int b = 0; b < 3; b++)
                        value.J[b] += (b == a) ? 2.0 * sign * outward - m.J[b] : m.J[b];
                    found++;
                }
                if (found == 0)
                    continue;
                value.phi /= found;
                for (int b = 0; b < 3; b++)
                    value.J[b] /= found;
            }
            total += weight[q];
            sum += weight[q] * value.phi;
            for (int b = 0; b < 3; b++)
                J[b] += weight[q] * value.J[b];
        }
        if (!(total > 0.0))
            return false;
        light[c] = std::max(0.0, (0.25 * sum + 0.5 * (J[0] * normal[0] + J[1] * normal[1] + J[2] * normal[2]) / length) / total);
    }
    return true;
}

/// Where the energy of one solve went, each as power (source units times mm^3).
struct Ledger final
{
    double source = 0.0, absorbed = 0.0, leaked = 0.0, occluded = 0.0;
    double trapped = 0.0; ///< source inside a region that neither absorbs nor lets light out, left out of the solve
    int iterations = 0;
    double residual = 0.0;
    bool converged = false;
    double Imbalance() const { return (source != 0.0) ? (source - absorbed - leaked - occluded) / source : 0.0; }
};

/// One channel's system on an nx x ny x nz grid (x fastest). Voxels are medium (D > 0), opaque (D == 0, albedo given)
/// or outside (D < 0: open air past the domain's edge). The scratch is allocated once, on Prepare, and reused by
/// every solve of a grid of that size; nothing allocates per iteration. `For(count, function(begin, end))` runs the
/// chunks [begin, end) of a range, on any threads; sums over chunks are taken in chunk order, so a solve's result does
/// not depend on how many threads ran it.
class DiffusionSystem final
{
public:
    static constexpr std::size_t kChunk = 4096;

    /// Fills the system's conductances. D and sigmaA in mm and 1/mm, albedo the opaque voxels' (others ignored).
    /// `blocked` (optional), bit a of a voxel: its face to the next voxel along +axis a is a wall thinner than a voxel
    /// (an occluder lies between the two centres): no light crosses it, and each side meets it as an occluder face of
    /// albedo `wall(lower, a, fromLower)`, the albedo of the wall's face toward that side (black when `wall` is null).
    using WallAlbedo = std::function<double(std::size_t lower, int axis, bool fromLower)>;
    template<typename For>
    void Prepare(const int size[3], double h, const float* D, const float* sigmaA, const float* albedo, const For& forRange,
                 const std::uint8_t* blocked = nullptr, const WallAlbedo* wall = nullptr)
    {
        for (int a = 0; a < 3; a++)
            n[a] = size[a];
        this->h = h;
        const std::size_t count = Count();
        for (int a = 0; a < 3; a++)
            G[a].resize(count);
        diag.resize(count);
        sigma.resize(count);
        leak.resize(count);
        occluded.resize(count);
        const std::size_t sx = 1, sy = std::size_t(n[0]), sz = std::size_t(n[0]) * n[1];
        const std::size_t stride[3] = { sx, sy, sz };
        const double h2 = h * h;
        forRange(count, [&](std::size_t begin, std::size_t end)
        {
            for (std::size_t v = begin; v < end; v++)
            {
                int index[3];
                index[0] = int(v % n[0]);
                index[1] = int((v / n[0]) % n[1]);
                index[2] = int(v / sz);
                const double d = D[v];
                double out = 0.0, occ = 0.0, total = 0.0;
                for (int a = 0; a < 3; a++)
                {
                    G[a][v] = 0.0f;
                    if (!(d > 0.0))
                        continue;
                    for (int side = -1; side <= 1; side += 2)
                    {
                        const int k = index[a] + side;
                        if ((k < 0) || (k >= n[a]))
                        {
                            out += RobinFace(d, h, 1.0) / h;
                            continue;
                        }
                        const std::size_t w = (side > 0) ? v + stride[a] : v - stride[a];
                        const double e = D[w];
                        if ((e > 0.0) && (blocked != nullptr) && ((blocked[(side > 0) ? v : w] >> a) & 1u))
                            occ += RobinFace(d, h, RobinConstant((wall != nullptr) ? (*wall)((side > 0) ? v : w, a, side > 0) : 0.0)) / h;
                        else if (e > 0.0)
                        {
                            const double g = 2.0 * d * e / (d + e) / h2;
                            total += g;
                            if (side > 0)
                                G[a][v] = float(g);
                        }
                        else if (e == 0.0)
                            occ += RobinFace(d, h, RobinConstant(albedo[w])) / h;
                        else
                            out += RobinFace(d, h, 1.0) / h;
                    }
                }
                const bool medium = d > 0.0;
                sigma[v] = medium ? float(sigmaA[v]) : 0.0f;
                leak[v] = float(out);
                occluded[v] = float(occ);
                diag[v] = medium ? double(sigma[v]) + out + occ + total : 1.0;
            }
        });
        // the float conductances, summed again as the product uses them, so the matrix is exactly symmetric
        forRange(count, [&](std::size_t begin, std::size_t end)
        {
            for (std::size_t v = begin; v < end; v++)
            {
                if (!(D[v] > 0.0))
                    continue;
                double sum = double(sigma[v]) + double(leak[v]) + double(occluded[v]);
                for (int a = 0; a < 3; a++)
                {
                    sum += G[a][v];
                    if ((v >= stride[a]) && (int((v / stride[a]) % n[a]) > 0))
                        sum += G[a][v - stride[a]];
                }
                diag[v] = sum;
            }
        });
        medium.resize(count);
        for (std::size_t v = 0; v < count; v++)
            medium[v] = D[v] > 0.0f;
        // a region of medium that neither absorbs nor lets light out (walled in white, lossless) has no steady
        // state: it leaves the system, and a source inside it is reported as trapped
        trapped.assign(count, 0);
        {
            // reached from a voxel that loses light, through conducting faces; what is never reached is trapped
            std::vector<std::uint32_t> queue;
            std::vector<std::uint8_t> reached(count, 0);
            for (std::size_t v = 0; v < count; v++)
                if (medium[v] && ((sigma[v] > 0.0f) || (leak[v] > 0.0f) || (occluded[v] > 0.0f)))
                {
                    reached[v] = 1;
                    queue.push_back(std::uint32_t(v));
                }
            for (std::size_t head = 0; head < queue.size(); head++)
            {
                const std::size_t v = queue[head];
                const int index[3] = { int(v % n[0]), int((v / n[0]) % n[1]), int(v / sz) };
                for (int a = 0; a < 3; a++)
                {
                    if ((index[a] + 1 < n[a]) && (G[a][v] > 0.0f) && !reached[v + stride[a]])
                    {
                        reached[v + stride[a]] = 1;
                        queue.push_back(std::uint32_t(v + stride[a]));
                    }
                    if ((index[a] > 0) && (G[a][v - stride[a]] > 0.0f) && !reached[v - stride[a]])
                    {
                        reached[v - stride[a]] = 1;
                        queue.push_back(std::uint32_t(v - stride[a]));
                    }
                }
            }
            for (std::size_t v = 0; v < count; v++)
            {
                if (!medium[v] || reached[v])
                    continue;
                medium[v] = 0;
                trapped[v] = 1;
                diag[v] = 1.0;
                for (int a = 0; a < 3; a++)
                {
                    G[a][v] = 0.0f;
                    if (int((v / stride[a]) % n[a]) > 0)
                        G[a][v - stride[a]] = 0.0f;
                }
            }
        }
        phi.assign(count, 0.0);
        r.resize(count);
        p.resize(count);
        q.resize(count);
        partial.resize((count + kChunk - 1) / kChunk * 2);
    }

    std::size_t Count() const { return std::size_t(n[0]) * n[1] * n[2]; }
    std::size_t Bytes() const
    {
        return (G[0].capacity() + G[1].capacity() + G[2].capacity() + sigma.capacity() + leak.capacity() + occluded.capacity()) * sizeof(float) +
               (diag.capacity() + phi.capacity() + r.capacity() + p.capacity() + q.capacity() + partial.capacity()) * sizeof(double) +
               medium.capacity() + trapped.capacity();
    }
    const std::vector<double>& Phi() const { return phi; }

    /// Solves for the source Q (power per mm^3, a voxel's own) to a relative residual tol; the fluence is Phi().
    template<typename For, typename Stop>
    Ledger Solve(const double* Q, double tol, int maxIterations, const For& forRange, const Stop& stop)
    {
        const std::size_t count = Count();
        Ledger ledger;
        std::fill(phi.begin(), phi.end(), 0.0);
        // solved for Q over its largest entry, then scaled back, so a faint source does not square to nothing
        double largest = 0.0;
        for (std::size_t v = 0; v < count; v++)
            if (medium[v] && std::isfinite(Q[v]))
                largest = std::max(largest, std::fabs(Q[v]));
        const double scale = (largest > 0.0) ? 1.0 / largest : 0.0;
        const double norm = std::sqrt(Reduce(forRange, [&](std::size_t v, double& a, double&)
        {
            const double s = medium[v] ? Q[v] * scale : 0.0;
            a += s * s;
        }).first);
        if (norm == 0.0)
        {
            ledger.converged = true;
            return Finish(Q, ledger, forRange);
        }
        // conjugate gradients from the current phi; on apparent convergence the true residual Q - A phi decides,
        // and a drifted recursive residual restarts from it
        int it = 0;
        double residual = 1.0;
        for (int restart = 0; restart < 4; restart++)
        {
            double rz = Reduce(forRange, [&](std::size_t v, double& a, double&)
            {
                const double s = medium[v] ? Q[v] * scale - Apply(v, phi) : 0.0;
                r[v] = s;
                p[v] = s / diag[v];
                a += s * p[v];
            }).first;
            bool broke = false;
            for (; it < maxIterations; )
            {
                if (!(rz > 0.0) || !std::isfinite(rz))
                    break;
                stop();
                it++;
                const double pAp = Reduce(forRange, [&](std::size_t v, double& a, double&)
                {
                    const double y = Apply(v, p);
                    q[v] = y;
                    a += p[v] * y;
                }).first;
                if (!(pAp > 0.0) || !std::isfinite(pAp))
                {
                    broke = true;
                    break;
                }
                const double alpha = rz / pAp;
                if (!std::isfinite(alpha))
                {
                    broke = true;
                    break;
                }
                const auto sums = Reduce(forRange, [&](std::size_t v, double& a, double& b)
                {
                    phi[v] += alpha * p[v];
                    r[v] -= alpha * q[v];
                    a += r[v] * r[v];
                    b += r[v] * r[v] / diag[v];
                });
                residual = std::sqrt(sums.first) / norm;
                if (residual < tol)
                    break;
                const double rzNew = sums.second, beta = rzNew / rz;
                if (!std::isfinite(beta))
                {
                    broke = true;
                    break;
                }
                rz = rzNew;
                forRange(count, [&](std::size_t begin, std::size_t end)
                {
                    for (std::size_t v = begin; v < end; v++)
                        p[v] = r[v] / diag[v] + beta * p[v];
                });
            }
            residual = std::sqrt(Reduce(forRange, [&](std::size_t v, double& a, double&)
            {
                const double s = medium[v] ? Q[v] * scale - Apply(v, phi) : 0.0;
                a += s * s;
            }).first) / norm;
            if ((residual < tol) || broke || (it >= maxIterations))
                break;
        }
        for (std::size_t v = 0; v < count; v++)
            phi[v] *= largest;
        ledger.iterations = it;
        ledger.residual = residual;
        ledger.converged = std::isfinite(residual) && (residual < tol);
        return Finish(Q, ledger, forRange);
    }

private:
    int n[3] = { 0, 0, 0 };
    double h = 1.0;
    std::vector<float> G[3];  ///< conductance per volume to the + neighbour along each axis (0 unless both are medium)
    std::vector<float> sigma, leak, occluded; ///< per volume: absorption, flux out of open faces and into occluders per unit phi
    std::vector<double> diag;
    std::vector<std::uint8_t> medium, trapped;
    std::vector<double> phi, r, p, q, partial;

    double Apply(std::size_t v, const std::vector<double>& x) const
    {
        if (!medium[v])
            return x[v];
        const std::size_t sy = std::size_t(n[0]), sz = std::size_t(n[0]) * n[1];
        double y = diag[v] * x[v];
        const std::size_t i = v % n[0], j = (v / sy) % n[1], k = v / sz;
        if (i + 1 < std::size_t(n[0])) y -= G[0][v] * x[v + 1];
        if (i > 0) y -= G[0][v - 1] * x[v - 1];
        if (j + 1 < std::size_t(n[1])) y -= G[1][v] * x[v + sy];
        if (j > 0) y -= G[1][v - sy] * x[v - sy];
        if (k + 1 < std::size_t(n[2])) y -= G[2][v] * x[v + sz];
        if (k > 0) y -= G[2][v - sz] * x[v - sz];
        return y;
    }

    /// Two sums of body(v, a, b) over every voxel, by chunks in chunk order.
    template<typename For, typename Body>
    std::pair<double, double> Reduce(const For& forRange, const Body& body)
    {
        const std::size_t count = Count(), chunks = (count + kChunk - 1) / kChunk;
        forRange(chunks, [&](std::size_t begin, std::size_t end)
        {
            for (std::size_t c = begin; c < end; c++)
            {
                double a = 0.0, b = 0.0;
                const std::size_t last = std::min(count, (c + 1) * kChunk);
                for (std::size_t v = c * kChunk; v < last; v++)
                    body(v, a, b);
                partial[2 * c] = a;
                partial[2 * c + 1] = b;
            }
        });
        double a = 0.0, b = 0.0;
        for (std::size_t c = 0; c < chunks; c++)
        {
            a += partial[2 * c];
            b += partial[2 * c + 1];
        }
        return std::make_pair(a, b);
    }

    template<typename For>
    Ledger Finish(const double* Q, Ledger ledger, const For& forRange)
    {
        const double volume = h * h * h;
        const auto source = Reduce(forRange, [&](std::size_t v, double& a, double& b)
        {
            if (trapped[v])
                b += Q[v];
            if (!medium[v])
                return;
            a += Q[v];
        });
        const auto kept = Reduce(forRange, [&](std::size_t v, double& a, double&)
        {
            if (medium[v])
                a += sigma[v] * phi[v];
        });
        ledger.trapped = source.second * volume;
        const auto lost = Reduce(forRange, [&](std::size_t v, double& a, double& b)
        {
            if (!medium[v])
                return;
            a += leak[v] * phi[v];
            b += occluded[v] * phi[v];
        });
        ledger.source = source.first * volume;
        ledger.absorbed = kept.first * volume;
        ledger.leaked = lost.first * volume;
        ledger.occluded = lost.second * volume;
        return ledger;
    }
};

}
}

#endif // POVRAY_CORE_LIGHTING_SCATTERINGSOLVE_H
