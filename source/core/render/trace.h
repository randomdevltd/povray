//******************************************************************************
///
/// @file core/render/trace.h
///
/// Declarations related to the @ref pov::Trace class.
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

#ifndef POVRAY_CORE_TRACE_H
#define POVRAY_CORE_TRACE_H

// Module config header file must be the first file included within POV-Ray unit header files
#include "core/configcore.h"

// C++ variants of C standard header files
//  (none at the moment)

// C++ standard header files
#include <chrono>
#include <memory>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <set>

// POV-Ray header files (base module)
//  (none at the moment)

// POV-Ray header files (core module)
#include "core/coretypes.h"
#include "core/bounding/bsptree.h"
#include "core/lighting/subsurface.h"
#include "core/lighting/subsurfaceinternal.h"
#include "core/material/texture.h"
#include "core/math/randomsequence.h"
#include "core/render/ray.h"
#include "core/scene/atmosphere_fwd.h"

namespace pov
{
class SurfaceBounceRadiance;
namespace surface_map { class Instance; }
class SurfaceNodeIndex;
struct SurfaceBounceNode;
struct BounceIncidentBeam;

//##############################################################################
///
/// @defgroup PovCoreRender Ray Tracing
/// @ingroup PovCore
///
/// @{

class PhotonGatherer;
struct Photon;
class Portal;
struct PreparedSet;
struct ScreenPattern;
class RefractionField;

struct NoSomethingFlagRayObjectCondition final  : public RayObjectCondition
{
    virtual bool operator()(const Ray& ray, ConstObjectPtr object, double) const override;
};

struct HasInteriorPointObjectCondition final : public PointObjectCondition
{
    explicit HasInteriorPointObjectCondition(bool shadowing = false) : shadowing(shadowing) {}
    virtual bool operator()(const Vector3d& point, ConstObjectPtr object) const override;
    bool shadowing; ///< only objects that cast shadows
};

struct ContainingInteriorsPointObjectCondition final : public PointObjectCondition
{
    ContainingInteriorsPointObjectCondition(RayInteriorVector& ci) : containingInteriors(ci) {}
    virtual bool operator()(const Vector3d& point, ConstObjectPtr object) const override;
    RayInteriorVector &containingInteriors;
};

struct EmitterDraw;
class Emitter;

struct LitInterval final
{
    bool lit;
    double s0, s1, ds;
    size_t l0, l1;

    LitInterval() :
        lit(false), s0(0.0), s1(0.0), ds(0.0), l0(0), l1(0) { }
    LitInterval(bool nlit, double ns0, double ns1, size_t nl0, size_t nl1) :
        lit(nlit), s0(ns0), s1(ns1), ds(ns1 - ns0), l0(nl0), l1(nl1) { }
};

struct MediaInterval final
{
    bool lit;
    int samples;
    double s0, s1, ds;
    size_t l0, l1;
    MathColour od;
    MathColour te;
    MathColour te2;

    MediaInterval() :
        lit(false), samples(0), s0(0.0), s1(0.0), ds(0.0), l0(0), l1(0) { }
    MediaInterval(bool nlit, int nsamples, double ns0, double ns1, double nds, size_t nl0, size_t nl1) :
        lit(nlit), samples(nsamples), s0(ns0), s1(ns1), ds(nds), l0(nl0), l1(nl1) { }
    MediaInterval(bool nlit, int nsamples, double ns0, double ns1, double nds, size_t nl0, size_t nl1, const MathColour& nod, const MathColour& nte, const MathColour& nte2) :
        lit(nlit), samples(nsamples), s0(ns0), s1(ns1), ds(nds), l0(nl0), l1(nl1), od(nod), te(nte), te2(nte2) { }

    bool operator<(const MediaInterval& other) const { return (s0 < other.s0); }
};

struct LightSourceIntersectionEntry final
{
    double s;
    size_t l;
    bool lit;

    LightSourceIntersectionEntry() :
        s(0.0), l(0), lit(false) { }
    LightSourceIntersectionEntry(double ns, size_t nl, bool nlit) :
        s(ns), l(nl), lit(nlit) { }

    bool operator<(const LightSourceIntersectionEntry& other) const { return (s < other.s); }
};

struct LightSourceEntry final
{
    double s0, s1;
    LightSource *light;

    LightSourceEntry() :
        s0(0.0), s1(0.0), light(nullptr) { }
    LightSourceEntry(LightSource *nlight) :
        s0(0.0), s1(0.0), light(nlight) { }
    LightSourceEntry(double ns0, double ns1, LightSource *nlight) :
        s0(ns0), s1(ns1), light(nlight) { }

    bool operator<(const LightSourceEntry& other) const { return (s0 < other.s0); }
};

// TODO: these sizes will need tweaking.
typedef PooledSimpleVector<Media *, MEDIA_VECTOR_SIZE> MediaVector;
typedef PooledSimpleVector<MediaInterval, MEDIA_INTERVAL_VECTOR_SIZE> MediaIntervalVector;
typedef PooledSimpleVector<LitInterval, LIT_INTERVAL_VECTOR_SIZE> LitIntervalVector;
typedef PooledSimpleVector<LightSourceIntersectionEntry, LIGHT_INTERSECTION_VECTOR_SIZE> LightSourceIntersectionVector;
typedef PooledSimpleVector<LightSourceEntry, LIGHTSOURCE_VECTOR_SIZE> LightSourceEntryVector;

/// Ray tracing and shading engine.
///
/// This class provides the fundamental functionality to trace rays and determine the effective colour of an object.
///
class Trace
{
    public:

        /// @todo This interface might also come in hand at other places,
        /// so we should pull it out of the @ref Trace class.
        class CooperateFunctor
        {
            public:
                virtual ~CooperateFunctor() {}
                virtual void operator()() { }
        };

        class MediaFunctor
        {
            public:
                class Path
                {
                    public:
                        virtual ~Path() {}
                        virtual void Finish(MathColour&) = 0;
                };
                virtual ~MediaFunctor() {}
                virtual std::unique_ptr<Path> BeginPath(const Ray&) { return nullptr; }
                virtual void ScalePathRadiance(const MathColour&) {}
                virtual void SetPathOffset(DBL) {}
                virtual void ComputeMedia(std::vector<Media>&, const Ray&, Intersection&, MathColour&, ColourChannel&) { }
                virtual void ComputeMedia(const RayInteriorVector&, const Ray&, Intersection&, MathColour&, ColourChannel&) { }
                virtual void ComputeMedia(MediaVector&, const Ray&, Intersection&, MathColour&, ColourChannel&) { }
                /// Sets the surface ending a curved path, for its chords that end at no surface; returns the previous one.
                virtual ConstObjectPtr SetPathReceiver(ConstObjectPtr) { return nullptr; }
        };

        class RadiosityFunctor
        {
            public:
                virtual ~RadiosityFunctor() {}
                virtual void ComputeAmbient(const Vector3d& ipoint, const Vector3d& raw_normal, const Vector3d& layer_normal, double brilliance, MathColour& ambient_colour, double weight, TraceTicket& ticket) { }
                virtual bool CheckRadiosityTraceLevel(const TraceTicket& ticket) { return false; }
                virtual bool IsFinalTrace() const { return false; } ///< whether the pretrace's samples are all there
                virtual bool LookupPretraceAmbient(const Vector3d& ipoint, const Vector3d& normal, MathColour& ambient_colour, PreparedSetId preparedSetId) { return false; }
        };

        /// @todo TraceThreadData already holds a reference to SceneData.
        Trace(std::shared_ptr<SceneData> sd, TraceThreadData *td, const QualityFlags& qf,
              CooperateFunctor& cf, MediaFunctor& mf, RadiosityFunctor& af);

        virtual ~Trace();
        /// Adds this thread's counts of shading points the subsurface cloud left unserved to the shared ones.
        void FlushSubsurfaceCounts();
        /// Runs jobs of subsurface cells other threads are building, waiting up to `wait` for one; whether it ran any.
        bool HelpSubsurfaceCells(std::chrono::milliseconds wait);
        /// What a camera sees at a bounce node from the side `normal` faces: the light the surface diffuses and its own emission,
        /// averaged over viewing directions (`view_directions` of them where the average is drawn); no highlights, mirror or
        /// see-through light, radiosity, or bounce lights.
        MathColour BounceExport(const Intersection& hit, const Vector3d& normal, std::uint64_t key, unsigned directions,
                                ConstObjectPtr internal = nullptr);
        /// The light entering a surface at `hit` from the side `outward` faces, as method 2's cloud points take it (one draw
        /// of each area light or emitter), from the lights `placed` (a prepared set's top-level object) receives there.
        MathColour ScatteringFieldEntry(const Intersection& hit, const Vector3d& outward, ConstObjectPtr placed, const FINISH* finish,
                                        PreparedSetId set, std::uint64_t key);
        /// The widest air gap a method 2 body's light crosses as its material (subsurface { bridge_gaps }), in scene units; 0 for none.
        double ScatteringFieldBridge(ConstObjectPtr body) { return SubsurfaceBridge(body); }

        /// Make rays with differentials filter textures over this multiple of the pixel footprint; zero turns it off.
        void SetTextureFilterScale(DBL scale) { textureFilterScale = scale; }
        /// Start each filtered pigment or normal with 3 taps, or with 8 (the default).
        void SetTextureFilterTaps(int taps) { textureFilterTaps = taps; }
        /// Which textures a footprint filters: pigments, normals, or both.
        void SetTextureFilterKinds(bool pigments, bool normals) { textureFilterPigments = pigments; textureFilterNormals = normals; }

        /// The object the last primary ray hit, and its top layer's pigment there.
        const void *primaryObject = nullptr;
        TransColour primaryPigment;

        /// Trace a ray.
        ///
        /// Call this if transmittance matters.
        ///
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[out]     colour          Computed colour.
        /// @param[out]     transm          Computed transmittance.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      continuedRay    Set to true when tracing a ray after it went through some surface
        ///                                 without a change in direction; this governs trace level handling.
        /// @param[in]      maxDepth        Objects at or beyond this distance won't be hit by the ray (ignored if
        ///                                 < EPSILON).
        /// @param[in]      missOpen        Whether a ray that hits nothing returns at once, leaving sky and atmosphere to the caller.
        /// @param[in]      fold            Normal on the side a reflected ray left, about which its sky footprint folds; null if none.
        /// @return                         The distance to the nearest object hit.
        ///
        virtual double TraceRay(Ray& ray, MathColour& colour, ColourChannel& transm, COLC weight, bool continuedRay, DBL maxDepth = 0.0,
                                bool missOpen = false, const Vector3d *fold = nullptr);
/*
        /// Trace a ray.
        ///
        /// Call this if transmittance will be ignored anyway.
        ///
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[out]     colour          Computed colour.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      continuedRay    Set to true when tracing a ray after it went through some surface
        ///                                 without a change in direction; this governs trace level handling.
        /// @param[in]      maxDepth        Objects at or beyond this distance won't be hit by the ray (ignored if
        ///                                 < EPSILON).
        /// @return                         The distance to the nearest object hit.
        ///
        virtual double TraceRay(Ray& ray, MathColour& colour, COLC weight, bool continuedRay, DBL maxDepth = 0.0);
*/
        bool FindIntersection(Intersection& isect, const Ray& ray);
        bool FindIntersection(Intersection& isect, const Ray& ray, const RayObjectCondition& precondition, const RayObjectCondition& postcondition);
        bool FindIntersection(ObjectPtr object, Intersection& isect, const Ray& ray, double closest = HUGE_VAL);
        bool FindIntersection(ObjectPtr object, Intersection& isect, const Ray& ray, const RayObjectCondition& postcondition, double closest = HUGE_VAL);
        /// Adds the interiors of the objects containing a point; with `shadowing`, of those that cast shadows only.
        void FindContainingInteriors(const Vector3d& point, RayInteriorVector& found, PreparedSetId preparedSetId = 0, bool shadowing = false);
        /// Whether interior media on the ray's interiors are integrated: a non-hollow one hides them only before version 4.0.
        bool InteriorMediaReach(const Ray& ray) const;

        unsigned int GetHighestTraceLevel();

        /// Traces a `screen`'s view at window point (u, v), v up; false where screens nest too deep to trace.
        bool TraceScreen(const ScreenPattern& screen, double u, double v, const Intersection *isect, const Ray& ray,
                         COLC weight, TransColour& result);

        /// Whether a random draw has shaped a trace's result since the last @ref ClearGrain(): partly shadowed
        /// jittered area lights, media, `crand`, rainbow jitter and subsurface light.
        bool Grainy() const { return grain; }
        void ClearGrain() { grain = false; }
        void MarkGrain() { grain = true; }

        bool TestShadow(const LightSource &light, double& depth, Ray& light_source_ray, const Vector3d& p, MathColour& colour,
                        const Vector2d* areaSample = nullptr); // TODO FIXME - this should not be exposed here

        bool SampleEmitterConnection(const LightSource& light, const Vector3d& point, Ray& ray, double& depth,
                                     MathColour& colour, const Vector2d& uv, bool shadows = true,
                                     const Vector3d* receiverNormal = nullptr, Interior* receiverInterior = nullptr);
        /// With `frontNormal`, a sample behind that normal is dropped before its shadow is traced.
        bool SampleEmitterConnection(const LightSource& light, const Vector3d& point, Ray& ray, double& depth,
                                     MathColour& colour, const EmitterDraw& draw, bool shadows = true,
                                     const Vector3d* receiverNormal = nullptr, Interior* receiverInterior = nullptr,
                                     const Vector3d* frontNormal = nullptr);

        /// Whether the first surface `ray` meets nearer than `depth` is an opaque one it leaves: its origin is inside an opaque solid.
        bool LeavesOpaqueSolid(const Ray& ray, double depth);
        /// Whether `point` is inside any of `objects`.
        bool InsideAny(const Vector3d& point, const std::vector<ConstObjectPtr>& objects);

    protected: // TODO FIXME - should be private

        /// The perturbed normals of the layer being lit over its pixel footprint: taps [first, end) of normalTaps.
        struct NormalSpread final
        {
            size_t first = 0, end = 0;
            DBL length = 1.0; ///< length of the taps' mean normal, 1 where they agree
            bool twoSided = false;
            bool eyeExit = false; ///< tapExit holds each tap's eye-side diffuse Fresnel factor for this ray
            bool Active() const { return end > first; }
        };

        /// Structure used to cache reflection information for multi-layered textures.
        struct WNRX final
        {
            double weight;
            Vector3d normal;
            MathColour reflec;
            SNGL reflex;
            NormalSpread spread;

            WNRX(DBL w, const Vector3d& n, const MathColour& r, SNGL x) :
                weight(w), normal(n), reflec(r), reflex(x) { }
        };

        /// How a hit point and its unperturbed normal change per image pixel step in x and y.
        struct SurfaceDifferentials final
        {
            Vector3d dPdx, dPdy, dNdx, dNdy;
            bool haveNormal = false;
            /// The perturbed normals a secondary ray leaves from, whose spread widens its direction differentials.
            NormalSpread spread;
        };

        /// Footprint means a filtered layer's shading needs that its averaged colour cannot give where taps filter.
        struct FilteredLayer final
        {
            MathColour transmitted;
            DBL opacity = 1.0;
            bool filters = false;
        };

        typedef std::vector<const TEXTURE*> TextureVectorData;
        typedef RefPool<TextureVectorData> TextureVectorPool;
        typedef Ref<TextureVectorData, RefClearContainer<TextureVectorData>> TextureVector;

        typedef std::vector<WNRX> WNRXVectorData;
        typedef RefPool<WNRXVectorData> WNRXVectorPool;
        typedef Ref<WNRXVectorData, RefClearContainer<WNRXVectorData>> WNRXVector;

        /// Structure used to cache shadow test results for complex textures.
        struct LightColorCache final
        {
            bool        tested;
            MathColour  colour;
            /// the lighting weight the shadow was sampled at; an area light is sampled again for a heavier layer
            double      weight = 1.0;
        };

        typedef std::vector<LightColorCache> LightColorCacheList;
        typedef std::vector<LightColorCacheList> LightColorCacheListList;

        /// List (well really vector) of lists of LightColorCaches.
        /// Each list is expected to have as many elements as there are global light sources.
        /// The number of lists should be at least that of max trace level.
        LightColorCacheListList lightColorCache;

        /// Current index into lightColorCaches.
        int lightColorCacheIndex;

        /// A light's unshadowed contribution, pending its shadow test.
        struct LightCandidate final
        {
            const LightSource*  light;
            int                 index;
            double              depth;
            Vector3d            direction;
            MathColour          colour;
            bool                backside;
            MathColour          potential;
            double              weight;
        };

        /// Stack of lights awaiting shadow tests in @ref ComputeSampledDiffuseLight().
        std::vector<LightCandidate> lightCandidates;
        /// Stack of indices into @ref lightCandidates, brightest first.
        std::vector<size_t> lightOrder;

        /// Scene data.
        std::shared_ptr<SceneData> sceneData;

        /// Maximum trace recursion level found.
        unsigned int maxFoundTraceLevel;
        /// Various quality-related flags.
        QualityFlags qualityFlags;
        /// Pixel footprint scale that hits of rays with differentials filter their textures over; zero turns filtering off.
        DBL textureFilterScale = 0.0;
        int textureFilterTaps = 8;
        bool textureFilterPigments = false, textureFilterNormals = false;

        std::vector<Vector3d> normalTaps;
        std::vector<double> tapExit;
        NormalSpread normalSpread;
        /// The footprint of the hit being lit, which shadow rays toward a light carry to the surfaces they cross.
        struct ShadowFootprint final
        {
            Vector3d point, dPdx, dPdy;
            bool active = false;
        };
        ShadowFootprint shadowFootprint;
        /// Distance from the lit point to the light, or emitter sample, the shadow ray being traced aims at; zero for parallel light.
        DBL shadowReach = 0.0;
        /// The fold of the reflected ray whose hit is being shaded, which a straight transmitted continuation keeps.
        const Vector3d *hitFold = nullptr;
        /// The object of the hit being shaded, whose surface its reflected and refracted rays leave.
        ConstObjectPtr hitObject = nullptr;
        /// Whether a bounce node is being shaded for BounceExport.
        bool bounceExport = false;
        /// When set, the host whose export takes only the light of the volume emitters it holds, carried out from inside.
        ConstObjectPtr bounceInternal = nullptr;
        /// The view directions the bounce node being shaded averages its view-dependent light over.
        unsigned bounceDirections = 0;
        std::unordered_map<double, double> fresnelAverages, ftAverages;
        bool ExportSkips(const LightSource& light) const;
        std::map<std::pair<ConstObjectPtr, PreparedSetId>, ConstObjectPtr> placedObjects;
        /// ScatteringFieldEntry's lights, kept for the part, finish and set they were collected for
        std::vector<const LightSource*> fieldLights;
        ConstObjectPtr fieldLightsPart = nullptr;
        const FINISH* fieldLightsFinish = nullptr;
        PreparedSetId fieldLightsSet = PreparedSetId(-1);
        /// The placed object holding `part`, which the shadow walk meets.
        ConstObjectPtr PlacedObject(ConstObjectPtr part, PreparedSetId preparedSetId);
        /// The mean of f(cos) over viewing directions, weighted by the cosine.
        static double ViewAverage(const std::function<double(double)>& f);
        double ViewAveragedFresnel(double ior);
        double ViewAveragedFt(double eta);
        MathColour ViewAveragedReflectivity(const FINISH *finish, const MathColour& pigment, double relativeIor);
        /// Whether the ray being shaded reached max_trace_level: its hit is lit but not reflected, and its transmitted part goes straight on.
        bool traceLimit = false;
        /// How many surfaces in a row the ray being shaded has continued through without taking a level.
        unsigned continuedHops = 0;

        /// Bounding slabs priority queue.
        BBoxPriorityQueue priorityQueue;
        /// BSP tree mailbox.
        BSPTree::Mailbox mailbox;
        /// Area light grid buffer.
        std::vector<MathColour> lightGrid;
        /// The grid an area light is sampled on at the point being lit, which weighted light sampling can make coarser.
        int areaSize1 = 0, areaSize2 = 0;
        /// The lit hit's share of the pixel under weighted light sampling; 1 takes every light's full samples.
        double lightingWeight = 1.0;

        /// Fast stack pool.
        IStackPool stackPool;
        /// Fast texture list pool.
        TextureVectorPool texturePool;
        /// Fast WNRX list pool.
        WNRXVectorPool wnrxPool;
        /// A cached shadow blocker and the object its roots were admitted as, which may be a compound holding it.
        struct ShadowCacheEntry final { ObjectPtr object = nullptr; ConstObjectPtr owner = nullptr; };
        /// Light source shadow cache for shadow tests of first trace level intersections.
        std::vector<ShadowCacheEntry> lightSourceLevel1ShadowCache;
        /// Light source shadow cache for shadow tests of higher trace level intersections.
        std::vector<ShadowCacheEntry> lightSourceOtherShadowCache;
        /// One shadow walk's admitted roots with the scene object each belongs to, kept across walks to reuse the storage.
        struct ShadowWalkHit { Intersection isect; ConstObjectPtr owner; };
        std::vector<ShadowWalkHit> shadowWalkHits;
        size_t shadowCacheLights;
        /// Per prepared set, which leaves of its flat tree a shadow walk asks one root at a time (see ObjectBase::ReturnsAllRoots()).
        std::vector<std::vector<std::uint8_t>> rootByRootLeaves;
        const std::vector<std::uint8_t>& RootByRootLeaves(PreparedSetId set, const std::vector<const void *>& tree);
        /// Sub-random uniform directions; each diffuse subsurface sample takes one at a keyed place.
        IndexedVectorGeneratorPtr ssltUniformDirections;
        /// Whether a random draw has shaped the result since @ref ClearGrain().
        bool grain = false;
        /// The subsurface cache's camera, once set: where it is, and a pixel's span as size plus angle times distance.
        Vector3d ssltCameraLocation;
        double ssltPixelSize = 0.0, ssltPixelAngle = 0.0;
        bool ssltCameraKnown = false;
        std::uint64_t ssltCameraId = 0; ///< the cache's id for ssltCameraLocation and the pixel, 0 while unknown
        std::shared_ptr<const SubsurfaceBoundary> ssltBoundary; ///< method 2's boundary for the last index it shaded
        /// Per light and channel, the lowest, mean and highest visibility of a few cloud points.
        struct SubsurfaceVisibility
        {
            std::vector<float> lo, mean, hi;
            std::vector<int> counts;
            void Reset(size_t lights);
            void Add(const float *visibility);
            void Finish();
            bool Agrees(int light) const;
            int count = 0;
        };
        /// Scratch space for subsurface cloud queries.
        std::vector<int> ssltScratchStack;
        std::vector<char> ssltScratchClosed, ssltScratchSampled;
        std::vector<double> ssltScratchFacets;
        std::vector<Vector3d> ssltScratchTaps;
        std::vector<Intersection> ssltScratchHits;
        std::vector<Intersection> ssltMapHits; ///< a cell lighting job's map points' hits
        SubsurfaceVisibility ssltScratchVisibility;
        /// Thread data.
        TraceThreadData *threadData;

        CooperateFunctor& cooperate;
        MediaFunctor& media;
        /// Recent interfaces by hit point and interior: the surfaces meeting there merged into one, which TakeCoincident,
        /// ComputeRelativeIOR and ComputeInterfaceIor share for one hit.
        struct InterfaceCache final
        {
            RayInteriorVector before, after;
            Vector3d point;
            const Interior *interior = nullptr;
            ConstObjectPtr take = nullptr;       ///< the object whose surface there is hit instead, if not the hit's own
            std::vector<ConstObjectPtr> faces;  ///< clear objects whose textures blend there, empty unless two or more
            double leave = 0.0;
            bool photon = false;
        };
        static const size_t kInterfaceCacheSize = 16;
        InterfaceCache sidesCache[kInterfaceCacheSize];
        /// An object with a surface near a hit, and the depth of that surface along the probe.
        typedef std::pair<ConstObjectPtr, double> Surface;
        /// Objects with a surface where an interface is being merged, each once at its nearest depth, in SurfaceBefore order.
        std::vector<Surface> coincident;
        bool loneSurface = false;            ///< whether the probe met one surface only, so crossing it toggles its interior
        size_t InterfaceSlot(const Interior *interior, const Vector3d& point) const;
        const InterfaceCache& InterfaceSides(const Ray& ray, Interior *interior, const Vector3d& point, const Vector3d& normal);
        void FindInterfaceSides(InterfaceCache& sides, const Ray& ray, Interior *interior, const Vector3d& point, const Vector3d& normal);
        /// Fills `coincident` from a probe along the ray from `back` before `point` to `reach` past it.
        void FindCoincident(const Ray& ray, const Vector3d& point, double back, double reach, const RayObjectCondition& precond);
        /// Gives `after` (a copy of `before`) the interiors beyond the surfaces in `coincident`, `interior` being the hit's.
        void CrossCoincident(RayInteriorVector& after, const RayInteriorVector& before, Interior *interior,
                             const Vector3d& beyond, bool photon);
        void StartProbe(Ray& probe, const Ray& ray);
        RadiosityFunctor& radiosity;

    ///
    //*****************************************************************************
    ///
    /// @name Texture Computations
    ///
    /// The following methods compute the effective colour of a given, possibly complex, texture.
    ///
    /// @{
    ///

        /// Compute the effective contribution of an intersection point as seen from the ray's origin, or deposits
        /// photons.
        ///
        /// Computations include any media effects between the ray's origin and the point of intersection.
        ///
        /// @remark         The computed contribution is _added_ to the value passed in `colour` (does not apply to
        ///                 photon pass).
        ///
        /// @todo           Some input parameters are non-const references.
        ///
        /// @param[in]      isect           Intersection information.
        /// @param[in,out]  resultColour    Computed colour [in,out]; during photon pass: light colour [in].
        /// @param[in,out]  resultTransm    Computed transparency; not used during photon pass.
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      photonpass      Whether to deposit photons instead of computing a colour
        ///
        void ComputeTextureColour(Intersection& isect, MathColour& resultColour, ColourChannel& resultTransm, Ray& ray, COLC weight, bool photonpass);

        /// Compute the effective colour of an arbitrarily complex texture, or deposits photons.
        ///
        /// @remark         The computed contribution _overwrites_ any value passed in `colour` (does not apply to
        ///                 photon pass).
        ///
        /// @remark         Computations do _not_ include media effects between the ray's origin and the point of
        ///                 intersection any longer.
        ///
        /// @todo           Some input parameters are non-const references or pointers.
        ///
        /// @param[in,out]  resultColour    Computed colour [out]; during photon pass: light colour [in].
        /// @param[out]     resultTransm    Computed transparency; not used during photon pass.
        /// @param[in]      texture         Texture.
        /// @param[in]      warps           Stack of warps to be applied.
        /// @param[in]      ipoint          Intersection point (possibly with earlier warps already applied).
        /// @param[in]      rawnormal       Geometric (possibly smoothed) surface normal.
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      isect           Intersection information.
        /// @param[in]      shadowflag      Whether to perform only computations necessary for shadow testing.
        /// @param[in]      photonpass      Whether to deposit photons instead of computing a colour.
        ///
        void ComputeOneTextureColour(MathColour& resultColour, ColourChannel& resultTransm, const TEXTURE *texture, std::vector<const TEXTURE *>& warps,
                                     const Vector3d& ipoint, const Vector3d& rawnormal, Ray& ray, COLC weight,
                                     Intersection& isect, bool shadowflag, bool photonpass);

        /// Compute the effective colour of an averaged texture, or deposits photons.
        ///
        /// @remark         The computed contribution _overwrites_ any value passed in `colour` (does not apply to
        ///                 photon pass).
        ///
        /// @remark         Computations do _not_ include media effects between the ray's origin and the point of
        ///                 intersection any longer.
        ///
        /// @todo           Some input parameters are non-const references or pointers.
        ///
        /// @param[in,out]  resultColour    Computed colour [out]; during photon pass: light colour [in].
        /// @param[out]     resultTransm    Computed transparency; not used during photon pass.
        /// @param[in]      texture         Texture.
        /// @param[in]      warps           Stack of warps to be applied.
        /// @param[in]      ipoint          Intersection point (possibly with earlier warps already applied).
        /// @param[in]      rawnormal       Geometric (possibly smoothed) surface normal.
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      isect           Intersection information.
        /// @param[in]      shadowflag      Whether to perform only computations necessary for shadow testing.
        /// @param[in]      photonpass      Whether to deposit photons instead of computing a colour.
        ///
        void ComputeAverageTextureColours(MathColour& resultColour, ColourChannel& resultTransm, const TEXTURE *texture, std::vector<const TEXTURE *>& warps,
                                          const Vector3d& ipoint, const Vector3d& rawnormal, Ray& ray, COLC weight,
                                          Intersection& isect, bool shadowflag, bool photonpass);

        /// Compute the effective colour of a simple or layered texture.
        ///
        /// Computations include secondary rays.
        ///
        /// @remark         The computed contribution _overwrites_ any value passed in `colour`.
        ///
        /// @remark         Computations do _not_ include media effects between the ray's origin and the point of
        ///                 intersection any longer.
        ///
        /// @remark         pov::PhotonTrace overrides this method to deposit photons instead.
        ///
        /// @todo           Some input parameters are non-const references or pointers.
        ///
        /// @param[in,out]  resultColour    Computed colour [out]; during photon pass: light colour [in].
        /// @param[out]     resultTransm    Computed transparency; not used during photon pass.
        /// @param[in]      texture         Texture.
        /// @param[in]      warps           Stack of warps to be applied.
        /// @param[in]      ipoint          Intersection point (possibly with earlier warps already applied).
        /// @param[in]      rawnormal       Geometric (possibly smoothed) surface normal.
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      isect           Intersection information.
        ///
        virtual void ComputeLightedTexture(MathColour& resultColour, ColourChannel& resultTransm, const TEXTURE *texture, std::vector<const TEXTURE *>& warps,
                                           const Vector3d& ipoint, const Vector3d& rawnormal, Ray& ray, COLC weight,
                                           Intersection& isect);

        /// Transfer the ray's differentials to the tangent plane at the hit; false when the ray has none or grazes it.
        bool TransferDifferentials(const Ray& ray, const Intersection& isect, const Vector3d& rawnormal, SurfaceDifferentials& diff) const;

        /// Derivative of the unperturbed normal across the footprint, by central differences of the object's own normal.
        void ComputeNormalDifferentials(const Intersection& isect, const Vector3d& rawnormal, SurfaceDifferentials& diff);

        /// World-space footprint of the ray's image pixel at the hit to filter pigments over; false when it has none.
        bool ComputePixelFootprint(const Intersection& isect, const std::vector<const TEXTURE *>& warps, const Vector3d& ipoint,
                                   const SurfaceDifferentials& diff, Vector3d& footX, Vector3d& footY) const;

        /// Average a pigment over the pixel footprint with adaptively added, deterministic taps; `means` is set where a tap filters.
        bool ComputeFilteredPigment(TransColour& colour, FilteredLayer& means, const PIGMENT *pigment, const std::vector<const TEXTURE *>& warps,
                                    const Vector3d& footX, const Vector3d& footY, Intersection& isect, Ray& ray, const TNORMAL *tnormal,
                                    const Vector3d& rawnormal);

        /// Texture-space point of the footprint tap at (u, v), with `tapIsect`, a copy of the hit, moved there.
        Vector3d FootprintTapPoint(DBL u, DBL v, const Vector3d& footX, const Vector3d& footY, const std::vector<const TEXTURE *>& warps,
                                   Intersection& tapIsect) const;

        /// Perturb a layer's normal at footprint taps appended to normalTaps; returns their mean, whose length is the spread's.
        Vector3d ComputeFilteredNormal(const TEXTURE *layer, const std::vector<const TEXTURE *>& warps, const Vector3d& rawnormal,
                                       const Vector3d& footX, const Vector3d& footY, Intersection& isect, const Ray& ray);

        /// The pixel footprint of the lit hit where its shadow ray crosses a surface; false without one.
        bool ShadowCrossingFootprint(const Intersection& isect, const std::vector<const TEXTURE *>& warps, const Vector3d& ipoint,
                                     const Vector3d& rawnormal, const Ray& ray, Vector3d& footX, Vector3d& footY) const;

        /// Per-footprint direction differential that a ray leaving a surface gets from one radian of its normals' tilt spread.
        double SpreadWidth(const SurfaceDifferentials& diff) const;

        /// The taps of a normal spread facing a direction, which a highlight sees: their mean direction, the length of their mean and their share.
        bool FacingSpread(const Vector3d& direction, Vector3d& normal, double& share, double& length) const;

        /// Compute the effective filtering effect of a simple or layered texture.
        ///
        /// @remark         The computed contribution _overwrites_ any value passed in `colour`.
        ///
        /// @remark         Computations do _not_ include media effects between the ray's origin and the point of
        ///                 intersection any longer.
        ///
        /// @todo           Some input parameters are non-const references or pointers.
        ///
        /// @param[out]     filtercolour    Computed filter colour.
        /// @param[in]      texture         Texture.
        /// @param[in]      warps           Stack of warps to be applied.
        /// @param[in]      ipoint          Intersection point (possibly with earlier warps already applied).
        /// @param[in]      rawnormal       Geometric (possibly smoothed) surface normal.
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[in]      isect           Intersection information.
        ///
        void ComputeShadowTexture(MathColour& filtercolour, const TEXTURE *texture, std::vector<const TEXTURE *>& warps,
                                  const Vector3d& ipoint, const Vector3d& rawnormal, const Ray& ray,
                                  Intersection& isect);

    ///
    /// @}
    ///
    //*****************************************************************************
    ///
    /// @name Reflection and Refraction Computations
    ///
    /// The following methods compute the contribution of secondary (reflected and refracted) rays.
    ///
    /// @{
    ///

        /// Shades a hit on a portal: the view beyond it where it is open and entered, the ray going on past it elsewhere.
        void TracePortal(const Portal& portal, Intersection& isect, Ray& ray, MathColour& colour, ColourChannel& transm, COLC weight,
                         const Vector3d *fold = nullptr);
        /// Traces the view through a portal entered at a hit; false where it leaves nothing to show.
        bool TracePortalView(const Portal& portal, Intersection& isect, const Ray& ray, const Vector3d& rawnormal, bool frontSide,
                             COLC weight, MathColour& view, ColourChannel& transm);

        /// Compute the refraction contribution.
        ///
        /// @remark         The computed contribution _overwrites_ any value passed in `colour`.
        ///
        /// @param[in]      finish          Object's finish.
        /// @param[in]      ipoint          Intersection point.
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[in]      normal          Effective (possibly pertubed) surface normal.
        /// @param[in]      rawnormal       Geometric (possibly smoothed) surface normal.
        /// @param[out]     colour          Computed colour.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      diff            Differentials at the hit for the reflected ray to carry, or `nullptr`.
        ///
        void ComputeReflection(const FINISH* finish, const Vector3d& ipoint, Ray& ray, const Vector3d& normal,
                               const Vector3d& rawnormal, MathColour& colour, COLC weight, const SurfaceDifferentials *diff = nullptr);

        /// Compute the refraction contribution.
        ///
        /// @remark         The computed contribution _overwrites_ any value passed in `colour`.
        ///
        /// @param[in]      finish          Object's finish.
        /// @param[in]      interior        Stack of currently effective interiors.
        /// @param[in]      ipoint          Intersection point.
        /// @param[in,out]  ray             Ray and associated information.
        /// @param[in]      normal          Effective (possibly pertubed) surface normal.
        /// @param[in]      rawnormal       Geometric (possibly smoothed) surface normal.
        /// @param[out]     colour          Computed colour.
        /// @param[out]     transm          Computed transmittance.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      tirWeight       Importance of the reflected ray if total internal reflection occurs.
        /// @param[in]      diff            Differentials at the hit for the refracted ray to carry, or `nullptr`.
        /// @param[in]      fold            Fold of the arriving ray, as @ref TraceRay takes it, for an unbent continuation.
        /// @return                         `true` if total internal reflection _did_ occur.
        ///
        bool ComputeRefraction(const FINISH* finish, Interior *interior, const Vector3d& ipoint, Ray& ray,
                               const Vector3d& normal, const Vector3d& rawnormal, MathColour& colour, ColourChannel& transm, COLC weight,
                               COLC tirWeight, const SurfaceDifferentials *diff = nullptr, const Vector3d *fold = nullptr);

        /// Compute the contribution of a single refracted ray.
        ///
        /// @remark         The computed contribution _overwrites_ any value passed in `colour`.
        ///
        /// @param[in]      finish          object's finish.
        /// @param[in]      ipoint          Intersection point.
        /// @param[in,out]  ray             Original ray and associated information.
        /// @param[in,out]  nray            Refracted ray [out] and associated information [in,out].
        /// @param[in]      ior             Relative index of refraction.
        /// @param[in]      n               Cosine of angle of incidence.
        /// @param[in]      normal          Effective (possibly pertubed) surface normal.
        /// @param[in]      rawnormal       Geometric (possibly smoothed) surface normal.
        /// @param[in]      localnormal     Effective surface normal, possibly flipped to match ray.
        /// @param[out]     colour          Computed colour.
        /// @param[out]     transm          Computed transmittance.
        /// @param[in]      weight          Importance of this computation.
        /// @param[in]      tirWeight       Importance of the reflected ray if total internal reflection occurs.
        /// @param[in]      leave           How far past the surface the refracted ray starts.
        /// @param[in]      diff            Differentials at the hit for the refracted ray to carry, or `nullptr`.
        /// @return                         `true` if total internal reflection _did_ occur.
        ///
        bool TraceRefractionRay(const FINISH* finish, const Vector3d& ipoint, Ray& ray, Ray& nray, double ior, double n,
                                const Vector3d& normal, const Vector3d& rawnormal, const Vector3d& localnormal,
                                MathColour& colour, ColourChannel& transm, COLC weight, COLC tirWeight, double leave,
                                const SurfaceDifferentials *diff = nullptr);

    ///
    /// @}
    ///
    //*****************************************************************************
    ///
    /// @name Classic Light Source Computations
    ///
    /// The following methods compute the (additional) contribution of classic lighting.
    ///
    /// @{
    ///

        /// @todo The name is misleading, as it computes all contributions of classic lighting, including highlights.
        MathColour PlainDiffuseChannels(const FINISH *finish) const;
        bool LightsAddNothing(const FINISH *finish, double attenuation) const;
        void ComputeDiffuseLight(const FINISH *finish, const Vector3d& ipoint, const  Ray& eye, const Vector3d& layer_normal, const MathColour& layer_pigment_colour,
                                 MathColour& colour, double attenuation, ObjectPtr object, double relativeIor, const Vector3d& geometricNormal);
        /// @todo The name is misleading, as it computes all contributions of classic lighting, including highlights.
        void ComputeOneDiffuseLight(const LightSource &lightsource, const Vector3d& reye, const FINISH *finish, const Vector3d& ipoint, const Ray& eye,
                                    const Vector3d& layer_normal, const MathColour& Layer_Pigment_Colour, MathColour& colour, double Attenuation, ConstObjectPtr Object, double relativeIor, int light_index = -1, const Vector3d* geometricNormal = nullptr);
        /// The ray, distance and unshadowed colour of a light; `false` if it cannot light this side of the surface.
        bool ComputeOneLightReach(const LightSource &lightsource, const FINISH *finish, const Vector3d& ipoint, const Vector3d& layer_normal, ConstObjectPtr object,
                                  double& lightsourcedepth, Ray& lightsourceray, MathColour& lightcolour, bool& backside);
        /// Filters a light's colour by what lies between it and the point.
        void TestOneLightShadow(const LightSource &lightsource, double lightsourcedepth, Ray& lightsourceray, const Vector3d& ipoint, MathColour& lightcolour, int light_index);
        /// Dims a shadow ray's colour by the media of the containers around its stretch past the last boundary.
        void DimShadowLastStretch(const LightSource& lightsource, double lightsourcedepth, double projectedDepth, const Ray& lightsourceray,
                                  MathColour& lightcolour);
        /// Starts a shadow ray in the interiors on the light's side of the receiving surface, the light `reach` along it;
        /// `shadowing` leaves out a no_shadow receiver's.
        void SetShadowStart(Ray& shadow, const Ray& eye, ConstObjectPtr object, const Vector3d& point, const Vector3d* geometricNormal,
                            double reach, bool shadowing);
        /// Adds the classic lighting of one light of the given (possibly shadowed) colour.
        void ComputeOneLightContribution(const LightSource &lightsource, const Vector3d& reye, const FINISH *finish, const Vector3d& ipoint, const Ray& eye,
                                         const Vector3d& layer_normal, const MathColour& layer_pigment_colour, MathColour& colour, double attenuation,
                                         ConstObjectPtr object, double relativeIor, double lightsourcedepth, Ray& lightsourceray,
                                         const MathColour& lightcolour, bool backside);
        /// Adds the classic lighting of a light as seen through a portal; `image` is the light under the portal's inverse map.
        void ComputePortalDiffuseLight(const LightSource& image, const Vector3d& reye, const FINISH *finish, const Vector3d& ipoint, const Ray& eye,
                                       const Vector3d& layer_normal, const MathColour& layer_pigment_colour, MathColour& colour, double attenuation,
                                       ConstObjectPtr object, double relativeIor);
        /// Whether to trace a reflection or refraction of this weight spawned by `ray`; below a gather ray, one whose share
        /// of its sample is under the ADC bailout survives in proportion to it, and `scale` compensates.
        bool SurvivesRadiosityRoulette(const Ray& ray, const Vector3d& point, double weight, unsigned int salt, double& scale);
        /// Classic lighting for radiosity rays: shadow-tests lights brightest first until the untested ones carry at most a
        /// quarter of the unshadowed light; unless they carry 5% or less, one drawn by its light then stands for them all.
        void ComputeSampledDiffuseLight(const FINISH *finish, const Vector3d& ipoint, const Ray& eye, const Vector3d& layer_normal,
                                        const MathColour& layer_pigment_colour, MathColour& colour, double attenuation, ObjectPtr object, double relativeIor, const Vector3d* geometricNormal);
        /// @todo The name is misleading, as it computes all contributions of classic lighting, including highlights.
        void ComputeFullAreaDiffuseLight(const LightSource &lightsource, const Vector3d& reye, const FINISH *finish, const Vector3d& ipoint, const Ray& eye,
                                         const Vector3d& layer_normal, const MathColour& layer_pigment_colour, MathColour& colour, double attenuation,
                                         double lightsourcedepth, Ray& lightsourceray, const MathColour& lightcolour,
                                         ConstObjectPtr object, double relativeIor, const Vector3d* geometricNormal = nullptr); // JN2007: Full area lighting

        /// Compute the direction, distance and unshadowed brightness of an unshadowed light source.
        ///
        /// Computations include spotlight falloff and distance-based attenuation.
        ///
        /// @param[in]      lightsource         Light source.
        /// @param[out]     lightsourcedepth    Distance to the light source.
        /// @param[in,out]  lightsourceray      Ray to the light source.
        /// @param[in]      ipoint              Intersection point.
        /// @param[out]     lightcolour         Effective brightness.
        /// @param[in]      forceAttenuate      `true` to immediately apply distance-based attenuation even for full
        ///                                     area lights.
        ///
        void ComputeOneLightRay(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray,
                                const Vector3d& ipoint, MathColour& lightcolour, bool forceAttenuate = false);

        void TraceShadowRay(const LightSource &light, double depth, Ray& lightsourceray, const Vector3d& point, MathColour& colour,
                            const Vector2d* areaSample = nullptr);
        void TracePointLightShadowRay(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray, MathColour& lightcolour);
        /// Shadow-tests one point of a light, `offset` from its centre: straight, or across the portal of an image.
        void TraceSampleShadowRay(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray, MathColour& lightcolour,
                                  const Vector3d& offset);
        /// Carries a light image's sample across its portal: the crossing, the pigment, the light's own cone and fade over the
        /// unfolded path, and shadows on both sides of the crossing; dark where the ray does not enter the portal.
        void TracePortalLightShadowRay(const LightSource &image, double& lightsourcedepth, Ray& lightsourceray, MathColour& lightcolour,
                                       const Vector3d& offset);
        /// Attenuates light through the media along one piece of a path through a portal, as a straight shadow ray is.
        void AttenuatePortalLightPiece(const LightSource& light, Ray& piece, double depth, MathColour& lightcolour);
        /// Dims straight light at each side short of `reach` that hands it to a partner, except `crossed` and its partner.
        void DivertPortalLight(const Ray& ray, double reach, MathColour& lightcolour, const Portal *crossed);
        /// The nearest hit on a portal's body short of `reach` through an open side, as a camera ray would enter it.
        bool FindPortalCrossing(const Portal& portal, const Ray& ray, double reach, Intersection& crossing);
        void TraceAreaLightShadowRay(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray,
                                     const Vector3d& ipoint, MathColour& lightcolour);
        void TraceAreaLightSubsetShadowRay(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray,
                                           const Vector3d& ipoint, MathColour& lightcolour, int u1, int  v1, int  u2, int  v2, int level, const Vector3d& axis1, const Vector3d& axis2);
        /// Test one point of an area light; `sample` in [0,1)^2 picks where on the light.
        void TraceAreaLightSampleShadowRay(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray,
                                           const Vector3d& ipoint, MathColour& lightcolour, const Vector2d& sample);
        void ComputeAreaLightAxes(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray,
                                  const Vector3d& ipoint, Vector3d& axis1, Vector3d& axis2);
        Vector3d AreaLightOffset(const LightSource &lightsource, double jitter_u, double jitter_v, const Vector3d& axis1, const Vector3d& axis2,
                                 int size1, int size2);
        /// The samples a lit hit takes of `samples` under weighted light sampling: scaled by its share of the pixel, at least 1.
        int WeightedLightSamples(double samples) const;
        /// An area light's grid along one axis at this hit: `size` points, fewer under weighted light sampling, never below 2.
        int WeightedAreaSize(int size) const;
        /// One emitter sample's shadow: the walk to it, then the media of the interiors it ends inside.
        void TraceEmitterSampleShadowRay(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray,
                                         MathColour& lightcolour, const Vector3d& offset);

        /// Compute the filtering effect of an object on incident light from a particular light source.
        ///
        /// Computations include any media effects between the ray's origin and the point of intersection.
        ///
        /// @todo           Some input parameters are non-const references.
        ///
        /// @param[in]      lightsource     Light source.
        /// @param[in]      isect           Intersection information.
        /// @param[in,out]  lightsourceray  Ray to the light source.
        /// @param[in,out]  colour          Computed effect on the incident light.
        ///
        void ComputeShadowColour(const LightSource &lightsource, Intersection& isect, Ray& lightsourceray,
                                 MathColour& colour);

        /// Compute the direction and distance of a single light source to a given intersection
        /// point.
        ///
        /// @remark         The `Origin` and `Direction` member of `lightsourceray` are updated, all other members are
        ///                 left unchanged; the distance is returned in a separate parameter. For cylindrical light
        ///                 sources, the values are set accordingly.
        ///
        /// @todo           The name is misleading, as it just computes direction and distance.
        ///
        /// @param[in]      lightsource         Light source.
        /// @param[out]     lightsourcedepth    Distance to the light source.
        /// @param[in,out]  lightsourceray      Ray to the light source.
        /// @param[in]      ipoint              Intersection point.
        /// @param[in]      jitter              Jitter to apply to the light source.
        ///
        void ComputeOneWhiteLightRay(const LightSource &lightsource, double& lightsourcedepth, Ray& lightsourceray,
                                     const Vector3d& ipoint, const Vector3d& jitter = Vector3d());

    ///
    /// @}
    ///
    //*****************************************************************************
    ///
    /// @name Photon Light Source Computations
    ///
    /// The following methods compute the (additional) contribution of photon-based lighting.
    ///
    /// @{
    ///

        /// @todo The name is misleading, as it computes all contributions of classic lighting, including highlights.
        void ComputePhotonDiffuseLight(const FINISH *Finish, const Vector3d& IPoint, const Ray& Eye, const Vector3d& Layer_Normal, const Vector3d& Raw_Normal,
                                       const Intersection& Isect, const MathColour& Layer_Pigment_Colour, MathColour& colour, double Attenuation,
                                       ConstObjectPtr Object, double relativeIor, PhotonGatherer& renderer, double pathWeight);

    ///
    /// @}
    ///
    //*****************************************************************************
    ///
    /// @name Material Finish Computations
    ///
    /// The following methods compute the contribution of a finish illuminated by light from a given direction.
    ///
    /// @{
    ///

        /// Fill tapExit with each tap's light-independent eye-side diffuse Fresnel factor; false where the finish has none.
        bool EyeExitTaps(const FINISH *finish, const NormalSpread& spread, const Vector3d& eyeDirection, double relativeIor);

        /// Compute the diffuse contribution of a finish illuminated by light from a given direction.
        ///
        /// @remark         The computed contribution is _added_ to the value passed in `colour`.
        ///
        /// @param[in]      finish                  Finish.
        /// @param[in]      lightDirection          Direction of incoming light.
        /// @param[in]      eyeDirection            Direction from observer.
        /// @param[in]      layer_normal            Effective (possibly pertubed) surface normal.
        /// @param[in,out]  colour                  Effective surface colour.
        /// @param[in]      light_colour            Effective light colour.
        /// @param[in]      layer_pigment_colour    Nominal pigment colour.
        /// @param[in]      attenuation             Attenuation factor to account for partial transparency.
        /// @param[in]      backside                Whether to use backside instead of frontside diffuse brightness
        ///                                         factor.
        ///
        void ComputeDiffuseColour(const FINISH *finish, const Vector3d& lightDirection, const Vector3d& eyeDirection, const Vector3d& layer_normal,
                                  MathColour& colour, const MathColour& light_colour,
                                  const MathColour& layer_pigment_colour, double relativeIor, double attenuation, bool backside,
                                  std::uint64_t key, std::uint64_t index);

        /// Compute the iridescence contribution of a finish illuminated by light from a given direction.
        ///
        /// @remark         The computed contribution is _added_ to the value passed in `colour`.
        ///
        /// @param[in]      finish          Finish.
        /// @param[in]      lightDirection  Direction of incoming light.
        /// @param[in]      eyeDirection    Direction from observer.
        /// @param[in]      layer_normal    Effective (possibly pertubed) surface normal.
        /// @param[in]      ipoint          Intersection point (possibly with earlier warps already applied).
        /// @param[in,out]  colour          Effective surface colour.
        ///
        void ComputeIridColour(const FINISH *finish, const Vector3d& lightDirection, const Vector3d& eyeDirection,
                               const Vector3d& layer_normal, const Vector3d& ipoint, MathColour& colour);

        /// Compute the Phong highlight contribution of a finish illuminated by light from a given direction.
        ///
        /// Computation uses the classic Phong highlight model.
        ///
        /// @remark         The model used is _not_ energy-conserving.
        ///
        /// @remark         The computed contribution is _added_ to the value passed in `colour`.
        ///
        /// @param[in]      finish                  Finish.
        /// @param[in]      lightDirection          Direction of ray from light source.
        /// @param[in]      eyeDirection            Direction from observer.
        /// @param[in]      layer_normal            Effective (possibly pertubed) surface normal.
        /// @param[in,out]  colour                  Effective surface colour.
        /// @param[in]      light_colour            Effective light colour.
        /// @param[in]      layer_pigment_colour    Nominal pigment colour.
        /// @param[in]      fresnel                 Whether to apply fresnel-based attenuation.
        ///
        void ComputePhongColour(const FINISH *finish, const Vector3d& lightDirection, const Vector3d& eyeDirection,
                                const Vector3d& layer_normal, MathColour& colour, const MathColour& light_colour,
                                const MathColour& layer_pigment_colour, double relativeIor);

        /// Compute the specular highlight contribution of a finish illuminated by light from a given direction.
        ///
        /// Computation uses the Blinn-Phong highlight model
        ///
        /// @remark     The model used is _not_ energy-conserving.
        ///
        /// @remark     The computed contribution is _added_ to the value passed in `colour`.
        ///
        /// @param[in]      finish                  Finish.
        /// @param[in]      lightDirection          Direction of ray from light source.
        /// @param[in]      eyeDirection            Direction from observer.
        /// @param[in]      layer_normal            Effective (possibly pertubed) surface normal.
        /// @param[in,out]  colour                  Effective surface colour.
        /// @param[in]      light_colour            Effective light colour.
        /// @param[in]      layer_pigment_colour    Nominal pigment colour.
        /// @param[in]      fresnel                 Whether to apply fresnel-based attenuation.
        ///
        void ComputeSpecularColour(const FINISH *finish, const Vector3d& lightDirection, const Vector3d& eyeDirection,
                                   const Vector3d& layer_normal, MathColour& colour, const MathColour& light_colour,
                                   const MathColour& layer_pigment_colour, double relativeIor);

    ///
    /// @}
    ///
    //*****************************************************************************
    ///

        /// Compute relative index of refraction.
        void ComputeRelativeIOR(const Ray& ray, const Interior* interior, const Vector3d& point, const Vector3d& normal, double& ior,
                                const RayInteriorVector* after = nullptr);

        /// The ratios a surface refracts by.
        struct InterfaceIor final
        {
            double ior;                      ///< index on the ray's side over the index beyond
            double dispersion;               ///< the same for dispersion
            unsigned int dispersionElements;
            double radiance;                 ///< radiance scale across it: (n / base ior) squared, the ray's side over beyond
            double leave;                    ///< how far past it the child ray starts: the tolerance where the crossing was seen, else 0
        };
        /// The one rule for the indices either side of a surface, for camera rays and photons; crosses every surface meeting there.
        void ComputeInterfaceIor(Ray& ray, Interior *interior, const Vector3d& point, const Vector3d& normal, InterfaceIor& result);

        /// How far either side of a surface other surfaces merge with it, and how far past it child rays start: small beside the
        /// coordinates and the interior's smallest extent, and at least twice the shortest hit distance where the object allows.
        double InterfaceTolerance(const Vector3d& point, const Interior *interior) const;
        /// Where other surfaces meet a hit that lets light through, hits an opaque one, else the one interface_texture picks.
        /// Returns whether it did; `shared` gets whether several faces blend there.
        bool TakeCoincident(Ray& ray, Intersection& isect, const Vector3d& normal, COLC weight, bool *shared = nullptr);
        /// Under interface_texture blend, fills `textures` with the textures of the clear faces meeting at a hit, if several.
        bool SharedFaceTextures(const Ray& ray, const Intersection& isect, const Vector3d& normal, WeightedTextureVector& textures,
                                std::unique_ptr<InterfaceCache>& sides);
        /// Whether interfaces merge coincident surfaces: version 4.0 or refraction field, with an ior or an opaque object.
        bool MergesSurfaces() const;
        /// Whether an object's plain pigment lets no light through where its surface meets `point` along the ray.
        bool OpaqueAt(ConstObjectPtr object, const Ray& ray, const Vector3d& point, double tolerance);
        /// Whether a surface's plain pigment lets any light through, or might.
        bool SurfaceTransmits(const Intersection& isect, const Ray& ray, COLC weight);
        /// Whether shading a hit needs the relative ior: it may let light through, or a finish uses Fresnel.
        bool NeedsRelativeIor(const TEXTURE *texture, ConstObjectPtr object) const;
        /// The ior where a ray holds `interiors`, by their ior_mix, else the atmosphere's; `dispersion` gets the dispersion
        /// mixed the same way, and `elements` the largest dispersion sample count among the interiors that count.
        double MixedIor(const RayInteriorVector& interiors, double *dispersion, unsigned int *elements) const;
        /// The index where a ray holds `interiors`: their mixed ior plus refraction field, whose part `offset` gets.
        double StackIndex(const RayInteriorVector& interiors, const Vector3d& point, double& offset, double *base = nullptr,
                          double *dispersion = nullptr, unsigned int *elements = nullptr);
        /// Warns once where a mean interior of ior 1 or the atmosphere's overlaps a denser one.
        void WarnThinOverlap(const RayInteriorVector& interiors, const Vector3d& point);
        /// Warns once per render for a SceneData::mediaWarningFlags bit.
        void WarnRefraction(unsigned flag, const char *format, ...);
        /// An index held at or above the smallest a curved ray may meet, warning once when it is not.
        double ClampIndex(double index, const Vector3d& point);
        bool RefractingRay(const Ray& ray) const;

        struct CurvedStep final
        {
            Vector3d origin, direction;
            double length, index;            ///< index: the refractive index at the chord's start
        };
        typedef std::vector<CurvedStep> CurvedPath;
        /// Follows a ray chord by chord to its first hit (1), none (0) or trapped (-1); `chord` ends as the last chord.
        int MarchCurvedRay(Ray& chord, RefractionField& field, double base, Intersection& isect, CurvedPath& path);
        double TraceCurvedRay(Ray& ray, RefractionField& field, MathColour& colour, ColourChannel& transm, COLC weight, bool continuedRay);
        double ShadeRay(Ray& ray, Intersection& bestisect, bool found, MathColour& colour, ColourChannel& transm, COLC weight,
                        bool continuedRay, const Vector3d *fold = nullptr);

        /// Compute Reflectivity.
        ///
        /// @remark         In Fresnel mode, light is presumed to be unpolarized on average, using
        ///                 @f$ R = \frac{1}{2} \left( R_s + R_p \right) @f$.
        ///
        void ComputeReflectivity(double& weight, MathColour& reflectivity, const MathColour& reflection_max,
                                 const MathColour& reflection_min, bool fresnel, double reflection_falloff,
                                 double cos_angle, double relativeIor);

        /// Compute metallic attenuation
        void ComputeMetallic(MathColour& colour, double metallic, const MathColour& metallicColour, double cosAngle);

        /// Compute fresnel-based reflectivity.
        void ComputeFresnel(MathColour& colour, const MathColour& rMax, const MathColour& rMin, double cos_angle, double relativeIor);

        /// Compute Fresnel reflectance term.
        ///
        /// This function computes the reflectance term _R_ of the Fresnel equations for the special
        /// case of a dielectric material and unpolarized light. The transmittance term _T_ can
        /// trivially be computed as _T=1-R_.
        ///
        /// @param[in]      cosTi           Cosine of angle between incident ray and surface normal.
        /// @param[in]      n               Relative refractive index of the material entered.
        ///
        static double FresnelR(double cosTi, double n);

        /// Compute Sky & Background Colour.
        ///
        /// @remark         The computed colour _overwrites_ any value passed in `colour` and `transm`.
        ///
        /// @param[in]      ray             Ray.
        /// @param[out]     colour          Computed sky/background colour.
        /// @param[out]     transm          Computed transmittance.
        /// @param[in]      fold            Normal on the side a reflected ray left, as @ref TraceRay takes it.
        ///
        void ComputeSky(const Ray& ray, MathColour& colour, ColourChannel& transm, const Vector3d *fold);

        /// A sky sphere pigment where a ray points; with +TF, averaged over the ray's direction footprint, folded about `fold` if given.
        /// `means` takes the mean transmitted colour where a filtered tap filters, as a surface layer's does.
        void ComputeSkyPigment(TransColour& colour, FilteredLayer& means, const PIGMENT *pigment, const Ray& ray, const Vector3d *fold);

        void ComputeFog(const Ray& ray, const Intersection& isect, MathColour& colour, ColourChannel& transm);
        double ComputeConstantFogDepth(const Ray &ray, double depth, double width, const FOG *fog);
        double ComputeGroundFogDepth(const Ray& ray, double depth, double width, const FOG *fog);
        void ComputeRainbow(const Ray& ray, const Intersection& isect, MathColour& colour, ColourChannel& transm);

        /// Compute media effect on traversing light rays.
        ///
        /// @note           This computes two things:
        ///                   - media and fog attenuation of the shadow ray (optional)
        ///                   - entry/exit of interiors
        ///                   .
        ///                 In other words, you can't skip this whole thing, because the entry/exit is important.
        ///
        void ComputeShadowMedia(Ray& light_source_ray, Intersection& isect, MathColour& resultcolour,
                                bool media_attenuation_and_interaction);

        /// Test whether an object is part of (or identical to) a given other object.
        ///
        /// @todo           The name is misleading, as the object to test against (`parent`) does not necessarily have
        ///                 to be a CSG compound object, but can actually be of any type. In that case, the function
        ///                 serves to test for identity.
        ///
        /// @param[in]      object          The object to test.
        /// @param[in]      parent          The object to test against.
        /// @return                         True if `object` is part of, or identical to, `parent`.
        ///
        bool IsObjectInCSG(ConstObjectPtr object, ConstObjectPtr parent);
        /// The light as the object receives it: a surface bounce light's own object receives its ownLight; null for none.
        const LightSource* LightOnObject(const LightSource& light, ConstObjectPtr object);


    ///
    //*****************************************************************************
    ///
    /// @name Subsurface Light Transport
    ///
    /// The following methods implement the BSSRDF approximation as outlined by Jensen et al.
    ///
    /// @{
    ///

        struct SubsurfaceThin;
        /// Method 2's log Rd at one reduced albedo, by squared optical radius in BeamRatio's layout but finer, filled as read.
        struct SubsurfaceRdTable
        {
            static const int kRdPerOctave = 16, kRdColumns = kRdPerOctave * SubsurfaceBoundary::kBeamOctaves + 1;
            double eta = 0.0; ///< the boundary's, which with the albedo defines the table; a boundary's address may be reused
            double albedo = -1.0;
            std::vector<double> logRd;
        };
        /// Per-channel constants of the diffusion profile at one shading point: method 1's classic dipole, or method 2's
        /// better dipole times beam diffusion's ratio from its boundary (see doc/PERF.md); lengths in mm.
        struct SubsurfaceProfile
        {
            PreciseMathColour scale, sigma_tr, z_r, z_v;
            std::shared_ptr<const SubsurfaceBoundary> boundary; ///< method 2's, or null for the classic dipole
            SubsurfaceDipole dipole[MathColour::channels]; ///< method 2's, in reduced mean free paths
            double extinction[MathColour::channels], extinctionSqr[MathColour::channels], beamWeight[MathColour::channels];
            double totalRatio[MathColour::channels], albedo[MathColour::channels];
            double eta = 0.0; ///< method 2's boundary's
            const float *beamRow[MathColour::channels];
            /// Method 2's extinction squared, dipole sigma, virtual depth, fluence and flux weights by lane (the last channel twice), for Rd.
            double lanes[5][4];
            /// The thread's tables for this profile's albedos, set for a gather; Rd evaluates the dipole where they are not.
            mutable SubsurfaceRdTable *table[MathColour::channels] = {};
            double FillRd(int channel, int column) const;
            void SetMethod2(const std::shared_ptr<const SubsurfaceBoundary>& boundary, const PreciseMathColour& albedo, const PreciseMathColour& extinction);
            /// With thin, times its near-face ratios (part 0), looked up at the same column as beam diffusion's.
            PreciseMathColour Rd(double distSqr, const SubsurfaceThin *thin = nullptr) const;
            PreciseMathColour RdDisc(double radius) const;
            PreciseMathColour RdEdgeShare(double inner, double outer, double d) const;
            PreciseMathColour RdTotal() const;
        };

        /// Method 2 on a part thinner than its diffusion: the multipole's ratios to the profile for the material's depth under
        /// the exit point, on its own face and through to the far one; see doc/PERF.md.
        struct SubsurfaceThin
        {
            bool active = false;
            double depth = 0.0; ///< through the material under the exit point, in mm
            const float *rows[MathColour::channels]; ///< the layer table at the albedo, or null where thick
            std::shared_ptr<const float> hold[MathColour::channels]; ///< keeps rows alive
            double depthWeight[MathColour::channels], extinctionSqr[MathColour::channels];
            bool same[MathColour::channels]; ///< whether a channel's ratios are the previous channel's
            /// Multiplies rd by the ratios at squared distance distSqr (mm^2): part 0 Rd, 1 its disc integral (radius squared), 2 Rd
            /// through, 3 its disc integral (radius squared).
            void Apply(PreciseMathColour& rd, double distSqr, int part) const;
        };
        SubsurfaceThin ssltThin;
        /// Rd tables per subsurface recursion depth, one per channel.
        SubsurfaceRdTable ssltRdTables[2][MathColour::channels];
        void AttachRdTables(const SubsurfaceProfile& profile, const TraceTicket& ticket);
        /// The layer tables this thread used last, by key, so that most lookups take no lock.
        struct SubsurfaceLayerSlot { double eta = 0.0; int step = -1, k = 0; std::shared_ptr<const float> rows; };
        static const int kLayerSlots = 32;
        SubsurfaceLayerSlot ssltLayers[kLayerSlots];

        /// A texture's subsurface layers blended as the viewer sees them: reflectance and colour weighted by each layer's
        /// opacity and filter, their sum, and the topmost layer, whose finish they scatter with.
        struct SubsurfaceLayers
        {
            MathColour reflectance, tint, weight;
            const TEXTURE *top = nullptr;
            bool bumped = false; ///< whether the top layer's normal is perturbed
            void Add(const TEXTURE *layer, const MathColour& pigment, const MathColour& visibility, bool bumps = false);
            bool Finish();
        };

        /// Where light enters the flesh: the flesh there, what the light is multiplied by (flesh times skin transmittance),
        /// and the flesh's emission times the flesh.
        struct SubsurfaceEntry
        {
            MathColour flesh{1.0}, factor{1.0}, emission;
        };

        /// The flesh and skin of one shading point, and what is looked up where light enters; see doc/PERF.md.
        struct SubsurfaceFlesh
        {
            const FINISH *finish = nullptr;
            const PIGMENT *skin = nullptr; ///< the skin's tint where light enters, when it is looked up there
            double depth = 0.0; ///< mean depth of the flesh's lookups below the surface, in scene units
            double spread = 0.0; ///< their standard deviation, in scene units
            double outside = 0.0; ///< the share of that normal curve above the surface, which the draws leave out
            double DepthAt(double draw) const;
            bool fleshAtDepth = false, emissionAtDepth = false;
            MathColour exitSkin{1.0}, entrySkin{1.0}; ///< the skin's transmittance here, and where light enters unless looked up there
            MathColour emission; ///< the flesh's emission where it is the same at every entry point
            PreciseMathColour reference{1.0}; ///< the flesh colour the looked-up one is taken relative to
            SubsurfaceEntry nearby; ///< the mean of a few entry points around this one, for light entering as it does here
            bool PerEntry() const { return fleshAtDepth || emissionAtDepth || (skin != nullptr); }
        };

        /// A subsurface sample lit by one light, before its shadow is tested.
        struct SubsurfaceCandidate
        {
            Vector3d point;
            MathColour factor, unshadowed;
            Vector3d normal, source;
            RayInteriorVector interiors;
            ConstObjectPtr whole = nullptr; ///< the object whose surface the point lies on, as shadow walks name it
            std::uint64_t key = 0;
            double bound = 0.0;
            void SetLight(const Vector3d& p, const MathColour& lightcolour);
        };

        /// An object's irradiance cloud as one shading point sees it: its levels, lights and the cells within reach.
        /// The lights of every part of a subsurface object, and which of them light each part (a light group's part has its
        /// own), in a fixed order so that every thread numbers them alike; and whether any part collects photons.
        struct SubsurfaceParts
        {
            std::vector<const LightSource*> lights;
            std::uint64_t lightsKey = 0; ///< a hash of the lights' indices, for the cloud's cell keys
            std::vector<std::vector<char>> sets;
            std::unordered_map<const void*, int> setOf;
            std::unordered_map<const void*, int> partOf; ///< each part's place in the walk of the parts, which its cloud points keep for their buried light
            std::unordered_set<const void*> sheets; ///< parts with no inside (discs, meshes with a border): no subsurface
            bool anyCollects = false;
            bool anyEntry = false; ///< whether any part's material looks up flesh or skin where light enters, so its points keep their own
            bool buried = false; ///< whether a volume light of its parts lies in a part's material, which its map points then carry
            std::shared_ptr<const surface_map::Instance> map; ///< the object's surface map, which its points come from; null for an unbounded object
            double area = 0.0; ///< on the map: the object's surface area from the map's coarsest read that finds any, in scene units squared; 0 if none does
            int depthLevel = 0; ///< on the map: the level its points are read at, from its domain_cells over its area
            double spacing = 0.0; ///< on the map: that level's spacing on this copy, in scene units
            double bridge = 0.0; ///< the widest air gap the body's light crosses as material (subsurface { bridge_gaps }), in scene units; 0 for none
        };

        struct SubsurfaceCloud
        {
            PreparedSetId preparedSetId = 0;
            ObjectPtr object = nullptr;
            const SubsurfaceFlesh *flesh = nullptr;
            bool bumps = false; ///< whether the exit point's texture perturbs the normal light enters by
            std::vector<Vector3d> bumped; ///< perturbed normals over the area the exit point's own light enters, on its INormal's side
            std::vector<double> bumpedShare; ///< each one's share of that light, by the profile at its offset
            const void *medium = nullptr; ///< the exit point's layer where it looks up flesh where light enters; null for nothing
            int sizeLevel = 0, depthLevel = kCloudNoDepthLevel; ///< on the map: depthLevel is the points' map level
            const surface_map::Instance *map = nullptr; ///< the object's surface map, for a bounded object
            int litLevel = 0; ///< on the map: the level whose cubes are the lit cells
            Vector3d origin = Vector3d(0.0); ///< where cell 0 starts: on the map its frame's origin
            SubsurfaceUnserved unserved = kUnservedSheet; ///< why the cloud could not be opened
            double size = 0.0, spacing = 0.0, reach = 0.0; ///< spacing: that of the cell holding the exit point
            bool local = false; ///< diffusion within about a pixel, or no points near: all of it is lit as the exit point is
            bool photons = false;
            bool radiosity = false; ///< the points carry the radiosity cache's light too
            double footprint = 0.0; ///< a pixel's span at the exit point, in mm
            const SubsurfaceParts *parts = nullptr;
            std::vector<const LightSource*> lights; ///< those of all its parts, which its points' shadows are kept by
            std::vector<int> exitSlot; ///< for each light of the exit point's part, its place in lights
            std::vector<MathColour> exitLight; ///< per light of the exit point's part, at the exit point, shadowed
            std::vector<Vector3d> exitDirection; ///< zero where the light sends nothing to the exit point
            std::vector<char> exitAgreed; ///< whether the light's shadow holds around the exit point
            bool edge = false; ///< the surface runs out within the ring
            std::vector<char> exitStray; ///< on a coarse cloud, whether the light's shadow at the exit point differs from its neighbours'
            bool exitShadowed = false; ///< every light on the exit point's outer side is blocked there
            mutable std::vector<double> entryEtas; ///< per light of the exit point's part, its entry IOR, while entryEtasKept
            mutable bool entryEtasKept = false; ///< within one exit point's bounce export, over its viewing directions
            std::vector<const SubsurfaceCell*> cells;
            std::vector<Vector3d> coords;
            /// Under a memory budget, where its last gather's pins start on the thread's stack of pinned cells.
            size_t pinMark = 0;
            bool internalServed = false; ///< whether the cloud gave the buried lights' radiance at the exit point, from points of its own class
            bool internalTried = false; ///< whether the cloud was read for it
            bool internalNearest = false; ///< whether it came from the nearest point of the class, none lying within the gather's reach
            std::uint64_t internalClass = 0; ///< the exit point's class (SubsurfaceInternalClass), 0 where it reads none
            MathColour internalRaw[2]; ///< that radiance, inside the surface heading out, before its exit factor, at the pivot cosine and its lean per unit cosine
        };

        /// The cloud of each subsurface recursion level, kept between shading points to save allocations.
        SubsurfaceCloud ssltClouds[2];
        /// The cells this thread's shading points have pinned with their bytes, innermost last: a nested point lets go of only its own.
        std::vector<std::pair<SpillBlock*, size_t>> ssltPins;
        size_t ssltPinnedBytes = 0; ///< what they hold
        /// While set, each cell pinned is noted here with its bytes, for the region schedule's tile footprints.
        std::vector<std::pair<SpillBlock*, size_t>> *footprint = nullptr;
    public:
        void SetFootprint(std::vector<std::pair<SpillBlock*, size_t>> *sink) { footprint = sink; }
    protected:
        size_t ssltPinFloor = 0; ///< where the pins of the point being shaded start; a gather never lets go below it
        void UnpinSubsurfaceCells(size_t mark)
        {
            for (; ssltPins.size() > mark; ssltPins.pop_back())
            {
                ssltPins.back().first->Unpin();
                ssltPinnedBytes -= ssltPins.back().second;
            }
        }
        SubsurfaceCloud ssltHelpCloud; ///< another thread's cloud with this thread's lights, while helping with its cell
        void SetUpSubsurfaceThin(const SubsurfaceCloud& cloud, const Vector3d& x, const Vector3d& n, const SubsurfaceProfile& profile, TraceTicket& ticket);
        void SetThinTables(double depth, const SubsurfaceProfile& profile, bool gate);
        double MapProbe(const SubsurfaceCloud& cloud, ConstObjectPtr part) const;
        bool MapPointOnSurface(ObjectPtr object, const surface_map::Instance& map, ConstObjectPtr leaf, const Vector3d& p, const Vector3d& n);
        /// Whether a map point on the surface faces a gap its body bridges (bridge in scene units), so it is no surface of the body's light.
        bool MapPointBridged(ObjectPtr object, const surface_map::Instance& map, ConstObjectPtr leaf, const Vector3d& p, const Vector3d& n,
                             double bridge);
        /// Whether the object lies within bridge (scene units) of p along its outward normal, from probe off p: p faces a bridged gap.
        bool BridgedFace(ObjectPtr object, const Vector3d& p, const Vector3d& outward, double probe, double bridge, TraceTicket& ticket);
        /// Whether the air past exit (a crossing where the material ends along dir, past it at `past`) is a gap the body bridges;
        /// if so, `far` is the crossing that closes it and `across` its distance from past.
        bool BridgesGap(ObjectPtr object, const Intersection& exit, const Vector3d& past, const Vector3d& dir, double bridge,
                        TraceTicket& ticket, Intersection& far, double& across);
        /// InsideByBounds, or in an air gap the cloud's body bridges.
        double FaceCosine(const Intersection& hit, const Vector3d& dir);
        bool BodyHit(ObjectPtr object, Intersection& hit, const Ray& ray, double length);
        bool MaterialAt(const SubsurfaceCloud& cloud, const Vector3d& point, const Vector3d *out);
        /// The body's bridge_gaps in scene units, resolved once per thread (on: its materials' longest diffusion length).
        double SubsurfaceBridge(ConstObjectPtr body);
        std::unordered_map<const void*, double> ssltBridges;
        /// Boundary tables by quantised relative index, for a thread with no shared subsurface cache (a scattering field's
        /// preparation resolving bridge_gaps on), so a body of many members builds each once.
        std::map<double, std::shared_ptr<const SubsurfaceBoundary>> ownBoundaries;
        bool MaterialEnd(ObjectPtr object, const Vector3d& origin, const Vector3d& dir, double reach, double probe, TraceTicket& ticket,
                         Intersection& end, double& run, double bridge, bool sceneCrossings = false);
        double SubsurfaceSingleDepth(const Intersection& out, const Intersection& first, const Vector3d& direction, double distance, TraceTicket& ticket);
        bool ComputeMapDiffusion(const Intersection& out, const Vector3d& base, const SubsurfaceProfile& profile, double ftOut,
                                 SubsurfaceCloud& cloud, MathColour& diffuse, TraceTicket& ticket, std::uint64_t key);
        /// Counts a shading point of an object for one of the render's subsurface warnings.
        void CountSubsurfaceObject(ConstObjectPtr object, SubsurfaceUnserved reason);
        std::unique_ptr<PhotonGatherer> ssltPhotonGatherers[2];
        std::vector<std::unique_ptr<PhotonGatherer>> surfacePhotonGatherers;
        size_t surfacePhotonGatherDepth = 0;
        /// The finished cells this thread has used, so it need not ask the shared cache again.
        /// The raw pointers hold only while cells are never freed mid-render: there is no eviction, the cap throws instead.
        std::unordered_map<SubsurfaceCellKey, const SubsurfaceCell*, SubsurfaceCellKeyHash> ssltCells;
        std::map<std::pair<const void*, PreparedSetId>, SubsurfaceParts> ssltParts;
        struct SubsurfaceUnservedCount { std::atomic<std::uint64_t> *shared = nullptr; std::uint64_t pending = 0; };
        std::map<std::pair<const void*, int>, SubsurfaceUnservedCount> ssltUnserved;

        struct ScreenViews;
        struct ScreenViewsDeleter final { void operator()(ScreenViews *views) const; };
        /// Tracers for the views shown on screens, made when first seen.
        std::unique_ptr<ScreenViews, ScreenViewsDeleter> screenViews;

        double ComputeFt(double cos_angle, double eta);
        void ComputeSurfaceTangents(const Vector3d& normal, Vector3d& u, Vector3d& v);
        void ComputeSSLTNormal (Intersection& Ray_Intersection);
        bool SubsurfaceEntryNormal(const Intersection& hit, const Vector3d& outward, TraceTicket& ticket, Vector3d& bumped);
        bool SubsurfaceEntryTaps(const Intersection& hit, const Vector3d& outward, double side, TraceTicket& ticket, std::vector<Vector3d>& taps,
                                 const SubsurfaceProfile *profile = nullptr, std::vector<double> *shares = nullptr);
        bool TextureEntryNormal(const TEXTURE *texture, std::vector<const TEXTURE *>& warps, const Vector3d& ipoint, const Vector3d& outward,
                                const Ray& ray, Intersection& isect, Vector3d& normal);
        bool IsSameSSLTObject(ConstObjectPtr obj1, ConstObjectPtr obj2);
        void ComputeDiffuseSampleBase(Vector3d& basePoint, const Intersection& out, const Vector3d& vOut, double avgFreeDist, TraceTicket& ticket);
        void ComputeDiffuseSamplePoint(const Vector3d& basePoint, ObjectPtr object, Intersection& in, double& sampleArea, TraceTicket& ticket,
                                       std::uint64_t key, int sample);
        ObjectPtr SubsurfaceObject(const Intersection& isect);
        void ComputeDiffuseCandidate(const LightSource& lightsource, const Intersection& in, const PreciseMathColour& rd, SubsurfaceCandidate& candidate, TraceTicket& ticket, std::uint64_t key);
        /// `object` holds the interior, `whole` is the object it belongs to and `tolerance` the hit part's stated accuracy.
        double ComputeSubsurfaceEntryIOR(const Vector3d& point, const Vector3d& normal, ConstObjectPtr object,
                                          ConstObjectPtr whole, double tolerance, const Vector3d& towardSource, TraceTicket& ticket);
        void SetSubsurfaceEmitterInteriors(const Vector3d& point, const Vector3d& normal, const Interior* interior, Ray& ray);
        void SetSubsurfaceShadowOrigin(Ray& ray, ConstObjectPtr whole, const Vector3d& point);
        void SetSubsurfaceEmitterEndpoint(const Intersection& in, const Ray& ray, double depth, SubsurfaceCandidate& candidate);
        void ComputeDiffuseAmbientContribution1(const Intersection& in, const PreciseMathColour& rd, MathColour& Total_Colour, double weight, TraceTicket& ticket);
        void ComputeSingleScatteringCandidate(const LightSource& lightsource, const Intersection& out, const PreciseMathColour& sigma_t_xo, const PreciseMathColour& sigma_s,
                                              const PreciseMathColour& weightOut, const Vector3d& bend_point, double ftOut, double cos_out_prime,
                                              SubsurfaceCandidate& candidate, TraceTicket& ticket, std::uint64_t key, bool bumps, bool internalSources);
        void ComputeSingleScatteringContribution(const Intersection& out, double dist, double ftOut, double cos_out_prime, const Vector3d& refractedREye,
                                                 const PreciseMathColour& sigma_t_xo, const PreciseMathColour& sigma_s, int numSamples, MathColour& Lo,
                                                 const std::vector<const LightSource*>& lights, const SubsurfaceCloud* cloud, const SubsurfaceFlesh& flesh,
                                                 TraceTicket& ticket, std::uint64_t key, bool bumps, bool internalSources);
        void ShadeSubsurfaceCandidates(const std::vector<const LightSource*>& lights, const SubsurfaceCandidate* candidates, int count, MathColour& total, TraceTicket& ticket,
                                       std::uint64_t key);
        MathColour DrawSubsurfaceShadows(const LightSource& lightsource, const SubsurfaceCandidate* candidates, int count, double sum, int budget, TraceTicket& ticket,
                                         std::uint64_t key);
        MathColour ComputeSubsurfaceIrradiance(const Vector3d& point, const Vector3d& normal, const std::vector<const LightSource*>& lights,
                                               int areaPoints, const Vector2d* areaShift, float* visibility, TraceTicket& ticket, std::uint64_t key,
                                               const Vector3d& geometricNormal, ConstObjectPtr object, ConstObjectPtr whole,
                                               double tolerance, const char* uses = nullptr, const Vector3d* bumped = nullptr,
                                               const double* shares = nullptr, size_t facets = 1, double lightSamples = 1.0);
        double ComputeFacetsEntry(const Vector3d& side, const Vector3d* facets, const double* shares, size_t count, const Vector3d& direction, double eta);
        const SubsurfaceParts& FindSubsurfaceParts(ObjectPtr object, PreparedSetId preparedSetId);
        double SubsurfaceTextureLength(const TEXTURE *texture, double eta, bool longest = false);
        std::string DescribeSubsurfaceObject(ConstObjectPtr object);
        bool SubsurfaceSheet(ConstObjectPtr part, bool cutter, SubsurfaceCache *shared);
        bool StepInMaterial(const SubsurfaceCloud& cloud, const Vector3d& x, const Vector3d& n, const Vector3d& p, const Vector3d& np);
        bool CreaseInMaterial(const SubsurfaceCloud& cloud, const Vector3d& x, const Vector3d& n, const Vector3d& p, const Vector3d& np);
        bool InsideByBounds(const Vector3d& point, ObjectPtr object, const Vector3d *out = nullptr);
        bool FindNearestDepth(ObjectPtr object, Intersection& isect, const Ray& ray);
        std::unordered_map<const void*, bool> ssltClosedMeshes; ///< whether a mesh met by InsideByBounds is closed
        std::unique_ptr<PhotonGatherer> cloudGatherer; ///< this thread's gatherer for lighting cloud points
        /// How far the material runs from origin along dir before it leaves the object, up to reach; see doc/PERF.md.
        double MaterialRun(ObjectPtr object, const Vector3d& origin, const Vector3d& dir, double reach, double step, double bridge, TraceTicket& ticket);
        /// How far the material runs from under the exit point x toward a direction in its tangent plane, from runs along a
        /// few directions kept for the shading point.
        double SubsurfaceEscape(const SubsurfaceCloud& cloud, const Vector3d& x, const Vector3d& n, const Vector3d& toward);
        static const int kEscapeDirections = 8;
        double ssltEscape[kEscapeDirections];
        Vector3d ssltEscapeAt, ssltEscapeAxes[2];
        bool ssltEscapeKnown = false;
        TraceTicket *ssltEscapeTicket = nullptr;
        bool SubsurfacePhotonsEnabled(ConstObjectPtr receiver, PreparedSetId preparedSetId) const;
        bool RecoverSubsurfacePhotonBoundary(const Vector3d& location, const Vector3d& normal, ObjectPtr receiver, double radius,
                                             double rootTolerance, Vector3d& outward, TraceTicket& ticket);
        bool ProbeSubsurfacePhotonBoundary(const Vector3d& location, const Vector3d& normal, ObjectPtr receiver, double tolerance,
                                           double probe, Vector3d& outward, TraceTicket& ticket);
        bool SubsurfacePhotonDeposit(const Photon& photon, const Vector3d& incoming, ObjectPtr receiver, double rootTolerance,
                                     Vector3d& outward, TraceTicket& ticket);
        /// `tolerance` is the stated accuracy of the surface part the point lies on, in world units.
        MathColour ComputeSubsurfacePhotonIrradiance(const Vector3d& point, const Vector3d& normal, ObjectPtr receiver, double tolerance,
                                                     PhotonGatherer& gatherer, TraceTicket& ticket, bool cloud);
        bool ComputeProjectedSubsurfacePhotons(const Intersection& out, const Vector3d& base, const SubsurfaceProfile& profile,
                                               const SubsurfaceFlesh& flesh, double ftOut, int samples, PhotonGatherer& gatherer,
                                               TraceTicket& ticket, std::uint64_t key, MathColour& diffuse);
        MathColour ComputeCloudExitIrradiance(const Intersection& out, const Vector3d& n, const SubsurfaceVisibility& disc, SubsurfaceCloud& cloud,
                                              bool coarse, TraceTicket& ticket, std::uint64_t key);
        PreciseMathColour ComputeCloudNearField(const Intersection& out, const Vector3d& base, const Vector3d& n, SubsurfaceCloud& cloud,
                                                const SubsurfaceProfile& profile, double radius, TraceTicket& ticket, std::uint64_t key);
        MathColour ComputeCloudExitPhotons(const Intersection& out, const Vector3d& n, const SubsurfaceCloud& cloud, TraceTicket& ticket);
        MathColour ComputeCloudExitAmbient(const Intersection& out, const Vector3d& n, const SubsurfaceCloud& cloud, TraceTicket& ticket);
        void BuildSubsurfaceCell(const SubsurfaceCloud& cloud, const SubsurfaceCellKey& key, SubsurfaceCell& cell);
        void SubsurfaceCellSteps(const SubsurfaceCloud& cloud, const SubsurfaceCellKey& key, double step[3], SubsurfaceStepTerm& finestTerm, bool& floored);
        void FinishSubsurfaceCell(SubsurfaceCell& cell, bool usable);
        void AddSubsurfaceAmbient(const SubsurfaceCloud& cloud, SubsurfaceCell& cell);
        /// Takes the cell's jobs; an idle helper returns once none is left to take, whether it ran any.
        bool WorkOnSubsurfaceCell(const SubsurfaceCloud& cloud, const SubsurfaceCellKey& key, SubsurfaceCell& cell, bool builder,
                                  bool idle = false);
        /// Runs jobs of another thread's cell, the cloud's lights at `slots` of this thread's copies of the scene's lights.
        bool HelpSubsurfaceCell(const SubsurfaceCloud& cloud, const std::vector<int>& slots, const SubsurfaceCellKey& key,
                                SubsurfaceCell& cell);
        void CastSubsurfaceLines(const SubsurfaceCloud& cloud, const SubsurfaceCellKey& key, SubsurfaceCell& cell, int job, TraceTicket& ticket);
        void TakeMapPoints(const SubsurfaceCloud& cloud, const SubsurfaceCellKey& key, SubsurfaceCell& cell);
        void RebuildMapHits(const SubsurfaceCloud& cloud, const SubsurfaceCell& cell, int first, int last, std::vector<Intersection>& hits);
        void LightSubsurfacePoints(const SubsurfaceCloud& cloud, const SubsurfaceCellKey& key, SubsurfaceCell& cell, int job, TraceTicket& ticket);
        void CollectCrossings(ObjectPtr object, const Vector3d& origin, const Vector3d& dir, double from, double to, std::vector<Intersection>& hits, TraceTicket& ticket);
        bool OpenSubsurfaceCloud(const Intersection& out, const Ray& eye, const SubsurfaceProfile& profile,
                                 const std::vector<const LightSource*>& lights, SubsurfaceCloud& cloud);
        bool GatherSubsurfaceCells(SubsurfaceCloud& cloud, const Vector3d& centre, double radius);
        const SubsurfaceCell *FindSubsurfaceCell(const SubsurfaceCloud& cloud, const Vector3d& q, bool nearestAny = false);
        bool LookupSubsurfaceVisibility(const SubsurfaceCloud& cloud, const Vector3d& q, const Vector3d& normal, SubsurfaceVisibility& visibility);
        bool ComputeSubsurfaceCloud(const Intersection& out, const Vector3d& base, const SubsurfaceProfile& profile, double ftOut, SubsurfaceCloud& cloud,
                                    MathColour& diffuse, TraceTicket& ticket, std::uint64_t key);
        /// Where the material ends along the ray; with a limit, the first crossing at or past it may stand in for the exit.
        SubsurfaceInternalBoundary SubsurfaceInternalBoundaryAt(const Vector3d& point, const Vector3d& direction,
            ConstObjectPtr object, ObjectPtr whole, TraceTicket& ticket, double limit = HUGE_VAL);
        /// face: the surface normal when point lies on the material's surface, zero for a start inside it.
        bool SubsurfaceInternalConnection(const LightSource& light, const Vector3d& point, const Vector3d& toward,
            double distance, ConstObjectPtr object, ConstObjectPtr whole, TraceTicket& ticket, const Vector3d& face);
        /// Whether point lies in object's material: inside its one body when it has one, else in its interior.
        bool ContainsSubsurfaceMaterial(const Vector3d& point, ConstObjectPtr object, PreparedSetId preparedSetId);
        /// The placed objects that carry a material, whose union ContainsSubsurfaceMaterial tests; `whole` always among them.
        const std::vector<ObjectPtr>& SubsurfaceMaterialBodies(const Interior* interior, ObjectPtr whole, PreparedSetId preparedSetId);
        std::map<std::tuple<PreparedSetId, const Interior*, ObjectPtr>, std::vector<ObjectPtr>> ssltMaterialBodies;
        /// Whether a volume light's container and a material share a volume, at bounding box resolution; see doc/PERF.md.
        bool SubsurfaceSourceOverlaps(const LightSource& light, const Interior* interior, ObjectPtr whole, PreparedSetId preparedSetId);
        std::map<std::tuple<PreparedSetId, const Interior*, ObjectPtr, const LightSource*>, bool> ssltSourceOverlaps;
        MathColour ComputeSubsurfaceInternalSource(const Intersection& out, Ray& eye, double eta,
            const PreciseMathColour& absorption, const PreciseMathColour& scattering,
            const std::vector<const LightSource*>& lights, double lightSamples, bool nested, std::uint64_t key, bool homogeneous,
            const SubsurfaceFlesh* skin, SubsurfaceInternalPart part = SubsurfaceInternalPart::kAll, bool cloud = false,
            MathColour* slope = nullptr, const char* unserved = nullptr);
        /// A buried volume light as a material receives it: the light, the emitter its paths connect to, and its share.
        struct SubsurfaceInternalSource { const LightSource* light; const Emitter* emitter; MathColour scale; };
        std::vector<SubsurfaceInternalSource> ssltScratchInternalSources;
        /// The buried lights a shading point's paths gather from, of the lights it receives.
        void CollectInternalSources(const Intersection& out, const std::vector<const LightSource*>& lights, PreparedSetId preparedSetId,
                                    std::vector<SubsurfaceInternalSource>& sources);
        /// The key under which cloud points serve each other's exit points with buried light: their sources, relative index and
        /// finish constants; never 0.
        std::uint64_t SubsurfaceInternalClass(const Intersection& out, const FINISH* finish, bool homogeneous,
                                              const std::vector<const LightSource*>& lights, PreparedSetId preparedSetId);
        /// The mean cosine inside of viewing directions cosine-weighted outside that refract in, about which a cloud point keeps its light.
        static double SubsurfaceInternalPivot(double eta);
        /// The share of cosine-weighted directions outside that refract in.
        static double SubsurfaceInternalCone(double eta);
        /// The least cosine inside of a direction refracted in from outside.
        static double SubsurfaceInternalLeast(double eta);
        /// A cloud point's paths as a line in the cosine inside: its value at the pivot cosine, and its lean in slope.
        static MathColour CloudInternalLine(const std::vector<Vector3d>& inwards, const std::vector<char>& refracted,
                                            const std::vector<double>& values, const Vector3d& normal, double eta, MathColour* slope);
        /// What a buried light's radiance inside the surface, heading out, becomes towards the eye: Ft / eta^2 by the refracted
        /// eye ray's cosine, or 0 for an eye inside the material.
        double SubsurfaceInternalExit(const Intersection& out, const Ray& eye, double eta, double* insideCosine = nullptr);
        /// The buried lights' light leaving towards the eye: the cloud's, when given. Else the eye ray's own paths, which run only
        /// when the scene asks for per-pixel paths; otherwise a point they would light stops the render, naming unserved.
        MathColour ComputeInternalAtExit(const Intersection& out, Ray& eye, double eta, const PreciseMathColour& absorption,
            const PreciseMathColour& scattering, const std::vector<const LightSource*>& lights, double lightSamples, bool nested,
            std::uint64_t key, bool homogeneous, const SubsurfaceFlesh* skin, const MathColour* scattered, const char* unserved);
        /// A cloud point's buried light: the radiance inside heading out, over cosine-weighted viewing directions, by its own
        /// material; see doc/PERF.md.
        bool CloudInternalRadiance(const Intersection& hit, const Vector3d& outward, const std::vector<const LightSource*>& lights,
                                   std::uint64_t key, TraceTicket& ticket, MathColour& value, MathColour& slope, std::uint64_t& cls);
        /// The translucency a finish carries, its untransported channels given the carried ones' mean.
        static PreciseMathColour CarriedTranslucency(const FINISH *finish);
        std::vector<const LightSource*> ssltScratchInternalLights;
        void LightCloudInternal(const SubsurfaceCloud& cloud, const SubsurfaceCellKey& key, SubsurfaceCell& cell, int k, const Intersection& hit,
                                const Vector3d& outward, const std::vector<char>& uses, TraceTicket& ticket);
        bool GatherCloudInternal(const Vector3d& x, const Vector3d& n, const Vector3d& u1, const Vector3d& u2, double farDepth,
                                 std::uint64_t cls, SubsurfaceCloud& cloud, MathColour result[2], bool* nearest);
        /// Measurement: whether ordinary surface shading is drawing a volume light of the object it shades, and whether the
        /// minimum_influence estimate is drawing its lights.
        bool emitterOwnTally = false, ssltEstimateTally = false;
        /// Counts a test of whether a light draw lies inside the material, the calls in calls and the discards in the next id.
        template<typename Test> bool TallyDiscard(IntStatsIndex calls, Test&& test);
        bool ReadCloudInternal(const Intersection& out, const Ray& eye, const Vector3d& base, const SubsurfaceProfile& profile,
                               const std::vector<const LightSource*>& lights, SubsurfaceCloud& cloud, bool opened, TraceTicket& ticket,
                               const char*& reason);
        /// `finish` gives the subsurface lit_by_tags query; null takes the object's first subsurface finish's.
        void CollectSubsurfaceLights(ConstObjectPtr object, std::vector<const LightSource*>& lights, PreparedSetId preparedSetId,
                                     const FINISH *finish = nullptr);
        void ComputeSubsurfaceScattering(const SubsurfaceLayers& layers, const Intersection& isect, Ray& Eye, double rayWeight, MathColour& colour);
        void SetUpSubsurfaceFlesh(SubsurfaceFlesh& flesh, const SubsurfaceLayers& layers, const Intersection& out, const Vector3d& inward,
                                  std::uint64_t key);
        /// The part of a layer's flesh that light entering anywhere on it looks up: its finish, depths and skin pigment.
        void SetUpEntryFlesh(SubsurfaceFlesh& flesh, const TEXTURE *layer) const;
        /// Whether a part of a subsurface body may look up flesh or skin where light enters.
        bool SubsurfaceLooksUpEntry(ConstObjectPtr part) const;
        /// The texture layer whose flesh light entering at a hit looks up, from the hit's own part; null for none.
        const TEXTURE *SubsurfaceEntryLayer(const Intersection& hit, const Vector3d& outward);
        /// While lighting a job of cloud points: the entry flesh of each layer met, so that it is set up once.
        std::vector<std::pair<const TEXTURE*, SubsurfaceFlesh>> ssltEntryFlesh;
        MathColour ComputeSubsurfaceSkin(const SubsurfaceFlesh& flesh, const Vector3d& point);
        void ComputeSubsurfaceEntry(const SubsurfaceFlesh& flesh, const Vector3d& point, const Vector3d& inward, double draw, SubsurfaceEntry& entry);
        bool SSLTComputeRefractedDirection(const Vector3d& v, const Vector3d& n, double eta, Vector3d& refracted);

    ///
    /// @}
    ///
    //*****************************************************************************
    ///

};

/// @}
///
//##############################################################################

}
// end of namespace pov

#endif // POVRAY_CORE_TRACE_H
