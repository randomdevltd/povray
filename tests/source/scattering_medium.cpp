// The scattering field's averaged medium against the Python proof (tools/scattering-field): the wall walk repeats
// mc_bricks.cpp's wall mode photon for photon, the averaging rule repeats homogenise.py's effective_medium, and the
// wall table's interpolation stays close to a direct walk.
#include "core/lighting/scatteringmedium.h"
#include "core/lighting/scatteringsolve.h"

#include <functional>
#include <vector>

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace
{

int failures = 0;

void Check(const char* what, double got, double want, double tolerance)
{
    const double scale = std::max(1e-12, std::fabs(want));
    if (!(std::fabs(got - want) <= tolerance * scale))
    {
        std::fprintf(stderr, "scattering_medium: %s is %.9g, expected %.9g (relative tolerance %g)\n", what, got, want, tolerance);
        failures++;
    }
}

}

int main()
{
    using namespace pov::scattering;
    // mc_bricks mode=wall eta=1.5 photons=20000 seed=3 and the sigma_s, sigma_a, thickness below; its JSON prints six
    // significant digits, so the walk must agree to that
    struct Case { double sigmaS, sigmaA, thickness, specular, reflected, transmitted, absorbed, rho2, cosR, cosT, cosS, track; };
    const Case cases[] = {
        { 10.0, 0.05, 1.2, 0.08845, 0.7007, 0.10285, 0.19645, 0.490129, -0.468684, 0.473861, 0.448682, 0.194801 },
        { 1.0, 0.004, 1.2, 0.08845, 0.43635, 0.54035, 0.0233, 7.38215, -0.456415, 0.671754, 0.448682, 0.0211893 },
        { 0.5, 0.001, 0.7, 0.08845, 0.27065, 0.72665, 0.0027, 8.30687, -0.335236, 0.872992, 0.448682, 0.00312499 },
    };
    for (const Case& c : cases)
    {
        const WallResponse r = WalkWall(c.sigmaS, c.sigmaA, 1.5, c.thickness, 20000, 3);
        Check("specular", r.specular, c.specular, 1e-5);
        Check("reflected", r.specular + r.diffuse, c.reflected, 1e-5);
        Check("transmitted", r.transmitted, c.transmitted, 1e-5);
        Check("absorbed, counted", r.absorbedCount, c.absorbed, 1e-5);
        Check("absorbed, by track", r.absorbed, c.track, 1e-5);
        Check("rho2", r.rho2, c.rho2, 1e-5);
        Check("cos_r", r.cosR, c.cosR, 1e-5);
        Check("cos_t", r.cosT, c.cosT, 1e-5);
        Check("cos_s", r.cosS, c.cosS, 1e-5);
    }

    // homogenise.effective_medium({air_m1: 9, air_m2: 120}, wall) for the first two walls above
    {
        WallResponse w;
        w.specular = 0.08845; w.diffuse = 0.7007 - 0.08845; w.transmitted = 0.10285; w.absorbed = 0.19645;
        w.rho2 = 0.490129; w.cosR = -0.468684; w.cosT = 0.473861; w.cosS = 0.448682;
        const Medium m = Average(9.0, 120.0, w, 1.2);
        Check("albedo", m.albedo, 0.80355, 1e-12);
        Check("g", m.g, -0.24706521342791357, 1e-12);
        Check("sigma_a", m.sigmaA, 0.02182777777777778, 1e-12);
        Check("D", m.D, 1.7367806072952445, 1e-12);
        Check("reach", m.Reach(), 8.920058831529051, 1e-12);
        Check("reach at reach_scale 2", Average(9.0, 120.0, w, 1.2, 2.0).Reach(), 2.0 * 8.920058831529051, 1e-12);
    }
    {
        WallResponse w;
        w.specular = 0.08845; w.diffuse = 0.43635 - 0.08845; w.transmitted = 0.54035; w.absorbed = 0.0233;
        w.rho2 = 7.38215; w.cosR = -0.456415; w.cosT = 0.671754; w.cosS = 0.448682;
        const Medium m = Average(9.0, 120.0, w, 1.2);
        Check("g (clear)", m.g, 0.24969941466161563, 1e-12);
        Check("D (clear)", m.D, 3.3289332670855214, 1e-12);
        Check("reach (clear)", m.Reach(), 35.8588071701212, 1e-12);
    }

    // the table between its nodes against a direct walk at the same thickness (both at the table's photon count)
    {
        WallTable table(10.0, 0.05, 1.5);
        const double thicknesses[] = { 0.37, 1.2, 2.9 };
        std::vector<int> todo;
        for (double t : thicknesses)
            table.Need(t, todo);
        for (int k : todo)
            table.Walk(k);
        for (double t : thicknesses)
        {
            if (!table.Ready(t))
            {
                std::fprintf(stderr, "scattering_medium: the table is not ready at %g mm\n", t);
                failures++;
                continue;
            }
            const WallResponse a = table.At(t), b = WalkWall(10.0, 0.05, 1.5, t, WallTable::kPhotons, 99);
            Check("table transmitted", a.transmitted, b.transmitted, 0.04);
            Check("table absorbed", a.absorbed, b.absorbed, 0.03);
            Check("table diffuse", a.diffuse, b.diffuse, 0.02);
            Check("table rho2", a.rho2, b.rho2, 0.06);
            const Medium ma = Average(9.0, 120.0, a, t), mb = Average(9.0, 120.0, b, t);
            Check("table reach", ma.Reach(), mb.Reach(), 0.02);
        }
    }

    // chord moments from length-weighted sums: chords of 2 and 6 mm, one each, every point of them sampled once
    {
        ChordSums s;
        s[ChordSums::kLength] = s[ChordSums::kAir] = 8.0f;
        s[ChordSums::kAirInverse] = 2.0f / 2.0f + 6.0f / 6.0f;
        s[ChordSums::kAirSquare] = 2.0f * 2.0f + 6.0f * 6.0f;
        const Structure m = Measure(s);
        Check("m1", m.m1, 4.0, 1e-6);
        Check("m2", m.m2, 20.0, 1e-6);
    }

    // the solve: a point source in a uniform medium against the Green's function P exp(-r / L) / (4 pi D r), its
    // ledger with an occluder in the way, and the same fluence however the work is split
    {
        const int n = 61;
        const int size[3] = { n, n, n };
        const std::size_t count = std::size_t(n) * n * n;
        const double h = 0.5, D0 = 1.0, sa = 0.1, L = std::sqrt(D0 / sa);
        std::vector<float> D(count, float(D0)), sigma(count, float(sa)), albedo(count, 0.0f);
        std::vector<double> Q(count, 0.0);
        const std::size_t centre = (std::size_t(n / 2) * n + n / 2) * n + n / 2;
        Q[centre] = 1.0 / (h * h * h);
        const auto serial = [](std::size_t items, const std::function<void(std::size_t, std::size_t)>& body) { body(0, items); };
        const auto split = [](std::size_t items, const std::function<void(std::size_t, std::size_t)>& body)
        {
            for (std::size_t b = 0; b < 7; b++)
                body(b * items / 7, (b + 1) * items / 7);
        };
        DiffusionSystem system;
        system.Prepare(size, h, D.data(), sigma.data(), albedo.data(), serial);
        const Ledger ledger = system.Solve(Q.data(), 1e-10, 20000, serial, []() {});
        if (!ledger.converged)
        {
            std::fprintf(stderr, "scattering_medium: the point source did not converge\n");
            failures++;
        }
        for (int r = 10; r <= 24; r += 2)
        {
            const double want = std::exp(-r * h / L) / (4.0 * M_PI * D0 * r * h);
            Check("point source fluence", system.Phi()[centre + r], want, 0.02);
        }
        Check("point source ledger", ledger.absorbed + ledger.leaked, ledger.source, 1e-8);
        const std::vector<double> once = system.Phi();
        DiffusionSystem again;
        again.Prepare(size, h, D.data(), sigma.data(), albedo.data(), split);
        again.Solve(Q.data(), 1e-10, 20000, split, []() {});
        bool same = true;
        for (std::size_t v = 0; v < count; v++)
            same = same && (once[v] == again.Phi()[v]);
        if (!same)
        {
            std::fprintf(stderr, "scattering_medium: the fluence depends on how the work is split\n");
            failures++;
        }
        // an occluder slab at albedo 0.5 beside the source, and a voxel outside the domain (D < 0)
        for (int k = 0; k < n; k++)
            for (int j = 0; j < n; j++)
            {
                const std::size_t v = (std::size_t(k) * n + j) * n + (n / 2 + 3);
                D[v] = 0.0f;
                albedo[v] = 0.5f;
            }
        D[centre - 2] = -1.0f;
        system.Prepare(size, h, D.data(), sigma.data(), albedo.data(), split);
        const Ledger shaded = system.Solve(Q.data(), 1e-10, 20000, split, []() {});
        Check("occluded ledger", shaded.absorbed + shaded.leaked + shaded.occluded, shaded.source, 1e-8);
        if (!(shaded.occluded > 0.0) || !(shaded.leaked > ledger.leaked * 0.0))
        {
            std::fprintf(stderr, "scattering_medium: the occluder took no light\n");
            failures++;
        }
        // a white occluder (albedo 1) takes nothing
        for (std::size_t v = 0; v < count; v++)
            if (D[v] == 0.0f)
                albedo[v] = 1.0f;
        system.Prepare(size, h, D.data(), sigma.data(), albedo.data(), split);
        const Ledger white = system.Solve(Q.data(), 1e-10, 20000, split, []() {});
        Check("white occluder takes nothing", white.occluded + 1.0, 1.0, 1e-15);
        Check("white occluder ledger", white.absorbed + white.leaked, white.source, 1e-8);
        // the same plane as a wall thinner than a voxel, between medium voxels (the face between x = n/2 + 2 and
        // n/2 + 3): no light crosses it from either side, and each side meets it at its own face's albedo
        std::vector<std::uint8_t> blocked(count, 0);
        for (std::size_t v = 0; v < count; v++)
            if (D[v] == 0.0f)
            {
                D[v] = float(D0);
                albedo[v] = 0.0f;
                blocked[v - 1] |= 1u;
            }
        const int plane = n / 2 + 3;
        const auto sideSum = [&](bool upper)
        {
            double sum = 0.0;
            for (int k = 0; k < n; k++)
                for (int j = 0; j < n; j++)
                    for (int i = upper ? plane : 0; i < (upper ? n : plane); i++)
                        sum += std::fabs(system.Phi()[(std::size_t(k) * n + j) * n + i]);
            return sum;
        };
        std::vector<double> mirrored(count, 0.0);
        mirrored[centre + 6] = 1.0 / (h * h * h); // x = n/2 + 6, on the upper side
        struct Case { const char* what; double lower, upper; const std::vector<double>* source; bool upperLit, takes; };
        const Case cases[] = {
            { "white toward the lit lower side", 1.0, 0.0, &Q, false, false },
            { "black toward the lit lower side", 0.0, 1.0, &Q, false, true },
            { "black toward the lit upper side", 1.0, 0.0, &mirrored, true, true },
            { "white toward the lit upper side", 0.0, 1.0, &mirrored, true, false },
        };
        for (const Case& t : cases)
        {
            const DiffusionSystem::WallAlbedo wall = [&](std::size_t lower, int axis, bool fromLower)
            {
                if ((axis != 0) || !(blocked[lower] & 1u))
                {
                    std::fprintf(stderr, "scattering_medium: a wall asked for a face that is not walled\n");
                    failures++;
                }
                return fromLower ? t.lower : t.upper;
            };
            system.Prepare(size, h, D.data(), sigma.data(), albedo.data(), split, blocked.data(), &wall);
            const Ledger walled = system.Solve(t.source->data(), 1e-10, 20000, split, []() {});
            Check(t.what, walled.absorbed + walled.leaked + walled.occluded, walled.source, 1e-8);
            const double dark = sideSum(!t.upperLit), lit = sideSum(t.upperLit);
            if ((dark != 0.0) || !(lit > 0.0) || ((walled.occluded > 0.0) != t.takes))
            {
                std::fprintf(stderr, "scattering_medium: %s: %g beyond the wall, %g on the lit side, %g into the wall\n", t.what, dark,
                             lit, walled.occluded);
                failures++;
            }
        }
    }

    // one medium voxel walled in white on five faces: through an outside sixth face it leaks, through a black
    // occluder there the same flux goes into the occluder; a white-walled lossless voxel elsewhere traps its source
    {
        const int size[3] = { 5, 3, 3 };
        const std::size_t count = 45;
        const double h = 2.0, D0 = 0.7, sa = 0.05;
        const auto at = [](int i, int j, int k) { return (std::size_t(k) * 3 + j) * 5 + i; };
        std::vector<float> D(count, 0.0f), sigma(count, 1.0f); // opaque voxels keep their albedo in sigma
        std::vector<double> Q(count, 0.0);
        const std::size_t centre = at(1, 1, 1), cavity = at(3, 1, 1);
        D[centre] = float(D0);
        sigma[centre] = float(sa);
        D[cavity] = float(D0);
        sigma[cavity] = 0.0f;
        D[at(0, 1, 1)] = -1.0f; // outside
        Q[centre] = 1.0;
        Q[cavity] = 0.25;
        const auto serial = [](std::size_t items, const std::function<void(std::size_t, std::size_t)>& body) { body(0, items); };
        DiffusionSystem system;
        system.Prepare(size, h, D.data(), sigma.data(), sigma.data(), serial);
        const Ledger open = system.Solve(Q.data(), 1e-12, 100, serial, []() {});
        const double face = RobinFace(D0, h, 1.0) / h;
        Check("one voxel fluence", system.Phi()[centre], 1.0 / (sa + face), 1e-6); // coefficients are stored as floats
        Check("one voxel leak", open.leaked, face / (sa + face) * h * h * h, 1e-6);
        Check("trapped source", open.trapped, 0.25 * h * h * h, 1e-12);
        Check("cavity fluence", system.Phi()[cavity] + 1.0, 1.0, 1e-15);
        D[at(0, 1, 1)] = 0.0f;
        sigma[at(0, 1, 1)] = 0.0f; // a black occluder
        system.Prepare(size, h, D.data(), sigma.data(), sigma.data(), serial);
        const Ledger black = system.Solve(Q.data(), 1e-12, 100, serial, []() {});
        Check("black occluder fluence", system.Phi()[centre], 1.0 / (sa + face), 1e-6);
        Check("black occluder takes the leak", black.occluded, open.leaked, 1e-9);
        Check("black occluder leaks nothing", black.leaked + 1.0, 1.0, 1e-15);
        if (!open.converged || !black.converged)
        {
            std::fprintf(stderr, "scattering_medium: the one-voxel solves did not converge\n");
            failures++;
        }
    }

    // the light handed back: over the grid's open faces it gives off exactly what the solve lets out; in a uniform
    // fluence it is phi / 4 every way; toward a white occluder it is the light arriving there, toward a black one the flux
    {
        const int size[3] = { 7, 6, 5 };
        const std::size_t count = 7 * 6 * 5;
        const double h = 1.5, D0 = 0.8, sa = 0.02;
        const auto at = [](int i, int j, int k) { return (std::size_t(k) * 6 + j) * 7 + i; };
        std::vector<float> D(count, float(D0)), sigma(count, float(sa)), phiF(count);
        std::vector<std::uint8_t> kind(count, 1);
        std::vector<double> Q(count, 0.0);
        Q[at(2, 3, 2)] = 1.0;
        Q[at(5, 1, 3)] = 0.5;
        const auto serial = [](std::size_t items, const std::function<void(std::size_t, std::size_t)>& body) { body(0, items); };
        DiffusionSystem system;
        system.Prepare(size, h, D.data(), sigma.data(), sigma.data(), serial);
        const Ledger ledger = system.Solve(Q.data(), 1e-12, 1000, serial, []() {});
        for (std::size_t v = 0; v < count; v++)
            phiF[v] = float(system.Phi()[v]);
        const auto Exitance1 = [&](const double* u, const double* n, double& light)
        {
            const float* d[1] = { D.data() };
            const float* a[1] = { sigma.data() };
            const float* f[1] = { phiF.data() };
            return Exitance<1>(size, h, kind.data(), d, a, f, u, n, &light);
        };
        double given = 0.0;
        bool served = true;
        for (int a = 0; a < 3; a++)
        {
            const int b = (a + 1) % 3, c = (a + 2) % 3;
            for (int side = 0; side < 2; side++)
                for (int y = 0; y < size[b]; y++)
                    for (int z = 0; z < size[c]; z++)
                    {
                        double u[3], n[3] = { 0.0, 0.0, 0.0 }, light = 0.0;
                        u[a] = side ? size[a] : 0.0;
                        u[b] = y + 0.5;
                        u[c] = z + 0.5;
                        n[a] = side ? 2.0 : -2.0;
                        served = served && Exitance1(u, n, light);
                        given += light * h * h;
                    }
        }
        Check("open faces give off the leak", given, ledger.leaked, 1e-6);
        std::fill(phiF.begin(), phiF.end(), 2.0f);
        const double middle[3] = { 3.5, 3.0, 2.5 }, slanted[3] = { 0.3, -0.5, 0.8 };
        double light = 0.0;
        served = served && Exitance1(middle, slanted, light);
        Check("uniform fluence gives off phi / 4", light, 0.5, 1e-12);
        // a column of occluders at i = 6: white, then black
        for (int j = 0; j < 6; j++)
            for (int k = 0; k < 5; k++)
            {
                kind[at(6, j, k)] = 2;
                sigma[at(6, j, k)] = 1.0f;
            }
        const double onFace[3] = { 6.0, 3.5, 2.5 }, toward[3] = { 1.0, 0.0, 0.0 };
        served = served && Exitance1(onFace, toward, light);
        Check("toward a white occluder", light, 0.5, 1e-12);
        for (int j = 0; j < 6; j++)
            for (int k = 0; k < 5; k++)
                sigma[at(6, j, k)] = 0.0f;
        served = served && Exitance1(onFace, toward, light);
        Check("toward a black occluder", light, 2.0 * RobinFace(D0, h, 1.0), 1e-6);
        const double off[3] = { 7.6, 3.0, 2.0 };
        if (!served || Exitance1(off, toward, light))
        {
            std::fprintf(stderr, "scattering_medium: the exitance was not served inside the grid, or was served outside it\n");
            failures++;
        }
    }

    if (failures == 0)
        std::printf("scattering_medium: ok\n");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
