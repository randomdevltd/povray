//******************************************************************************
///
/// @file core/lighting/scatteringfield.cpp
///
/// Builds a scattering field's voxel grid: splat lines through the members and occluders inside the domain measure
/// each voxel's structure, and the averaging rule (scatteringmedium.h) turns it into a diffusion medium.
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

// configcore.h must always be the first POV file included in core *.cpp files (pulls in platform config)
#include "core/configcore.h"
#include "core/lighting/scatteringfield.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "base/pov_err.h"

#include "core/bounding/boundingbox.h"
#include "core/lighting/lightsource.h"
#include "core/lighting/photons.h"
#include "core/lighting/scatteringmedium.h"
#include "core/lighting/scatteringsolve.h"
#include "core/lighting/subsurface.h"
#include "core/lighting/subsurfaceinternalboundary.h"
#include "core/material/media.h"
#include "core/material/pattern.h"
#include "core/material/pigment.h"
#include "core/material/texture.h"
#include "core/math/intersectiondepth.h"
#include "core/render/ray.h"
#include "core/render/trace.h"
#include "core/scene/object.h"
#include "core/scene/scenedata.h"
#include "core/scene/tracethreaddata.h"
#include "core/shape/csg.h"
#include "core/support/parallel.h"
#include "core/support/preparationprogress.h"

// this must be the last file included
#include "base/povdebug.h"

namespace pov
{

std::size_t ScatteringFieldGrid::Bytes() const
{
    std::size_t bytes = kind.capacity() * sizeof(ScatteringVoxel);
    for (int c = 0; c < kChannels; c++)
        bytes += (D[c].capacity() + sigmaA[c].capacity() + phi[c].capacity()) * sizeof(float);
    // a hash set's node and bucket per part
    return bytes + parts.size() * (sizeof(ConstObjectPtr) + 3 * sizeof(void*));
}

bool ScatteringFieldGrid::Exitance(const Vector3d& point, const Vector3d& normal, double light[kChannels]) const
{
    if (!Lit())
        return false;
    double u[3];
    for (int a = 0; a < 3; a++)
        u[a] = (point[a] - lower[a]) / step;
    const double n[3] = { normal[X], normal[Y], normal[Z] };
    static_assert(sizeof(ScatteringVoxel) == 1, "the exitance reads voxel kinds as bytes");
    const std::uint8_t* kinds = reinterpret_cast<const std::uint8_t*>(kind.data());
    const float* d[kChannels] = { D[0].data(), D[1].data(), D[2].data() };
    const float* albedo[kChannels] = { sigmaA[0].data(), sigmaA[1].data(), sigmaA[2].data() };
    const float* fluence[kChannels] = { phi[0].data(), phi[1].data(), phi[2].data() };
    return scattering::Exitance<kChannels>(size, stepMM, kinds, d, albedo, fluence, u, n, light);
}

bool ScatteringFieldLight(const SceneData& scene, ConstObjectPtr part, PreparedSetId set, const Vector3d& point,
                          const Vector3d& normal, MathColour& light)
{
    for (const auto& field : scene.scatteringFields)
    {
        const ScatteringFieldGrid* grid = field->Grid(set);
        if ((grid == nullptr) || !grid->Lit() || (grid->parts.count(part) == 0))
            continue;
        double e[ScatteringFieldGrid::kChannels];
        if (!grid->Exitance(point, normal, e))
            continue;
        for (int c = 0; c < ScatteringFieldGrid::kChannels; c++)
            light[c] = ColourChannel(e[c]);
        return true;
    }
    return false;
}

namespace
{

using scattering::ChordSums;
using scattering::Medium;
using scattering::Rng;
using scattering::Structure;
using scattering::WallResponse;
using scattering::WallTable;

constexpr int kChannels = ScatteringFieldGrid::kChannels;
/// The most voxels a field may have: a finer grid is a resolution mistake, not a scene.
constexpr double kMostVoxels = 1.0e8;
/// The most member materials a field averages; past it they are merged to the nearest kept one.
constexpr std::size_t kMostMaterials = 64;
/// The solve stops at this residual relative to the source (field_solve.py's default)
constexpr double kSolveTolerance = 1e-10;
constexpr int kSolveIterations = 20000;

enum class Role : std::uint8_t { Member, Occluder };
enum class State : std::uint8_t { Air, Member, Opaque };

/// A member material: the flesh of each channel, or for an occluder the albedo its faces reflect.
struct Material final
{
    Role role = Role::Member;
    double reflectance[kChannels] = { 0.0, 0.0, 0.0 };
    double translucency[kChannels] = { 0.0, 0.0, 0.0 }; ///< mm; 0 carries no light inside
    double eta = 1.0;
    double sigmaS[kChannels] = { 0.0, 0.0, 0.0 }, sigmaA[kChannels] = { 0.0, 0.0, 0.0 }; ///< 1/mm
    std::unique_ptr<WallTable> walls[kChannels];
    double flesh = 0.0, fleshInverse = 0.0; ///< over every voxel it rules: the member chord sums, for a fallback thickness
    std::size_t objects = 0;
};

struct Candidate final
{
    ObjectPtr object;
    ObjectPtr placed; ///< the prepared set's top-level object it is or belongs to
    const FINISH* finish; ///< its material's, for the lights the render selects on it
    double lo[3], hi[3];
    std::uint16_t material;
    Role role;
    /// a member's method 2 body, and the widest air gap that body's light crosses as material (subsurface { bridge_gaps },
    /// scene units; 0 for none)
    const void* body = nullptr;
    double bridge = 0.0;
};

/// The candidates by uniform bins over the domain's box, each listing every candidate whose box meets it.
struct Bins final
{
    double lo[3] = { 0.0, 0.0, 0.0 }, step = 1.0;
    int n[3] = { 1, 1, 1 };
    std::vector<std::uint32_t> first, items;

    std::size_t Index(int i, int j, int k) const { return (std::size_t(k) * n[1] + j) * n[0] + i; }
    int Cell(double v, int a) const
    {
        const double x = std::floor((v - lo[a]) / step);
        return (x > 0.0) ? ((x < n[a] - 1) ? int(x) : n[a] - 1) : 0;
    }

    void Build(const std::vector<Candidate>& candidates, const double boxLo[3], const double boxHi[3])
    {
        double volume = 1.0;
        for (int a = 0; a < 3; a++)
            volume *= std::max(1e-12, boxHi[a] - boxLo[a]);
        // about one candidate per bin, and at most 4M bins
        step = std::cbrt(volume / std::max<double>(1.0, double(candidates.size())));
        step = std::max(step, std::cbrt(volume / 4.0e6));
        for (int a = 0; a < 3; a++)
        {
            lo[a] = boxLo[a];
            n[a] = std::max(1, int(std::ceil((boxHi[a] - boxLo[a]) / step)));
        }
        const std::size_t count = std::size_t(n[0]) * n[1] * n[2];
        first.assign(count + 1, 0);
        const auto range = [&](const Candidate& c, int from[3], int to[3])
        {
            for (int a = 0; a < 3; a++)
            {
                from[a] = Cell(c.lo[a], a);
                to[a] = Cell(c.hi[a], a);
            }
        };
        // the listings must fit 32-bit offsets: a few candidates spanning every bin would not
        std::uint64_t listed = 0;
        for (const Candidate& c : candidates)
        {
            int from[3], to[3];
            range(c, from, to);
            listed += std::uint64_t(to[0] - from[0] + 1) * (to[1] - from[1] + 1) * (to[2] - from[2] + 1);
        }
        if (listed > 0x7FFFFFFFull)
            throw POV_EXCEPTION_STRING("A scattering field's objects overlap too many of its search bins; give its domain fewer "
                                       "or smaller objects.");
        for (int pass = 0; pass < 2; pass++)
        {
            if (pass == 1)
            {
                for (std::size_t b = 0; b < count; b++)
                    first[b + 1] += first[b];
                items.resize(first[count]);
            }
            std::vector<std::uint32_t> filled;
            if (pass == 1)
                filled.assign(first.begin(), first.end() - 1);
            for (std::size_t index = 0; index < candidates.size(); index++)
            {
                int from[3], to[3];
                range(candidates[index], from, to);
                for (int k = from[2]; k <= to[2]; k++)
                    for (int j = from[1]; j <= to[1]; j++)
                        for (int i = from[0]; i <= to[0]; i++)
                        {
                            if (pass == 0)
                                first[Index(i, j, k) + 1]++;
                            else
                                items[filled[Index(i, j, k)]++] = std::uint32_t(index);
                        }
            }
        }
    }
};

/// Where a ray along d from p meets the box lo..hi: the depths in and out (t0 > t1 when it misses).
static void Slab(const Vector3d& p, const Vector3d& d, const double lo[3], const double hi[3], double& t0, double& t1)
{
    t0 = -HUGE_VAL;
    t1 = HUGE_VAL;
    for (int a = 0; a < 3; a++)
    {
        if (d[a] == 0.0)
        {
            if ((p[a] < lo[a]) || (p[a] > hi[a]))
            {
                t0 = 1.0;
                t1 = 0.0;
                return;
            }
            continue;
        }
        double u = (lo[a] - p[a]) / d[a], v = (hi[a] - p[a]) / d[a];
        if (u > v)
            std::swap(u, v);
        t0 = std::max(t0, u);
        t1 = std::min(t1, v);
    }
}

/// One run of a line in one state, from depth a to b relative to the sample point.
struct Run final
{
    double a, b;
    State state;
    std::uint16_t material;
    bool openA, openB; ///< ends at the window (or the domain's box) rather than at a face
    std::int32_t face; ///< the hit it starts at, -1 at the window
};

struct Hit final
{
    double depth;
    std::uint32_t item, at; ///< the candidate, and its intersection in the tracer's list
    bool operator<(const Hit& o) const { return (depth < o.depth) || ((depth == o.depth) && (item < o.item)); }
};

/// A line's runs over a window; each worker has its own.
struct Tracer final
{
    const std::vector<Candidate>* candidates;
    const Bins* bins;
    TraceThreadData* td;
    std::vector<std::uint32_t> stamp;
    std::uint32_t current = 0;
    std::vector<std::uint8_t> inside;
    std::vector<std::uint32_t> touched;
    std::vector<Hit> hits;
    std::vector<Intersection> intersections;
    std::vector<Run> runs;
    std::vector<std::uint32_t> activeMembers, activeOccluders;
    Vector3d direction; ///< the line's, for its faces' slant

    Tracer(const std::vector<Candidate>& c, const Bins& b, TraceThreadData* t) :
        candidates(&c), bins(&b), td(t), stamp(c.size(), 0), inside(c.size(), 0) {}

    struct Chord final : RayRootQuery
    {
        double farDepth;
        explicit Chord(double f) : farDepth(f) {}
        bool Admit(ConstObjectPtr, double depth) const override { return IsFiniteIntersectionDepth(depth); }
        bool AllRoots() const override { return true; }
        bool PreciseBoundary() const override { return true; }
        bool Segment(double& n, double& f) const override { n = 0.0; f = farDepth; return true; }
    };

    void Visit(std::uint32_t item, const Vector3d& q, const Vector3d& d, double length)
    {
        if (stamp[item] == current)
            return;
        stamp[item] = current;
        const Candidate& c = (*candidates)[item];
        double t0, t1;
        Slab(q, d, c.lo, c.hi, t0, t1);
        if ((t0 > t1) || (t1 < 0.0) || (t0 > length))
            return;
        if ((t0 <= 0.0) && Inside_Object(q, c.object, td))
        {
            inside[item] = 1;
            touched.push_back(item);
        }
        Chord query(length);
        TraceTicket ticket(1, 0.0);
        Ray ray(ticket, q, d);
        IStack stack(td->stackPool);
        const RayRootQueryDisabled restore(ray);
        ray.SetRootQuery(&query);
        const IsoShadowWindow exactHits(td, 0.0, 0.0);
        ray.SetFlags(Ray::OtherRay);
        c.object->All_Intersections(ray, stack, td);
        bool any = false;
        for (; !stack->empty(); stack->pop())
        {
            const double depth = stack->top().Depth;
            if ((depth > 0.0) && (depth < length))
            {
                hits.push_back(Hit{ depth, item, std::uint32_t(intersections.size()) });
                intersections.push_back(stack->top());
                any = true;
            }
        }
        if (any && (inside[item] == 0))
            touched.push_back(item);
    }

    /// The runs of the line p + t d over t in [w0, w1]; the ends of the window are open ends.
    void Trace(const Vector3d& p, const Vector3d& d, double w0, double w1, double sliver)
    {
        if (++current == 0)
        {
            std::fill(stamp.begin(), stamp.end(), 0);
            current = 1;
        }
        hits.clear();
        intersections.clear();
        touched.clear();
        runs.clear();
        const Vector3d q = p + d * w0;
        const double length = w1 - w0;
        direction = d;
        // the bins along the segment, in order (Amanatides and Woo)
        const Bins& g = *bins;
        int cell[3], stepDir[3];
        double next[3], delta[3];
        for (int a = 0; a < 3; a++)
        {
            cell[a] = g.Cell(q[a], a);
            if (d[a] > 0.0)
            {
                stepDir[a] = 1;
                next[a] = (g.lo[a] + (cell[a] + 1) * g.step - q[a]) / d[a];
                delta[a] = g.step / d[a];
            }
            else if (d[a] < 0.0)
            {
                stepDir[a] = -1;
                next[a] = (g.lo[a] + cell[a] * g.step - q[a]) / d[a];
                delta[a] = -g.step / d[a];
            }
            else
            {
                stepDir[a] = 0;
                next[a] = delta[a] = HUGE_VAL;
            }
        }
        for (;;)
        {
            const std::size_t b = g.Index(cell[0], cell[1], cell[2]);
            for (std::uint32_t at = g.first[b]; at < g.first[b + 1]; at++)
                Visit(g.items[at], q, d, length);
            const int a = (next[0] < next[1]) ? ((next[0] < next[2]) ? 0 : 2) : ((next[1] < next[2]) ? 1 : 2);
            if (next[a] > length)
                break;
            cell[a] += stepDir[a];
            if ((cell[a] < 0) || (cell[a] >= g.n[a]))
                break;
            next[a] += delta[a];
        }
        std::sort(hits.begin(), hits.end());

        // the objects the line is inside, in the order it entered them; a run takes its state from these and its
        // material from the earliest one still entered
        activeMembers.clear();
        activeOccluders.clear();
        for (std::uint32_t item : touched)
            if (inside[item])
                (((*candidates)[item].role == Role::Member) ? activeMembers : activeOccluders).push_back(item);
        const auto state = [&]() { return !activeOccluders.empty() ? State::Opaque : (!activeMembers.empty() ? State::Member : State::Air); };
        const auto material = [&](State s)
        {
            if (s == State::Opaque)
                return (*candidates)[activeOccluders.front()].material;
            if (s == State::Member)
                return (*candidates)[activeMembers.front()].material;
            return std::uint16_t(0);
        };
        State now = state();
        runs.push_back(Run{ w0, w1, now, material(now), true, true, -1 });
        for (std::size_t h = 0; h < hits.size(); h++)
        {
            const Hit& hit = hits[h];
            const Candidate& c = (*candidates)[hit.item];
            std::uint8_t& in = inside[hit.item];
            in ^= 1;
            std::vector<std::uint32_t>& active = (c.role == Role::Member) ? activeMembers : activeOccluders;
            if (in)
                active.push_back(hit.item);
            else
                active.erase(std::find(active.begin(), active.end(), hit.item));
            const State after = state();
            if (after == now)
                continue;
            const double at = w0 + hit.depth;
            runs.back().b = at;
            runs.back().openB = false;
            runs.push_back(Run{ at, w1, after, material(after), false, true, std::int32_t(h) });
            now = after;
        }
        for (std::uint32_t item : touched)
            inside[item] = 0;
        // a run thinner than the faces' own precision (two touching faces) is no run: it joins the run before it, and
        // runs of one state then join
        std::size_t kept = 0;
        for (std::size_t r = 0; r < runs.size(); r++)
        {
            const Run& run = runs[r];
            const bool sliverRun = (run.b - run.a < sliver) && !run.openA && !run.openB;
            if ((kept > 0) && (sliverRun || (runs[kept - 1].state == run.state)))
            {
                runs[kept - 1].b = run.b;
                runs[kept - 1].openB = run.openB;
                continue;
            }
            runs[kept++] = run;
        }
        runs.resize(kept);
        if (bridging)
            Bridge();
    }

    /// Whether any candidate's body bridges gaps; set once the candidates are known.
    bool bridging = false;

    /// The longest run the bridge of the member whose face is hit h crosses at any slant; 0 for no member or bridge.
    double Reach(std::int32_t h) const
    {
        if (h < 0)
            return 0.0;
        const Candidate& c = (*candidates)[hits[h].item];
        return (c.role == Role::Member) ? SubsurfaceBridgeReach(0.0, c.bridge) : 0.0;
    }

    /// |cosine| between the face of a hit in the list and the line, 1 where the face gives no normal.
    double Cosine(std::size_t h, const Vector3d& d)
    {
        Intersection& at = intersections[hits[h].at];
        Vector3d normal;
        at.Object->Normal(normal, &at, td);
        const double length = normal.length();
        return (length > 0.0) ? std::fabs(dot(normal, d)) / length : 1.0;
    }

    /// Air between two members of one body that the body's subsurface { bridge_gaps } crosses as its material is member
    /// material to the field too, by method 2's own rule (SubsurfaceBridgesRun, the run measured square to the steeper of
    /// its two faces): method 2 already carries the body's light across such a gap, so the field must neither take light
    /// entering there as a source, nor carry light crossing a member on across it, nor measure its walls as the medium's
    /// interfaces. Light carried across it twice made a bridged body brighter than the same body without gaps.
    void Bridge()
    {
        if (runs.size() < 3)
            return;
        bool joined = false;
        for (std::size_t r = 1; r + 1 < runs.size(); r++)
        {
            Run& run = runs[r];
            if ((run.state != State::Air) || run.openA || run.openB || (runs[r - 1].state != State::Member) ||
                (runs[r + 1].state != State::Member) || (run.face < 0) || (runs[r + 1].face < 0))
                continue;
            const Candidate& left = (*candidates)[hits[run.face].item];
            const Candidate& right = (*candidates)[hits[runs[r + 1].face].item];
            if ((left.role != Role::Member) || (right.role != Role::Member) || (left.body == nullptr) || (left.body != right.body) ||
                !(left.bridge > 0.0))
                continue;
            // no wider than the bridge crosses at any slant; past its reach at the steepest, never
            const double length = run.b - run.a;
            if (!(length <= SubsurfaceBridgeReach(0.0, left.bridge)))
                continue;
            // method 2 measures the run square to the steeper face: both faces must pass
            if (!(length <= left.bridge) && (!SubsurfaceBridgesRun(length, Cosine(run.face, direction), left.bridge) ||
                                             !SubsurfaceBridgesRun(length, Cosine(runs[r + 1].face, direction), left.bridge)))
                continue;
            run.state = State::Member;
            run.material = runs[r - 1].material;
            joined = true;
        }
        if (!joined)
            return;
        std::size_t kept = 0;
        for (std::size_t r = 0; r < runs.size(); r++)
        {
            if ((kept > 0) && (runs[kept - 1].state == runs[r].state))
            {
                runs[kept - 1].b = runs[r].b;
                runs[kept - 1].openB = runs[r].openB;
                continue;
            }
            runs[kept++] = runs[r];
        }
        runs.resize(kept);
    }
};

/// The member and occluder materials a voxel saw most of, by line length.
struct Votes final
{
    static constexpr int kSlots = 4;
    std::uint16_t material[kSlots];
    double weight[kSlots];
    int used = 0;
    void Add(std::uint16_t m, double w)
    {
        for (int s = 0; s < used; s++)
            if (material[s] == m)
            {
                weight[s] += w;
                return;
            }
        if (used < kSlots)
        {
            material[used] = m;
            weight[used++] = w;
            return;
        }
        int least = 0;
        for (int s = 1; s < kSlots; s++)
            if (weight[s] < weight[least])
                least = s;
        if (w > weight[least])
        {
            material[least] = m;
            weight[least] = w;
        }
    }
    int Top() const
    {
        int best = -1;
        for (int s = 0; s < used; s++)
            if ((best < 0) || (weight[s] > weight[best]))
                best = s;
        return (best < 0) ? -1 : int(material[best]);
    }
};

static const TEXTURE* FirstTexture(ConstObjectPtr object)
{
    if (object == nullptr)
        return nullptr;
    if (object->Texture != nullptr)
        return object->Texture;
    if (const CompoundObject* compound = dynamic_cast<const CompoundObject*>(object))
        for (ConstObjectPtr child : compound->children)
            if (const TEXTURE* texture = FirstTexture(child))
                return texture;
    return nullptr;
}

static bool PlainColour(const PIGMENT* pigment, MathColour& colour)
{
    if (pigment == nullptr)
        return false;
    if (pigment->Type == PLAIN_PATTERN)
    {
        colour = pigment->colour.colour();
        return true;
    }
    if (const ColourBlendMap* map = dynamic_cast<const ColourBlendMap*>(pigment->Blend_Map.get()))
    {
        if (map->Blend_Map_Entries.empty())
            return false;
        colour = MathColour(0.0);
        for (const ColourBlendMap::Entry& entry : map->Blend_Map_Entries)
            colour += entry.Vals.colour();
        colour /= double(map->Blend_Map_Entries.size());
        return true;
    }
    return false;
}

/// A worker's shading of the light entering members' faces, as a render thread's.
struct Shader final
{
    struct Cooperate final : Trace::CooperateFunctor { void operator()() override {} };
    Shader(std::shared_ptr<SceneData> scene, TraceThreadData* td) :
        trace(scene, td, QualityFlags(9), cooperate, media, radiosity), media(td, &trace, &photons),
        photons(&scene->GetPreparedSet(0).surfacePhotonMap, scene->photonSettings) {}
    Cooperate cooperate;
    Trace::RadiosityFunctor radiosity;
    Trace trace;
    MediaFunction media;
    PhotonGatherer photons;
};

struct Builder final
{
    std::shared_ptr<SceneData> scene;
    TraceThreadData* td;
    PreparationProgress* progress;
    const std::function<void()>& cooperate;
    std::vector<std::unique_ptr<TraceThreadData>> helpers;
    std::size_t threads;
    std::vector<std::vector<LightSource*>> savedLights;
    std::vector<std::unique_ptr<Shader>> shaders;

    Builder(std::shared_ptr<SceneData> s, TraceThreadData* t, const std::function<void()>& c) :
        scene(s), td(t), progress(t->preparationProgress), cooperate(c)
    {
        threads = std::max(1u, scene->workThreads);
        for (std::size_t worker = 1; worker < threads; worker++)
        {
            helpers.emplace_back(new TraceThreadData(scene, worker, false));
            helpers.back()->stochasticRandomSeedBase = td->stochasticRandomSeedBase;
        }
        // each worker its own copies of the lights, as a render thread holds them
        for (std::size_t worker = 0; worker < threads; worker++)
        {
            std::vector<LightSource*> lights;
            for (LightSource* light : scene->lightSources)
            {
                LightSource* const copy = static_cast<LightSource*>(Copy_Object(light));
                if (copy->Photon_Only)
                {
                    copy->colour.Clear();
                    copy->Media_Interaction = false;
                }
                lights.push_back(copy);
            }
            savedLights.push_back(std::move(Thread(worker)->lightSources));
            Thread(worker)->lightSources = std::move(lights);
        }
        shaders.resize(threads);
    }
    ~Builder()
    {
        shaders.clear();
        for (std::size_t worker = 0; worker < savedLights.size(); worker++)
        {
            for (LightSource* light : Thread(worker)->lightSources)
                Destroy_Object(light);
            Thread(worker)->lightSources = std::move(savedLights[worker]);
        }
        for (const auto& helper : helpers)
            td->Stats() += helper->Stats();
    }
    Trace& Shading(std::size_t worker)
    {
        if (!shaders[worker])
            shaders[worker].reset(new Shader(scene, Thread(worker)));
        return shaders[worker]->trace;
    }
    TraceThreadData* Thread(std::size_t worker) const { return (worker == 0) ? td : helpers[worker - 1].get(); }
    void Stop() const
    {
        if (scene->meshBuildCancelled && scene->meshBuildCancelled->load(std::memory_order_relaxed))
            throw POV_EXCEPTION_CODE(kUserAbortErr);
    }
    template<typename Function>
    void For(std::size_t count, const Function& function)
    {
        ParallelFor(count, threads, [&](std::size_t index, std::size_t worker)
        {
            Stop();
            function(index, worker);
        }, [&]() { if (cooperate) cooperate(); });
    }
    void Note(const std::string& text) const
    {
        if (progress != nullptr)
            progress->Note(text, true);
    }
    void Warn(const std::string& text) const
    {
        if (progress != nullptr)
            progress->Warn(text);
    }

    /// The field's grid in a prepared set, or one an earlier set built with the same members and lights.
    std::shared_ptr<ScatteringFieldGrid> Build(ScatteringFieldSettings& field, std::size_t fieldIndex, PreparedSetId set,
                                               std::vector<std::pair<std::vector<const void*>, std::shared_ptr<ScatteringFieldGrid>>>& built);
    scattering::Ledger Solve(const ScatteringFieldGrid& grid, int channel, const double* Q, scattering::DiffusionSystem& system,
                             const std::uint8_t* blocked = nullptr, const scattering::DiffusionSystem::WallAlbedo* wall = nullptr);
};

static std::string Label(const ScatteringFieldSettings& field)
{
    return field.name.empty() ? ("the scattering_field at " + field.where) : ("scattering_field \"" + field.name + "\"");
}

std::shared_ptr<ScatteringFieldGrid> Builder::Build(ScatteringFieldSettings& field, std::size_t fieldIndex, PreparedSetId set,
                                                    std::vector<std::pair<std::vector<const void*>, std::shared_ptr<ScatteringFieldGrid>>>& built)
{
    const double mm = scene->mmPerUnit;
    const std::string label = Label(field);
    auto grid = std::make_shared<ScatteringFieldGrid>();

    // the grid over the domain's box
    double boxLo[3], boxHi[3];
    {
        Vector3d lo, hi;
        Make_min_max_from_BBox(lo, hi, field.domain->BBox);
        for (int a = 0; a < 3; a++)
        {
            boxLo[a] = lo[a];
            boxHi[a] = hi[a];
        }
    }
    const double volume = (boxHi[0] - boxLo[0]) * (boxHi[1] - boxLo[1]) * (boxHi[2] - boxLo[2]);
    double step = (field.resolution > 0.0) ? field.resolution / mm : std::cbrt(volume / field.CellBudget());
    double cells = 1.0;
    for (int a = 0; a < 3; a++)
        cells *= std::max(1.0, std::ceil((boxHi[a] - boxLo[a]) / step * (1.0 - 1e-9)));
    if (cells > kMostVoxels)
        throw POV_EXCEPTION_STRING((label + ": resolution " + std::to_string(field.resolution) + " mm makes " +
                                    std::to_string(cells) + " voxels over its domain, more than 1e8; give a coarser resolution or a cells budget.").c_str());
    grid->step = step;
    grid->stepMM = step * mm;
    for (int a = 0; a < 3; a++)
    {
        // a budget's cube root lands a hair past a whole count, which is not one more voxel
        grid->size[a] = std::max(1, int(std::ceil((boxHi[a] - boxLo[a]) / step * (1.0 - 1e-9))));
        grid->lower[a] = 0.5 * (boxLo[a] + boxHi[a]) - 0.5 * grid->size[a] * step;
        boxLo[a] = grid->lower[a];
        boxHi[a] = grid->lower[a] + grid->size[a] * step;
    }
    const std::size_t count = grid->Count();
    const int nx = grid->size[0], ny = grid->size[1], nz = grid->size[2];

    // candidates: the main view's objects whose box centre lies inside the domain
    std::vector<Candidate> candidates;
    bool bridging = false;
    std::vector<Material> materials;
    std::map<std::tuple<int, long, long, long, long, long, long, long>, std::uint16_t> materialIndex;
    bool warnedColour = false;
    const auto colourOf = [&](const TEXTURE* texture, MathColour& colour, ConstObjectPtr object)
    {
        if ((texture != nullptr) && PlainColour(texture->Pigment, colour))
            return;
        colour = MathColour(0.8);
        if (!warnedColour)
            Warn(label + ": " + (object->source ? "the object at " + *object->source : std::string("an object")) +
                 " has no plain pigment; the field averages it as grey 0.8.");
        warnedColour = true;
    };
    // a union or merge that stayed whole (inside CSG, or with Split_Unions off) takes part child by child: its children
    // are separate bodies to the splat, which counts overlaps itself, and a child each keeps the bins small
    struct Leaf final
    {
        ObjectPtr object, placed;
        const TEXTURE* texture;
        const Interior* interior;
        ObjectPtr csg; ///< the CSG a hit on it names (Intersection::Csg): the outermost merge above it, if any
    };
    std::vector<Leaf> leaves;
    ObjectPtr placed = nullptr;
    // a merge names itself in its hits, over any merge inside it; a plain union passes its children's hits on unnamed
    ObjectPtr owner = nullptr;
    const std::function<void(ObjectPtr, const TEXTURE*, const Interior*)> flatten = [&](ObjectPtr object, const TEXTURE* texture,
                                                                                         const Interior* interior)
    {
        if ((object->Type & LIGHT_SOURCE_OBJECT) || !object->scatteringFieldMember)
            return;
        // an emitting surface is a source whatever its shape
        if (object->surfaceLight)
        {
            leaves.push_back(Leaf{ object, placed, nullptr, nullptr, owner });
            return;
        }
        if (object->Texture != nullptr)
            texture = object->Texture;
        if (object->interior != nullptr)
            interior = object->interior.get();
        CSGUnion* csg = dynamic_cast<CSGUnion*>(object);
        if ((csg != nullptr) && object->Clip.empty() && !Test_Flag(object, INVERTED_FLAG) && !object->surfaceLight)
        {
            const ObjectPtr outer = owner;
            if ((owner == nullptr) && (dynamic_cast<CSGMerge*>(object) != nullptr))
                owner = object;
            for (ObjectPtr child : csg->children)
                flatten(child, texture, interior);
            owner = outer;
            return;
        }
        // an infinite part never has its box centre inside a domain; a sheet (a patch, or a shape that never holds a
        // point) has no inside to measure and belongs to the ordinates model
        if (Test_Flag(object, INFINITE_FLAG) || (object->Type & (PATCH_OBJECT | NO_INSIDE_OBJECT)))
            return;
        leaves.push_back(Leaf{ object, placed, (texture != nullptr) ? texture : FirstTexture(object), interior, owner });
    };
    for (ObjectPtr object : scene->GetPreparedSet(set).objects)
    {
        placed = object;
        flatten(object, nullptr, nullptr);
    }
    for (const Leaf& leaf : leaves)
    {
        ObjectPtr object = leaf.object;
        if (field.members.specified && !MatchesTags(object->tags, field.members))
            continue;
        Vector3d lo, hi;
        Make_min_max_from_BBox(lo, hi, object->BBox);
        if (!((hi - lo).length() < BOUND_HUGE))
            continue;
        const Vector3d centre = 0.5 * (lo + hi);
        if (!Inside_Object(centre, field.domain, td))
            continue;
        if (object->surfaceLight)
        {
            grid->sources++;
            continue;
        }
        const TEXTURE* texture = leaf.texture;
        const FINISH* finish = (texture != nullptr) ? texture->Finish : nullptr;
        Material m;
        MathColour colour;
        colourOf(texture, colour, object);
        const double diffuse = (finish != nullptr) ? finish->Diffuse : 0.6;
        m.role = ((finish != nullptr) && finish->UseSubsurface) ? Role::Member : Role::Occluder;
        if ((m.role == Role::Member) && finish->SubsurfaceHasColour)
        {
            MathColour flesh = finish->SubsurfaceColour;
            if (finish->SubsurfacePigment != nullptr)
                PlainColour(finish->SubsurfacePigment, flesh);
            colour = flesh;
        }
        for (int c = 0; c < kChannels; c++)
        {
            m.reflectance[c] = std::max(0.0, std::min(1.0, double(colour[c]) * diffuse));
            if (m.role == Role::Member)
                m.translucency[c] = std::max(0.0, double(finish->SubsurfaceTranslucency[c]));
        }
        if ((m.role == Role::Member) && (leaf.interior != nullptr) && (scene->legacyIorStack || scene->dielectrics))
            m.eta = leaf.interior->IOR / scene->atmosphereIOR;
        const auto q = [](double v, double unit) { return long(std::lround(v / unit)); };
        // a face that reflects everything stays apart from one that keeps a little: only the second lets light out
        const auto r = [&](double v) { return (v >= 1.0) ? 1025l : std::min(1024l, q(v, 1.0 / 1024)); };
        const auto key = std::make_tuple(int(m.role), r(m.reflectance[0]), r(m.reflectance[1]), r(m.reflectance[2]), q(std::log(1e-6 + m.translucency[0]), 0.01),
                                         q(std::log(1e-6 + m.translucency[1]), 0.01), q(std::log(1e-6 + m.translucency[2]), 0.01), q(m.eta, 1e-3));
        auto found = materialIndex.find(key);
        if (found == materialIndex.end())
        {
            if (materials.size() >= kMostMaterials)
            {
                // the nearest kept material of the same role
                std::size_t best = 0;
                double bestDistance = HUGE_VAL;
                for (std::size_t k = 0; k < materials.size(); k++)
                {
                    if (materials[k].role != m.role)
                        continue;
                    double distance = std::fabs(materials[k].eta - m.eta);
                    for (int c = 0; c < kChannels; c++)
                        distance += std::fabs(materials[k].reflectance[c] - m.reflectance[c]) +
                                    std::fabs(std::log(1e-6 + materials[k].translucency[c]) - std::log(1e-6 + m.translucency[c]));
                    if (distance < bestDistance)
                    {
                        bestDistance = distance;
                        best = k;
                    }
                }
                found = materialIndex.emplace(key, std::uint16_t(best)).first;
                if (bestDistance == HUGE_VAL)
                {
                    materials.push_back(std::move(m));
                    found->second = std::uint16_t(materials.size() - 1);
                }
            }
            else
            {
                materials.push_back(std::move(m));
                found = materialIndex.emplace(key, std::uint16_t(materials.size() - 1)).first;
            }
        }
        Material& kept = materials[found->second];
        kept.objects++;
        Candidate candidate;
        candidate.object = object;
        candidate.placed = leaf.placed;
        candidate.finish = finish;
        for (int a = 0; a < 3; a++)
        {
            candidate.lo[a] = lo[a];
            candidate.hi[a] = hi[a];
        }
        candidate.material = found->second;
        candidate.role = kept.role;
        // a member's method 2 body, as its shading finds it (Trace::SubsurfaceObject): the union of subsurface members it is
        // part of, else the outermost merge it lies in, else itself (a plain union names no hit); only method 2 bridges gaps
        if ((candidate.role == Role::Member) &&
            (((finish->SubsurfaceMethod != 0) ? finish->SubsurfaceMethod : scene->subsurfaceMethod) == kSubsurfaceMethodPointCloud))
        {
            ObjectPtr body = (object->subsurfaceBody != nullptr) ? object->subsurfaceBody : ((leaf.csg != nullptr) ? leaf.csg : object);
            candidate.body = body;
            candidate.bridge = Shading(0).ScatteringFieldBridge(body);
            bridging = bridging || (candidate.bridge > 0.0);
        }
        candidates.push_back(candidate);
        (candidate.role == Role::Member ? grid->members : grid->occluders)++;
    }
    grid->materials = materials.size();
    // the members, everything that can shade the light entering them, and the lights
    std::vector<const void*> signature;
    for (const Candidate& c : candidates)
        signature.push_back(c.object);
    signature.push_back(nullptr);
    for (ObjectPtr object : scene->GetPreparedSet(set).objects)
        signature.push_back(object);
    signature.push_back(nullptr);
    {
        const PreparedSet& view = scene->GetPreparedSet(set);
        for (unsigned int light : view.globalLights)
            signature.push_back(reinterpret_cast<const void*>(std::uintptr_t(light) + 1));
        signature.push_back(nullptr);
        for (bool in : view.groupLightIn)
            signature.push_back(reinterpret_cast<const void*>(std::uintptr_t(in) + 1));
    }
    for (const auto& earlier : built)
        if (earlier.first == signature)
            return earlier.second;
    if (grid->members == 0)
        Warn(label + " holds no member: no object with a subsurface finish has its box centre inside the domain.");

    // the members' flesh, as method 2 inverts it at the member's relative index
    for (Material& m : materials)
    {
        if (m.role != Role::Member)
            continue;
        const double eta = SubsurfaceBoundary::Quantise(m.eta);
        std::shared_ptr<const SubsurfaceBoundary> shared;
        std::unique_ptr<SubsurfaceBoundary> own;
        const SubsurfaceBoundary* boundary = nullptr;
        if (td->subsurfaceCache)
            boundary = (shared = td->subsurfaceCache->Boundary(eta)).get();
        else
            boundary = (own.reset(new SubsurfaceBoundary(eta)), own.get());
        MathColour reflectance;
        for (int c = 0; c < kChannels; c++)
            reflectance[c] = m.reflectance[c];
        const PreciseMathColour albedo = boundary->GetReducedAlbedo(reflectance);
        for (int c = 0; c < kChannels; c++)
        {
            if (!(m.translucency[c] > 0.0))
                continue;
            const double a = std::max(double(albedo[c]), kSubsurfaceAlbedoFloor);
            m.sigmaS[c] = 1.0 / m.translucency[c];
            m.sigmaA[c] = m.sigmaS[c] * (1.0 / a - 1.0);
            // channels of one flesh share their table
            bool shared = false;
            for (int e = 0; e < c; e++)
                shared = shared || (m.walls[e] && (m.sigmaS[e] == m.sigmaS[c]) && (m.sigmaA[e] == m.sigmaA[c]));
            if (!shared)
                m.walls[c].reset(new WallTable(m.sigmaS[c], m.sigmaA[c], m.eta));
        }
    }
    const auto wallOf = [&](const Material& m, int c) -> WallTable*
    {
        if (!(m.translucency[c] > 0.0))
            return nullptr;
        for (int e = 0; e <= c; e++)
            if (m.walls[e] && (m.walls[e]->SigmaS() == m.sigmaS[c]) && (m.walls[e]->SigmaA() == m.sigmaA[c]))
                return m.walls[e].get();
        return nullptr;
    };

    // which voxels are the domain's: centre inside it and not inside a field nested in it
    std::vector<ObjectPtr> nested;
    for (const auto& other : scene->scatteringFields)
    {
        if (other.get() == &field)
            continue;
        const BoundingBox& b = other->domain->BBox;
        const Vector3d otherLo(b.lowerLeft), otherHi = otherLo + Vector3d(b.size);
        const Vector3d centre = 0.5 * (otherLo + otherHi);
        if ((b.size[0] * b.size[1] * b.size[2] < volume) && Inside_Object(centre, field.domain, td))
            nested.push_back(other->domain);
    }
    grid->kind.assign(count, ScatteringVoxel::Outside);
    const auto centreOf = [&](int i, int j, int k)
    {
        return Vector3d(grid->lower[0] + (i + 0.5) * step, grid->lower[1] + (j + 0.5) * step, grid->lower[2] + (k + 0.5) * step);
    };
    For(std::size_t(ny) * nz, [&](std::size_t row, std::size_t worker)
    {
        TraceThreadData* thread = Thread(worker);
        const int j = int(row % ny), k = int(row / ny);
        for (int i = 0; i < nx; i++)
        {
            const Vector3d p = centreOf(i, j, k);
            bool in = Inside_Object(p, field.domain, thread);
            for (ObjectPtr inner : nested)
                in = in && !Inside_Object(p, inner, thread);
            if (in)
                grid->kind[grid->Index(i, j, k)] = ScatteringVoxel::Medium;
        }
    });

    // the splat: per voxel, `samples` isotropic lines through random points in it, each traced until the runs over the
    // voxel are closed by faces or reach the domain's box
    Bins bins;
    bins.Build(candidates, boxLo, boxHi);
    std::vector<ChordSums> sums(count);
    std::vector<std::int16_t> memberOf(count, -1), occluderOf(count, -1);
    std::vector<std::unique_ptr<Tracer>> tracers(threads);
    const double sliver = 1e-6 * step;
    const std::uint64_t salt = Rng::Mix(0x5CA77E12ull + fieldIndex);
    // per voxel and channel: the light entering members' faces from air, summed over the lines as the faces are
    std::vector<float> entering[kChannels];
    const bool lit = (grid->members > 0) && (field.model != ScatteringModel::Ordinates);
    for (int c = 0; lit && (c < kChannels); c++)
        entering[c].assign(count, 0.0f);
    // and where it goes. A member's own method 2 draws all the light that enters it, through to its far side; what the
    // field adds is that light's journey on to other faces. So the share that crosses the member is placed where the line,
    // carried on past the member, next meets a face across closed air (another member, or an occluder): to (in the air
    // just before that face) or, where that voxel is no medium, alt (where the light left the member). Light that leaves
    // into open air is the member's own to show and is not carried. Kept by row of the voxel that holds the entry face,
    // so the sums run in the same order on any thread count.
    struct Moved final
    {
        std::uint32_t to, alt, from;
        float light[kChannels];
        std::int16_t hit; ///< the occluder the light meets first, whose albedo it takes; -1 for a member's face
        std::uint8_t reaches; ///< bit 0: the place in `to` sees its centre with no occluder between; bit 1: in `alt`
    };
    struct Onward final
    {
        Vector3d at, dir;
        std::uint32_t from;
        float light[kChannels];
    };
    std::vector<std::vector<Moved>> moved(lit ? std::size_t(ny) * nz : 0);
    if (progress != nullptr)
        progress->AddWork(std::size_t(ny) * nz);
    For(std::size_t(ny) * nz, [&](std::size_t row, std::size_t worker)
    {
        if (!tracers[worker])
        {
            tracers[worker].reset(new Tracer(candidates, bins, Thread(worker)));
            tracers[worker]->bridging = bridging;
        }
        Tracer& tracer = *tracers[worker];
        TraceThreadData* const thread = Thread(worker);
        const int j = int(row % ny), k = int(row / ny);
        for (int i = 0; i < nx; i++)
        {
            const std::size_t v = grid->Index(i, j, k);
            if (grid->kind[v] == ScatteringVoxel::Outside)
                continue;
            Rng rng(salt ^ Rng::Mix(v + 1));
            double s[ChordSums::kCount] = {};
            double light[kChannels] = { 0.0, 0.0, 0.0 };
            Votes members, occluders;
            std::vector<Onward> onward;
            const double vlo[3] = { grid->lower[0] + i * step, grid->lower[1] + j * step, grid->lower[2] + k * step };
            const double vhi[3] = { vlo[0] + step, vlo[1] + step, vlo[2] + step };
            for (int n = 0; n < field.samples; n++)
            {
                const Vector3d p(vlo[0] + rng() * step, vlo[1] + rng() * step, vlo[2] + rng() * step);
                const double z = 2.0 * rng() - 1.0, phi = 2.0 * M_PI * rng(), r = std::sqrt(std::max(0.0, 1.0 - z * z));
                const Vector3d d(r * std::cos(phi), z, r * std::sin(phi));
                double s0, s1, d0, d1;
                Slab(p, d, vlo, vhi, s0, s1);
                Slab(p, d, boxLo, boxHi, d0, d1);
                s0 = std::min(s0, 0.0);
                s1 = std::max(s1, 0.0);
                double reachA = 2.0 * step, reachB = 2.0 * step;
                for (;;)
                {
                    const double w0 = std::max(d0, s0 - reachA), w1 = std::min(d1, s1 + reachB);
                    tracer.Trace(p, d, w0, w1, sliver);
                    const Run* firstRun = nullptr;
                    const Run* lastRun = nullptr;
                    for (const Run& run : tracer.runs)
                        if ((run.b > s0) && (run.a < s1))
                        {
                            if (firstRun == nullptr)
                                firstRun = &run;
                            lastRun = &run;
                        }
                    if (firstRun == nullptr)
                        break;
                    // a member over the voxel that ends against air open to the window's end may be followed by a gap its
                    // body bridges: the window widens until that air closes, so the member's chord is whole
                    const std::vector<Run>& seen = tracer.runs;
                    const bool gapA = tracer.bridging && (firstRun != &seen.front()) && (firstRun->state == State::Member) &&
                                      (firstRun[-1].state == State::Air) && firstRun[-1].openA &&
                                      (firstRun[-1].b - firstRun[-1].a <= tracer.Reach(firstRun->face));
                    const bool gapB = tracer.bridging && (lastRun != &seen.back()) && (lastRun->state == State::Member) &&
                                      (lastRun[1].state == State::Air) && lastRun[1].openB &&
                                      (lastRun[1].b - lastRun[1].a <= tracer.Reach(lastRun[1].face));
                    const bool widenA = (firstRun->openA || gapA) && (w0 > d0);
                    const bool widenB = (lastRun->openB || gapB) && (w1 < d1);
                    if (!widenA && !widenB)
                        break;
                    if (widenA)
                        reachA *= 4.0;
                    if (widenB)
                        reachB *= 4.0;
                }
                const std::vector<Run>& runs = tracer.runs;
                // a uniform point and direction meet the voxel along a chord in proportion to its length; weighting the
                // line by the inverse of that chord makes every point of the voxel count alike
                const double w = step / (s1 - s0);
                // the member faces the line crosses in the voxel, each in the one voxel that holds it (half open)
                for (std::size_t r = 1; r < runs.size(); r++)
                {
                    const Run& run = runs[r];
                    if ((run.a < s0) || (run.a > s1) || ((run.state == State::Member) == (runs[r - 1].state == State::Member)))
                        continue;
                    const Vector3d at = p + d * run.a;
                    if ((int(std::floor((at[X] - grid->lower[0]) / step)) != i) || (int(std::floor((at[Y] - grid->lower[1]) / step)) != j) ||
                        (int(std::floor((at[Z] - grid->lower[2]) / step)) != k))
                        continue;
                    s[ChordSums::kFaces] += w;
                    const bool into = (run.state == State::Member);
                    if (!lit || (run.face < 0) || ((into ? runs[r - 1].state : run.state) != State::Air))
                        continue;
                    const Hit& hit = tracer.hits[run.face];
                    const Candidate& member = candidates[hit.item];
                    if (member.role != Role::Member)
                        continue;
                    Intersection& face = tracer.intersections[hit.at];
                    Vector3d normal;
                    face.Object->Normal(normal, &face, thread);
                    normal.normalize();
                    // the face's side toward the air the line crosses
                    if ((dot(normal, d) > 0.0) == into)
                        normal.invert();
                    const std::uint64_t key = Rng::Mix(salt ^ Rng::Mix(v + 1) ^ (std::uint64_t(n) << 48) ^ (std::uint64_t(r) << 32));
                    const MathColour e = Shading(worker).ScatteringFieldEntry(face, normal, member.placed, member.finish, set, key);
                    for (int c = 0; c < kChannels; c++)
                        light[c] += w * double(e[c]);
                    if (!(e[0] > 0.0f) && !(e[1] > 0.0f) && !(e[2] > 0.0f))
                        continue;
                    // followed on past the member once this line's runs are done with
                    onward.push_back(Onward{ at, into ? d : -d, std::uint32_t(v),
                                             { float(w * double(e[0])), float(w * double(e[1])), float(w * double(e[2])) } });
                }
                for (std::size_t r = 0; r < runs.size(); r++)
                {
                    const Run& run = runs[r];
                    if ((run.b <= s0) || (run.a >= s1))
                        continue;
                    const double ov = std::min(run.b, s1) - std::max(run.a, s0), l = run.b - run.a;
                    const double ovmm = w * ov * mm, lmm = l * mm, share = w * ov / l;
                    const bool closed = !run.openA && !run.openB;
                    s[ChordSums::kLength] += ovmm;
                    switch (run.state)
                    {
                        case State::Member:
                            s[ChordSums::kSolid] += ovmm;
                            members.Add(run.material, ovmm);
                            if (closed)
                            {
                                s[ChordSums::kFlesh] += ovmm;
                                s[ChordSums::kFleshInverse] += share;
                            }
                            break;
                        case State::Opaque:
                            s[ChordSums::kOpaque] += ovmm;
                            occluders.Add(run.material, ovmm);
                            break;
                        case State::Air:
                            if (closed)
                            {
                                s[ChordSums::kAir] += ovmm;
                                s[ChordSums::kAirInverse] += share;
                                s[ChordSums::kAirSquare] += ovmm * lmm;
                            }
                            else
                            {
                                s[ChordSums::kOpen] += ovmm;
                                s[ChordSums::kOpenInverse] += share;
                                s[ChordSums::kOpenSquare] += ovmm * lmm;
                            }
                            // the walls that close it are the voxel's walls too
                            if ((r > 0) && (runs[r - 1].state == State::Member))
                                members.Add(runs[r - 1].material, 0.5 * ovmm);
                            if ((r + 1 < runs.size()) && (runs[r + 1].state == State::Member))
                                members.Add(runs[r + 1].material, 0.5 * ovmm);
                            break;
                    }
                }
                // each lit crossing's light, through its member and on to the next face across closed air
                for (const Onward& o : onward)
                {
                    double b0, b1;
                    Slab(o.at, o.dir, boxLo, boxHi, b0, b1);
                    const double inset = 1e-5 * step, edge = std::max(0.0, b1);
                    double reach = 2.0 * step, leftAt = -1.0, arrive = -1.0, before = 0.0;
                    int hit = -1;
                    for (;;)
                    {
                        const double w1 = std::min(edge, reach);
                        tracer.Trace(o.at + o.dir * inset, o.dir, 0.0, w1, sliver);
                        const std::vector<Run>& ahead = tracer.runs;
                        std::size_t k = 0;
                        while ((k < ahead.size()) && (ahead[k].state == State::Member))
                            k++;
                        bool known = true;
                        if (k == ahead.size())
                            known = false; // still in the member at the window's end
                        else if (ahead[k].state == State::Opaque)
                        {
                            // straight onto an occluder: the light meets it where it leaves the member
                            leftAt = arrive = ahead[k].a;
                            before = 0.0;
                            hit = ahead[k].material;
                        }
                        else if (!ahead[k].openB)
                        {
                            leftAt = ahead[k].a;
                            arrive = ahead[k].b;
                            before = std::min(0.25 * step, 0.5 * (ahead[k].b - ahead[k].a));
                            hit = ((k + 1 < ahead.size()) && (ahead[k + 1].state == State::Opaque)) ? ahead[k + 1].material : -1;
                        }
                        else
                            known = false; // air open to the window's end
                        if (known || (w1 >= edge))
                            break;
                        reach *= 4.0;
                    }
                    if (arrive < 0.0)
                        continue; // into open air, or the member runs to the domain's edge: none of it is carried
                    const auto voxelOf = [&](const Vector3d& q) -> std::uint32_t
                    {
                        int cell[3];
                        for (int a = 0; a < 3; a++)
                        {
                            const double u = std::floor((q[a] - grid->lower[a]) / step);
                            if (!((u >= 0.0) && (u < grid->size[a])))
                                return std::uint32_t(-1);
                            cell[a] = int(u);
                        }
                        return std::uint32_t(grid->Index(cell[0], cell[1], cell[2]));
                    };
                    const Vector3d start = o.at + o.dir * inset;
                    const Vector3d places[2] = { start + o.dir * (arrive - before), start + o.dir * leftAt };
                    Moved m{ voxelOf(places[0]), voxelOf(places[1]), o.from, { o.light[0], o.light[1], o.light[2] },
                             std::int16_t(hit), 0 };
                    // whether each place lies on its voxel centre's side of every occluder: a voxel a thin wall
                    // crosses has its centre on one side only, and the flood below follows centres
                    const std::uint32_t at[2] = { m.to, m.alt };
                    for (int e = 0; e < 2; e++)
                    {
                        if (at[e] >= count)
                            continue;
                        const int ci = int(at[e] % nx), cj = int((at[e] / nx) % ny), ck = int(at[e] / (std::size_t(nx) * ny));
                        const Vector3d toCentre = centreOf(ci, cj, ck) - places[e];
                        const double length = toCentre.length();
                        bool clear = true;
                        if (length > sliver)
                        {
                            tracer.Trace(places[e], toCentre / length, 0.0, length, sliver);
                            for (const Run& run : tracer.runs)
                                clear = clear && (run.state != State::Opaque);
                        }
                        if (clear)
                            m.reaches |= std::uint8_t(1u << e);
                    }
                    // this voxel's records are the row's last; one with the same places takes the light
                    std::vector<Moved>& list = moved[row];
                    bool merged = false;
                    for (std::size_t q = list.size(); (q > 0) && (list[q - 1].from == m.from) && !merged; q--)
                    {
                        Moved& e = list[q - 1];
                        if ((e.to == m.to) && (e.alt == m.alt) && (e.hit == m.hit) && (e.reaches == m.reaches))
                        {
                            for (int c = 0; c < kChannels; c++)
                                e.light[c] += m.light[c];
                            merged = true;
                        }
                    }
                    if (!merged)
                        list.push_back(m);
                }
                onward.clear();
            }
            for (int q = 0; q < ChordSums::kCount; q++)
                sums[v][q] = float(s[q]);
            for (int c = 0; lit && (c < kChannels); c++)
                entering[c][v] = float(light[c]);
            memberOf[v] = std::int16_t(members.Top());
            occluderOf[v] = std::int16_t(occluders.Top());
        }
        if (progress != nullptr)
            progress->Advance();
    });

    // a voxel mostly inside occluders is one; the rest of the domain is medium
    for (std::size_t v = 0; v < count; v++)
        if ((grid->kind[v] == ScatteringVoxel::Medium) && (sums[v][ChordSums::kLength] > 0.0f) && (sums[v][ChordSums::kOpaque] > 0.5f * sums[v][ChordSums::kLength]) &&
            (occluderOf[v] >= 0))
            grid->kind[v] = ScatteringVoxel::Opaque;

    // What light cannot reach is opaque too: the hollow inside a closed occluder (a shell core) is reached only through
    // its walls, which a wall thinner than a voxel would let the averaged medium leak through. Each medium voxel's centre
    // is linked to its face neighbours' unless the segment between them meets an occluder (or starts inside one); medium
    // that no chain of links joins to where crossing light is placed, or to the domain's edge, is closed off and becomes the occluder it lies in.
    tracers.clear();
    std::size_t closedOff = 0;
    double floodBytes = 0.0;
    std::vector<std::uint8_t> links; // bit a: a medium voxel's centre is linked to its neighbour's along +axis a
    int commonWall = -1;             // the occluder material most voxels saw
    // an unlinked pair's wall: the occluder material met first from each end of the segment between their centres
    struct FaceWall final
    {
        std::uint32_t lower;
        std::uint8_t axis;
        std::int16_t fromLower, fromUpper;
    };
    std::vector<std::vector<FaceWall>> rowWalls;
    if (lit && (grid->occluders > 0))
    {
        // the segments need only the occluders
        std::vector<Candidate> walls;
        for (const Candidate& c : candidates)
            if (c.role == Role::Occluder)
                walls.push_back(c);
        Bins wallBins;
        wallBins.Build(walls, boxLo, boxHi);
        std::vector<std::unique_ptr<Tracer>> wallTracers(threads);
        links.assign(count, 0);
        rowWalls.assign(std::size_t(ny) * nz, std::vector<FaceWall>());
        For(std::size_t(ny) * nz, [&](std::size_t row, std::size_t worker)
        {
            if (!wallTracers[worker])
                wallTracers[worker].reset(new Tracer(walls, wallBins, Thread(worker)));
            Tracer& tracer = *wallTracers[worker];
            const int j = int(row % ny), k = int(row / ny);
            for (int i = 0; i < nx; i++)
            {
                const std::size_t v = grid->Index(i, j, k);
                if (grid->kind[v] != ScatteringVoxel::Medium)
                    continue;
                const int at[3] = { i, j, k };
                for (int a = 0; a < 3; a++)
                {
                    if (at[a] + 1 >= grid->size[a])
                        continue;
                    const std::size_t u = v + ((a == 0) ? 1 : ((a == 1) ? std::size_t(nx) : std::size_t(nx) * ny));
                    if (grid->kind[u] != ScatteringVoxel::Medium)
                        continue;
                    Vector3d d(0.0, 0.0, 0.0);
                    d[a] = 1.0;
                    tracer.Trace(centreOf(i, j, k), d, 0.0, step, sliver);
                    std::int16_t first = -1, last = -1;
                    for (const Run& run : tracer.runs)
                        if (run.state == State::Opaque)
                        {
                            if (first < 0)
                                first = std::int16_t(run.material);
                            last = std::int16_t(run.material);
                        }
                    if (first < 0)
                        links[v] |= std::uint8_t(1u << a);
                    else
                        rowWalls[row].push_back(FaceWall{ std::uint32_t(v), std::uint8_t(a), first, last });
                }
            }
        });
        std::vector<std::uint8_t> reached(count, 0);
        std::vector<std::uint32_t> queue;
        const auto seed = [&](std::size_t v)
        {
            if ((v < count) && !reached[v] && (grid->kind[v] == ScatteringVoxel::Medium))
            {
                reached[v] = 1;
                queue.push_back(std::uint32_t(v));
            }
        };
        // where the light crossing members is placed (the voxel the solve will use: where it meets the face if that is
        // medium, else where it left the member), when the place is on its centre's side of the walls; the light is
        // placed in that voxel all the same, and if the flood does not reach it, goes to the other or is not carried
        for (const std::vector<Moved>& list : moved)
            for (const Moved& m : list)
            {
                const bool first = (m.to < count) && (grid->kind[m.to] == ScatteringVoxel::Medium);
                if (m.reaches & (first ? 1u : 2u))
                    seed(first ? m.to : m.alt);
            }
        // medium open to the domain's edge (the grid's faces, or outside voxels) is open air, never closed off
        for (std::size_t v = 0; v < count; v++)
        {
            if (grid->kind[v] != ScatteringVoxel::Medium)
                continue;
            const int at[3] = { int(v % nx), int((v / nx) % ny), int(v / (std::size_t(nx) * ny)) };
            const std::size_t strides[3] = { 1, std::size_t(nx), std::size_t(nx) * ny };
            bool open = false;
            for (int a = 0; (a < 3) && !open; a++)
                open = (at[a] == 0) || (at[a] + 1 == grid->size[a]) || (grid->kind[v - strides[a]] == ScatteringVoxel::Outside) ||
                       (grid->kind[v + strides[a]] == ScatteringVoxel::Outside);
            if (open)
                seed(v);
        }
        const std::size_t strides[3] = { 1, std::size_t(nx), std::size_t(nx) * ny };
        for (std::size_t head = 0; head < queue.size(); head++)
        {
            const std::size_t v = queue[head];
            const int at[3] = { int(v % nx), int((v / nx) % ny), int(v / (std::size_t(nx) * ny)) };
            for (int a = 0; a < 3; a++)
            {
                // up along a through this voxel's link, down through the neighbour's
                if ((at[a] + 1 < grid->size[a]) && (links[v] & (1u << a)) && !reached[v + strides[a]])
                {
                    reached[v + strides[a]] = 1;
                    queue.push_back(std::uint32_t(v + strides[a]));
                }
                if ((at[a] > 0) && (links[v - strides[a]] & (1u << a)) && !reached[v - strides[a]])
                {
                    reached[v - strides[a]] = 1;
                    queue.push_back(std::uint32_t(v - strides[a]));
                }
            }
        }
        floodBytes = double(count) * 2.0 + double(queue.capacity()) * sizeof(std::uint32_t);
        // the occluder material most voxels saw, for closed-off voxels that saw none
        std::vector<std::size_t> seen(materials.size(), 0);
        for (std::size_t v = 0; v < count; v++)
            if (occluderOf[v] >= 0)
                seen[occluderOf[v]]++;
        const std::size_t common = std::size_t(std::max_element(seen.begin(), seen.end()) - seen.begin());
        if (seen[common] > 0)
            commonWall = int(common);
        if (!queue.empty() && (seen[common] > 0))
        {
            const std::vector<std::int16_t> observed(occluderOf);
            for (std::size_t v = 0; v < count; v++)
                if ((grid->kind[v] == ScatteringVoxel::Medium) && !reached[v])
                {
                    grid->kind[v] = ScatteringVoxel::Opaque;
                    // its own occluder, else its neighbours' most seen (the wall it is closed off by), else the field's
                    if (occluderOf[v] < 0)
                    {
                        const int i = int(v % nx), j = int((v / nx) % ny), k = int(v / (std::size_t(nx) * ny));
                        Votes near;
                        for (int c = -1; c <= 1; c++)
                            for (int b = -1; b <= 1; b++)
                                for (int a = -1; a <= 1; a++)
                                {
                                    const int x = i + a, y = j + b, z = k + c;
                                    if ((x >= 0) && (y >= 0) && (z >= 0) && (x < nx) && (y < ny) && (z < nz) &&
                                        (observed[grid->Index(x, y, z)] >= 0))
                                        near.Add(std::uint16_t(observed[grid->Index(x, y, z)]), 1.0);
                                }
                        occluderOf[v] = std::int16_t((near.Top() >= 0) ? near.Top() : int(common));
                    }
                    // pooled into its medium neighbours' measurements as opaque, not as the hollow's air
                    const float length = sums[v][ChordSums::kLength];
                    sums[v] = ChordSums();
                    sums[v][ChordSums::kLength] = length;
                    sums[v][ChordSums::kOpaque] = length;
                    memberOf[v] = -1;
                    closedOff++;
                }
        }
    }

    // A wall thinner than a voxel between two reached medium voxels (a thin core both sides of which are lit) is kept in
    // the solve: their shared face is blocked, and each side meets it as that wall's occluder face.
    std::vector<std::uint8_t> blocked;
    std::vector<FaceWall> faceWalls; // the blocked faces' walls, ordered by (lower voxel, axis)
    std::size_t blockedFaces = 0;
    if (!links.empty())
    {
        blocked.assign(count, 0);
        const std::size_t strides[3] = { 1, std::size_t(nx), std::size_t(nx) * ny };
        for (std::size_t v = 0; v < count; v++)
        {
            if (grid->kind[v] != ScatteringVoxel::Medium)
                continue;
            const int at[3] = { int(v % nx), int((v / nx) % ny), int(v / (std::size_t(nx) * ny)) };
            for (int a = 0; a < 3; a++)
                if ((at[a] + 1 < grid->size[a]) && (grid->kind[v + strides[a]] == ScatteringVoxel::Medium) && !(links[v] & (1u << a)))
                {
                    blocked[v] |= std::uint8_t(1u << a);
                    blockedFaces++;
                }
        }
        if (blockedFaces == 0)
        {
            blocked.clear();
            blocked.shrink_to_fit();
        }
        else
            for (const std::vector<FaceWall>& row : rowWalls)
                for (const FaceWall& f : row)
                    if ((blocked[f.lower] >> f.axis) & 1u)
                        faceWalls.push_back(f);
        links.clear();
        links.shrink_to_fit();
        rowWalls.clear();
        rowWalls.shrink_to_fit();
    }

    // each member material's mean member chord over the voxels it rules, for voxels that measured none
    for (std::size_t v = 0; v < count; v++)
        if ((memberOf[v] >= 0) && (grid->kind[v] != ScatteringVoxel::Outside))
        {
            materials[memberOf[v]].flesh += sums[v][ChordSums::kFlesh];
            materials[memberOf[v]].fleshInverse += sums[v][ChordSums::kFleshInverse];
        }

    // the field as a whole: every medium voxel's own lines, for the statistics
    ChordSums total;
    {
        double t[ChordSums::kCount] = {};
        for (std::size_t v = 0; v < count; v++)
            if (grid->kind[v] == ScatteringVoxel::Medium)
                for (int q = 0; q < ChordSums::kCount; q++)
                    t[q] += sums[v][q];
        for (int q = 0; q < ChordSums::kCount; q++)
            total[q] = float(t[q]);
    }

    const std::string& dump = scene->scatteringFieldDump;
    std::vector<ChordSums> raw;
    if (!dump.empty() && (set == 0))
        raw = sums;

    // pool each voxel's sums with its 26 neighbours': a voxel's few lines are a noisy measure of a structure about
    // as large as it, and the pool is three voxels across
    {
        const auto pass = [&](int axis)
        {
            const int n = grid->size[axis];
            const int other1 = (axis == 0) ? 1 : 0, other2 = (axis == 2) ? 1 : 2;
            const std::size_t stride = (axis == 0) ? 1 : ((axis == 1) ? std::size_t(nx) : std::size_t(nx) * ny);
            For(std::size_t(grid->size[other1]) * grid->size[other2], [&](std::size_t line, std::size_t)
            {
                int index[3];
                index[axis] = 0;
                index[other1] = int(line % grid->size[other1]);
                index[other2] = int(line / grid->size[other1]);
                const std::size_t base = grid->Index(index[0], index[1], index[2]);
                std::vector<ChordSums> buffer(n);
                for (int t = 0; t < n; t++)
                    buffer[t] = sums[base + t * stride];
                for (int t = 0; t < n; t++)
                {
                    ChordSums& out = sums[base + t * stride];
                    for (int q = 0; q < ChordSums::kCount; q++)
                    {
                        double total = buffer[t][q];
                        if (t > 0)
                            total += buffer[t - 1][q];
                        if (t + 1 < n)
                            total += buffer[t + 1][q];
                        out[q] = float(total);
                    }
                }
            });
        };
        pass(0);
        pass(1);
        pass(2);
    }

    // the material of a medium voxel that saw none: its neighbours' most common, else the field's
    std::vector<std::size_t> ruled(materials.size(), 0);
    for (std::size_t v = 0; v < count; v++)
        if (memberOf[v] >= 0)
            ruled[memberOf[v]]++;
    int fieldMaterial = -1;
    for (std::size_t m = 0; m < materials.size(); m++)
        if ((materials[m].role == Role::Member) && ((fieldMaterial < 0) || (ruled[m] > ruled[fieldMaterial])))
            fieldMaterial = int(m);
    std::vector<std::int16_t> materialOf(count, -1);
    std::vector<std::uint8_t> guessed(count, 0);
    for (int k = 0; k < nz; k++)
        for (int j = 0; j < ny; j++)
            for (int i = 0; i < nx; i++)
            {
                const std::size_t v = grid->Index(i, j, k);
                if (grid->kind[v] != ScatteringVoxel::Medium)
                    continue;
                int m = memberOf[v];
                if (m < 0)
                {
                    Votes near;
                    for (int c = -1; c <= 1; c++)
                        for (int b = -1; b <= 1; b++)
                            for (int a = -1; a <= 1; a++)
                            {
                                const int x = i + a, y = j + b, z = k + c;
                                if ((x < 0) || (y < 0) || (z < 0) || (x >= nx) || (y >= ny) || (z >= nz))
                                    continue;
                                const int n = memberOf[grid->Index(x, y, z)];
                                if (n >= 0)
                                    near.Add(std::uint16_t(n), 1.0);
                            }
                    m = near.Top();
                    if (m < 0)
                    {
                        // no member in reach: the field's material, unless its walls are occluders
                        m = fieldMaterial;
                        guessed[v] = 1;
                    }
                }
                materialOf[v] = std::int16_t(m);
            }

    // the walls each voxel's thickness reads, walked once per node of each flesh's table, in parallel
    const auto thicknessOf = [&](std::size_t v, const Material& m)
    {
        const Structure s = scattering::Measure(sums[v]);
        if (s.fleshChord > 0.0)
            return 0.5 * s.fleshChord;
        if (m.fleshInverse > 0.0)
            return 0.5 * m.flesh / m.fleshInverse;
        return 0.25 * grid->stepMM;
    };
    {
        std::vector<std::pair<WallTable*, int>> todo;
        std::vector<int> nodes;
        for (std::size_t v = 0; v < count; v++)
        {
            if ((grid->kind[v] != ScatteringVoxel::Medium) || (materialOf[v] < 0))
                continue;
            Material& m = materials[materialOf[v]];
            const double t = thicknessOf(v, m);
            for (int c = 0; c < kChannels; c++)
                if (WallTable* table = wallOf(m, c))
                {
                    nodes.clear();
                    table->Need(t, nodes);
                    for (int node : nodes)
                        todo.emplace_back(table, node);
                }
        }
        For(todo.size(), [&](std::size_t index, std::size_t) { todo[index].first->Walk(todo[index].second); });
    }

    // the averaged medium of each voxel
    for (int c = 0; c < kChannels; c++)
    {
        grid->D[c].assign(count, 0.0f);
        grid->sigmaA[c].assign(count, 0.0f);
    }
    const double scale2 = field.reachScale * field.reachScale;
    For(std::size_t(ny) * nz, [&](std::size_t row, std::size_t)
    {
        const int j = int(row % ny), k = int(row / ny);
        for (int i = 0; i < nx; i++)
        {
            const std::size_t v = grid->Index(i, j, k);
            if (grid->kind[v] == ScatteringVoxel::Opaque)
            {
                const Material& o = materials[occluderOf[v]];
                for (int c = 0; c < kChannels; c++)
                    grid->sigmaA[c][v] = float(o.reflectance[c]);
                continue;
            }
            if (grid->kind[v] != ScatteringVoxel::Medium)
                continue;
            const Structure s = scattering::Measure(sums[v]);
            const Material* m = (materialOf[v] >= 0) ? &materials[materialOf[v]] : nullptr;
            // air closed only by occluders: their faces are the walls
            const Material* walls = (guessed[v] && (occluderOf[v] >= 0)) ? &materials[occluderOf[v]] : nullptr;
            for (int c = 0; c < kChannels; c++)
            {
                Medium medium;
                if (walls != nullptr)
                    medium = s.closed ? scattering::Average(s.m1, s.m2, scattering::OpaqueWall(walls->reflectance[c]), 0.0, field.reachScale)
                                      : scattering::FreeFlight(s.m1, s.m2);
                else if ((m == nullptr) || ((sums[v][ChordSums::kSolid] <= 0.0f) && !s.closed) || guessed[v])
                    medium = scattering::FreeFlight(s.m1, s.m2);
                else if (!(s.m1 > 0.0))
                {
                    // flesh with no air: the flesh's own diffusion, or a channel that carries no light inside
                    if (m->translucency[c] > 0.0)
                        medium = scattering::Flesh(m->sigmaS[c], m->sigmaA[c], field.reachScale);
                    else
                    {
                        medium.D = 1e-3 * grid->stepMM;
                        medium.sigmaA = 1.0 / grid->stepMM / scale2;
                    }
                }
                else
                {
                    const double t = thicknessOf(v, *m);
                    const WallTable* table = wallOf(*m, c);
                    const WallResponse wall = table ? table->At(t) : scattering::OpaqueWall(m->reflectance[c]);
                    medium = scattering::Average(s.m1, s.m2, wall, t, field.reachScale);
                }
                if (!(medium.D > 0.0) || !std::isfinite(medium.D))
                    medium.D = grid->stepMM / 3.0;
                // an overflow (a tiny reach_scale) saturates below; only a meaningless value loses its absorption
                if (!(medium.sigmaA >= 0.0))
                    medium.sigmaA = 0.0;
                grid->D[c][v] = float(std::min(medium.D, 1e30));
                grid->sigmaA[c][v] = float(std::min(medium.sigmaA, 1e30));
            }
        }
    });
    for (std::size_t v = 0; v < count; v++)
    {
        grid->mediumVoxels += (grid->kind[v] == ScatteringVoxel::Medium);
        grid->opaqueVoxels += (grid->kind[v] == ScatteringVoxel::Opaque);
    }

    const Structure whole = scattering::Measure(total);
    grid->buildPeakBytes = double(grid->Bytes()) + double(count) * (sizeof(ChordSums) * (raw.empty() ? 1 : 2) + 3 * sizeof(std::int16_t) +
                                                                    (lit ? kChannels * sizeof(float) : 0)) +
                           double(bins.first.capacity() + bins.items.capacity()) * sizeof(std::uint32_t);
    // the closed-off flood ran before the raw copy was taken
    grid->buildPeakBytes = std::max(grid->buildPeakBytes, grid->buildPeakBytes - (raw.empty() ? 0.0 : double(count) * sizeof(ChordSums)) + floodBytes) + double(blocked.capacity()) + double(faceWalls.capacity()) * sizeof(FaceWall);
    char line[512];
    std::snprintf(line, sizeof(line), "Scattering field %s: %dx%dx%d voxels of %.3g mm, %lu medium, %lu opaque (%lu closed off by occluders), %lu faces walled; %lu members "
                  "(%lu materials), %lu occluders, %lu sources; %.1f MiB (%.1f MiB while built)",
                  field.name.empty() ? field.where.c_str() : ("\"" + field.name + "\"").c_str(), nx, ny, nz, grid->stepMM,
                  (unsigned long)grid->mediumVoxels, (unsigned long)grid->opaqueVoxels, (unsigned long)closedOff, (unsigned long)blockedFaces, (unsigned long)grid->members,
                  (unsigned long)materials.size(), (unsigned long)grid->occluders, (unsigned long)grid->sources,
                  grid->Bytes() / 1048576.0, grid->buildPeakBytes / 1048576.0);
    Note(line);
    if (fieldMaterial >= 0)
    {
        const Material& m = materials[fieldMaterial];
        const double t = (whole.fleshChord > 0.0) ? 0.5 * whole.fleshChord : 0.25 * grid->stepMM;
        double reach[kChannels];
        for (int c = 0; c < kChannels; c++)
        {
            const WallResponse wall = (m.translucency[c] > 0.0) ? scattering::WalkWall(m.sigmaS[c], m.sigmaA[c], m.eta, t, WallTable::kPhotons, 1)
                                                                : scattering::OpaqueWall(m.reflectance[c]);
            reach[c] = scattering::Average(whole.m1, whole.m2, wall, t, field.reachScale).Reach();
        }
        std::snprintf(line, sizeof(line), "Scattering field %s: member fraction %.3f, faces %.3g/mm, air chord %.3g mm (rms %.3g), "
                      "member chord %.3g mm; reach %.3g, %.3g, %.3g mm%s",
                      field.name.empty() ? field.where.c_str() : ("\"" + field.name + "\"").c_str(), whole.f, whole.surface,
                      whole.m1, std::sqrt(whole.m2), whole.fleshChord, reach[0], reach[1], reach[2],
                      (field.reachScale != 1.0) ? (" at reach_scale " + std::to_string(field.reachScale) + ", an exaggeration").c_str() : "");
        Note(line);
    }

    if (!raw.empty())
    {
        const std::string base = dump + "/field-" + std::to_string(fieldIndex);
        if (FILE* probe = std::fopen((base + ".json").c_str(), "w"))
            std::fclose(probe);
        else
            Warn(label + ": cannot write its grid to " + base + ".json (Scattering_Field_Dump); nothing is dumped.");
        if (FILE* f = std::fopen((base + ".json").c_str(), "w"))
        {
            std::fprintf(f, "{\"name\": \"%s\", \"size\": [%d, %d, %d], \"lower\": [%.17g, %.17g, %.17g], \"step\": %.17g, "
                         "\"step_mm\": %.17g, \"mm_per_unit\": %.17g, \"samples\": %d, \"reach_scale\": %.17g, \"materials\": [",
                         field.name.c_str(), nx, ny, nz, grid->lower[0], grid->lower[1], grid->lower[2], step, grid->stepMM, mm,
                         field.samples, field.reachScale);
            for (std::size_t m = 0; m < materials.size(); m++)
            {
                const Material& x = materials[m];
                std::fprintf(f, "%s{\"member\": %s, \"objects\": %lu, \"eta\": %.17g, \"reflectance\": [%.17g, %.17g, %.17g], "
                             "\"translucency\": [%.17g, %.17g, %.17g], \"sigma_s\": [%.17g, %.17g, %.17g], \"sigma_a\": [%.17g, %.17g, %.17g]}",
                             m ? ", " : "", (x.role == Role::Member) ? "true" : "false", (unsigned long)x.objects, x.eta,
                             x.reflectance[0], x.reflectance[1], x.reflectance[2], x.translucency[0], x.translucency[1], x.translucency[2],
                             x.sigmaS[0], x.sigmaS[1], x.sigmaS[2], x.sigmaA[0], x.sigmaA[1], x.sigmaA[2]);
            }
            std::fprintf(f, "], \"arrays\": [\"sums f32 x12\", \"kind u8\", \"material i16\", \"D f32 x3\", \"sigma_a f32 x3\"]}\n");
            std::fclose(f);
        }
        if (FILE* f = std::fopen((base + ".bin").c_str(), "wb"))
        {
            std::fwrite(raw.data(), sizeof(ChordSums), count, f);
            std::fwrite(grid->kind.data(), sizeof(ScatteringVoxel), count, f);
            std::fwrite(materialOf.data(), sizeof(std::int16_t), count, f);
            for (int c = 0; c < kChannels; c++)
                std::fwrite(grid->D[c].data(), sizeof(float), count, f);
            for (int c = 0; c < kChannels; c++)
                std::fwrite(grid->sigmaA[c].data(), sizeof(float), count, f);
            std::fclose(f);
        }
        // walled faces: per voxel, bit a blocks its face toward +axis a (written only when some face is walled)
        std::remove((base + ".walls").c_str());
        if (!blocked.empty())
            if (FILE* f = std::fopen((base + ".walls").c_str(), "wb"))
            {
                std::fwrite(blocked.data(), 1, count, f);
                std::fclose(f);
            }
    }
    // sources: the light entering members' faces from air that crosses their walls, 2 (sum of w E) / (samples h) per
    // volume as faces are 2 (sum of w) / (samples h); why: tools/scattering-field/README.md#sources
    const double perVolume = 2.0 / (double(field.samples) * grid->stepMM);
    const double voxelVolume = grid->stepMM * grid->stepMM * grid->stepMM;
    const std::string base = raw.empty() ? std::string() : dump + "/field-" + std::to_string(fieldIndex);
    std::vector<double> given;
    if (!raw.empty())
        if (FILE* f = std::fopen((base + ".q").c_str(), "rb"))
        {
            given.resize(count * kChannels);
            if (std::fread(given.data(), sizeof(double), given.size(), f) != given.size())
                given.clear();
            std::fclose(f);
        }
    const auto crossing = [&](std::size_t v, int c)
    {
        if ((grid->kind[v] != ScatteringVoxel::Medium) || (materialOf[v] < 0))
            return 0.0;
        const Material& m = materials[materialOf[v]];
        const WallTable* table = wallOf(m, c);
        if (table == nullptr)
            return 0.0;
        const WallResponse wall = table->At(thicknessOf(v, m));
        return (wall.specular < 1.0) ? wall.transmitted / (1.0 - wall.specular) : 0.0;
    };
    // light meeting an occluder first is reflected by it before it spreads: the rest its face absorbs, never carried
    const auto firstReflected = [&](const Moved& m, int c)
    {
        return (m.hit >= 0) ? materials[m.hit].reflectance[c] : 1.0;
    };
    std::vector<double> Q;
    const auto medium = [&](std::uint32_t v) { return (v < count) && (grid->kind[v] == ScatteringVoxel::Medium); };
    // where a share is placed: the voxel where it meets the face if that is medium and its centre lies on the share's side
    // of every occluder, else the one where it left the member on the same terms, else nowhere (not carried)
    const auto destination = [&](const Moved& m) -> std::size_t
    {
        if (medium(m.to) && (m.reaches & 1u))
            return m.to;
        if (medium(m.alt) && (m.reaches & 2u))
            return m.alt;
        return count;
    };
    for (int c = 0; c < kChannels; c++)
    {
        double in = 0.0, carried = 0.0;
        for (std::size_t v = 0; lit && (v < count); v++)
            if (grid->kind[v] == ScatteringVoxel::Medium)
                in += double(entering[c][v]) * perVolume;
        for (const std::vector<Moved>& list : moved)
            for (const Moved& m : list)
            {
                const double share = double(m.light[c]) * perVolume * crossing(m.from, c) * firstReflected(m, c);
                if ((share > 0.0) && (destination(m) < count))
                    carried += share;
            }
        grid->entering[c] = in * voxelVolume;
        grid->carried[c] = carried * voxelVolume;
    }
    if ((field.model == ScatteringModel::Ordinates) && (grid->members > 0))
        Warn(label + ": model ordinates (thin sheets) does not carry light in this build; the field gives off none.");
    const bool sourced = !given.empty() || (grid->carried[0] > 0.0) || (grid->carried[1] > 0.0) || (grid->carried[2] > 0.0);
    double solveBytes = 0.0;
    std::string ledgers;
    FILE* sourceFile = (!raw.empty() && sourced) ? std::fopen((base + ".src").c_str(), "wb") : nullptr;
    FILE* phiFile = (!raw.empty() && sourced) ? std::fopen((base + ".phi").c_str(), "wb") : nullptr;
    if (sourced)
    {
        scattering::DiffusionSystem system;
        Q.resize(count);
        for (int c = 0; c < kChannels; c++)
        {
            if (!given.empty())
            {
                std::copy(given.begin() + c * count, given.begin() + (c + 1) * count, Q.begin());
                for (std::size_t v = 0; v < count; v++)
                    if ((Q[v] != 0.0) && (grid->kind[v] != ScatteringVoxel::Medium))
                    {
                        Warn(label + ": a given source lies in a voxel that is not medium; the solve leaves it out.");
                        break;
                    }
            }
            else
            {
                // each face's crossing share where its line leaves the member, in the medium voxel there (else the face's)
                std::fill(Q.begin(), Q.end(), 0.0);
                for (const std::vector<Moved>& list : moved)
                    for (const Moved& m : list)
                    {
                        const double share = double(m.light[c]) * perVolume * crossing(m.from, c) * firstReflected(m, c);
                        const std::size_t at = destination(m);
                        if ((share > 0.0) && (at < count))
                            Q[at] += share;
                    }
            }
            // a walled face's albedo toward each side: the wall's material met from that side's centre
            const scattering::DiffusionSystem::WallAlbedo wall = [&](std::size_t lower, int axis, bool fromLower)
            {
                const auto at = std::lower_bound(faceWalls.begin(), faceWalls.end(), std::make_pair(lower, axis),
                                                 [](const FaceWall& f, const std::pair<std::size_t, int>& key)
                                                 { return (f.lower < key.first) || ((f.lower == key.first) && (f.axis < key.second)); });
                int o = commonWall;
                if ((at != faceWalls.end()) && (at->lower == lower) && (at->axis == axis))
                    o = fromLower ? at->fromLower : at->fromUpper;
                return (o >= 0) ? materials[o].reflectance[c] : 0.0;
            };
            const auto start = std::chrono::steady_clock::now();
            const scattering::Ledger ledger = Solve(*grid, c, Q.data(), system, blocked.empty() ? nullptr : blocked.data(),
                                                    blocked.empty() ? nullptr : &wall);
            solveBytes = std::max(solveBytes, double(system.Bytes() + Q.capacity() * sizeof(double)));
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            grid->phi[c].resize(count);
            const std::vector<double>& phi = system.Phi();
            for (std::size_t v = 0; v < count; v++)
                grid->phi[c][v] = float(phi[v]);
            if (sourceFile != nullptr)
                std::fwrite(Q.data(), sizeof(double), count, sourceFile);
            if (phiFile != nullptr)
                std::fwrite(phi.data(), sizeof(double), count, phiFile);
            char text[512];
            std::snprintf(text, sizeof(text), "%s{\"source\": %.17g, \"absorbed\": %.17g, \"leaked\": %.17g, \"occluded\": %.17g, "
                          "\"trapped\": %.17g, \"imbalance\": %.17g, \"iterations\": %d, \"residual\": %.17g, \"converged\": %s, "
                          "\"seconds\": %.6g, \"bytes\": %lu, \"entering\": %.17g, \"carried\": %.17g}", c ? ", " : "", ledger.source,
                          ledger.absorbed, ledger.leaked, ledger.occluded, ledger.trapped, ledger.Imbalance(), ledger.iterations,
                          ledger.residual, ledger.converged ? "true" : "false", seconds, (unsigned long)system.Bytes(),
                          grid->entering[c], grid->carried[c]);
            ledgers += text;
            std::snprintf(text, sizeof(text), "Scattering field %s: channel %d: %.4g entering members' faces, %.4g carried into "
                          "the field; solved in %d iterations (%.3gs, %.1f MiB), %.3g absorbed, %.3g out of its domain, %.3g into "
                          "occluders, imbalance %.2g", field.name.empty() ? field.where.c_str() : ("\"" + field.name + "\"").c_str(),
                          c, grid->entering[c], grid->carried[c], ledger.iterations, seconds, system.Bytes() / 1048576.0,
                          ledger.absorbed, ledger.leaked, ledger.occluded, ledger.Imbalance());
            Note(text);
            if (!ledger.converged)
                Warn(label + ": the diffusion solve of channel " + std::to_string(c) + " stopped at relative residual " +
                     std::to_string(ledger.residual) + " without converging.");
            if (ledger.trapped > 0.0)
                Warn(label + ": light is given off inside a region that neither absorbs nor lets light out; it is left out.");
        }
    }
    else if (grid->members > 0)
        Note("Scattering field " + (field.name.empty() ? field.where : "\"" + field.name + "\"") +
             (((grid->entering[0] > 0.0) || (grid->entering[1] > 0.0) || (grid->entering[2] > 0.0))
                  ? ": no light that crosses a member meets another face across closed air, so it gives off none."
                  : ": no light enters its members' faces, so it gives off none."));
    if (sourceFile != nullptr)
        std::fclose(sourceFile);
    if (phiFile != nullptr)
        std::fclose(phiFile);
    if (!raw.empty() && sourced)
        if (FILE* f = std::fopen((base + ".ledger.json").c_str(), "w"))
        {
            std::fprintf(f, "[%s]\n", ledgers.c_str());
            std::fclose(f);
        }
    // every part of every member, as a hit on it names it
    {
        const std::function<void(ConstObjectPtr)> add = [&](ConstObjectPtr object)
        {
            grid->parts.insert(object);
            if (object->Type & IS_COMPOUND_OBJECT)
                for (ObjectPtr child : static_cast<const CSG*>(object)->children)
                    add(child);
        };
        for (const Candidate& c : candidates)
            if (c.role == Role::Member)
                add(c.object);
    }
    // the check tool's probes: points and normals in, the field's exitance there out
    if (!raw.empty() && grid->Lit())
        if (FILE* f = std::fopen((base + ".probe").c_str(), "rb"))
        {
            std::vector<double> probes;
            double record[6];
            while (std::fread(record, sizeof(double), 6, f) == 6)
                probes.insert(probes.end(), record, record + 6);
            std::fclose(f);
            if (FILE* o = std::fopen((base + ".exit").c_str(), "wb"))
            {
                for (std::size_t at = 0; at < probes.size(); at += 6)
                {
                    double light[kChannels] = { -1.0, -1.0, -1.0 };
                    grid->Exitance(Vector3d(probes[at], probes[at + 1], probes[at + 2]),
                                   Vector3d(probes[at + 3], probes[at + 4], probes[at + 5]), light);
                    std::fwrite(light, sizeof(double), kChannels, o);
                }
                std::fclose(o);
            }
        }
    // a field no light enters gives off none: only its statistics stay
    if (!grid->Lit())
    {
        std::vector<ScatteringVoxel>().swap(grid->kind);
        for (int c = 0; c < kChannels; c++)
        {
            std::vector<float>().swap(grid->D[c]);
            std::vector<float>().swap(grid->sigmaA[c]);
        }
    }
    {
        double enteringBytes = lit ? double(count) * kChannels * sizeof(float) : 0.0;
        for (const std::vector<Moved>& list : moved)
            enteringBytes += double(list.capacity()) * sizeof(Moved) + sizeof(list);
        grid->buildPeakBytes = std::max(grid->buildPeakBytes, double(grid->Bytes()) + enteringBytes + solveBytes);
        char text[256];
        std::snprintf(text, sizeof(text), "Scattering field %s: keeps %.1f MiB for the render, %.1f MiB at most while built and solved",
                      field.name.empty() ? field.where.c_str() : ("\"" + field.name + "\"").c_str(), grid->Bytes() / 1048576.0,
                      grid->buildPeakBytes / 1048576.0);
        Note(text);
    }
    built.emplace_back(std::move(signature), grid);
    return grid;
}

scattering::Ledger Builder::Solve(const ScatteringFieldGrid& grid, int channel, const double* Q, scattering::DiffusionSystem& system,
                                  const std::uint8_t* blocked, const scattering::DiffusionSystem::WallAlbedo* wall)
{
    const std::size_t count = grid.Count();
    // the system reads a voxel's kind from the sign of D: medium above 0, an occluder at 0, outside below
    std::vector<float> D(count);
    for (std::size_t v = 0; v < count; v++)
        D[v] = (grid.kind[v] == ScatteringVoxel::Medium) ? std::max(grid.D[channel][v], 1e-30f)
                                                         : ((grid.kind[v] == ScatteringVoxel::Opaque) ? 0.0f : -1.0f);
    const auto forRange = [&](std::size_t items, const std::function<void(std::size_t, std::size_t)>& body)
    {
        const std::size_t blocks = std::max<std::size_t>(1, std::min(items, threads * 4));
        ParallelFor(blocks, threads, [&](std::size_t b, std::size_t) { body(b * items / blocks, (b + 1) * items / blocks); },
                    []() {});
    };
    system.Prepare(grid.size, grid.stepMM, D.data(), grid.sigmaA[channel].data(), grid.sigmaA[channel].data(), forRange, blocked,
                   wall);
    return system.Solve(Q, kSolveTolerance, kSolveIterations, forRange, [&]() { Stop(); if (cooperate) cooperate(); });
}

}

void PrepareScatteringFields(TraceThreadData *td, const std::function<void()>& cooperate)
{
    const auto scene = std::const_pointer_cast<SceneData>(td->GetSceneData());
    if (scene->scatteringFields.empty())
        return;
    if (td->preparationProgress)
        td->preparationProgress->Begin("fields", 0);
    Builder builder(scene, td, cooperate);
    // each prepared set whose filter keeps the field gets its grid; set 0 is the scene's own, whose filter the parse applied
    std::vector<const TagFilter*> filters(scene->preparedSets.size(), nullptr);
    for (const auto& entry : scene->preparedSetFilters)
        if (entry.second < filters.size())
            filters[entry.second] = &entry.first;
    for (std::size_t index = 0; index < scene->scatteringFields.size(); index++)
    {
        ScatteringFieldSettings& field = *scene->scatteringFields[index];
        std::vector<std::pair<std::vector<const void*>, std::shared_ptr<ScatteringFieldGrid>>> built;
        field.grids.assign(scene->preparedSets.size(), nullptr);
        for (PreparedSetId set = 0; set < scene->preparedSets.size(); set++)
            if ((filters[set] == nullptr) || MatchesTags(field.tags, *filters[set]))
                field.grids[set] = builder.Build(field, index, set, built);
    }
    if (td->preparationProgress)
        td->preparationProgress->End();
}

}
// end of namespace pov
