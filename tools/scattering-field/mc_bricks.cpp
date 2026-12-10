// Reference Monte Carlo through an explicit pile of hollow translucent bricks (Fresnel faces, reduced
// scattering inside); modes slab, point, bulk and wall, arguments key=value. See README.md.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <omp.h>

struct Rng
{
    uint64_t s;
    // scrambled, so neighbouring seeds start far apart instead of one step apart in the sequence
    explicit Rng(uint64_t seed) : s(Mix(Mix(seed + 0x632BE59BD9B4E019ull))) {}
    static uint64_t Mix(uint64_t z)
    {
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double operator()()
    {
        s += 0x9E3779B97F4A7C15ull;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        return ((z >> 11) + 0.5) * (1.0 / 9007199254740992.0);
    }
};

enum Kind { kWall, kInner, kGap, kSide, kTop };

struct Axis
{
    std::vector<double> lo, hi;
    std::vector<int> kind;
    double pitch;
    void Add(double a, double b, int k)
    {
        if (b - a > 1e-9) { lo.push_back(a); hi.push_back(b); kind.push_back(k); }
    }
};

struct Pile
{
    Axis ax[3];
    int nb = 6, layers = 6;
    double eta = 1.5, sigmaS = 10.0, sigmaA = 0.01;
    bool periodicY = false, bond = false;
    std::vector<uint8_t> present;
    double Height() const { return layers * ax[1].pitch; }
    double Offset(int cy) const { return (bond && (cy & 1)) ? 0.5 * ax[0].pitch : 0.0; }
    bool Solid(const int c[3], const int i[3]) const
    {
        int cy = periodicY ? ((c[1] % layers) + layers) % layers : c[1];
        if ((cy < 0) || (cy >= layers))
            return false;
        int cx = ((c[0] % nb) + nb) % nb, cz = ((c[2] % nb) + nb) % nb;
        if (!present[(cx * layers + cy) * nb + cz])
            return false;
        int kx = ax[0].kind[i[0]], ky = ax[1].kind[i[1]], kz = ax[2].kind[i[2]];
        if ((kx == kGap) || (kz == kGap) || (ky == kGap))
            return false;
        return (ky == kTop) || (kx == kWall) || (kz == kWall);
    }
};

struct State
{
    int c[3], i[3];
    double l[3], d[3];
    bool solid;
};

static void LocateAxis(const Pile& p, double v, int a, State& s)
{
    const Axis& x = p.ax[a];
    s.c[a] = (int)std::floor(v / x.pitch);
    s.l[a] = v - s.c[a] * x.pitch;
    s.i[a] = 0;
    while ((s.i[a] + 1 < (int)x.lo.size()) && (s.l[a] >= x.hi[s.i[a]]))
        s.i[a]++;
}

static void Locate(const Pile& p, const double pos[3], State& s)
{
    LocateAxis(p, pos[1], 1, s);
    for (int a = 0; a < 3; a++)
    {
        const Axis& x = p.ax[a];
        if (a == 1) continue;
        s.c[a] = (int)std::floor((pos[a] - p.Offset(s.c[1])) / x.pitch);
        s.l[a] = pos[a] - p.Offset(s.c[1]) - s.c[a] * x.pitch;
        s.i[a] = 0;
        while ((s.i[a] + 1 < (int)x.lo.size()) && (s.l[a] >= x.hi[s.i[a]]))
            s.i[a]++;
    }
    s.solid = p.Solid(s.c, s.i);
}

static double Fresnel(double cosi, double n1, double n2, double& cost)
{
    double sint2 = (n1 / n2) * (n1 / n2) * (1.0 - cosi * cosi);
    if (sint2 >= 1.0) { cost = 0.0; return 1.0; }
    cost = std::sqrt(1.0 - sint2);
    double rs = (n1 * cosi - n2 * cost) / (n1 * cosi + n2 * cost);
    double rp = (n1 * cost - n2 * cosi) / (n1 * cost + n2 * cosi);
    return 0.5 * (rs * rs + rp * rp);
}

static void Isotropic(Rng& r, double d[3])
{
    double z = 2.0 * r() - 1.0, phi = 2.0 * M_PI * r(), s = std::sqrt(std::max(0.0, 1.0 - z * z));
    d[0] = s * std::cos(phi); d[1] = z; d[2] = s * std::sin(phi);
}

struct Tally
{
    double reflected = 0, transmitted = 0, absorbed = 0, specular = 0;
    double airPath = 0, solidPath = 0, events = 0, unfinished = 0, r2[3] = {0, 0, 0};
    std::vector<double> air, solid, absorb;   // per bin: track length in air, in solid, absorbed weight
};

// Global position of the state along axis a.
static inline double Global(const Pile& p, const State& s, int a)
{
    return s.c[a] * p.ax[a].pitch + s.l[a] + ((a == 1) ? 0.0 : p.Offset(s.c[1]));
}

// Moves the state across the face it sits on along axis; a layer change under a running bond relocates x and z.
static void Cross(const Pile& p, const State& s, int axis, State& n)
{
    n = s;
    const Axis& x = p.ax[axis];
    if (s.d[axis] > 0.0)
    {
        n.l[axis] = x.hi[s.i[axis]];
        if (++n.i[axis] >= (int)x.lo.size()) { n.i[axis] = 0; n.c[axis]++; n.l[axis] -= x.pitch; }
    }
    else
    {
        n.l[axis] = x.lo[s.i[axis]];
        if (--n.i[axis] < 0) { n.i[axis] = (int)x.lo.size() - 1; n.c[axis]--; n.l[axis] += x.pitch; }
    }
    if ((axis == 1) && (n.c[1] != s.c[1]) && (p.Offset(n.c[1]) != p.Offset(s.c[1])))
        for (int a : {0, 2})
        {
            LocateAxis(p, Global(p, s, a) - p.Offset(n.c[1]), a, n);
        }
}

struct Binner
{
    int mode = 0;              // 0: bins in y (depth from the top), 1: bins in radius around a point
    double width = 0.25, centre[3] = {0, 0, 0};
    int count = 0;
    void Add(const Pile& p, const State& s, double len, std::vector<double>& bins) const
    {
        if ((len <= 0.0) || (count == 0))
            return;
        if (mode == 0)
        {
            double y0 = Global(p, s, 1), y1 = y0 + s.d[1] * len;
            double top = p.Height();
            double a = top - std::max(y0, y1), b = top - std::min(y0, y1);
            if (b - a < 1e-12)
            {
                int k = (int)(a / width);
                if ((k >= 0) && (k < count)) bins[k] += len;
                return;
            }
            double perY = len / (b - a);
            for (int k = std::max(0, (int)(a / width)); (k < count) && (k * width < b); k++)
            {
                double lo = std::max(a, k * width), hi = std::min(b, (k + 1) * width);
                if (hi > lo) bins[k] += (hi - lo) * perY;
            }
            return;
        }
        int pieces = (int)std::ceil(len / (0.5 * width));
        double step = len / pieces;
        for (int q = 0; q < pieces; q++)
        {
            double t = (q + 0.5) * step, r2 = 0.0;
            for (int a = 0; a < 3; a++)
            {
                double v = Global(p, s, a) + s.d[a] * t - centre[a];
                r2 += v * v;
            }
            int k = (int)(std::sqrt(r2) / width);
            if (k < count) bins[k] += step;
        }
    }
};

static void Move(State& s, double t)
{
    for (int a = 0; a < 3; a++) s.l[a] += s.d[a] * t;
}

// Walks one photon until it is absorbed or leaves the pile; returns 0 absorbed, 1 out of the top, 2 out of the bottom,
// 3 unfinished (step budget spent).
static int Walk(const Pile& p, State& s, Rng& rng, Tally& t, const Binner& bin, bool& entered)
{
    const double sigmaT = p.sigmaS + p.sigmaA;
    for (long steps = 0; steps < 100000000L; steps++)
    {
        int axis = -1;
        double dmin = HUGE_VAL;
        for (int a = 0; a < 3; a++)
        {
            if (s.d[a] == 0.0) continue;
            const Axis& x = p.ax[a];
            double edge = (s.d[a] > 0.0) ? x.hi[s.i[a]] : x.lo[s.i[a]];
            double dist = std::max(0.0, (edge - s.l[a]) / s.d[a]);
            if (dist < dmin) { dmin = dist; axis = a; }
        }
        if (s.solid)
        {
            double free = -std::log(rng()) / sigmaT;
            if (free < dmin)
            {
                bin.Add(p, s, free, t.solid);
                t.solidPath += free;
                Move(s, free);
                if (rng() * sigmaT < p.sigmaA)
                {
                    if (bin.count > 0)
                    {
                        double y = (bin.mode == 0) ? p.Height() - Global(p, s, 1) : 0.0;
                        if (bin.mode == 1)
                        {
                            double r2 = 0;
                            for (int a = 0; a < 3; a++) { double v = Global(p, s, a) - bin.centre[a]; r2 += v * v; }
                            y = std::sqrt(r2);
                        }
                        int k = (int)(y / bin.width);
                        if ((k >= 0) && (k < bin.count)) t.absorb[k] += 1.0;
                    }
                    return 0;
                }
                Isotropic(rng, s.d);
                continue;
            }
            bin.Add(p, s, dmin, t.solid);
            t.solidPath += dmin;
        }
        else
        {
            bin.Add(p, s, dmin, t.air);
            t.airPath += dmin;
        }
        Move(s, dmin);
        // the neighbouring interval along the axis
        State n;
        const Axis& x = p.ax[axis];
        Cross(p, s, axis, n);
        if (!p.periodicY && (axis == 1) && ((n.c[1] < 0) || (n.c[1] >= p.layers)))
        {
            if (s.solid)
            {
                double cost, R = Fresnel(std::fabs(s.d[1]), p.eta, 1.0, cost);
                if (rng() < R) { s.l[1] = (s.d[1] > 0.0) ? x.hi[s.i[1]] : x.lo[s.i[1]]; s.d[1] = -s.d[1]; continue; }
            }
            return (n.c[1] >= p.layers) ? 1 : 2;
        }
        n.solid = p.Solid(n.c, n.i);
        s.l[axis] = (s.d[axis] > 0.0) ? x.hi[s.i[axis]] : x.lo[s.i[axis]];
        if (n.solid != s.solid)
        {
            double n1 = s.solid ? p.eta : 1.0, n2 = n.solid ? p.eta : 1.0, cost;
            double cosi = std::fabs(s.d[axis]);
            double R = Fresnel(cosi, n1, n2, cost);
            if (rng() < R) { s.d[axis] = -s.d[axis]; continue; }
            double ratio = n1 / n2;
            for (int a = 0; a < 3; a++)
                if (a != axis) n.d[a] = s.d[a] * ratio;
            n.d[axis] = (s.d[axis] > 0.0) ? cost : -cost;
            if (n.solid) { entered = true; t.events += 1; }
        }
        s = n;
    }
    return 3;
}

// absorbedTrack: the absorption as sigma_a times the path walked inside, the same expectation as counting absorbed photons
// with far less noise where little is absorbed
struct Response { double specular, diffuse, transmitted, absorbed, rho2, cosR, cosT, cosS, unfinished, absorbedTrack; };

// Diffuse-incidence response of one flat wall of the pile's flesh, by the same walk; normal incidence with collimated.
static Response WallResponse(const Pile& like, double thickness, long photons, uint64_t seed, bool collimated = false)
{
    Pile w;
    w.eta = like.eta; w.sigmaS = like.sigmaS; w.sigmaA = like.sigmaA;
    w.nb = 1; w.layers = 1;
    w.ax[0].pitch = w.ax[2].pitch = 1.0;
    w.ax[0].Add(0, 1, kWall); w.ax[2].Add(0, 1, kWall);
    w.ax[1].pitch = thickness; w.ax[1].Add(0, thickness, kTop);
    w.present.assign(1, 1);
    Tally t;
    Binner none;
    none.count = 0;
    Response r = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (long k = 0; k < photons; k++)
    {
        Rng rng(seed * 1000003ull + (uint64_t)k);
        double mu = collimated ? 1.0 : std::sqrt(rng()), phi = 2.0 * M_PI * rng(), sn = std::sqrt(1.0 - mu * mu);
        double dir[3] = { sn * std::cos(phi), -mu, sn * std::sin(phi) };
        double cost, R = Fresnel(mu, 1.0, w.eta, cost);
        if (rng() < R) { r.specular += 1; r.cosS += 1.0 - 2.0 * mu * mu; continue; }
        State s;
        double pos[3] = { rng(), thickness * (1.0 - 1e-12), rng() };
        Locate(w, pos, s);
        s.d[0] = dir[0] / w.eta; s.d[2] = dir[2] / w.eta; s.d[1] = -cost;
        bool entered = true;
        int out = Walk(w, s, rng, t, none, entered);
        if (out == 0) { r.absorbed += 1; continue; }
        if (out == 3) { r.unfinished += 1; continue; }
        if (out == 1) r.diffuse += 1; else r.transmitted += 1;
        double dx = Global(w, s, 0) - pos[0], dz = Global(w, s, 2) - pos[2];
        r.rho2 += dx * dx + dz * dz;
        // the direction it leaves by, refracted into the air
        double ox = s.d[0] * w.eta, oz = s.d[2] * w.eta, oy = std::sqrt(std::max(0.0, 1.0 - ox * ox - oz * oz));
        oy = (s.d[1] > 0.0) ? oy : -oy;
        (out == 1 ? r.cosR : r.cosT) += dir[0] * ox + dir[1] * oy + dir[2] * oz;
    }
    r.cosS /= std::max(1.0, r.specular);
    r.cosR /= std::max(1.0, r.diffuse);
    r.cosT /= std::max(1.0, r.transmitted);
    r.rho2 /= std::max(1.0, r.diffuse + r.transmitted);
    r.specular /= photons; r.diffuse /= photons; r.transmitted /= photons; r.absorbed /= photons;
    r.absorbedTrack = w.sigmaA * t.solidPath / photons;
    return r;
}

int main(int argc, char** argv)
{
    std::map<std::string, std::string> arg;
    for (int k = 1; k < argc; k++)
    {
        const char* eq = std::strchr(argv[k], '=');
        if (eq) arg[std::string(argv[k], size_t(eq - argv[k]))] = eq + 1;
    }
    auto num = [&](const char* key, double def) { return arg.count(key) ? std::atof(arg[key].c_str()) : def; };
    std::string mode = arg.count("mode") ? arg["mode"] : "slab";
    Pile p;
    p.eta = num("eta", 1.5);
    p.sigmaS = num("sigma_s", 10.0);
    p.sigmaA = num("sigma_a", 0.01);
    long photons = (long)num("photons", 100000);
    uint64_t seed = (uint64_t)num("seed", 1);
    Binner bin;
    bin.width = num("bin", 0.25);
    bin.count = (int)num("bins", 0);
    double wall = num("wall", 1.2), top = num("top", 1.0), gapX = num("gap_x", 0.2), gapY = num("gap_y", 0.0);
    double pitchX = num("pitch_x", 16.0), pitchY = num("pitch_y", 9.6);
    if (mode == "wall")
    {
        Response r = WallResponse(p, num("thickness", wall), photons, seed, num("collimated", 0) != 0.0);
        std::printf("{\"specular\": %.6g, \"reflected\": %.6g, \"transmitted\": %.6g, \"absorbed\": %.6g, \"rho2\": %.6g, "
                    "\"cos_r\": %.6g, \"cos_t\": %.6g, \"cos_s\": %.6g, \"unfinished\": %.6g, \"absorbed_track\": %.6g}\n",
                    r.specular, r.specular + r.diffuse, r.transmitted, r.absorbed, r.rho2, r.cosR, r.cosT, r.cosS, r.unfinished / photons,
                    r.absorbedTrack);
        return 0;
    }
    {
        p.nb = (int)num("nb", 6);
        p.layers = (int)num("layers", 6);
        for (int a : {0, 2})
        {
            Axis& x = p.ax[a];
            x.pitch = pitchX;
            x.Add(0, wall, kWall);
            x.Add(wall, pitchX - gapX - wall, kInner);
            x.Add(pitchX - gapX - wall, pitchX - gapX, kWall);
            x.Add(pitchX - gapX, pitchX, kGap);
        }
        Axis& y = p.ax[1];
        y.pitch = pitchY;
        double h = pitchY - gapY;
        y.Add(0, h - top, kSide);
        y.Add(h - top, h, kTop);
        y.Add(h, pitchY, kGap);
        double missing = num("missing", 0.0);
        Rng mr(seed * 7919 + 17);
        p.present.resize(p.nb * p.layers * p.nb);
        for (auto& v : p.present) v = (mr() >= missing) ? 1 : 0;
    }
    double src[3] = { num("x", 0), num("y", 0), num("z", 0) };
    for (int a = 0; a < 3; a++) bin.centre[a] = src[a];
    if (mode == "point") bin.mode = 1;
    p.periodicY = (mode == "bulk");
    if ((mode == "bulk") && (std::count(p.present.begin(), p.present.end(), 1) == 0))
    {
        std::fprintf(stderr, "bulk mode needs at least one brick to absorb in\n");
        return 2;
    }
    p.bond = num("bond", 0) != 0;

    const bool diffuse = num("diffuse", 0) != 0;
    int threads = (int)num("threads", 4);
    std::vector<Tally> tallies(threads);
    for (auto& t : tallies) { t.air.assign(bin.count, 0); t.solid.assign(bin.count, 0); t.absorb.assign(bin.count, 0); }
    #pragma omp parallel for num_threads(threads) schedule(dynamic, 256)
    for (long k = 0; k < photons; k++)
    {
        Tally& t = tallies[omp_get_thread_num()];
        Rng rng(seed * 1000003ull + (uint64_t)k);
        State s;
        double pos[3], dir[3];
        if (mode == "bulk")
        {
            // a walker born at a uniform point of the air, followed to its absorption in an unbounded pile
            do
            {
                pos[0] = rng() * p.nb * pitchX; pos[1] = rng() * p.Height(); pos[2] = rng() * p.nb * pitchX;
                Locate(p, pos, s);
            } while (s.solid);
            Isotropic(rng, s.d);
            bool entered = false;
            if (Walk(p, s, rng, t, bin, entered) == 3) { t.unfinished += 1; continue; }
            for (int a = 0; a < 3; a++) t.r2[a] += (Global(p, s, a) - pos[a]) * (Global(p, s, a) - pos[a]);
            t.absorbed += 1;
            continue;
        }
        if (mode == "point")
        {
            pos[0] = src[0]; pos[1] = src[1]; pos[2] = src[2];
            Isotropic(rng, dir);
        }
        else
        {
            double span = p.nb * pitchX;
            pos[0] = rng() * span; pos[2] = rng() * span;
            pos[1] = p.Height() * (1.0 - 1e-12);
            if (diffuse)
            {
                double mu = std::sqrt(rng()), phi = 2.0 * M_PI * rng(), sn = std::sqrt(1.0 - mu * mu);
                dir[0] = sn * std::cos(phi); dir[1] = -mu; dir[2] = sn * std::sin(phi);
            }
            else { dir[0] = 0; dir[1] = -1; dir[2] = 0; }
        }
        Locate(p, pos, s);
        bool entered = s.solid;
        if ((mode != "point") && s.solid)
        {
            // light arriving on a solid top face meets the Fresnel boundary first
            double cost, R = Fresnel(std::fabs(dir[1]), 1.0, p.eta, cost);
            if (rng() < R) { t.reflected += 1; t.specular += 1; continue; }
            double ratio = 1.0 / p.eta;
            dir[0] *= ratio; dir[2] *= ratio; dir[1] = -cost;
        }
        for (int a = 0; a < 3; a++) s.d[a] = dir[a];
        int out = Walk(p, s, rng, t, bin, entered);
        if (out == 3) t.unfinished += 1;
        else if (out == 0) t.absorbed += 1;
        else if (out == 1) { t.reflected += 1; if (!entered) t.specular += 1; }
        else t.transmitted += 1;
    }
    Tally total;
    total.air.assign(bin.count, 0); total.solid.assign(bin.count, 0); total.absorb.assign(bin.count, 0);
    for (auto& t : tallies)
    {
        total.reflected += t.reflected; total.transmitted += t.transmitted; total.absorbed += t.absorbed; total.specular += t.specular;
        total.airPath += t.airPath; total.solidPath += t.solidPath; total.events += t.events; total.unfinished += t.unfinished;
        for (int a = 0; a < 3; a++) total.r2[a] += t.r2[a];
        for (int k = 0; k < bin.count; k++) { total.air[k] += t.air[k]; total.solid[k] += t.solid[k]; total.absorb[k] += t.absorb[k]; }
    }
    double inv = 1.0 / photons;
    std::printf("{\"photons\": %ld, \"reflected\": %.6g, \"transmitted\": %.6g, \"absorbed\": %.6g, \"specular\": %.6g",
                photons, total.reflected * inv, total.transmitted * inv, total.absorbed * inv, total.specular * inv);
    auto dump = [&](const char* name, const std::vector<double>& v) {
        std::printf(", \"%s\": [", name);
        for (int k = 0; k < bin.count; k++) std::printf("%s%.6g", k ? ", " : "", v[k] * inv);
        std::printf("]");
    };
    if (bin.count > 0) { dump("air", total.air); dump("solid", total.solid); dump("absorb", total.absorb); }
    std::printf(", \"air_path\": %.6g, \"solid_path\": %.6g, \"events\": %.6g, \"unfinished\": %.6g, \"r2\": [%.6g, %.6g, %.6g]", total.airPath * inv, total.solidPath * inv, total.events * inv, total.unfinished * inv,
                total.r2[0] * inv, total.r2[1] * inv, total.r2[2] * inv);
    std::printf(", \"bin\": %g}\n", bin.width);
    return 0;
}
