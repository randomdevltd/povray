//******************************************************************************
///
/// @file core/lighting/subsurface.h
///
/// Declarations related to subsurface light transport.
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

#ifndef POVRAY_CORE_SUBSURFACE_H
#define POVRAY_CORE_SUBSURFACE_H

// Module config header file must be the first file included within POV-Ray unit header files
#include "core/configcore.h"

// C++ variants of C standard header files
#include <cstdint>
#include <cstring>

// C++ standard header files
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

// Boost header files
#include <boost/flyweight.hpp>
#include <boost/flyweight/key_value.hpp>

// POV-Ray header files (base module)
//  (none at the moment)

// POV-Ray header files (core module)
#include "core/coretypes.h"
#include "core/support/cachebudget.h"

namespace pov
{

class PhotonMap;
class Trace;
struct Photon;

//##############################################################################
///
/// @defgroup PovCoreLightingSubsurface Subsurface Scattering
/// @ingroup PovCore
///
/// @{

using boost::flyweights::flyweight;
using boost::flyweights::key_value;

/// Class storing SSLT data precomputed based on index of refraction.
class SubsurfaceInterior final
{

    public:

        SubsurfaceInterior(double ior);
        PreciseMathColour GetReducedAlbedo(const MathColour& diffuseReflectance) const;

    protected:

        static const int ReducedAlbedoSamples = 100;

        // precomputed reduced albedo for selected values of diffuse reflectance
        struct PrecomputedReducedAlbedo final
        {
            float reducedAlbedo[ReducedAlbedoSamples+1];
            PrecomputedReducedAlbedo(float ior);
            PreciseColourChannel operator()(PreciseColourChannel diffuseReflectance) const;
        };

        flyweight<key_value<float,PrecomputedReducedAlbedo>> precomputedReducedAlbedo;
};

/// How subsurface light is found: rays under every shading point, or a point cloud shared by them; see doc/PERF.md.
enum SubsurfaceMethod
{
    kSubsurfaceMethodSampled = 1,
    kSubsurfaceMethodPointCloud = 2,
};

/// Why the cloud left a shading point without diffuse subsurface light.
enum SubsurfaceUnserved
{
    kUnservedSheet,       ///< the exit point is on an open sheet (a disc, or a mesh with a border), which has no inside
    kUnservedLights,      ///< the exit point's part has a light the object's parts were not found to have
    kUnservedReach,       ///< the diffusion's reach is not finite
    kUnservedCoordinates, ///< the cells lie too far from the origin to be numbered
    kUnservedNoSurface,   ///< the surface map found no surface on the object at any level, so it has no area to share points over
    kUnservedFarPoints,   ///< served, but the map had no point beyond one point's area of the exit point: lit as the exit point
    kUnservedReasons
};

/// What a reason left a shading point without, as a warning names it.
inline const char* SubsurfaceUnservedText(SubsurfaceUnserved reason)
{
    static const char* const reasons[kUnservedReasons + 1] = {
        "it is an open sheet (a disc, or a mesh whose triangles leave a border), with no inside for light to diffuse through",
        "its part has a light the object's other parts were not found to have",
        "the diffusion's reach is not finite",
        "its cells lie too far from the origin to be numbered",
        "its surface map found no surface on it at any level",
        "",
        "",
    };
    return reasons[(reason >= 0 && reason <= kUnservedReasons) ? reason : kUnservedReasons];
}

/// The depth level of a cell whose step the diffusion and pixel rules alone set.
const int kCloudNoDepthLevel = -10000;

/// Memory all subsurface clouds may take together when global_settings { subsurface { memory MB } } sets a cap; without
/// one they take the memory they need, and the system's own out-of-memory failure stops the render.
const double kSubsurfaceUncappedMB = 0.0;
/// A map record's place among its read's points when no point is made of it: on a part with no inside, or inside the body.
const std::uint32_t kSubsurfaceSheetPlace = 0xFFFFFFFFu, kSubsurfaceInsidePlace = 0xFFFFFFFEu;

/// The most map points per square millimetre a bounded method 2 body without its own subsurface { domain_cells } asks: it
/// asks one per square of its material's shortest diffusion length 1/sigma_tr at its colour, at most this many, a spacing
/// floor of 1 / sqrt(1.73) = 0.760 mm. A body whose colour varies over its surface, as the stock leaf's flesh does, takes
/// the floor: the stock leaf's former 4096 over its area; see changes.txt.
const double kSubsurfacePointsPerMM2 = 1.73;
/// Memory method 2's boundary and layer tables keep for reuse, besides those render threads are using; see doc/PERF.md.
const double kSubsurfaceTablesMB = 32.0;

/// The least reduced albedo method 2 gives a channel, so one that reflects nothing keeps a finite extinction; see doc/PERF.md.
const double kSubsurfaceAlbedoFloor = 1e-4;

class SubsurfaceBoundary;

/// Which rule set a cell's point step: the diffusion (a 128th of the cell), the pixel, the object's size, the floor, or
/// the object's domain_cells on the surface map.
enum SubsurfaceStepTerm { kStepDiffusion, kStepPixel, kStepObject, kStepFinest, kStepMap, kStepTerms };

/// The clouds' totals for the render statistics.
struct SubsurfaceCloudStatistics final
{
    double peakBytes = 0.0, chargedBytes = 0.0, mapBytes = 0.0, cells = 0.0, points = 0.0, read = 0.0;
    double termCells[kStepTerms] = {}, termPoints[kStepTerms] = {};
    std::uint64_t digest = 0; ///< the cells' points and light, combined independently of build order
    double boundaries = 0.0, layers = 0.0, evicted = 0.0, tablesPeakBytes = 0.0; ///< method 2's tables built, dropped for the cap, and the most alive at once
    double reused = 0.0; ///< of the cells a view used, those an earlier view of the scene built
};

/// Floats a cloud point keeps of its buried lights' light: per channel its radiance at the pivot cosine, then its lean.
constexpr int kSubsurfaceInternalStride = 2 * MathColour::channels;

/// A point of a subsurface irradiance cloud: the light entering the surface there, and the area it stands for (mm^2).
struct SubsurfacePoint final
{
    Vector3d position;
    float normal[3]; ///< the surface's own, pointing out of the object; a smooth mesh's interpolated normal only sets its light's cosine
    float irradiance[MathColour::channels]; ///< until lit, the shading normal
    static_assert(MathColour::channels >= 3, "a point keeps its shading normal in its irradiance until lit");
    float area;
    float tolerance; ///< the stated accuracy of the surface part the point lies on, in world units
    unsigned id : 30; ///< index into the cell's visibility, which stays in build order; while casting, its part's light set and photons
    unsigned axis : 2; ///< that of the line that found it
    unsigned char taps; ///< how many perturbed normals over its area its texture gives it, kept in its cell's taps until lit
};

/// A node of a cell's point hierarchy: its box, area-weighted centre, total area, area-weighted irradiance, and the
/// mean normal of its points with the least cosine between it and theirs.
struct SubsurfaceNode final
{
    Vector3d lo, hi, centre;
    float area;
    float irradiance[MathColour::channels];
    float normal[3];
    float cone;
    int first, count; ///< points of a leaf; for an inner node, count is 0 and first the second child
};

/// The distance between points with these steps along the axes on a surface with this unit normal.
double SubsurfaceSpacing(const double step[3], const Vector3d& normal);

/// Builds a point hierarchy over the points, reordering them: the one a cell builds over its own.
void BuildSubsurfaceHierarchy(std::vector<SubsurfacePoint>& points, std::vector<SubsurfaceNode>& nodes);

/// On the surface map, where the lit cells are finer than the reach: the hierarchy the points of a reach-wide cube's map read
/// take as one cell, over its cells' lit points in the read's order, with each point's facing and shadows in hierarchy order.
/// Single scattering's cached-shadow lookup reads it, so that which points vote on a shadow does not depend on how the
/// cube is cut into cells.
struct SubsurfaceReadTree final
{
    struct Node final
    {
        Vector3d lo, hi;
        int first, count; ///< as SubsurfaceNode's
    };
    std::vector<Node> nodes; ///< empty where the read holds no points
    std::vector<float> normals; ///< three floats a point, in hierarchy order
    std::vector<float> visibility; ///< per point in hierarchy order, per light, per channel, as a cell's
    double step[3] = {};
    int lights = 0;
    size_t Bytes() const
    {
        return sizeof(*this) + nodes.capacity() * sizeof(Node) + (normals.capacity() + visibility.capacity()) * sizeof(float);
    }
};

/// The irradiance cloud of one object in one cube of space, with its point hierarchy; see doc/PERF.md. Under a memory
/// budget a ready cell is a block of the budget: a gather pins it, and an unpinned one may be spilled and read back.
struct SubsurfaceCell final : public SpillBlock
{
    std::vector<SubsurfacePoint> points;
    std::vector<SubsurfaceNode> nodes;
    std::vector<float> visibility; ///< per point, per light, per channel: shadowed over unshadowed light
    std::vector<float> ambient; ///< while lighting a radiosity cell: per point and channel, the cache's light, or NaN if none
    std::vector<float> photonEntry; ///< entry-filtered photons, in point id order, for core reconstruction
    std::vector<float> entry; ///< where the body looks up flesh: per point, the flesh times skin its light enters by, then its emission, per channel
    std::vector<float> internal; ///< where the body holds a buried volume light: per point, the scattered radiance inside heading out and its lean with the cosine, per channel
    std::vector<std::uint64_t> internalClass; ///< beside internal: per point, the key of the buried lights and material constants it was found with (SubsurfaceInternalClass), 0 for none
    double step[3] = {}; ///< between points on a surface facing each axis, in scene units
    int lights = 0;
    bool usable = false;
    bool empty = false; ///< ready and usable with no points: never spilled, so a gather passes it by without a pin
    std::uint64_t view = 0; ///< the view of the scene that built it
    SubsurfaceStepTerm term = kStepDiffusion; ///< the rule that set its finest step
    size_t charged = 0, staged = 0; ///< bytes of its finished arrays counted against the cap; of its rows while casting
    bool settled = false; ///< charged or refunded, after which its rows no longer count
    std::unique_ptr<std::atomic<std::uint32_t>[]> read; ///< a bit per node whose points a gather has used, alone or summed
    void BuildHierarchy();
    double Spacing(const Vector3d& normal) const; ///< between points on a surface with this unit normal
    size_t Bytes() const; ///< held by the cell and its arrays
    void Release(); ///< frees its arrays, for a cell that cannot be used
    void MarkRead(int node) const;
    size_t PointsRead() const; ///< points under a node a gather has used
    std::uint64_t Digest() const; ///< its points and their light, for the statistics
    /// What the statistics read of a cell the budget spilled, kept when it was admitted and when it was dropped.
    struct Figures final { size_t points = 0, nodes = 0, read = 0; std::uint64_t digest = 0; bool kept = false; } figures;

    /// Building goes in stages, each split into jobs that every thread needing the cell meanwhile takes a share of.
    /// A cell whose build throws ends ready but unusable, and the render stops.
    enum Stage { kCasting, kLighting, kReady };
    std::mutex mutex;
    std::condition_variable changed;
    Stage stage = kCasting;
    int jobs = 0, next = 0, done = 0, steps[3] = {}; ///< steps: lines per row along each axis
    std::atomic<bool> failed{false};
    size_t found = 0; ///< while casting: points kept
    size_t tapBytes = 0; ///< while casting: normal tap row capacities
    std::vector<std::vector<SubsurfacePoint>> rows; ///< points found by each row of lines while casting
    std::vector<std::vector<float>> tapRows; ///< the perturbed normals over each row's points' areas, in point order
    std::vector<float> taps; ///< while lighting, those of all points in point order, three floats a normal
    std::vector<std::vector<const void*>> layerRows; ///< where the body looks up flesh, each row's points' texture layers while casting
    std::vector<const void*> layers; ///< while lighting, those of all cast points in point order
    std::vector<size_t> tapStart; ///< while lighting, where each point's normals begin in taps
    /// On the surface map, while lighting: the read its points came from, and each point's part, chunk in the part and record
    /// in the chunk, from which its hit is rebuilt when it is lit, and the place that seeds its draws.
    std::shared_ptr<const void> mapRead;
    struct MapRef final { std::uint32_t part, chunk, record, draw; };
    std::vector<MapRef> mapRefs;
protected:
    size_t HeldBytes() const override;
    std::string SpillBytes() const override;
    void Drop() override;
    void Restore(const std::string& bytes) override;
};

/// Where a cell sits: the object, the cell size level (its side is 2^level scene units) and the cell's integer position.
struct SubsurfaceCellKey final
{
    const void *object;
    int sizeLevel;
    std::int64_t x, y, z;
    bool photons;
    bool radiosity; ///< whether its points carry the radiosity cache's light as well as the lights'
    size_t preparedSetId;
    int depthLevel; ///< where the diffusion would set too coarse a step for its depth, the step is 2^depthLevel scene units
    double lightSamples = 1.0;
    bool normals = true; ///< whether entry lighting uses texture normals
    /// What of its view a cell's contents depend on, 0 where nothing does, so that views of one scene share the rest: the
    /// camera spacing of a cell off the surface map (SubsurfaceStore::CameraId), the view whose radiosity cache a radiosity
    /// cell reads, and the shooting of the photon maps a cell with photons gathers.
    std::uint64_t camera = 0, view = 0, photonShot = 0;
    /// the lights its object's parts receive (their lit_by_tags queries resolved in its view), as a hash of their indices
    std::uint64_t lights = 0;
    /// on a surface map: the level of the cube as wide as the reach, which sets the cube whose map read the cell takes its
    /// points from and seeds their draws (after the fields the gathers give in order)
    int reachLevel = 0;
    bool operator==(const SubsurfaceCellKey& o) const
    {
        return object == o.object && sizeLevel == o.sizeLevel && x == o.x && y == o.y && z == o.z && radiosity == o.radiosity &&
               photons == o.photons && preparedSetId == o.preparedSetId && depthLevel == o.depthLevel && reachLevel == o.reachLevel && lightSamples == o.lightSamples && normals == o.normals &&
               camera == o.camera && view == o.view && photonShot == o.photonShot && lights == o.lights;
    }
};

struct SubsurfaceCellKeyHash final
{
    size_t operator()(const SubsurfaceCellKey& k) const;
};

/// Each photon's recovered deposit boundary on each receiver, shared by all render threads without locks.
/// Normals are kept folded onto the unit octahedron in two floats, and a photon off the receiver's boundary keeps none.
class SubsurfacePhotonBoundaries final
{
    public:
        /// The photon's index in the map and the receiver as one key; false when the table cannot hold it.
        bool Key(const PhotonMap& map, const Photon* photon, const void* receiver, std::uint64_t& key);
        bool Find(std::uint64_t key, float folded[2]) const;
        /// Stores the first boundary computed for key; a slot another thread holds, or a full table, keeps nothing.
        void Store(std::uint64_t key, const float folded[2]);
        static void Fold(const Vector3d& normal, bool valid, float folded[2]);
        static bool Unfold(const float folded[2], Vector3d& normal);

    private:
        struct Slot final
        {
            std::atomic<std::uint64_t> word{0}; ///< 0 empty, else key * 2, plus 1 once folded is written
            float folded[2];
        };
        static const int kReceivers = 64;
        std::once_flag once;
        std::unique_ptr<Slot[]> slots;
        std::uint64_t mask = 0;
        unsigned int blockSize = 0;
        std::vector<std::pair<std::uintptr_t, std::uint32_t>> blocks; ///< block start and id, by address
        std::atomic<const void*> receivers[kReceivers] = {};
        void Allocate(const PhotonMap& map);
};

/// Irradiance clouds built on demand and shared by all render threads and by every view of a scene; a cap the scene sets
/// stops the render once the clouds of all its views pass it, and without one they take the memory they need until the
/// system runs out. A cell is a function of its key alone, so a view reuses the cells earlier views built.
class SubsurfaceStore final
{
    public:
        /// capMB in MB caps the clouds when at least 1; below it (kSubsurfaceUncappedMB, the scene's default) they are
        /// uncapped.
        explicit SubsurfaceStore(double capMB = kSubsurfaceUncappedMB);
        ~SubsurfaceStore();
        /// The cell for key, and whether the caller, of the view numbered view, is the first to ask and so must build it.
        std::shared_ptr<SubsurfaceCell> Acquire(const SubsurfaceCellKey& key, bool& build, std::uint64_t view);
        /// Readies the cells for a new view and returns its number, from 1: drops those a stopped view left unusable and
        /// those no later view can read (radiosity cells, photon cells of an earlier shooting), refunds their bytes, clears
        /// the read marks of the rest, and lifts a stop an earlier view hit if what remains fits the cap.
        std::uint64_t BeginView();
        void Charge(SubsurfaceCell& cell);
        void Stage(SubsurfaceCell& cell, size_t bytes);
        bool CellFits(size_t bytes);
        void Refund(SubsurfaceCell& cell);
        void ChargeMap(const void *map, size_t bytes);
        void CheckCap() const;
        /// The share of the current view's image done, for the error a passed cap gives; the bytes counted and the cap.
        void Progress(double fraction, size_t& held, size_t& capBytes);
        /// The memory and table figures of the statistics, for all views so far.
        void Totals(SubsurfaceCloudStatistics& stats) const;
        bool ClosedMesh(const void *mesh, const std::function<bool()>& compute);
        /// The place each record of a map read holds among the read's points (kSubsurfaceSheetPlace or kSubsurfaceInsidePlace
        /// for a record no point is made of), made once by the first of the cells cut from that read to ask and shared by the others; read names
        /// the read's object, cube and levels. Its bytes are counted with the surface maps.
        std::shared_ptr<const std::vector<std::uint32_t>> ReadPlaces(const SubsurfaceCellKey& read,
                                                                     const std::function<std::vector<std::uint32_t>()>& compute);
        /// The hierarchy of a reach-wide cube's read, under the key of the cell the cube was before it was cut (with its lit
        /// cells' other fields), if one is kept; Keep keeps the first given for a key, counting its bytes with the surface
        /// maps, and returns the one kept. Every thread makes the same one, so whichever is kept, the image is the same.
        std::shared_ptr<const SubsurfaceReadTree> ReadTree(const SubsurfaceCellKey& reach) const;
        std::shared_ptr<const SubsurfaceReadTree> KeepReadTree(const SubsurfaceCellKey& reach, std::shared_ptr<const SubsurfaceReadTree> tree);
        std::shared_ptr<const float> Layer(const SubsurfaceBoundary& boundary, int step, int k);
        std::shared_ptr<const SubsurfaceBoundary> Boundary(double eta);
        /// Counts the clouds against a memory budget, spilling ready cells beyond it; a null budget leaves them in memory.
        void SetBudget(const std::shared_ptr<CacheBudget>& budget);
        const std::shared_ptr<CacheBudget>& Budget() const { return budget; }
        /// A cell just made ready: under a budget it can now be spilled.
        void Ready(SubsurfaceCell& cell);
        /// The same number for views whose cameras space points alike, from 1.
        std::uint64_t CameraId(const Vector3d& location, double pixelSize, double pixelAngle);
        /// The number of the scene's photon maps, from 1: a new one when they are shot afresh, else the last one's. A fresh
        /// shooting drops the photon cells of earlier ones, which no view can read again.
        std::uint64_t PhotonShot(bool fresh);

    private:
        /// Drops the cells `drop` picks and refunds their bytes, clears the read marks of the rest, and lifts a stop an
        /// earlier view hit if what remains fits the cap; only between views, when no thread works on a cell.
        void Drop(const std::function<bool(const SubsurfaceCellKey&, const SubsurfaceCell&)>& drop);
        struct TableKey
        {
            double eta;
            int step, k; ///< a layer table's; step -1 for the boundary itself
            bool operator==(const TableKey& o) const { return (eta == o.eta) && (step == o.step) && (k == o.k); }
        };
        struct TableKeyHash { size_t operator()(const TableKey& key) const; };
        struct TableEntry { std::shared_ptr<const void> table; size_t bytes; std::list<TableKey>::iterator use; };
        /// Bytes of the tables alive anywhere, those threads hold after the cache dropped them included.
        struct TableBytes { std::atomic<size_t> live{0}, peak{0}; };
        std::shared_ptr<const void> Table(const TableKey& key, size_t bytes, const std::function<std::shared_ptr<const void>()>& build);
        mutable std::mutex tablesMutex;
        std::unordered_map<TableKey, TableEntry, TableKeyHash> tables;
        std::list<TableKey> tableUse; ///< most recently used first
        size_t tablesHeld = 0, tableLayers = 0, tableBoundaries = 0, tablesEvicted = 0;
        std::shared_ptr<TableBytes> tableBytes = std::make_shared<TableBytes>();
        mutable std::mutex mutex;
        std::unordered_map<SubsurfaceCellKey, std::shared_ptr<SubsurfaceCell>, SubsurfaceCellKeyHash> cells;
        std::map<const void*, bool> closedMeshes;
        std::mutex closedMeshesMutex;
        struct ReadPlacesEntry final
        {
            std::once_flag once;
            std::shared_ptr<const std::vector<std::uint32_t>> places;
        };
        std::unordered_map<SubsurfaceCellKey, std::shared_ptr<ReadPlacesEntry>, SubsurfaceCellKeyHash> readPlaces;
        std::mutex readPlacesMutex;
        std::unordered_map<SubsurfaceCellKey, std::shared_ptr<const SubsurfaceReadTree>, SubsurfaceCellKeyHash> readTrees;
        mutable std::mutex readTreesMutex;
        size_t cap, charged = 0, staged = 0, peak = 0, refused = 0;
        double progress = 0.0, refusedAt = 0.0;
        std::unordered_map<const void*, size_t> mapBytes; ///< what each map read by the clouds held when last counted
        std::vector<std::array<double, 5>> cameras; ///< each camera spacing given an id, at its id less one
        std::uint64_t views = 0, photonShots = 0;
        std::shared_ptr<CacheBudget> budget;
        CacheAccount *cloudAccount = nullptr, *mapAccount = nullptr;
        void Budgeted(std::int64_t staging);
};

/// One view's use of its scene's clouds: its camera, its photon shooting, its share of the statistics and its progress
/// against the cap, with the cells and tables of the shared SubsurfaceStore.
class SubsurfaceCache final
{
    public:
        /// A cache with clouds of its own, capped as SubsurfaceStore is.
        explicit SubsurfaceCache(double capMB = kSubsurfaceUncappedMB);
        /// A new view of the scene's clouds in `store`.
        explicit SubsurfaceCache(const std::shared_ptr<SubsurfaceStore>& store);
        SubsurfacePhotonBoundaries& PhotonBoundaries(const PhotonMap& map);
        /// The cell for key, and whether the caller is the first to ask and so must build it.
        std::shared_ptr<SubsurfaceCell> Acquire(const SubsurfaceCellKey& key, bool& build);
        /// Counts a finished cell's bytes against the cap, so that whether a render stops depends on the scene alone; throws
        /// the fatal error once the clouds pass it.
        void Charge(SubsurfaceCell& cell) { store->Charge(cell); }
        /// Rows a cell casts into, counted only in the peak.
        void Stage(SubsurfaceCell& cell, size_t bytes) { store->Stage(cell, bytes); }
        /// Whether one cell's own points fit the cap; past it, the stop is recorded, as no total could then fit.
        bool CellFits(size_t bytes) { return store->CellFits(bytes); }
        void Refund(SubsurfaceCell& cell) { store->Refund(cell); }
        /// Counts what the surface map `map` holds now against the cap, past what was counted for it before; throws the
        /// fatal error once the clouds and maps pass it.
        void ChargeMap(const void *map, size_t bytes) { store->ChargeMap(map, bytes); }
        /// Throws the fatal error once any cell has passed the cap.
        void CheckCap() const { store->CheckCap(); }
        /// The memory budget the clouds are counted against, or null.
        CacheBudget *Budget() const { return store->Budget().get(); }
        void Ready(SubsurfaceCell& cell) { store->Ready(cell); }
        /// The share of the image done; once past half, whether cells built at the second quarter's rate would pass the cap.
        bool Progress(double fraction, double& heldMB, double& projectedMB, double& capMB);
        /// The clouds' memory for all views so far, and the cells and points this view used.
        SubsurfaceCloudStatistics Statistics() const;
        /// The count of shading points of one object the cloud could not serve for one reason, for the render's warnings.
        std::atomic<std::uint64_t>& UnservedCounter(const void *object, SubsurfaceUnserved reason, const std::string& description);
        struct UnservedObject { std::string description; SubsurfaceUnserved reason; std::uint64_t count; };
        std::vector<UnservedObject> Unserved() const;
        /// Each bounded object's point budget as the clouds use it: its area on the map, domain_cells, and the spacing and map
        /// level they give, in scene units.
        struct BudgetObject { std::string description; double area, budget, spacing; int level; };
        void ReportBudget(const void *object, const BudgetObject& budget);
        std::vector<BudgetObject> Budgets() const;
        /// Whether a mesh's triangles close it: each edge shared by exactly two of them; computed once per mesh.
        bool ClosedMesh(const void *mesh, const std::function<bool()>& compute) { return store->ClosedMesh(mesh, compute); }
        std::shared_ptr<const std::vector<std::uint32_t>> ReadPlaces(const SubsurfaceCellKey& read,
                                                                     const std::function<std::vector<std::uint32_t>()>& compute)
        {
            return store->ReadPlaces(read, compute);
        }
        std::shared_ptr<const SubsurfaceReadTree> ReadTree(const SubsurfaceCellKey& reach) const { return store->ReadTree(reach); }
        std::shared_ptr<const SubsurfaceReadTree> KeepReadTree(const SubsurfaceCellKey& reach, std::shared_ptr<const SubsurfaceReadTree> tree)
        {
            return store->KeepReadTree(reach, std::move(tree));
        }
        /// The camera that cells space their points for: the first of the view's threads to set it, so every thread builds
        /// alike; id names its spacing in the keys of cells off the surface map, 0 while it is unset.
        void SetCamera(const Vector3d& location, double pixelSize, double pixelAngle);
        bool GetCamera(Vector3d& location, double& pixelSize, double& pixelAngle, std::uint64_t& id) const;
        /// This view's number, for the keys of the cells its radiosity cache lights.
        std::uint64_t View() const { return view; }
        /// Whether the view shoots its photon maps afresh or reuses those last shot.
        void PhotonsShot(bool fresh);
        /// The photon shooting this view gathers from, for the keys of cells with photons.
        std::uint64_t PhotonShot() const { return photonShot; }
        /// A layer table of the boundary (SubsurfaceBoundary::BuildLayer), kept within kSubsurfaceTablesMB with the
        /// least recently used dropped first; a table is a function of its key alone, so dropping one costs only time.
        std::shared_ptr<const float> Layer(const SubsurfaceBoundary& boundary, int step, int k) { return store->Layer(boundary, step, k); }
        /// The boundary for a quantised index (SubsurfaceBoundary::Quantise), kept as the layer tables are.
        std::shared_ptr<const SubsurfaceBoundary> Boundary(double eta) { return store->Boundary(eta); }
        /// Lets threads with nothing else to do take jobs of a cell being built, through `work`, until it is withdrawn.
        void Offer(const SubsurfaceCell *cell, std::function<bool(Trace&)> work);
        void Withdraw(const SubsurfaceCell *cell);
        /// Runs jobs of an offered cell on `trace`, waiting up to `wait` for an offer; whether it ran any.
        bool Help(Trace& trace, std::chrono::milliseconds wait);

    private:
        std::shared_ptr<SubsurfaceStore> store;
        std::uint64_t view = 0, photonShot = 0;
        std::mutex offersMutex;
        std::condition_variable offered;
        std::vector<std::pair<const SubsurfaceCell*, std::shared_ptr<std::function<bool(Trace&)>>>> offers;
        size_t nextOffer = 0;
        std::atomic<size_t> offerCount{0}; ///< offers.size(), read without the lock by a poll that does not wait
        mutable std::mutex mutex;
        std::unordered_map<const SubsurfaceCell*, std::shared_ptr<SubsurfaceCell>> used; ///< the cells this view acquired
        struct UnservedEntry { std::string description; std::atomic<std::uint64_t> count{0}; };
        std::map<std::pair<const void*, int>, std::unique_ptr<UnservedEntry>> unserved;
        std::map<const void*, BudgetObject> budgets;
        std::mutex photonBoundariesMutex;
        std::unordered_map<const PhotonMap*, std::unique_ptr<SubsurfacePhotonBoundaries>> photonBoundaries;
        double firstFraction = 0.0;
        size_t firstCharged = 0;
        bool projected = false;
        bool cameraSet = false;
        Vector3d cameraLocation;
        double cameraPixelSize = 0.0, cameraPixelAngle = 0.0;
        std::uint64_t cameraId = 0;
};

/// Approximation to the Fresnel diffuse reflectance.
inline double FresnelDiffuseReflectance(double eta)
{
#if 0
    // This is the original formula as per the 2001 Jensen et al. paper;
    // however, this breaks down for large values of eta, or values < 1.0,
    // and comes with some other bogosities.
    return clip( -1.440/Sqr(eta) + 0.710/eta + 0.668 + 0.0636*eta, 0.0, 1.0-EPSILON );
#else
    // My own approximation; maybe it's utterly wrong, but at least it is stable.
    if (eta < 1.0)
        return Sqr(eta)-pow(eta,2.25);
    else
        return ( (1.0-1.0/eta) + 3*pow(1.0-1.0/eta,4.5) ) / 4.0;
#endif
}

class SubsurfaceBoundary;

/// d'Eon's better dipole in units of the reduced mean free path, for one reduced albedo at one boundary.
struct SubsurfaceDipole final
{
    double fluence, flux; ///< the weights of the fluence and flux terms: albedo cphi / (4 pi D), albedo ce / (4 pi)
    double sigma, zb; ///< the transport coefficient; how far the virtual source lies above a real one, 4 A D
    SubsurfaceDipole() = default;
    SubsurfaceDipole(double albedo, const SubsurfaceBoundary& boundary);
    /// Rd at squared radius xSqr from a real source at depth.
    double Rd(double xSqr, double depth = 1.0) const;
    /// Rd integrated over a disc of radius x, or the whole plane if x is infinite.
    double Disc(double x) const;
};

/// Method 2's boundary at one relative index: Fresnel moments, beam diffusion's ratio to the better dipole, and the reduced
/// albedo whose total diffuse reflectance is a given colour; SubsurfaceCache keeps them. See doc/PERF.md.
class SubsurfaceBoundary final
{
    public:
        explicit SubsurfaceBoundary(double eta);
        /// The index a boundary is built for: eta rounded to 12 bits after its leading one, a step of 2^-12 from 1 to 2.
        static double Quantise(double eta);
        /// Bytes a boundary holds.
        static size_t Bytes();
        PreciseMathColour GetReducedAlbedo(const MathColour& diffuseReflectance) const;
        double eta;
        double c1, c2; ///< the Fresnel reflectance from inside times the cosine (squared) integrated over cosines 0 to 1
        double fdr; ///< the diffuse Fresnel reflectance from inside, 2 c1
        double exitScale; ///< 1 / T, T = 1 - the diffuse Fresnel reflectance from outside = eta^2 (1 - fdr)
        double ab, cphi, ce; ///< the dipole's boundary factor (1 + 3 c2) / (1 - 2 c1); the fluence's and flux's shares of exitance

        /// Beam diffusion's table: rows by u = sqrt(3 (1 - albedo)), columns by squared optical radius, four to an octave
        /// from 2^kBeamFirstOctave; each entry the ratio to the dipole of Rd and of Rd's integral over the disc.
        static const int kBeamRows = 128, kBeamOctaves = 54, kBeamColumns = 4 * kBeamOctaves + 1, kBeamFirstOctave = -27;
        /// The row at or below a reduced albedo, and the weight of the next.
        const float *BeamRow(double albedo, double& weight) const;
        /// Beam diffusion over the dipole for the whole plane.
        double BeamTotalRatio(double albedo) const;
        /// The profile's total diffuse reflectance at a reduced albedo.
        double Total(double albedo) const;

        /// A part 2^(k/4) reduced mean free paths deep, for k from kLayerFirst to kLayerLast, at the albedo whose u is
        /// step / kLayerSteps (see doc/PERF.md): for k and k + 1 in BeamRatio's layout, the ratios to the dipole of Rd and its
        /// disc integral on the near face, then from kLayerFar on, of Rd through to the far face and of its integral over the disc
    /// (over the dipole's at the straight distance through); SubsurfaceCache keeps them.
        static const int kLayerFirst = -40, kLayerLast = 48, kLayerFar = 4 * kBeamColumns, kLayerSteps = 4096;
        static const size_t kLayerFloats = 2 * kLayerFar;
        void BuildLayer(int step, int k, float *rows) const;

        /// Beam diffusion over the dipole at a squared optical radius, interpolated within a quarter octave: of Rd for
        /// disc 0, of its integral over the disc for disc 1.
        static double BeamRatio(const float *row, double weight, double radiusSqr, int disc)
        {
            int k;
            double p;
            BeamColumn(radiusSqr, k, p);
            return BeamAt(row, weight, k, p, disc);
        }
        /// BeamRatio's column at a squared optical radius, and the share of the next.
        static void BeamColumn(double radiusSqr, int& column, double& next)
        {
            std::uint64_t bits, unit;
            std::memcpy(&bits, &radiusSqr, sizeof(bits));
            unit = (bits & 0xFFFFFFFFFFFFFull) | 0x3FF0000000000000ull;
            double mantissa;
            std::memcpy(&mantissa, &unit, sizeof(mantissa));
            double s = 4.0 * (mantissa - 1.0);
            int quarter = int(s), k = 4 * (int((bits >> 52) & 0x7FF) - 1023 - kBeamFirstOctave) + quarter;
            double p = s - quarter;
            if (k < 0)
            {
                k = 0;
                p = 0.0;
            }
            else if (k > kBeamColumns - 2)
            {
                k = kBeamColumns - 2;
                p = 1.0;
            }
            column = k;
            next = p;
        }
        /// BeamRatio at a column found by BeamColumn.
        static double BeamAt(const float *row, double weight, int k, double p, int disc)
        {
            const float *a = row + 2 * k + disc, *b = a + 2 * kBeamColumns;
            return (1.0 - weight) * (a[0] + p * (a[2] - a[0])) + weight * (b[0] + p * (b[2] - b[0]));
        }

    private:
        static const int kSamples = 100;
        float reducedAlbedo[kSamples + 1];
        std::vector<float> beam; ///< per row and column: the ratios of Rd and of its disc integral
        std::vector<float> beamTotal; ///< per row: the ratio of the integrals over the plane
};

/// @}
///
//##############################################################################

}
// end of namespace pov

#endif // POVRAY_CORE_SUBSURFACE_H
