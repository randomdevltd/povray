//******************************************************************************
///
/// @file core/lighting/scatteringmedium.h
///
/// The scattering field's averaged medium: the response of one flat wall of a member's flesh, and the rule that turns
/// what splat lines measure in a voxel (solid fraction, air chord moments, solid chord) plus that wall response into
/// the voxel's diffusion coefficient and absorption. Pure numerics with no scene types, so a unit test and the proof
/// tools (tools/scattering-field) check it against the Python reference directly. Lengths are in mm.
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

#ifndef POVRAY_CORE_LIGHTING_SCATTERINGMEDIUM_H
#define POVRAY_CORE_LIGHTING_SCATTERINGMEDIUM_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace pov
{
namespace scattering
{

/// splitmix64, scrambled at the seed so neighbouring seeds start far apart: the stream of the proof's mc_bricks.cpp,
/// so a wall walked here with the proof's seed is the proof's wall, photon for photon.
struct Rng final
{
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(Mix(Mix(seed + 0x632BE59BD9B4E019ull))) {}
    static std::uint64_t Mix(std::uint64_t z)
    {
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double operator()()
    {
        s += 0x9E3779B97F4A7C15ull;
        return ((Mix(s) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
    }
};

/// Unpolarised Fresnel reflectance from index n1 into n2 at incidence cosine cosi; cost is the refracted cosine.
inline double Fresnel(double cosi, double n1, double n2, double& cost)
{
    const double sint2 = (n1 / n2) * (n1 / n2) * (1.0 - cosi * cosi);
    if (sint2 >= 1.0)
    {
        cost = 0.0;
        return 1.0;
    }
    cost = std::sqrt(1.0 - sint2);
    const double rs = (n1 * cosi - n2 * cost) / (n1 * cosi + n2 * cost);
    const double rp = (n1 * cost - n2 * cosi) / (n1 * cost + n2 * cosi);
    return 0.5 * (rs * rs + rp * rp);
}

/// What one flat wall does with diffuse light falling on it: fractions reflected at its face (specular), reflected
/// after scattering inside (diffuse), transmitted and absorbed; the mean squared lateral offset of the light that leaves
/// by diffuse reflection or transmission (mm^2); and the mean cosine between the directions in and out for each exit.
struct WallResponse final
{
    double specular = 0.0, diffuse = 0.0, transmitted = 0.0, absorbed = 0.0;
    double rho2 = 0.0, cosR = 0.0, cosT = 0.0, cosS = 0.0;
    double unfinished = 0.0;
    /// photons absorbed, counted; `absorbed` is sigma_a times the path walked inside, the same expectation with far
    /// less noise where the flesh absorbs little (clear plastic absorbs a few photons in ten thousand per wall)
    double absorbedCount = 0.0;
};

/// Diffuse incidence on a wall of thickness (mm) of flesh with reduced scattering sigmaS and absorption sigmaA (1/mm),
/// relative index eta: the walk of mc_bricks.cpp's WallResponse, the same stream and the same steps (its unit lateral
/// cells only spend random numbers), so equal arguments give the proof's numbers.
inline WallResponse WalkWall(double sigmaS, double sigmaA, double eta, double thickness, long photons, std::uint64_t seed)
{
    WallResponse r;
    const double sigmaT = sigmaS + sigmaA;
    double sumR2 = 0.0, track = 0.0;
    for (long k = 0; k < photons; k++)
    {
        Rng rng(seed * 1000003ull + std::uint64_t(k));
        const double mu = std::sqrt(rng()), phi = 2.0 * M_PI * rng(), sn = std::sqrt(1.0 - mu * mu);
        const double dir[3] = { sn * std::cos(phi), -mu, sn * std::sin(phi) };
        double cost;
        const double R = Fresnel(mu, 1.0, eta, cost);
        if (rng() < R)
        {
            r.specular += 1.0;
            r.cosS += 1.0 - 2.0 * mu * mu;
            continue;
        }
        const double start[3] = { rng(), thickness * (1.0 - 1e-12), rng() };
        // per axis: the unit cell (x, z) and the place within it; y is the wall itself, [0, thickness)
        int c[3] = { int(std::floor(start[0])), 0, int(std::floor(start[2])) };
        double l[3] = { start[0] - c[0], start[1], start[2] - c[2] };
        double d[3] = { dir[0] / eta, -cost, dir[2] / eta };
        const double hi[3] = { 1.0, thickness, 1.0 };
        int out = 3;
        for (long steps = 0; steps < 100000000L; steps++)
        {
            int axis = -1;
            double dmin = HUGE_VAL;
            for (int a = 0; a < 3; a++)
            {
                if (d[a] == 0.0)
                    continue;
                const double edge = (d[a] > 0.0) ? hi[a] : 0.0;
                const double dist = std::max(0.0, (edge - l[a]) / d[a]);
                if (dist < dmin)
                {
                    dmin = dist;
                    axis = a;
                }
            }
            const double free = -std::log(rng()) / sigmaT;
            if (free < dmin)
            {
                track += free;
                for (int a = 0; a < 3; a++)
                    l[a] += d[a] * free;
                if (rng() * sigmaT < sigmaA)
                {
                    out = 0;
                    break;
                }
                const double z = 2.0 * rng() - 1.0, ph = 2.0 * M_PI * rng(), s = std::sqrt(std::max(0.0, 1.0 - z * z));
                d[0] = s * std::cos(ph);
                d[1] = z;
                d[2] = s * std::sin(ph);
                continue;
            }
            track += dmin;
            for (int a = 0; a < 3; a++)
                l[a] += d[a] * dmin;
            if (axis != 1)
            {
                // into the next unit cell, the same flesh
                if (d[axis] > 0.0)
                {
                    l[axis] = 0.0;
                    c[axis]++;
                }
                else
                {
                    l[axis] = 1.0;
                    c[axis]--;
                }
                continue;
            }
            const bool top = d[1] > 0.0;
            double ct;
            if (rng() < Fresnel(std::fabs(d[1]), eta, 1.0, ct))
            {
                l[1] = top ? thickness : 0.0;
                d[1] = -d[1];
                continue;
            }
            out = top ? 1 : 2;
            break;
        }
        if (out == 0)
        {
            r.absorbedCount += 1.0;
            continue;
        }
        if (out == 3)
        {
            r.unfinished += 1.0;
            continue;
        }
        (out == 1 ? r.diffuse : r.transmitted) += 1.0;
        const double dx = c[0] + l[0] - start[0], dz = c[2] + l[2] - start[2];
        sumR2 += dx * dx + dz * dz;
        // the direction it leaves by, refracted into the air
        const double ox = d[0] * eta, oz = d[2] * eta;
        double oy = std::sqrt(std::max(0.0, 1.0 - ox * ox - oz * oz));
        oy = (d[1] > 0.0) ? oy : -oy;
        (out == 1 ? r.cosR : r.cosT) += dir[0] * ox + dir[1] * oy + dir[2] * oz;
    }
    r.cosS /= std::max(1.0, r.specular);
    r.cosR /= std::max(1.0, r.diffuse);
    r.cosT /= std::max(1.0, r.transmitted);
    r.rho2 = sumR2 / std::max(1.0, r.diffuse + r.transmitted);
    r.specular /= photons;
    r.diffuse /= photons;
    r.transmitted /= photons;
    r.absorbedCount /= photons;
    r.absorbed = sigmaA * track / photons;
    r.unfinished /= photons;
    return r;
}

/// A wall that carries no light inside (a channel of translucency 0): its face reflects `reflectance` diffusely and
/// absorbs the rest. The mean cosine between a diffuse direction in and a Lambertian one out is -(2/3)^2.
inline WallResponse OpaqueWall(double reflectance)
{
    WallResponse r;
    r.diffuse = std::max(0.0, std::min(1.0, reflectance));
    r.absorbed = 1.0 - r.diffuse;
    r.cosR = -4.0 / 9.0;
    return r;
}

/// The wall responses of one flesh (one colour channel of one member material) against wall thickness. The walk scales
/// with the optical thickness tau = (sigmaS + sigmaA) thickness, so the table holds nodes at tau = 2^(k/4), walked on
/// first use with a seed fixed by k, and interpolates linearly in log tau between the two nodes around a thickness;
/// the lateral spread is kept per squared thickness. Not thread-safe: Prepare every node needed, then read.
class WallTable final
{
public:
    static constexpr int kPerOctave = 4;
    static constexpr long kPhotons = 40000;

    WallTable(double sigmaS, double sigmaA, double eta) : sigmaS(sigmaS), sigmaA(sigmaA), eta(eta) {}

    double SigmaS() const { return sigmaS; }
    double SigmaA() const { return sigmaA; }
    double Eta() const { return eta; }
    /// The node indices a thickness reads: k and k + 1.
    int Node(double thickness) const
    {
        const double tau = std::max(1e-300, (sigmaS + sigmaA) * thickness);
        return int(std::floor(std::log2(tau) * kPerOctave));
    }
    /// Walks nodes k and k + 1 if they are not walked yet; their work, as indices, appends to `todo`.
    void Need(double thickness, std::vector<int>& todo)
    {
        const int k = std::max(kLowest, std::min(kHighest - 1, Node(thickness)));
        for (int j = k; j <= k + 1; j++)
        {
            Slot& slot = slots[j - kLowest];
            if (!slot.wanted)
            {
                slot.wanted = true;
                todo.push_back(j);
            }
        }
    }
    /// The node's walk; may run on any thread, each node on one.
    void Walk(int k)
    {
        const double thickness = std::exp2(double(k) / kPerOctave) / (sigmaS + sigmaA);
        WallResponse r = WalkWall(sigmaS, sigmaA, eta, thickness, kPhotons, std::uint64_t(k + 4096));
        r.rho2 /= thickness * thickness;
        slots[k - kLowest].response = r;
        slots[k - kLowest].walked = true;
    }
    /// The response at a thickness from its two walked nodes.
    WallResponse At(double thickness) const
    {
        const double tau = std::max(1e-300, (sigmaS + sigmaA) * thickness);
        const double x = std::log2(tau) * kPerOctave;
        const int k = std::max(kLowest, std::min(kHighest - 1, int(std::floor(x))));
        const double w = std::max(0.0, std::min(1.0, x - k));
        const WallResponse& a = slots[k - kLowest].response;
        const WallResponse& b = slots[k + 1 - kLowest].response;
        WallResponse r;
        const auto mix = [w](double u, double v) { return (1.0 - w) * u + w * v; };
        r.specular = mix(a.specular, b.specular);
        r.diffuse = mix(a.diffuse, b.diffuse);
        r.transmitted = mix(a.transmitted, b.transmitted);
        r.absorbed = mix(a.absorbed, b.absorbed);
        r.absorbedCount = mix(a.absorbedCount, b.absorbedCount);
        r.rho2 = mix(a.rho2, b.rho2) * thickness * thickness;
        r.cosR = mix(a.cosR, b.cosR);
        r.cosT = mix(a.cosT, b.cosT);
        r.cosS = mix(a.cosS, b.cosS);
        r.unfinished = mix(a.unfinished, b.unfinished);
        return r;
    }
    bool Ready(double thickness) const
    {
        const int k = std::max(kLowest, std::min(kHighest - 1, Node(thickness)));
        return slots[k - kLowest].walked && slots[k + 1 - kLowest].walked;
    }

private:
    // tau from 2^-16 to 2^16: thinner walls are clear air to light, thicker ones a half-space
    static constexpr int kLowest = -16 * kPerOctave, kHighest = 16 * kPerOctave;
    struct Slot final
    {
        WallResponse response;
        bool wanted = false, walked = false;
    };
    double sigmaS, sigmaA, eta;
    Slot slots[kHighest - kLowest + 1];
};

/// What splat lines measured in a voxel (or a pool of voxels), as sums over the lines' lengths inside it. Every chord
/// (a run of air, or of member flesh, between two faces) is counted by the length `ov` of it inside the voxel; summing
/// ov / l and ov l over the chords of length l gives the chords' number-weighted moments, since a point on a line falls
/// in a chord in proportion to its length: m1 = sum(ov) / sum(ov / l), m2 = m1 sum(ov l) / sum(ov). Lengths in mm.
struct ChordSums final
{
    enum : int
    {
        kLength,        ///< line length inside
        kSolid,         ///< of it, inside members
        kOpaque,        ///< of it, inside objects that are not members (occluders)
        kFaces,         ///< member faces crossed inside
        kAir, kAirInverse, kAirSquare,    ///< air chords closed at both ends by a face: sum ov, ov / l, ov l
        kOpen, kOpenInverse, kOpenSquare, ///< air chords that run out of the domain: the same
        kFlesh, kFleshInverse,            ///< member chords closed at both ends: sum ov, ov / l
        kCount
    };
    float v[kCount] = {};
    float& operator[](int i) { return v[i]; }
    float operator[](int i) const { return v[i]; }
};

/// The voxel's measured structure, from its sums.
struct Structure final
{
    double f = 0.0;          ///< member fraction of the volume
    double opaque = 0.0;     ///< occluder fraction
    double surface = 0.0;    ///< member face area per volume, 1/mm: twice the faces per line length
    double m1 = 0.0, m2 = 0.0; ///< air chord moments, mm and mm^2 (closed chords; open ones where it has none)
    bool closed = false;     ///< whether the air chords are closed by faces, else open to the domain's edge or absent
    double fleshChord = 0.0; ///< mean member chord, mm; 0 where none was measured
};

inline Structure Measure(const ChordSums& s)
{
    using C = ChordSums;
    Structure m;
    if (s[C::kLength] > 0.0f)
    {
        m.f = double(s[C::kSolid]) / s[C::kLength];
        m.opaque = double(s[C::kOpaque]) / s[C::kLength];
        m.surface = 2.0 * double(s[C::kFaces]) / s[C::kLength];
    }
    if ((s[C::kAir] > 0.0f) && (s[C::kAirInverse] > 0.0f))
    {
        m.closed = true;
        m.m1 = double(s[C::kAir]) / s[C::kAirInverse];
        m.m2 = m.m1 * double(s[C::kAirSquare]) / s[C::kAir];
    }
    else if ((s[C::kOpen] > 0.0f) && (s[C::kOpenInverse] > 0.0f))
    {
        m.m1 = double(s[C::kOpen]) / s[C::kOpenInverse];
        m.m2 = m.m1 * double(s[C::kOpenSquare]) / s[C::kOpen];
    }
    if ((s[C::kFlesh] > 0.0f) && (s[C::kFleshInverse] > 0.0f))
        m.fleshChord = double(s[C::kFlesh]) / s[C::kFleshInverse];
    return m;
}

/// The averaged medium of one colour channel: diffusion coefficient D (mm) and absorption sigmaA (1/mm) of the
/// composite fluence (air path length per composite volume); albedo a and mean cosine g of a wall event.
struct Medium final
{
    double albedo = 1.0, g = 0.0, sigmaA = 0.0, D = 0.0;
    double Reach() const { return (sigmaA > 0.0) ? std::sqrt(D / sigmaA) : HUGE_VAL; }
};

/// The averaging rule of tools/scattering-field/homogenise.py effective_medium: a persistent random walk of wall
/// events, one per air chord. An event keeps a = 1 - A, turns the light by the wall's mean cosine g (specular, diffuse
/// and transmitted exits each with their own), and moves a diffuse exit by the wall's lateral spread and a transmitted
/// one by the wall's thickness too. reachScale s divides the absorption by s^2, which multiplies the reach by s.
inline Medium Average(double m1, double m2, const WallResponse& wall, double thickness, double reachScale = 1.0)
{
    Medium out;
    const double a = std::max(0.0, std::min(1.0, 1.0 - wall.absorbed));
    out.albedo = a;
    if (!(m1 > 0.0))
        return out;
    out.g = (a > 0.0) ? (wall.transmitted * wall.cosT + wall.diffuse * wall.cosR + wall.specular * wall.cosS) / a : 0.0;
    const double ag = std::min(a * out.g, 1.0 - 1e-9);
    const double spread = (a > 0.0) ? ((wall.diffuse + wall.transmitted) * wall.rho2 + wall.transmitted * thickness * thickness) / a : 0.0;
    out.D = (m2 + 2.0 * m1 * m1 * ag / (1.0 - ag) + spread) / (6.0 * m1);
    out.sigmaA = (1.0 - a) / m1 / (reachScale * reachScale);
    return out;
}

/// Open air with no walls in reach: free flights to the domain's edge, nothing absorbed.
inline Medium FreeFlight(double m1, double m2)
{
    Medium out;
    out.D = (m1 > 0.0) ? m2 / (6.0 * m1) : 0.0;
    return out;
}

/// A voxel filled with flesh and no air: the flesh's own diffusion, D = 1 / (3 sigma_t').
inline Medium Flesh(double sigmaS, double sigmaA, double reachScale = 1.0)
{
    Medium out;
    out.albedo = sigmaS / (sigmaS + sigmaA);
    out.D = 1.0 / (3.0 * (sigmaS + sigmaA));
    out.sigmaA = sigmaA / (reachScale * reachScale);
    return out;
}

}
}

#endif // POVRAY_CORE_LIGHTING_SCATTERINGMEDIUM_H
