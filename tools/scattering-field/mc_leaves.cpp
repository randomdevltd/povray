// Reference Monte Carlo for sunlight in a periodic slab of explicit bi-Lambertian leaf squares, depth z down;
// prints per scattering order the fractions leaving top and bottom. Arguments key=value; see README.md.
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
        return ((Mix(s) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
    }
};

struct V { double x, y, z; };
static V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static V operator-(V a, V b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static V operator*(V a, double s) { return {a.x * s, a.y * s, a.z * s}; }
static double Dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V Cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static V Norm(V a) { return a * (1.0 / std::sqrt(Dot(a, a))); }

static V Sphere(Rng& r)
{
    double z = 2.0 * r() - 1.0, phi = 2.0 * M_PI * r(), s = std::sqrt(std::max(0.0, 1.0 - z * z));
    return {s * std::cos(phi), s * std::sin(phi), z};
}

static V Lambert(Rng& r, V n)
{
    V t = Norm(Cross(n, std::fabs(n.x) < 0.9 ? V{1, 0, 0} : V{0, 1, 0})), b = Cross(n, t);
    double mu = std::sqrt(r()), phi = 2.0 * M_PI * r(), s = std::sqrt(1.0 - mu * mu);
    return n * mu + t * (s * std::cos(phi)) + b * (s * std::sin(phi));
}

struct Leaf { V c, n, u, v; };

int main(int argc, char** argv)
{
    std::map<std::string, std::string> arg;
    for (int k = 1; k < argc; k++)
    {
        const char* eq = std::strchr(argv[k], '=');
        if (eq) arg[std::string(argv[k], size_t(eq - argv[k]))] = eq + 1;
    }
    auto num = [&](const char* key, double def) { return arg.count(key) ? std::atof(arg[key].c_str()) : def; };
    const double lai = num("lai", 4), H = num("height", 10), W = num("width", 10), side = num("side", 0.25);
    const double rho = num("rho", 0.45), tau = num("tau", 0.45), sun = num("sun", 30) * M_PI / 180.0;
    const long photons = (long)num("photons", 200000);
    const uint64_t seed = (uint64_t)num("seed", 1);
    const int orders = 12;
    const double half = 0.5 * side;

    Rng lr(seed * 31 + 7);
    // centres fill the slab padded by half a leaf, at the slab's density, so leaf area per depth stays LAI / H up to
    // the faces; the walk ends at the faces, which clip the leaves that stand out of them
    const double pad = half;
    long count = std::lround(lai * W * W * (H + 2.0 * pad) / (H * side * side));
    std::vector<Leaf> leaves(count);
    for (Leaf& l : leaves)
    {
        l.c = {lr() * W, lr() * W, lr() * (H + 2.0 * pad) - pad};
        l.n = Sphere(lr);
        l.u = Norm(Cross(l.n, std::fabs(l.n.x) < 0.9 ? V{1, 0, 0} : V{0, 1, 0}));
        double a = 2.0 * M_PI * lr();
        V b = Cross(l.n, l.u);
        l.u = l.u * std::cos(a) + b * std::sin(a);
        l.v = Cross(l.n, l.u);
    }
    // uniform grid; x and y wrap, so a leaf sits in every cell its box touches modulo the width
    const int nxy = std::max(1, (int)(W / side)), nz = std::max(1, (int)(H / side));
    const double cxy = W / nxy, cz = H / nz;
    // each entry is a leaf and the shift of the copy that touches the cell, in widths
    struct Entry { int leaf, sx, sy; };
    std::vector<std::vector<Entry>> grid((size_t)nxy * nxy * nz);
    for (int k = 0; k < count; k++)
    {
        const Leaf& l = leaves[k];
        double ex = half * (std::fabs(l.u.x) + std::fabs(l.v.x)), ey = half * (std::fabs(l.u.y) + std::fabs(l.v.y));
        double ez = half * (std::fabs(l.u.z) + std::fabs(l.v.z));
        int x0 = (int)std::floor((l.c.x - ex) / cxy), x1 = (int)std::floor((l.c.x + ex) / cxy);
        int y0 = (int)std::floor((l.c.y - ey) / cxy), y1 = (int)std::floor((l.c.y + ey) / cxy);
        int z0 = std::max(0, (int)std::floor((l.c.z - ez) / cz)), z1 = std::min(nz - 1, (int)std::floor((l.c.z + ez) / cz));
        for (int i = x0; i <= x1; i++)
            for (int j = y0; j <= y1; j++)
                for (int m = z0; m <= z1; m++)
                {
                    const int wi = ((i % nxy) + nxy) % nxy, wj = ((j % nxy) + nxy) % nxy;
                    grid[((size_t)wi * nxy + wj) * nz + m].push_back({k, -(i - wi) / nxy, -(j - wj) / nxy});
                }
    }

    std::vector<double> top(orders + 1, 0), bottom(orders + 1, 0);
    double absorbed = 0;
    const int threads = (int)num("threads", 4);
    std::vector<std::vector<double>> tt(threads, std::vector<double>(orders + 1, 0)), tb = tt;
    std::vector<double> ta(threads, 0);
    #pragma omp parallel for num_threads(threads) schedule(dynamic, 1024)
    for (long p = 0; p < photons; p++)
    {
        int th = omp_get_thread_num();
        Rng r(seed * 1000003ull + (uint64_t)p);
        V o = {r() * W, r() * W, 0.0}, d = {std::sin(sun), 0.0, std::cos(sun)};
        int order = 0, skip = -1;
        V skipAt = {0, 0, 0};
        for (;;)
        {
            // walk the grid cells along the ray, nearest hit within each cell's span
            int ci = (int)std::floor(o.x / cxy), cj = (int)std::floor(o.y / cxy);
            int ck = std::min(nz - 1, std::max(0, (int)std::floor(o.z / cz)));
            double tx = (d.x > 0) ? ((ci + 1) * cxy - o.x) / d.x : (d.x < 0) ? (ci * cxy - o.x) / d.x : HUGE_VAL;
            double ty = (d.y > 0) ? ((cj + 1) * cxy - o.y) / d.y : (d.y < 0) ? (cj * cxy - o.y) / d.y : HUGE_VAL;
            double tz = (d.z > 0) ? ((ck + 1) * cz - o.z) / d.z : (d.z < 0) ? (ck * cz - o.z) / d.z : HUGE_VAL;
            double dx = (d.x != 0) ? cxy / std::fabs(d.x) : HUGE_VAL, dy = (d.y != 0) ? cxy / std::fabs(d.y) : HUGE_VAL;
            double dz = (d.z != 0) ? cz / std::fabs(d.z) : HUGE_VAL;
            double tEnter = 0.0;
            int hit = -1;
            double tHit = HUGE_VAL;
            V hitAt = {0, 0, 0};
            for (;;)
            {
                double tExit = std::min(tx, std::min(ty, tz));
                const int wi = ((ci % nxy) + nxy) % nxy, wj = ((cj % nxy) + nxy) % nxy;
                const std::vector<Entry>& cell = grid[((size_t)wi * nxy + wj) * nz + ck];
                const double baseX = W * ((ci - wi) / nxy), baseY = W * ((cj - wj) / nxy);
                for (const Entry& e : cell)
                {
                    const int k = e.leaf;
                    const Leaf& l = leaves[k];
                    V c = l.c;
                    c.x += baseX + W * e.sx;
                    c.y += baseY + W * e.sy;
                    if ((k == skip) && (std::fabs(c.x - skipAt.x) < 1e-9) && (std::fabs(c.y - skipAt.y) < 1e-9)) continue;
                    double dn = Dot(d, l.n);
                    if (std::fabs(dn) < 1e-12) continue;
                    double t = Dot(c - o, l.n) / dn;
                    if ((t <= 1e-9) || (t < tEnter - 1e-12) || (t > tExit) || (t >= tHit)) continue;
                    V q = o + d * t - c;
                    if ((std::fabs(Dot(q, l.u)) <= half) && (std::fabs(Dot(q, l.v)) <= half)) { tHit = t; hit = k; hitAt = c; }
                }
                if (hit >= 0) break;
                tEnter = tExit;
                if (tExit == tx) { ci += (d.x > 0) ? 1 : -1; tx += dx; }
                else if (tExit == ty) { cj += (d.y > 0) ? 1 : -1; ty += dy; }
                else { ck += (d.z > 0) ? 1 : -1; tz += dz; if ((ck < 0) || (ck >= nz)) break; }
            }
            if (hit < 0)
            {
                (d.z > 0 ? tb : tt)[th][std::min(order, orders)] += 1;
                break;
            }
            o = o + d * tHit;
            const Leaf& l = leaves[hit];
            V facing = (Dot(d, l.n) < 0) ? l.n : l.n * -1.0;   // the side the light arrived on
            double u = r();
            if (u < rho) d = Lambert(r, facing);
            else if (u < rho + tau) d = Lambert(r, facing * -1.0);
            else { ta[th] += 1; break; }
            skip = hit;
            order++;
            // keep the walk's origin inside the periodic tile, and the hit copy's centre with it
            const double shiftX = W * std::floor(o.x / W), shiftY = W * std::floor(o.y / W);
            o.x -= shiftX;
            o.y -= shiftY;
            skipAt = {hitAt.x - shiftX, hitAt.y - shiftY, hitAt.z};
        }
    }
    for (int t = 0; t < threads; t++)
    {
        absorbed += ta[t];
        for (int k = 0; k <= orders; k++) { top[k] += tt[t][k]; bottom[k] += tb[t][k]; }
    }
    std::printf("{\"leaves\": %ld, \"absorbed\": %.6g, \"top\": [", count, absorbed / photons);
    for (int k = 0; k <= orders; k++) std::printf("%s%.6g", k ? ", " : "", top[k] / photons);
    std::printf("], \"bottom\": [");
    for (int k = 0; k <= orders; k++) std::printf("%s%.6g", k ? ", " : "", bottom[k] / photons);
    std::printf("]}\n");
    return 0;
}
