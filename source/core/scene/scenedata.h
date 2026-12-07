//******************************************************************************
///
/// @file core/scene/scenedata.h
///
/// @todo   What's in here?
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

#ifndef POVRAY_CORE_SCENEDATA_H
#define POVRAY_CORE_SCENEDATA_H

// Module config header file must be the first file included within POV-Ray unit header files
#include "core/configcore.h"
#include "core/scene/scenedata_fwd.h"

// C++ variants of C standard header files
//  (none at the moment)

// C++ standard header files
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <unordered_set>

// POV-Ray header files (base module)
#include "base/image/colourspace_fwd.h"

// POV-Ray header files (core module)
#include "core/lighting/radiosity.h"
#include "core/lighting/photonaim.h"
#include "core/lighting/progressivephotonmap.h"
#include "core/lighting/progressivevolumemap.h"
#include "core/bounding/boundingbox_fwd.h"
#include "core/scene/atmosphere_fwd.h"
#include "core/scene/camera.h"
#include "core/scene/tagfilter.h"
#include "core/lighting/scatteringfield.h"
#include "core/shape/truetype.h"

namespace pov
{

//##############################################################################
///
/// @addtogroup PovCore
///
/// @{

using namespace pov_base;

class BSPTree;
class SubsurfaceCache;
namespace surface_map { class Maps; }
struct DeferredMeshState;
class DeferredMeshPool;
class PreparedCaches;
class CacheBudget;

/// What remains of an object under a filter. An excluded object is empty space, so an excluded inverted operand, such
/// as a difference's cutter, is everything; `Part` means some descendants were removed.
enum class TagSelection { Empty, Everything, Whole, Part };

TagSelection SelectTagged(ConstObjectPtr object, const TagFilter& filter, const std::vector<std::string> *inherited = nullptr);
/// The tags an object answers to: its own, plus `inherited` (its parent's) when it inherits them; `merged` may hold them.
const std::vector<std::string>& EffectiveTags(ConstObjectPtr object, const std::vector<std::string> *inherited,
                                              std::vector<std::string>& merged);
/// Writes the effective tags into each object below `object`, once nothing will copy them as written.
void ResolveInheritedTags(ObjectPtr object, const std::vector<std::string> *inherited = nullptr);
/// What pruning took out: every object of a dropped part, recorded before it is destroyed, and each container that lost parts.
struct TagPruning final
{
    std::vector<ObjectPtr> removed;
    std::vector<ObjectPtr> reshaped;
};
/// Destroys the descendants of a parsed root that the filter removes; the root itself is left to the caller.
TagSelection PruneTagged(ObjectPtr object, const TagFilter& filter, TagPruning& pruning);

/// A photon light of a prepared set and where its method 2 photons are aimed.
struct ProgressiveAiming final
{
    LightSource* light;
    PhotonAimDomain domain;
};

struct PreparedSet final
{
    std::vector<ObjectPtr> objects;
    /// compounds rebuilt for this set with only the children it selects; they share those children
    std::vector<ObjectPtr> views;
    /// sorted by part: the outermost compound with a `bounded_by` above each part beneath one; null where a part has two
    std::vector<std::pair<ConstObjectPtr, ConstObjectPtr>> boundedAncestors;
    /// The compound a part is tested through for a bound above it, `owner` where it has two, or null where it has none.
    ConstObjectPtr BoundedAncestor(ConstObjectPtr part, ConstObjectPtr owner) const
    {
        const auto at = std::lower_bound(boundedAncestors.begin(), boundedAncestors.end(), part,
                                         [](const std::pair<ConstObjectPtr, ConstObjectPtr>& e, ConstObjectPtr key) { return e.first < key; });
        if ((at == boundedAncestors.end()) || (at->first != part))
            return nullptr;
        return (at->second != nullptr) ? at->second : owner;
    }
    std::vector<LightSource*> lights;
    /// indices into SceneData::lightSources (and each thread's copies) of the global lights in this set
    std::vector<unsigned int> globalLights;
    /// membership by LightSource::index, consulted only where a portal crossing changes set
    std::vector<bool> globalLightIn, groupLightIn;
    bool groupLightsFiltered = false;
    bool UsesGroupLight(unsigned int index) const { return !groupLightsFiltered || groupLightIn[index]; }
    std::vector<const LightSource*> globalPortalImages;
    /// by lit_by_tags query: the global lights of this set it selects, and those lights' images through portals in this set
    std::vector<std::vector<unsigned int>> litByLights;
    std::vector<std::vector<const LightSource*>> litByPortalImages;
    /// The global lights a block with this lit_by_tags query receives here; -1 for no query, all of them.
    const std::vector<unsigned int>& Lights(int query) const { return (query < 0) ? globalLights : litByLights[query]; }
    const std::vector<const LightSource*>& PortalImages(int query) const { return (query < 0) ? globalPortalImages : litByPortalImages[query]; }
    /// by lit_by_tags query, then group light index: whether the query selects that group light
    std::vector<std::vector<bool>> litByGroupIn;
    /// Whether a group member with this lit_by_tags query receives the group light here: both the set and the query must allow it.
    bool UsesGroupLight(unsigned int index, int query) const { return UsesGroupLight(index) && ((query < 0) || litByGroupIn[query][index]); }
    /// by group light index: that light's images through portals in this set
    std::vector<std::vector<const LightSource*>> groupPortalImages;
    std::vector<const Portal*> portalMouths;
    PhotonMap surfacePhotonMap;
    PhotonMap mediaPhotonMap;
    ProgressivePhotonMap progressiveSurface;
    ProgressiveVolumePhotonMap progressiveMedia;
    std::vector<ProgressivePhotonFeedback> progressiveFeedback;
    std::vector<ProgressiveAiming> progressiveAiming;
    std::string photonKey;
    unsigned int boundingMethod = 0;
    unsigned int numberOfFiniteObjects = 0;
    unsigned int numberOfInfiniteObjects = 0;
    /// with `mediaBounded`, every point an interior with media can contain lies in `mediaBounds`
    bool mediaBounded = false;
    BoundingBox mediaBounds;
    BBOX_TREE *boundingSlabs = nullptr;
    FlatBBoxTree *flatSlabs = nullptr;
    BSPTree *tree = nullptr;
    unsigned int nodes = 0, splitNodes = 0, objectNodes = 0, emptyNodes = 0, maxObjects = 0, maxDepth = 0, aborts = 0;
    float averageObjects = 0.0f, averageDepth = 0.0f, averageAborts = 0.0f, averageAbortObjects = 0.0f;

    ~PreparedSet();
};

/// Class holding scene specific data.
///
/// "For private use by Scene, View and Renderer classes only!
/// This class just provides access to scene specific data
/// needed in many parts of the code. Be aware that while most
/// data is members are public, they shall **not** be modified
/// carelessly. Code from POV-Ray v3.6 and earlier does depend
/// on simple access of this data all over the old code, so
/// this provides an efficient way to reuse all the old code.
/// By no means shall this way of data access be used for any
/// other newly created classes!!!"
///
/// Which texture a clear face shared by several objects shows.
enum InterfaceTexture
{
    kInterfaceTextureAuto  = -1, ///< not set: far before language version 4.0, blend from it
    kInterfaceTextureFar   = 0,  ///< the object the ray enters there
    kInterfaceTextureNear  = 1,  ///< the object the ray leaves there
    kInterfaceTextureBlend = 2,  ///< the mean of every object's texture there
};

class SceneData
{
    public:
        mutable std::atomic<unsigned> mediaWarningFlags{0};

        /// the prepared media cell limit in effect: the larger of the scene's and the machine's
        /// The cap on a prepared grid that belongs to no single medium or light: twice the scene's default domain_cells.
        double PreparedCellLimit() const { return 2.0 * domainCells; }

        typedef std::map<std::string, std::string> DeclaredVariablesMap;

        /// Destructor.
        virtual ~SceneData();

        /// list of all shape objects
        std::vector<ObjectPtr> objects;
        TagFilter defaultFilterTags;
        TagFilter parseFilterTags;
        /// meshes recorded during parsing, in source order, and how many of them a geometry query built then
        std::vector<std::weak_ptr<DeferredMeshState>> deferredMeshes;
        std::shared_ptr<std::atomic<bool>> meshBuildCancelled = std::make_shared<std::atomic<bool>>(false);
        unsigned int deferredMeshesBuiltForQueries = 0;
        unsigned int deferredMeshesQueriedBuiltAhead = 0;
        /// meshes left to the mesh build task: a function tests an object or runs a function a snapshot cannot take
        unsigned int deferredMeshesLeftToTask = 0;
        /// threads that build recorded meshes while the parser runs, when eager preparation is on
        std::shared_ptr<DeferredMeshPool> meshPool;
        /// prepared media density grids the eager threads build, with each job that works on one
        std::vector<std::pair<std::shared_ptr<DeferredMeshState>, std::shared_ptr<Media::EagerField>>> eagerMediaFields;
        /// caches whose density a snapshot cannot take (an object test or a foreign function)
        std::vector<std::weak_ptr<Media::FastCache>> eagerMediaUnsafe;
        /// where prepared caches are saved and loaded (Save_Caches, Cache_Path), empty when they are not; Cache_Verify
        std::string preparedCacheDirectory;
        bool preparedCacheVerify = false;
        /// media caches of the key this parse is expected to give exist, so eager threads leave media grids to be loaded
        bool preparedCachesFound = false;
        /// a key known before the parse (build, settings, declares, scene file name), under which a manifest predicts the scene key
        std::uint64_t preparedCachePreKey = 0;
        /// Cache_Max_Size in bytes, 0 for no cap
        std::uint64_t preparedCacheMaxBytes = 0;
        /// the render settings a parse reads, and the renderer-provided declares it read, both part of the cache key
        std::string preparedCacheSettings;
        std::set<std::string> rendererDeclaresRead;
        /// the parse read the time of day (`now`), so nothing it prepared can be reused
        bool readsTime = false;
        /// built once the preparation knows the scene's inputs; null when caches are off
        std::shared_ptr<PreparedCaches> preparedCaches;
        /// Max_Cache_Memory: the budget every large cache is counted against, spilling to disk past it; null when unset
        std::shared_ptr<CacheBudget> cacheBudget;
        /// Whether a declare is one the renderer provides (image size, clock, frames, input file name) rather than the user.
        static bool RendererDeclare(const std::string& name);
        POV_LONG meshQueryRealTime = 0, meshQueryCpuTime = 0; ///< milliseconds the parser spent on builds for geometry queries
        std::vector<std::unique_ptr<PreparedSet>> preparedSets;
        std::map<TagFilter, PreparedSetId> preparedSetFilters;
        unsigned int maxPreparedSetFiniteObjects = 0;

        TagFilter EffectiveFilterTags(const TagFilter& requested) const;
        PreparedSetId RegisterPreparedSet(const TagFilter& filter);
        PreparedSetId FindPreparedSet(const TagFilter& filter) const;
        PreparedSet& GetPreparedSet(PreparedSetId index) { return *preparedSets.at(index); }
        const PreparedSet& GetPreparedSet(PreparedSetId index) const { return *preparedSets.at(index); }
        bool LightInPreparedSet(const LightSource& light, PreparedSetId index) const;
        /// lit_by_tags queries, one entry per distinct expression; a block names its own by index, -1 when it has none
        std::vector<TagFilter> litByQueries;
        /// the scene's scattering_field blocks, in parse order
        std::vector<std::unique_ptr<ScatteringFieldSettings>> scatteringFields;
        /// Scattering_Field_Dump (else the environment variable POV_SCATTERING_FIELD_DUMP): where each field writes its grid
        /// and reads the check tool's given sources and probes, for tools/scattering-field; empty for none
        std::string scatteringFieldDump;
        /// by query, then by LightSource::index of a global light: whether the light's tags match; see ResolveLitByTags
        std::vector<std::vector<bool>> litByMembers;
        /// the same by LightSource::index of a group light; a group light reaches a member only if its query selects it too
        std::vector<std::vector<bool>> litByGroupMembers;
        int AddLitByQuery(const TagFilter& filter);
        /// Matches every query against the global and group lights' final tags; runs once, before the first prepared set.
        void ResolveLitByTags();
        /// Whether a block with this query receives the light; -1 receives every light.
        bool LitBy(int query, const LightSource& light) const;
        /// The query an object's surface answers to: its first finish's own, else the object's.
        static int SurfaceLitBy(ConstObjectPtr object);
        /// Whether the light lights the object's surface, which is what photons from it need to aim at or land on the object.
        bool LightsSurface(const LightSource& light, ConstObjectPtr object) const { return LitBy(SurfaceLitBy(object), light); }
        void FinalizeScreenCameras();
        /// list of all global light sources
        std::vector<LightSource*> lightSources;
        /// list of all lights that are part of light groups
        std::vector<LightSource*> lightGroupLightSources;
        /// lights made from emitting media, which own them; each is also in lightSources or lightGroupLightSources
        std::vector<LightSource *> mediaLights;
        /// lights as seen through portals, owned here; empty when no light reaches through a portal
        std::vector<LightSource*> portalLights;
        /// every portal mouth with an open side; empty in a scene without portals
        std::vector<const Portal*> portalMouths;
        /// factory generating contexts for legacy VM-based functions in scene
        GenericFunctionContextFactoryIPtr functionContextFactory;
        /// atmosphere index of refraction
        DBL atmosphereIOR;
        /// atmosphere dispersion
        DBL atmosphereDispersion;
        /// atmospheric media
        std::vector<Media> atmosphere;
        /// background color - TODO - allow pattern here (useful for background image maps) [trf]
        TransColour backgroundColour; // may have a filter/transmit component (but filter is ignored)
        /// ambient light in scene
        MathColour ambientLight;
        /// TODO - what is this again? [trf]
        MathColour iridWavelengths;
        /// fog in scene
        Fog_Struct *fog;
        /// rainbow in scene
        Rainbow_Struct *rainbow;
        /// skysphere around scene
        Skysphere_Struct *skysphere;
        /// language version to assume
        int languageVersion;
        /// true if a #version statement has been encountered
        bool languageVersionSet;
        /// true if the first #version statement was found after other declarations
        bool languageVersionLate;
        /// warning level
        int warningLevel;
        /// legacy `charset` global setting
        LegacyCharset legacyCharset;
        /// default noise generator to use
        int noiseGenerator;
        /// whether or not the noise generator was explicitly set by the scene - TODO FIXME remove [trf]
        bool explicitNoiseGenerator;
        /// bounding method selector
        unsigned int boundingMethod;
        /// the render's thread count (+WT), for preparation work that splits into independent parts
        unsigned int workThreads = 1;
        /// Working gamma.
        pov_base::SimpleGammaCurvePtr workingGamma;
        /// Working gamma to sRGB encoding/decoding.
        pov_base::GammaCurvePtr workingGammaToSRGB;
        /// Default assumed decoding gamma of input files.
        SimpleGammaCurvePtr inputFileGamma;
        /// What gamma mode to use.
        /// One of kPOVList_GammaMode_*.
        int gammaMode;

        /// distance scaling factor for subsurface scattering effects
        DBL mmPerUnit;

        /// whether the scene should be rendered with alpha channel
        bool outputAlpha;

        /// whether to use subsurface light transport
        bool useSubsurface;
        /// samples for subsurface scattering diffuse contribution
        int subsurfaceSamplesDiffuse;
        /// samples for subsurface scattering single scattering contribution
        int subsurfaceSamplesSingle;
        /// whether to compute radiosity contribution to subsurface effects
        bool subsurfaceUseRadiosity;
        /// how subsurface light is found where a finish does not say: kSubsurfaceMethodSampled or kSubsurfaceMethodPointCloud
        int subsurfaceMethod;
        bool explicitSubsurfaceMethod;

        /// whether any medium mixes other than by adding, has a priority, or an interior clears
        bool mediaBlendModes;
        /// whether a non-hollow interior on a ray hides interior media too, as before language version 4.0
        bool solidBlocksInteriorMedia;
        /// whether any object carries interior media
        bool interiorMedia;
        /// whether any interior has a refraction field, so rays curve where it varies
        bool fieldRefraction;
        /// whether surfaces refract by the innermost interior entered, as before language version 4.0
        bool legacyIorStack;
        /// whether any interior's ior_mix is surface or replace, so overlaps need more than the mean
        bool iorMixModes;
        /// whether an object that is not guaranteed opaque has an ior_mix other than surface
        bool crossedNonSurface;
        /// which texture a clear face shared by several objects shows: an InterfaceTexture
        int interfaceTexture;
        /// whether a finish that states no light_samples mode samples by contribution (from #version 4.0)
        bool lightSamplesByContribution;
        /// whether a ray at max_trace_level is shaded locally with its transmitted part continued straight, not black (from #version 4.0)
        bool traceLimitContinues;
        /// the largest change of direction, in degrees, a curved ray takes in one step
        double refractionAngle;
        /// the default cell budget of a medium's domain (#default { media { domain_cells } })
        double domainCells;
        /// the default cell budget of an interior light (#default { interior { light { domain_cells N } } })
        double lightDomainCells;
        /// the default detail of a refraction field (#default { refraction { detail D } }), in scene units; 0 is auto
        double refractionDetail;
        /// the default cell budget of a refraction field (#default { refraction { domain_cells N } })
        double refractionDomainCells;
        /// the node budget of each surface light (#default { light { domain_cells N } })
        double surfaceDomainCells;
        /// the view directions of each surface bounce point (#default { light { bounce { view_directions N } } })
        unsigned surfaceBounceDirections;
        // Every surface map of this render, made empty when preparation starts.
        std::shared_ptr<surface_map::Maps> surfaceMaps;
        /// the machine's method 2 photon memory ceiling in GB (INI/CLI Photon_Memory); zero when not given
        double machinePhotonMemory;
        /// whether any interior has an ior or dispersion other than the atmosphere's, or refracting media
        bool dielectrics;
        /// whether any object is guaranteed opaque
        bool anyOpaque;
        /// the lowest Interior::precedence of any interior with media
        unsigned int firstMediaPrecedence;
        /// point-cloud method: how coarsely far groups of points may be summed as one
        double subsurfaceErrorBound;
        /// point-cloud method: the memory all clouds may take, in MB, past which the render stops; 0, the default,
        /// leaves the clouds uncapped
        double subsurfaceMemory;
        bool subsurfaceInternalPaths; ///< walk each shading point's own buried-light paths at render time instead of reading the cloud: a reference

        // ********************************************************************************
        // temporary variables for BSP testing ... we may or may not keep these in future
        // releases, depending on whether or not a valid need for them has been demonstrated.
        // ********************************************************************************
        unsigned int bspMaxDepth;
        float bspObjectIsectCost;
        float bspBaseAccessCost;
        float bspChildAccessCost;
        float bspMissChance;

        /// set if real-time raytracing is enabled.
        bool realTimeRaytracing;

        // ********************************************************************************
        // Old globals from v3.6 and earlier are temporarily kept below. Please carefully
        // consider what is added and mark it accordingly if it needs to go away again
        // prior to final release! [trf]
        // ********************************************************************************

        /// number of waves to use in waves and ripples pattern
        unsigned int numberOfWaves;

        /// maximum trace recursion level allowed
        unsigned int parsedMaxTraceLevel;
        /// adc bailout
        DBL parsedAdcBailout;
        /// radiosity settings
        SceneRadiositySettings radiositySettings;

        double surfacePhotonMinGatherRad = 0.0;
        double surfacePhotonMinGatherRadMult = 1.0;
        double mediaPhotonMinGatherRad = 0.0;
        double mediaPhotonMinGatherRadMult = 1.0;

        ScenePhotonSettings photonSettings; // TODO FIXME - is modified! [trf]

        // TODO - decide if we want to keep this here
        // (we can't move it to the parser though, as part of the data needs to survive into rendering)
        std::vector<TrueTypeFont*> TTFonts;

        // name of the parsed file
        UCS2String inputFile; // TODO - handle differently
        UCS2String headerFile;
        /// Where a 4.0 scene writes the classic SDL it was lowered to (testing aid), if not empty.
        UCS2String pov4LoweredFile;
        /// Language version a 4.0 scene runs under, normally 400 (testing aid).
        int pov4Version;

        /// Aspect ratio of the output image.
        DBL aspectRatio;

        int defaultFileType;

        FrameSettings frameSettings; // TODO - move ???
        DeclaredVariablesMap declaredVariables; // TODO - move to parser
        Camera parsedCamera; // TODO - handle differently or move to parser
        bool clocklessAnimation; // TODO - this is support for an experimental feature and may be changed or removed
        std::vector<Camera> cameras; // TODO - this is support for an experimental feature and may be changed or removed
        /// Some accepted camera has an output block: those cameras are collected into `cameras`, each rendered as its own view.
        bool multipleCameras = false;
        /// The cameras of the scene's screens, one per screen block parsed.
        std::vector<std::shared_ptr<const Camera>> screenCameras;
        std::vector<std::weak_ptr<const Camera>> screenCameraCandidates;

        // this is for fractal support
        int Fractal_Iteration_Stack_Length; // TODO - move somewhere else
        int Max_Blob_Components; // TODO - move somewhere else
        // lathe and sor support (bounding cylinders)
        unsigned int Max_Bounding_Cylinders; // TODO - move somewhere else
        BBOX_TREE *boundingSlabs;
        FlatBBoxTree *flatSlabs;

        // TODO FIXME move to parser somehow
        bool splitUnions; // INI option, defaults to false
        bool removeBounds; // INI option, defaults to true

        // experimental
        BSPTree *tree;
        unsigned int numberOfFiniteObjects;
        unsigned int numberOfInfiniteObjects;

        // BSP statistics // TODO - not sure if this is the best place for stats
        unsigned int nodes, splitNodes, objectNodes, emptyNodes, maxObjects, maxDepth, aborts;
        float averageObjects, averageDepth, averageAborts, averageAbortObjects;


        /// Convenience function to determine the effective SDL version.
        ///
        /// Given that version v3.7 and later require the first statement in the file to be
        /// a `#version` statement, the absence of such a statement can be presumed to
        /// indicate a pre-v3.7 scene; this function assumes v3.6.2 in that case
        /// (which was the latest version before v3.7.0).
        /// @note       It is recommended to use this function only where behaviour differs
        ///             significantly from pre-v3.7 versions.
        /// @return     The current language version in integer format (e.g. 370 for v3.7.0)
        ///             if explicitly specified, or 362 otherwise.
        ///
        inline unsigned int EffectiveLanguageVersion() const
        {
            if (languageVersionSet)
                return languageVersion;
            else
                return 362;
        }

        /// Create new scene specific data.
        SceneData();

    private:

        SceneData(const SceneData&) = delete;
        SceneData& operator=(const SceneData&) = delete;
};

/// @}
///
//##############################################################################

}
// end of namespace pov

#endif // POVRAY_CORE_SCENEDATA_H
