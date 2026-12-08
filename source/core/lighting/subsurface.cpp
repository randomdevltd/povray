//******************************************************************************
///
/// @file core/lighting/subsurface.cpp
///
/// Implementations related to subsurface light transport.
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
/// ----------------------------------------------------------------------------
///
/// POV-Ray is based on the popular DKB raytracer version 2.12.
/// DKBTrace was originally written by David K. Buck.
/// DKBTrace Ver 2.0-2.12 were written by David K. Buck & Aaron A. Collins.
///
/// @endparblock
///
//******************************************************************************

// Unit header file must be the first file included within POV-Ray *.cpp files (pulls in config)
#include "core/lighting/subsurface.h"

// C++ variants of C standard header files
#include <cmath>
#include <cstdio>

// C++ standard header files
#include <algorithm>
#include <functional>
#include <limits>

// POV-Ray header files (base module)
#include "base/mathutil.h"

// POV-Ray header files (core module)
#include "core/lighting/bounceorders.h"
#include "core/lighting/photons.h"
#include "core/math/simd.h"
#include "core/support/preparedcache.h"

// this must be the last file included
#include "base/povdebug.h"

namespace pov
{

/// Computes the BRDF approximation of the diffuse reflectance term.
inline double DiffuseReflectance(double A, double alphaPrime)
{
    double root = sqrt(3*(1-alphaPrime));
    return (alphaPrime/2) * ( 1 + exp(-(4.0/3.0)*A*root) ) * exp(-root);
}


SubsurfaceInterior::SubsurfaceInterior(double ior) :
    precomputedReducedAlbedo(ior)
{}

SubsurfaceInterior::PrecomputedReducedAlbedo::PrecomputedReducedAlbedo(float ior)
{
    reducedAlbedo[ReducedAlbedoSamples] = 1.0;
    double Fdr = FresnelDiffuseReflectance(ior);
    double A = (1+Fdr)/(1-Fdr);
    double alphaPrime = 1.0;
    double Rd = 1.0;
    int it = 0;
    for (int i = ReducedAlbedoSamples-1; i > 0; i --)
    {
        double Rd0 = 0.0;
        double Rd1 = Rd;
        double diffuseReflectance = double(i)/ReducedAlbedoSamples;
        double alphaPrime0 = 0.0;
        double alphaPrime1 = alphaPrime;
        while(abs(Rd-diffuseReflectance) >= EPSILON)
        {
            double p = (diffuseReflectance-Rd0)/(Rd1-Rd0);
            alphaPrime = alphaPrime0 + p*(alphaPrime1-alphaPrime0);
            Rd = DiffuseReflectance(A, alphaPrime);
            if (Rd < diffuseReflectance)
            {
                alphaPrime0 = alphaPrime;
                Rd0 = Rd;
            }
            else
            {
                alphaPrime1 = alphaPrime;
                Rd1 = Rd;
            }
            it ++;
        }
        reducedAlbedo[i] = alphaPrime;
    }
    reducedAlbedo[0] = 0.0;
}

PreciseColourChannel SubsurfaceInterior::PrecomputedReducedAlbedo::operator()(PreciseColourChannel diffuseReflectance) const
{
    PreciseColourChannel Rd = clip(diffuseReflectance, 0.0, 1.0);
    PreciseColourChannel i = Rd * ReducedAlbedoSamples;
    int i0 = floor(i);
    int i1 = ceil(i);
    PreciseColourChannel p = (i-i0);
    return (1-p)*reducedAlbedo[i0] + p*reducedAlbedo[i1];
}

PreciseMathColour SubsurfaceInterior::GetReducedAlbedo(const MathColour& diffuseReflectance) const
{
    PreciseMathColour result;
    for (int i = 0; i < MathColour::channels; i ++)
        result[i] = (precomputedReducedAlbedo.get())(diffuseReflectance[i]);
    return result;
}

// Unpolarised Fresnel reflectance for light inside a medium of relative index eta meeting its boundary at cosine c.
static double FresnelFromInside(double c, double eta)
{
    double s2 = Sqr(eta) * (1.0 - Sqr(c));
    if (s2 >= 1.0)
        return 1.0;
    double ct = sqrt(1.0 - s2), rs = (eta * c - ct) / (eta * c + ct), rp = (c - eta * ct) / (c + eta * ct);
    return 0.5 * (Sqr(rs) + Sqr(rp));
}

// Real sources along the beam, by the log of their depth: how many, and the depths they span.
static const int kBeamDepths = 32;
static const double kBeamShallowest = 1e-7, kBeamDeepest = 48.0;

SubsurfaceDipole::SubsurfaceDipole(double albedo, const SubsurfaceBoundary& boundary)
{
    double absorption = 1.0 - albedo, D = (2.0 * absorption + albedo) / 3.0;
    sigma = sqrt(absorption / D);
    zb = 4.0 * boundary.ab * D;
    fluence = albedo * boundary.cphi / (4.0 * M_PI * D);
    flux = albedo * boundary.ce / (4.0 * M_PI);
}

double SubsurfaceDipole::Rd(double xSqr, double depth) const
{
    double zv = depth + zb, dr = sqrt(xSqr + Sqr(depth)), dv = sqrt(xSqr + Sqr(zv));
    double er = exp(-sigma * dr), ev = exp(-sigma * dv);
    return fluence * (er / dr - ev / dv) + flux * (depth * (1.0 + sigma * dr) * er / (dr * Sqr(dr)) + zv * (1.0 + sigma * dv) * ev / (dv * Sqr(dv)));
}

// (exp(-sigma a) - exp(-sigma b)) / sigma, which is b - a without absorption.
static double ExpDifference(double sigma, double a, double b)
{
    return (sigma > 0.0) ? -exp(-sigma * a) * expm1(-sigma * (b - a)) / sigma : b - a;
}

double SubsurfaceDipole::Disc(double x) const
{
    double zv = 1.0 + zb, phi = ExpDifference(sigma, 1.0, zv), e = exp(-sigma) + exp(-sigma * zv);
    if (x < HUGE_VAL)
    {
        double dr = sqrt(Sqr(x) + 1.0), dv = sqrt(Sqr(x) + Sqr(zv));
        phi -= ExpDifference(sigma, dr, dv);
        e -= exp(-sigma * dr) / dr + zv * exp(-sigma * dv) / dv;
    }
    return 2.0 * M_PI * (fluence * phi + flux * e);
}

SubsurfaceBoundary::SubsurfaceBoundary(double e) :
    eta(e), c1(0.0), c2(0.0)
{
    // Below the critical cosine all light reflects; above it, midpoint sums.
    double critical = (eta > 1.0) ? sqrt(1.0 - 1.0 / Sqr(eta)) : 0.0;
    c1 = Sqr(critical) / 2.0;
    c2 = critical * Sqr(critical) / 3.0;
    const int steps = 8192;
    for (int i = 0; i < steps; i++)
    {
        double c = critical + (1.0 - critical) * (i + 0.5) / steps, f = FresnelFromInside(c, eta) * (1.0 - critical) / steps;
        c1 += f * c;
        c2 += f * Sqr(c);
    }
    fdr = 2.0 * c1;
    exitScale = 1.0 / (Sqr(eta) * (1.0 - fdr));
    ab = (1.0 + 3.0 * c2) / (1.0 - 2.0 * c1);
    cphi = 0.25 * (1.0 - 2.0 * c1);
    ce = 0.5 * (1.0 - 3.0 * c2);

    // Beam diffusion (Habel et al. 2013): real sources of the better dipole along the refracted beam, each damped near the
    // surface, as a ratio to the dipole at one depth, per row of u and column; Simpson's rule over the log radius.
    beam.assign(size_t(kBeamRows) * kBeamColumns * 2, 1.0f);
    beamTotal.assign(kBeamRows, 1.0f);
    const double logShallowest = log(kBeamShallowest), h = (log(kBeamDeepest) - logShallowest) / kBeamDepths;
    for (int row = 0; row < kBeamRows; row++)
    {
        double u = sqrt(3.0) * row / (kBeamRows - 1), albedo = 1.0 - Sqr(u) / 3.0;
        SubsurfaceDipole dipole(albedo, *this);
        auto beamRd = [&](double x)
        {
            double sum = 0.0;
            for (int k = 0; k < kBeamDepths; k++)
            {
                double t = exp(logShallowest + (k + 0.5) * h), dr = sqrt(Sqr(x) + Sqr(t));
                sum += exp(-t) * -expm1(-2.0 * (dr + t)) * dipole.Rd(Sqr(x), t) * t * h;
            }
            return albedo * sum;
        };
        double x = 0.0, rd = 0.0, disc = 0.0, rdRatio = 1.0, discRatio = 1.0;
        for (int k = 0; k < kBeamColumns; k++)
        {
            double x0 = x, rd0 = rd;
            x = sqrt(ldexp(1.0 + (k % 4) / 4.0, kBeamFirstOctave + k / 4));
            rd = beamRd(x);
            if (k == 0)
                disc = M_PI * Sqr(x) * rd;
            else
            {
                double mid = sqrt(x0 * x);
                disc += 2.0 * M_PI * log(x / x0) / 6.0 * (Sqr(x0) * rd0 + 4.0 * Sqr(mid) * beamRd(mid) + Sqr(x) * rd);
            }
            double rdDipole = dipole.Rd(Sqr(x)), discDipole = dipole.Disc(x);
            rdRatio = ((rd > 0.0) && (rdDipole > 0.0)) ? rd / rdDipole : rdRatio;
            discRatio = (discDipole > 0.0) ? disc / discDipole : discRatio;
            beam[(size_t(row) * kBeamColumns + k) * 2] = float(rdRatio);
            beam[(size_t(row) * kBeamColumns + k) * 2 + 1] = float(discRatio);
        }
        // Past the last radius the profile is the dipole times its last ratio.
        double whole = dipole.Disc(HUGE_VAL);
        beamTotal[row] = (whole > 0.0) ? float((disc + rdRatio * (whole - dipole.Disc(x))) / whole) : float(discRatio);
    }

    for (int i = 0; i <= kSamples; i++)
    {
        double lo = 0.0, hi = 1.0, target = double(i) / kSamples;
        for (int k = 0; (i > 0) && (i < kSamples) && (k < 60); k++)
            ((Total(0.5 * (lo + hi)) < target) ? lo : hi) = 0.5 * (lo + hi);
        reducedAlbedo[i] = (i == 0) ? 0.0f : (i == kSamples) ? 1.0f : float(0.5 * (lo + hi));
    }
}

const float *SubsurfaceBoundary::BeamRow(double albedo, double& weight) const
{
    double f = sqrt(clip(1.0 - albedo, 0.0, 1.0)) * (kBeamRows - 1);
    int row = std::min(kBeamRows - 2, int(floor(f)));
    weight = f - row;
    return &beam[size_t(row) * kBeamColumns * 2];
}

double SubsurfaceBoundary::BeamTotalRatio(double albedo) const
{
    double f = sqrt(clip(1.0 - albedo, 0.0, 1.0)) * (kBeamRows - 1);
    int row = std::min(kBeamRows - 2, int(floor(f)));
    return (1.0 - (f - row)) * beamTotal[row] + (f - row) * beamTotal[row + 1];
}

double SubsurfaceBoundary::Total(double albedo) const
{
    return SubsurfaceDipole(albedo, *this).Disc(HUGE_VAL) * BeamTotalRatio(albedo);
}

// The better dipole's Rd, and its integral over a disc of radius x, from a source of sign s at signed depth z (above a
// face where z < 0): the multipole's terms, at four squared radii (x the square root of xSqr) at once.
typedef simd::Vec<double, 4> LayerLanes;
static LayerLanes LayerRd(const SubsurfaceDipole& d, LayerLanes xSqr, double z, double s)
{
    LayerLanes r = simd::sqrt(xSqr + LayerLanes(Sqr(z))), e = simd::exp(LayerLanes(-d.sigma) * r);
    return LayerLanes(s) * e * (LayerLanes(d.fluence) / r + LayerLanes(d.flux * z) * (LayerLanes(1.0) + LayerLanes(d.sigma) * r) / (r * (r * r)));
}

static LayerLanes LayerDisc(const SubsurfaceDipole& d, LayerLanes x, double z, double s)
{
    double a = fabs(z), ea = exp(-d.sigma * a);
    LayerLanes r = simd::sqrt(x * x + LayerLanes(Sqr(z))), er = simd::exp(LayerLanes(-d.sigma) * r);
    LayerLanes flux = LayerLanes(z > 0.0 ? 1.0 : -1.0) * (LayerLanes(ea) - LayerLanes(a) * er / r);
    LayerLanes diff = (d.sigma > 0.0) ? LayerLanes(-ea) * simd::expm1(LayerLanes(-d.sigma) * (r - LayerLanes(a))) / LayerLanes(d.sigma) : r - LayerLanes(a);
    return LayerLanes(s * 2.0 * M_PI) * (LayerLanes(d.fluence) * diff + LayerLanes(d.flux) * flux);
}

// Donner and Jensen's multipole for a layer tau deep, from one source at min(1, tau / 2) carrying the light that scatters
// in the layer, 1 - e^-tau, over the better dipole: the light leaving the near face, and the far face (over the dipole at the
// straight distance through the layer).
void SubsurfaceBoundary::BuildLayer(int step, int k, float *rows) const
{
    double u = double(step) / kLayerSteps;
    SubsurfaceDipole dipole(1.0 - Sqr(u) / 3.0, *this);
    for (int part = 0; part < 2; part++)
    {
        double tau = exp2(0.25 * (k + part)), z = std::min(1.0, 0.5 * tau), scatter = -expm1(-tau), period = 2.0 * (tau + dipole.zb);
        int images = (dipole.sigma * period > 0.0) ? std::min(64, int(ceil(12.0 / (dipole.sigma * period)))) : 64;
        float *near = rows + part * 2 * kBeamColumns, *far = near + kLayerFar;
        double rdRatio = 1.0, discRatio = 1.0, farRatio = 1.0, farDiscRatio = 1.0;
        double sums[4][4];
        for (int c = 0; c < kBeamColumns; c++)
        {
            double xSqr = ldexp(1.0 + (c % 4) / 4.0, kBeamFirstOctave + c / 4), x = sqrt(xSqr);
            // The image sums run over four columns at a time, the ratios after them column by column.
            if (c % 4 == 0)
            {
                double lanes[4];
                for (int l = 0; l < 4; l++)
                {
                    const int column = std::min(c + l, kBeamColumns - 1);
                    lanes[l] = ldexp(1.0 + (column % 4) / 4.0, kBeamFirstOctave + column / 4);
                }
                const LayerLanes xs = LayerLanes::load(lanes), xl = simd::sqrt(xs);
                LayerLanes rd(0.0), disc(0.0), through(0.0), throughDisc(0.0);
                for (int i = -images; i <= images; i++)
                {
                    double real = i * period + z, image = i * period - z - dipole.zb;
                    rd = rd + (LayerRd(dipole, xs, real, 1.0) + LayerRd(dipole, xs, image, -1.0));
                    disc = disc + (LayerDisc(dipole, xl, real, 1.0) + LayerDisc(dipole, xl, image, -1.0));
                    through = through + (LayerRd(dipole, xs, tau - real, 1.0) + LayerRd(dipole, xs, tau - image, -1.0));
                    throughDisc = throughDisc + (LayerDisc(dipole, xl, tau - real, 1.0) + LayerDisc(dipole, xl, tau - image, -1.0));
                }
                rd.store(sums[0]);
                disc.store(sums[1]);
                through.store(sums[2]);
                throughDisc.store(sums[3]);
            }
            double rd = sums[0][c % 4], disc = sums[1][c % 4], through = sums[2][c % 4], throughDisc = sums[3][c % 4];
            double rdDipole = dipole.Rd(xSqr), discDipole = dipole.Disc(x), farDipole = dipole.Rd(xSqr + Sqr(tau));
            // the far face's disc integral over the dipole's at the straight distance through the layer
            double farDiscDipole = dipole.Disc(sqrt(xSqr + Sqr(tau))) - dipole.Disc(tau);
            rdRatio = (rdDipole > 0.0) ? std::max(0.0, scatter * rd / rdDipole) : rdRatio;
            discRatio = (discDipole > 0.0) ? std::max(0.0, scatter * disc / discDipole) : discRatio;
            farRatio = (farDipole > 0.0) ? std::max(0.0, scatter * through / farDipole) : farRatio;
            farDiscRatio = (farDiscDipole > 0.0) ? std::max(0.0, scatter * throughDisc / farDiscDipole) : farDiscRatio;
            near[2 * c] = float(rdRatio);
            near[2 * c + 1] = float(discRatio);
            far[2 * c] = float(farRatio);
            far[2 * c + 1] = float(farDiscRatio);
        }
    }
}

double SubsurfaceBoundary::Quantise(double eta)
{
    int exponent;
    double mantissa = frexp(eta, &exponent);
    return ldexp(std::round(ldexp(mantissa, 13)), exponent - 13);
}

size_t SubsurfaceBoundary::Bytes()
{
    return sizeof(SubsurfaceBoundary) + (size_t(kBeamRows) * kBeamColumns * 2 + kBeamRows) * sizeof(float);
}

PreciseMathColour SubsurfaceBoundary::GetReducedAlbedo(const MathColour& diffuseReflectance) const
{
    PreciseMathColour result;
    for (int j = 0; j < MathColour::channels; j++)
    {
        double i = clip(double(diffuseReflectance[j]), 0.0, 1.0) * kSamples;
        int i0 = int(floor(i)), i1 = int(ceil(i));
        result[j] = (1.0 - (i - i0)) * reducedAlbedo[i0] + (i - i0) * reducedAlbedo[i1];
    }
    return result;
}

size_t SubsurfaceCellKeyHash::operator()(const SubsurfaceCellKey& k) const
{
    size_t h = std::hash<const void*>()(k.object) ^
               (std::hash<size_t>()(k.preparedSetId) * 65599u) ^ std::hash<double>()(k.lightSamples);
    for (std::int64_t v : { std::int64_t(k.sizeLevel), k.x, k.y, k.z, std::int64_t(k.radiosity), std::int64_t(k.photons), std::int64_t(k.depthLevel), std::int64_t(k.reachLevel), std::int64_t(k.normals),
                            std::int64_t(k.camera), std::int64_t(k.view), std::int64_t(k.photonShot), std::int64_t(k.lights) })
        h = h * 1000003u ^ std::hash<std::int64_t>()(v);
    return h;
}

SubsurfacePhotonBoundaries& SubsurfaceCache::PhotonBoundaries(const PhotonMap& map)
{
    std::lock_guard<std::mutex> lock(photonBoundariesMutex);
    auto& entry = photonBoundaries[&map];
    if (!entry)
        entry.reset(new SubsurfacePhotonBoundaries());
    return *entry;
}

// Slots of 16 bytes: at most 64 MiB, or about 32 bytes per photon below that.
static const std::uint64_t kBoundarySlotsMin = std::uint64_t(1) << 12, kBoundarySlotsMax = std::uint64_t(1) << 22;
static const int kBoundaryProbes = 32;

static std::uint64_t MixBoundaryKey(std::uint64_t key)
{
    key = (key ^ (key >> 30)) * 0xbf58476d1ce4e5b9u;
    key = (key ^ (key >> 27)) * 0x94d049bb133111ebu;
    return key ^ (key >> 31);
}

void SubsurfacePhotonBoundaries::Allocate(const PhotonMap& map)
{
    std::uint64_t count = kBoundarySlotsMin;
    while ((count < kBoundarySlotsMax) && (count < 2 * std::uint64_t(std::max(map.numPhotons, 0))))
        count *= 2;
    slots.reset(new Slot[count]);
    mask = count - 1;
    blockSize = PhotonMap::GetBlockSize();
    for (std::uint32_t id = 0; id < map.mBlockList.size(); id++)
        blocks.emplace_back(reinterpret_cast<std::uintptr_t>(map.GetBlockStart(id)), id);
    std::sort(blocks.begin(), blocks.end());
}

bool SubsurfacePhotonBoundaries::Key(const PhotonMap& map, const Photon* photon, const void* receiver, std::uint64_t& key)
{
    std::call_once(once, [&]() { Allocate(map); });
    std::uintptr_t address = reinterpret_cast<std::uintptr_t>(photon);
    auto block = std::upper_bound(blocks.begin(), blocks.end(), std::make_pair(address, std::numeric_limits<std::uint32_t>::max()));
    if (block == blocks.begin())
        return false;
    --block;
    std::uintptr_t offset = address - block->first;
    if ((offset % sizeof(Photon) != 0) || (offset / sizeof(Photon) >= blockSize))
        return false;
    std::uint64_t index = std::uint64_t(block->second) * blockSize + offset / sizeof(Photon);
    for (int id = 0; id < kReceivers; id++)
    {
        const void* expected = receivers[id].load(std::memory_order_acquire);
        if ((expected == nullptr) && receivers[id].compare_exchange_strong(expected, receiver, std::memory_order_acq_rel))
            expected = receiver;
        if (expected == receiver)
        {
            key = (std::uint64_t(id + 1) << 32) | index;
            return true;
        }
    }
    return false;
}

bool SubsurfacePhotonBoundaries::Find(std::uint64_t key, float folded[2]) const
{
    for (std::uint64_t i = MixBoundaryKey(key), probe = 0; probe < kBoundaryProbes; i++, probe++)
    {
        const Slot& slot = slots[i & mask];
        std::uint64_t word = slot.word.load(std::memory_order_acquire);
        if ((word >> 1) == key)
        {
            if ((word & 1) == 0)
                return false;
            std::copy(slot.folded, slot.folded + 2, folded);
            return true;
        }
        if (word == 0)
            return false;
    }
    return false;
}

void SubsurfacePhotonBoundaries::Store(std::uint64_t key, const float folded[2])
{
    for (std::uint64_t i = MixBoundaryKey(key), probe = 0; probe < kBoundaryProbes; i++, probe++)
    {
        Slot& slot = slots[i & mask];
        std::uint64_t word = slot.word.load(std::memory_order_relaxed);
        if ((word == 0) && slot.word.compare_exchange_strong(word, key << 1, std::memory_order_relaxed))
        {
            std::copy(folded, folded + 2, slot.folded);
            slot.word.store((key << 1) | 1, std::memory_order_release);
            return;
        }
        if ((word >> 1) == key)
            return;
    }
}

void SubsurfacePhotonBoundaries::Fold(const Vector3d& normal, bool valid, float folded[2])
{
    double l1 = valid ? fabs(normal[X]) + fabs(normal[Y]) + fabs(normal[Z]) : 0.0;
    if (!(l1 > 0.0) || !std::isfinite(l1))
    {
        folded[0] = folded[1] = 2.0f;
        return;
    }
    double u = normal[X] / l1, v = normal[Y] / l1;
    if (normal[Z] < 0.0)
    {
        double w = u;
        u = std::copysign(1.0 - fabs(v), w);
        v = std::copysign(1.0 - fabs(w), v);
    }
    folded[0] = float(u);
    folded[1] = float(v);
}

bool SubsurfacePhotonBoundaries::Unfold(const float folded[2], Vector3d& normal)
{
    double u = folded[0], v = folded[1], z = 1.0 - fabs(u) - fabs(v);
    if (fabs(u) > 1.0)
        return false;
    if (z < 0.0)
        normal = Vector3d(std::copysign(1.0 - fabs(v), u), std::copysign(1.0 - fabs(u), v), z);
    else
        normal = Vector3d(u, v, z);
    normal.normalize();
    return true;
}

std::shared_ptr<SubsurfaceCell> SubsurfaceStore::Acquire(const SubsurfaceCellKey& key, bool& build, std::uint64_t view)
{
    std::lock_guard<std::mutex> lock(mutex);
    std::shared_ptr<SubsurfaceCell>& slot = cells[key];
    build = (slot == nullptr);
    if (build)
    {
        slot = std::make_shared<SubsurfaceCell>();
        slot->view = view;
    }
    return slot;
}

SubsurfaceStore::SubsurfaceStore(double capMB) :
    cap(capMB >= 1.0 ? size_t(capMB * 1048576.0) : std::numeric_limits<size_t>::max())
{}

SubsurfaceStore::~SubsurfaceStore()
{
    // the budget's clock holds the cells by address, so they leave it before they go
    if (budget != nullptr)
        for (const auto& slot : cells)
            budget->Forget(*slot.second);
}

void SubsurfaceStore::SetBudget(const std::shared_ptr<CacheBudget>& owner)
{
    budget = owner;
    cloudAccount = budget ? &budget->Account("subsurface clouds", false) : nullptr;
    mapAccount = budget ? &budget->Account("subsurface surface maps", true) : nullptr;
}

void SubsurfaceStore::Budgeted(std::int64_t staging)
{
    if ((budget != nullptr) && (staging != 0))
        budget->Charge(*cloudAccount, staging);
}

void SubsurfaceStore::Ready(SubsurfaceCell& cell)
{
    if ((budget == nullptr) || !cell.usable || cell.points.empty())
        return;
    cell.figures.points = cell.points.size();
    cell.figures.nodes = cell.nodes.size();
    cell.figures.digest = cell.Digest();
    cell.figures.kept = true;
    budget->Admit(cell, *cloudAccount);
}

void SubsurfaceStore::Drop(const std::function<bool(const SubsurfaceCellKey&, const SubsurfaceCell&)>& drop)
{
    // views of a scene render one after another, so no thread works on a cell here
    std::vector<std::pair<SubsurfaceCellKey, std::shared_ptr<SubsurfaceCell>>> all;
    {
        std::lock_guard<std::mutex> lock(mutex);
        all.assign(cells.begin(), cells.end());
    }
    std::vector<std::pair<SubsurfaceCellKey, std::shared_ptr<SubsurfaceCell>>> dropped;
    for (const auto& slot : all)
    {
        SubsurfaceCell& cell = *slot.second;
        std::lock_guard<std::mutex> cellLock(cell.mutex);
        if (drop(slot.first, cell))
            dropped.push_back(slot);
        else if (cell.read)
        {
            // a spilled cell's nodes are on disk, but its read marks stay in memory
            const size_t nodes = cell.Resident() ? cell.nodes.size() : cell.figures.nodes;
            for (size_t i = 0; i < (nodes + 31) / 32; i++)
                cell.read[i].store(0, std::memory_order_relaxed);
            cell.figures.read = 0;
        }
    }
    std::int64_t unstaged = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& slot : dropped)
        {
            SubsurfaceCell& cell = *slot.second;
            charged -= std::min(charged, cell.charged);
            staged -= std::min(staged, cell.staged);
            unstaged += std::int64_t(cell.staged);
            cell.charged = cell.staged = 0;
            cell.settled = true;
            cells.erase(slot.first);
        }
    }
    if (budget != nullptr)
        for (const auto& slot : dropped)
            budget->Forget(*slot.second);
    Budgeted(-unstaged);
    std::lock_guard<std::mutex> lock(mutex);
    // with the dropped cells refunded, the view stops only if what it holds, or its own cells, pass the cap
    refused = (charged > cap) ? charged : 0;
    refusedAt = 0.0;
}

std::uint64_t SubsurfaceStore::BeginView()
{
    // A cell no later view can read is dropped as well as one a stopped view left unusable, so that the cap holds what
    // later views can use and does not grow with each camera: one lit from its view's radiosity cache (its key names that
    // view), and one gathering photons of an earlier shooting than the last, which views reuse only from the last.
    std::uint64_t lastShot;
    {
        std::lock_guard<std::mutex> lock(mutex);
        progress = 0.0;
        lastShot = photonShots;
    }
    Drop([lastShot](const SubsurfaceCellKey& key, const SubsurfaceCell& cell)
    {
        return (cell.stage != SubsurfaceCell::kReady) || !cell.usable || (key.view != 0) ||
               ((key.photonShot != 0) && (key.photonShot != lastShot));
    });
    std::lock_guard<std::mutex> lock(mutex);
    return ++views;
}

std::uint64_t SubsurfaceStore::CameraId(const Vector3d& location, double pixelSize, double pixelAngle)
{
    const std::array<double, 5> spacing = {{ location[X], location[Y], location[Z], pixelSize, pixelAngle }};
    std::lock_guard<std::mutex> lock(mutex);
    auto found = std::find(cameras.begin(), cameras.end(), spacing);
    if (found == cameras.end())
        found = cameras.insert(cameras.end(), spacing);
    return std::uint64_t(found - cameras.begin()) + 1;
}

std::uint64_t SubsurfaceStore::PhotonShot(bool fresh)
{
    // a fresh shooting leaves the photon cells of the last one unreadable; the view sets it before it renders
    if (fresh)
    {
        Drop([](const SubsurfaceCellKey& key, const SubsurfaceCell&) { return key.photonShot != 0; });
        // and the hierarchies of their reach-wide cubes, whose bytes are refunded
        std::vector<std::shared_ptr<ReadTreeEntry>> dropped;
        {
            std::lock_guard<std::mutex> lock(readTreesMutex);
            // room for them all before any is taken out, so that none leaves the store without its refund
            dropped.reserve(readTrees.size());
            for (auto slot = readTrees.begin(); slot != readTrees.end(); )
                if (slot->first.photonShot != 0)
                {
                    dropped.push_back(slot->second);
                    slot = readTrees.erase(slot);
                }
                else
                    ++slot;
        }
        std::int64_t refunded = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (const std::shared_ptr<ReadTreeEntry>& entry : dropped)
            {
                auto known = mapBytes.find(entry->tree.get());
                if ((entry->tree == nullptr) || (known == mapBytes.end()))
                    continue;
                charged -= std::min(charged, known->second);
                refunded += std::int64_t(known->second);
                mapBytes.erase(known);
            }
            // as after Drop, the next view stops only if what is left passes the cap
            refused = (charged > cap) ? charged : 0;
            refusedAt = 0.0;
        }
        if ((budget != nullptr) && (refunded > 0))
            budget->Charge(*mapAccount, -refunded);
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (fresh || (photonShots == 0))
        ++photonShots;
    return photonShots;
}

void SubsurfaceStore::Progress(double fraction, size_t& held, size_t& capBytes)
{
    std::lock_guard<std::mutex> lock(mutex);
    progress = fraction;
    held = charged;
    capBytes = cap;
}

void SubsurfaceStore::Totals(SubsurfaceCloudStatistics& stats) const
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& map : mapBytes)
            stats.mapBytes += double(map.second);
        stats.peakBytes = double(peak);
        stats.chargedBytes = double(charged);
    }
    std::lock_guard<std::mutex> lock(tablesMutex);
    stats.boundaries = double(tableBoundaries);
    stats.layers = double(tableLayers);
    stats.evicted = double(tablesEvicted);
    stats.tablesPeakBytes = double(tableBytes->peak.load());
}

SubsurfaceCache::SubsurfaceCache(double capMB) :
    store(std::make_shared<SubsurfaceStore>(capMB)), view(1)
{}

SubsurfaceCache::SubsurfaceCache(const std::shared_ptr<SubsurfaceStore>& store) :
    store(store), view(store->BeginView())
{}

std::shared_ptr<SubsurfaceCell> SubsurfaceCache::Acquire(const SubsurfaceCellKey& key, bool& build)
{
    std::shared_ptr<SubsurfaceCell> cell = store->Acquire(key, build, view);
    std::lock_guard<std::mutex> lock(mutex);
    used.emplace(cell.get(), cell);
    return cell;
}

void SubsurfaceCache::PhotonsShot(bool fresh)
{
    photonShot = store->PhotonShot(fresh);
}

void SubsurfaceStore::ChargeMap(const void *map, size_t bytes)
{
    std::int64_t grown = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        size_t& known = mapBytes[map];
        if (bytes > known)
        {
            charged += bytes - known;
            grown = std::int64_t(bytes - known);
            known = bytes;
            peak = std::max(peak, charged + staged);
            if ((charged > cap) && (refused == 0))
            {
                refused = charged;
                refusedAt = progress;
            }
        }
    }
    // surface maps are read anywhere along a gather, so they are pinned; counted outside the store's lock
    if ((budget != nullptr) && (grown > 0))
        budget->Charge(*mapAccount, grown);
    // checked whether or not this call counted it, so that no caller goes on past a refusal another caller met
    CheckCap();
}

void SubsurfaceStore::Charge(SubsurfaceCell& cell)
{
    size_t bytes = cell.Bytes();
    std::int64_t unstaged = 0;
    // the rows it cast into are freed; its arrays are counted when it is ready
    struct Unstage final { SubsurfaceStore& store; std::int64_t& bytes; ~Unstage() { store.Budgeted(-bytes); } } unstage = { *this, unstaged };
    {
        std::lock_guard<std::mutex> lock(mutex);
        // finished, it holds its arrays and what it cast into at once, until the cast rows are freed and it is ready
        if (budget != nullptr)
            budget->NoteCell(bytes + cell.staged);
        staged -= std::min(staged, cell.staged);
        unstaged = std::int64_t(cell.staged);
        cell.staged = 0;
        cell.settled = true;
        if ((refused == 0) && (charged + bytes <= cap))
        {
            charged += bytes;
            cell.charged = bytes;
            peak = std::max(peak, charged + staged);
            return;
        }
        if (refused == 0)
        {
            refused = charged + bytes;
            refusedAt = progress;
        }
    }
    CheckCap();
}

void SubsurfaceStore::Stage(SubsurfaceCell& cell, size_t bytes)
{
    size_t building;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (cell.settled)
            return;
        staged += bytes;
        cell.staged += bytes;
        building = cell.staged;
        peak = std::max(peak, charged + staged);
    }
    // a cell being built bounds what a thread holds as much as a ready one
    if (budget != nullptr)
        budget->NoteCell(building);
    // a cell being built is in use, so it is counted but cannot be spilled
    Budgeted(std::int64_t(bytes));
}

void SubsurfaceStore::Refund(SubsurfaceCell& cell)
{
    std::int64_t unstaged = 0;
    struct Unstage final { SubsurfaceStore& store; std::int64_t& bytes; ~Unstage() { store.Budgeted(-bytes); } } unstage = { *this, unstaged };
    std::lock_guard<std::mutex> lock(mutex);
    charged -= std::min(charged, cell.charged);
    staged -= std::min(staged, cell.staged);
    unstaged = std::int64_t(cell.staged);
    cell.charged = cell.staged = 0;
    cell.settled = true;
}

size_t SubsurfaceStore::TableKeyHash::operator()(const TableKey& key) const
{
    return (std::hash<double>()(key.eta) * 1000003u ^ std::hash<int>()(key.step)) * 1000003u ^ std::hash<int>()(key.k);
}

std::shared_ptr<const void> SubsurfaceStore::Table(const TableKey& key, size_t bytes, const std::function<std::shared_ptr<const void>()>& build)
{
    {
        std::lock_guard<std::mutex> lock(tablesMutex);
        auto found = tables.find(key);
        if (found != tables.end())
        {
            tableUse.splice(tableUse.begin(), tableUse, found->second.use);
            return found->second.table;
        }
    }
    // Built without the lock; a thread that built the same table meanwhile wins, with the same values.
    std::shared_ptr<const void> table = build();
    size_t live = (tableBytes->live += bytes), peak = tableBytes->peak.load();
    while ((live > peak) && !tableBytes->peak.compare_exchange_weak(peak, live)) {}
    std::lock_guard<std::mutex> lock(tablesMutex);
    auto found = tables.find(key);
    if (found != tables.end())
    {
        tableUse.splice(tableUse.begin(), tableUse, found->second.use);
        return found->second.table;
    }
    (key.step < 0 ? tableBoundaries : tableLayers)++;
    tableUse.push_front(key);
    tables[key] = TableEntry{ table, bytes, tableUse.begin() };
    tablesHeld += bytes;
    while ((tablesHeld > size_t(kSubsurfaceTablesMB * 1048576.0)) && (tableUse.size() > 1))
    {
        auto oldest = tables.find(tableUse.back());
        tablesHeld -= oldest->second.bytes;
        tables.erase(oldest);
        tableUse.pop_back();
        tablesEvicted++;
    }
    return table;
}

std::shared_ptr<const float> SubsurfaceStore::Layer(const SubsurfaceBoundary& boundary, int step, int k)
{
    const size_t bytes = SubsurfaceBoundary::kLayerFloats * sizeof(float);
    std::shared_ptr<TableBytes> counted = tableBytes;
    return std::static_pointer_cast<const float>(Table({ boundary.eta, step, k }, bytes, [&]()
    {
        float *rows = new float[SubsurfaceBoundary::kLayerFloats];
        boundary.BuildLayer(step, k, rows);
        return std::shared_ptr<const void>(rows, [counted, bytes](const void *p) { delete[] static_cast<const float*>(p); counted->live -= bytes; });
    }));
}

void SubsurfaceCache::Offer(const SubsurfaceCell *cell, std::function<bool(Trace&)> work)
{
    {
        std::lock_guard<std::mutex> lock(offersMutex);
        offers.emplace_back(cell, std::make_shared<std::function<bool(Trace&)>>(std::move(work)));
        offerCount.store(offers.size(), std::memory_order_release);
    }
    offered.notify_all();
}

void SubsurfaceCache::Withdraw(const SubsurfaceCell *cell)
{
    std::lock_guard<std::mutex> lock(offersMutex);
    offers.erase(std::remove_if(offers.begin(), offers.end(), [cell](const auto& offer) { return offer.first == cell; }), offers.end());
    offerCount.store(offers.size(), std::memory_order_release);
    offered.notify_all();
}

bool SubsurfaceCache::Help(Trace& trace, std::chrono::milliseconds wait)
{
    std::vector<std::shared_ptr<std::function<bool(Trace&)>>> works;
    // the poll before each pixel block costs nothing while no cell is being built
    if ((wait.count() == 0) && (offerCount.load(std::memory_order_acquire) == 0))
        return false;
    {
        std::unique_lock<std::mutex> lock(offersMutex);
        if (offers.empty() && (wait.count() > 0))
            offered.wait_for(lock, wait);
        // helpers start at different offers, so they spread over the cells being built
        for (size_t k = 0; k < offers.size(); k++)
            works.push_back(offers[(nextOffer + k) % offers.size()].second);
        nextOffer++;
    }
    // a helper's shared_ptr can run an offer's function once more after its Withdraw, so the function must own everything it touches
    bool ran = false;
    for (const auto& work : works)
        ran = (*work)(trace) || ran;
    return ran;
}

std::shared_ptr<const SubsurfaceBoundary> SubsurfaceStore::Boundary(double eta)
{
    const size_t bytes = SubsurfaceBoundary::Bytes();
    std::shared_ptr<TableBytes> counted = tableBytes;
    return std::static_pointer_cast<const SubsurfaceBoundary>(Table({ eta, -1, 0 }, bytes, [&]()
    {
        return std::shared_ptr<const void>(new SubsurfaceBoundary(eta), [counted, bytes](const void *p)
        {
            delete static_cast<const SubsurfaceBoundary*>(p);
            counted->live -= bytes;
        });
    }));
}

bool SubsurfaceStore::CellFits(size_t bytes)
{
    if (bytes <= cap)
        return true;
    std::lock_guard<std::mutex> lock(mutex);
    if (refused == 0)
    {
        refused = bytes;
        refusedAt = progress;
    }
    return false;
}

std::atomic<std::uint64_t>& SubsurfaceCache::UnservedCounter(const void *object, SubsurfaceUnserved reason, const std::string& description)
{
    std::lock_guard<std::mutex> lock(mutex);
    std::unique_ptr<UnservedEntry>& entry = unserved[std::make_pair(object, int(reason))];
    if (!entry)
    {
        entry.reset(new UnservedEntry());
        entry->description = description;
    }
    return entry->count;
}

std::vector<SubsurfaceCache::UnservedObject> SubsurfaceCache::Unserved() const
{
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<UnservedObject> list;
    for (const auto& entry : unserved)
        list.push_back({ entry.second->description, SubsurfaceUnserved(entry.first.second), entry.second->count.load() });
    std::sort(list.begin(), list.end(), [](const UnservedObject& a, const UnservedObject& b)
              { return (a.description != b.description) ? a.description < b.description : a.reason < b.reason; });
    return list;
}

void SubsurfaceCache::ReportBudget(const void *object, const BudgetObject& budget)
{
    std::lock_guard<std::mutex> lock(mutex);
    budgets.emplace(object, budget);
}

std::vector<SubsurfaceCache::BudgetObject> SubsurfaceCache::Budgets() const
{
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<BudgetObject> list;
    for (const auto& entry : budgets)
        list.push_back(entry.second);
    std::sort(list.begin(), list.end(), [](const BudgetObject& a, const BudgetObject& b) { return a.description < b.description; });
    return list;
}

bool SubsurfaceStore::ClosedMesh(const void *mesh, const std::function<bool()>& compute)
{
    std::lock_guard<std::mutex> lock(closedMeshesMutex);
    auto found = closedMeshes.find(mesh);
    if (found != closedMeshes.end())
        return found->second;
    return closedMeshes[mesh] = compute();
}

std::shared_ptr<const std::vector<std::uint32_t>> SubsurfaceStore::ReadPlaces(const SubsurfaceCellKey& read,
                                                                               const std::function<std::vector<std::uint32_t>()>& compute)
{
    std::shared_ptr<ReadPlacesEntry> entry;
    {
        std::lock_guard<std::mutex> lock(readPlacesMutex);
        std::shared_ptr<ReadPlacesEntry>& slot = readPlaces[read];
        if (!slot)
            slot = std::make_shared<ReadPlacesEntry>();
        entry = slot;
    }
    // the first cell to ask makes them; the read's other cells wait for it here (an exception lets the next one try)
    std::call_once(entry->once, [&]() { entry->places = std::make_shared<const std::vector<std::uint32_t>>(compute()); });
    // counted once the vector is kept, so a cap it passes leaves no bytes counted for a vector that is gone; every caller
    // checks, the first counting it
    ChargeMap(entry.get(), entry->places->capacity() * sizeof(std::uint32_t));
    return entry->places;
}

std::shared_ptr<const SubsurfaceReadTree> SubsurfaceStore::ReadTree(const SubsurfaceCellKey& reach,
                                                                    const std::function<std::shared_ptr<const SubsurfaceReadTree>()>& build)
{
    std::shared_ptr<ReadTreeEntry> entry;
    {
        std::lock_guard<std::mutex> lock(readTreesMutex);
        auto known = readTrees.find(reach);
        if (known != readTrees.end())
            entry = known->second;
        else
        {
            // made before it is put in, so that a failed allocation leaves no empty entry
            entry = std::make_shared<ReadTreeEntry>();
            readTrees.emplace(reach, entry);
        }
    }
    // one thread builds it while the others wait: its builder only waits on cells, whose builders never wait here
    std::call_once(entry->once, [&]() { entry->tree = build(); });
    // counted once the tree is kept; every caller checks, the first counting it, and a cap it passes stops the render
    ChargeMap(entry->tree.get(), entry->tree->Bytes());
    return entry->tree;
}

void SubsurfaceStore::CheckCap() const
{
    size_t needed;
    double at;
    {
        std::lock_guard<std::mutex> lock(mutex);
        needed = refused;
        at = refusedAt;
    }
    if (needed == 0)
        return;
    // Memory goes about as an object's domain_cells, its count of points.
    auto roundUp = [](double v) { double unit = std::pow(10.0, std::floor(std::log10(v)) - 1.0); return std::ceil(v / unit) * unit; };
    double neededMB = needed / 1048576.0, capMB = cap / 1048576.0;
    char text[640];
    std::snprintf(text, sizeof(text), "Subsurface clouds and their surface maps need at least %.4g MB after %.0f%% of the image, past "
                  "their memory cap of %.4g MB, so the render stopped. Raise the cap above memory %g in global_settings { subsurface "
                  "{ ... } }, or give the objects fewer points with subsurface { domain_cells N } (about %.3g times fewer would hold "
                  "what was built so far); the rest of the image will need more.",
                  neededMB, 100.0 * at, capMB, roundUp(neededMB), neededMB / capMB);
    throw POV_EXCEPTION(kOutOfMemoryErr, text);
}

bool SubsurfaceCache::Progress(double fraction, double& heldMB, double& projectedMB, double& capMB)
{
    size_t charged, cap;
    store->Progress(fraction, charged, cap);
    std::lock_guard<std::mutex> lock(mutex);
    if (projected || !(fraction >= 0.25))
        return false;
    // Cells already built serve the rest of the image, so the clouds grow more slowly as it goes: the projection takes
    // the rate between a quarter and a half of the image, which still overshoots, rather than the first quarter's mean.
    // The clouds held include earlier views', which the cap counts too.
    if (firstFraction == 0.0)
    {
        firstFraction = fraction;
        firstCharged = charged;
        return false;
    }
    if (!(fraction >= 0.5) || !(fraction > firstFraction))
        return false;
    projected = true;
    heldMB = charged / 1048576.0;
    projectedMB = heldMB + (double(charged) - double(firstCharged)) / (fraction - firstFraction) * (1.0 - fraction) / 1048576.0;
    capMB = cap / 1048576.0;
    return (projectedMB > capMB);
}

SubsurfaceCloudStatistics SubsurfaceCache::Statistics() const
{
    SubsurfaceCloudStatistics stats;
    store->Totals(stats);
    std::vector<std::shared_ptr<SubsurfaceCell>> all;
    {
        std::lock_guard<std::mutex> lock(mutex);
        all.reserve(used.size());
        for (const auto& slot : used)
            all.push_back(slot.second);
    }
    for (const std::shared_ptr<SubsurfaceCell>& cell : all)
    {
        std::lock_guard<std::mutex> cellLock(cell->mutex);
        // no spill or read-back can run while it is inspected, whether or not render threads are still about; a cell the
        // budget spilled is described by the figures kept when it went, without reading it back
        cell->Inspect([&](bool resident)
        {
            const size_t count = resident ? cell->points.size() : cell->figures.points;
            if (!cell->usable || (count == 0))
                return;
            double points = double(count);
            stats.cells += 1.0;
            stats.reused += (cell->view != view) ? 1.0 : 0.0;
            stats.points += points;
            stats.read += double(resident ? cell->PointsRead() : cell->figures.read);
            stats.termCells[cell->term] += 1.0;
            stats.termPoints[cell->term] += points;
            stats.digest ^= resident ? cell->Digest() : cell->figures.digest;
        });
    }
    return stats;
}

void SubsurfaceCache::SetCamera(const Vector3d& location, double pixelSize, double pixelAngle)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (cameraSet)
        return;
    cameraLocation = location;
    cameraPixelSize = pixelSize;
    cameraPixelAngle = pixelAngle;
    cameraId = store->CameraId(location, pixelSize, pixelAngle);
    cameraSet = true;
}

bool SubsurfaceCache::GetCamera(Vector3d& location, double& pixelSize, double& pixelAngle, std::uint64_t& id) const
{
    std::lock_guard<std::mutex> lock(mutex);
    location = cameraLocation;
    pixelSize = cameraPixelSize;
    pixelAngle = cameraPixelAngle;
    id = cameraId;
    return cameraSet;
}

// Splits the points until four or fewer remain.
static int BuildSubsurfaceNode(std::vector<SubsurfacePoint>& points, std::vector<SubsurfaceNode>& nodes, int first, int count)
{
    int index = int(nodes.size());
    nodes.emplace_back();
    SubsurfaceNode node;
    node.lo = node.hi = points[first].position;
    node.centre = Vector3d(0.0);
    node.area = 0.0f;
    Vector3d normal(0.0);
    for (int j = 0; j < MathColour::channels; j++)
        node.irradiance[j] = 0.0f;
    for (int i = first; i < first + count; i++)
    {
        const SubsurfacePoint& p = points[i];
        for (int a = 0; a < 3; a++)
        {
            node.lo[a] = std::min(node.lo[a], p.position[a]);
            node.hi[a] = std::max(node.hi[a], p.position[a]);
            normal[a] += p.normal[a] * p.area;
        }
        for (int j = 0; j < MathColour::channels; j++)
            node.irradiance[j] += p.irradiance[j] * p.area;
        node.centre += p.position * p.area;
        node.area += p.area;
    }
    node.centre /= std::max(double(node.area), 1e-30);
    normal = (normal.length() > 0.0) ? normal.normalized() : Vector3d(0.0);
    node.cone = 1.0f;
    for (int i = first; i < first + count; i++)
        node.cone = std::min(node.cone, float(points[i].normal[0] * normal[X] + points[i].normal[1] * normal[Y] + points[i].normal[2] * normal[Z]));
    for (int a = 0; a < 3; a++)
        node.normal[a] = float(normal[a]);
    if (count <= 4)
    {
        node.first = first;
        node.count = count;
        nodes[index] = node;
        return index;
    }
    // Points facing opposite ways (the two faces of a thin part) are split by facing first, so each face's groups can
    // be summed as one; otherwise at the median of the longest axis.
    int half = 0;
    if (node.cone < 0.0f)
    {
        const float d[3] = { points[first].normal[0], points[first].normal[1], points[first].normal[2] };
        half = int(std::partition(points.begin() + first, points.begin() + first + count, [&d](const SubsurfacePoint& p)
                                  { return p.normal[0] * d[0] + p.normal[1] * d[1] + p.normal[2] * d[2] >= 0.0f; }) - points.begin()) - first;
    }
    if ((half <= 0) || (half >= count))
    {
        Vector3d extent = node.hi - node.lo;
        int axis = (extent[X] >= extent[Y] && extent[X] >= extent[Z]) ? X : (extent[Y] >= extent[Z] ? Y : Z);
        half = count / 2;
        std::nth_element(points.begin() + first, points.begin() + first + half, points.begin() + first + count,
                         [axis](const SubsurfacePoint& a, const SubsurfacePoint& b) { return a.position[axis] < b.position[axis]; });
    }
    node.count = 0;
    nodes[index] = node;
    BuildSubsurfaceNode(points, nodes, first, half);
    nodes[index].first = BuildSubsurfaceNode(points, nodes, first + half, count - half);
    return index;
}

double SubsurfaceCell::Spacing(const Vector3d& normal) const
{
    return SubsurfaceSpacing(step, normal);
}

double SubsurfaceSpacing(const double step[3], const Vector3d& normal)
{
    double facing = 0.0, density = 0.0;
    for (int a = 0; a < 3; a++)
    {
        facing += fabs(normal[a]);
        density += fabs(normal[a]) / (step[a] * step[a]);
    }
    return (density > 0.0) ? sqrt(facing / density) : std::max(step[0], std::max(step[1], step[2]));
}

void BuildSubsurfaceHierarchy(std::vector<SubsurfacePoint>& points, std::vector<SubsurfaceNode>& nodes)
{
    nodes.clear();
    if (!points.empty())
    {
        nodes.reserve(points.size());
        BuildSubsurfaceNode(points, nodes, 0, int(points.size()));
    }
}

void SubsurfaceCell::BuildHierarchy()
{
    BuildSubsurfaceHierarchy(points, nodes);
    size_t words = (nodes.size() + 31) / 32;
    read.reset(new std::atomic<std::uint32_t>[words]);
    for (size_t i = 0; i < words; i++)
        read[i].store(0, std::memory_order_relaxed);
}

size_t SubsurfaceCell::Bytes() const
{
    return sizeof(SubsurfaceCell) + points.capacity() * sizeof(SubsurfacePoint) + nodes.capacity() * sizeof(SubsurfaceNode) +
           (visibility.capacity() + ambient.capacity() + photonEntry.capacity() + entry.capacity() + internal.capacity()) * sizeof(float) + internalClass.capacity() * sizeof(std::uint64_t) +
           (read ? (nodes.size() + 31) / 32 * sizeof(std::uint32_t) : 0) + rows.capacity() * sizeof(std::vector<SubsurfacePoint>);
}

namespace
{
// the arrays a ready cell spills, in the order they are written
template<class F> void ForEachSpilled(SubsurfaceCell& cell, F&& f)
{
    f(cell.points); f(cell.nodes); f(cell.visibility); f(cell.ambient); f(cell.photonEntry); f(cell.entry); f(cell.internal); f(cell.internalClass);
}
}

size_t SubsurfaceCell::HeldBytes() const
{
    size_t bytes = 0;
    ForEachSpilled(const_cast<SubsurfaceCell&>(*this), [&bytes](const auto& values) { bytes += values.capacity() * sizeof(values[0]); });
    return bytes;
}

std::string SubsurfaceCell::SpillBytes() const
{
    std::string bytes;
    bytes.reserve(HeldBytes() + 8 * sizeof(std::uint64_t));
    ForEachSpilled(const_cast<SubsurfaceCell&>(*this), [&bytes](const auto& values)
    {
        const std::uint64_t count = values.size();
        bytes.append(reinterpret_cast<const char *>(&count), sizeof(count));
        bytes.append(reinterpret_cast<const char *>(values.data()), values.size() * sizeof(values[0]));
    });
    return bytes;
}

void SubsurfaceCell::Drop()
{
    // the read marks stay, so the points read so far are counted now, as no gather reads it until it is back
    figures.read = PointsRead();
    ForEachSpilled(*this, [](auto& values) { std::remove_reference_t<decltype(values)>().swap(values); });
}

void SubsurfaceCell::Restore(const std::string& bytes)
{
    const char *at = bytes.data(), *end = bytes.data() + bytes.size();
    ForEachSpilled(*this, [&at, end](auto& values)
    {
        std::uint64_t count;
        if (size_t(end - at) < sizeof(count))
            throw CacheFormatError("a spilled subsurface cell ends early");
        std::memcpy(&count, at, sizeof(count));
        at += sizeof(count);
        if (count > size_t(end - at) / sizeof(values[0]))
            throw CacheFormatError("a spilled subsurface cell's array runs past its section");
        values.resize(size_t(count));
        std::memcpy(static_cast<void *>(values.data()), at, size_t(count) * sizeof(values[0]));
        at += size_t(count) * sizeof(values[0]);
    });
    if (at != end)
        throw CacheFormatError("a spilled subsurface cell is longer than its arrays");
    if ((points.size() != figures.points) || (nodes.size() != figures.nodes))
        throw CacheFormatError("a spilled subsurface cell came back with other points");
}

std::uint64_t SubsurfaceCell::Digest() const
{
    std::uint64_t digest = 0;
    for (const SubsurfacePoint& p : points)
    {
        std::uint64_t bits[6] = {};
        static_assert(sizeof(p.irradiance) <= 2 * sizeof(std::uint64_t), "a point's light fits two words");
        std::memcpy(bits, &p.position, sizeof(p.position));
        std::memcpy(&bits[3], &p.area, sizeof(p.area));
        std::memcpy(&bits[4], p.irradiance, sizeof(p.irradiance));
        for (std::uint64_t b : bits) digest = BounceOrderMix(digest ^ b);
        if (!internal.empty())
        {
            std::uint64_t light[3] = {};
            std::memcpy(light, &internal[p.id * kSubsurfaceInternalStride], kSubsurfaceInternalStride * sizeof(float));
            for (std::uint64_t b : light) digest = BounceOrderMix(digest ^ b);
        }
    }
    return digest;
}

void SubsurfaceCell::Release()
{
    std::vector<SubsurfacePoint>().swap(points);
    std::vector<SubsurfaceNode>().swap(nodes);
    std::vector<float>().swap(visibility);
    std::vector<float>().swap(ambient);
    std::vector<float>().swap(photonEntry);
    std::vector<float>().swap(entry);
    std::vector<float>().swap(internal);
    std::vector<std::uint64_t>().swap(internalClass);
    std::vector<float>().swap(taps);
    std::vector<size_t>().swap(tapStart);
    std::vector<std::vector<float>>().swap(tapRows);
    std::vector<const void*>().swap(layers);
    std::vector<std::vector<const void*>>().swap(layerRows);
    read.reset();
}

void SubsurfaceCell::MarkRead(int node) const
{
    std::uint32_t bit = std::uint32_t(1) << (node & 31);
    std::atomic<std::uint32_t>& word = read[node >> 5];
    if ((word.load(std::memory_order_relaxed) & bit) == 0)
        word.fetch_or(bit, std::memory_order_relaxed);
}

size_t SubsurfaceCell::PointsRead() const
{
    if (nodes.empty() || !read)
        return 0;
    std::function<size_t(int, bool)> count = [&](int index, bool used) -> size_t
    {
        const SubsurfaceNode& node = nodes[index];
        used = used || ((read[index >> 5].load(std::memory_order_relaxed) >> (index & 31)) & 1);
        if (node.count > 0)
            return used ? size_t(node.count) : 0;
        return count(index + 1, used) + count(node.first, used);
    };
    return count(0, false);
}

}
// end of namespace pov
