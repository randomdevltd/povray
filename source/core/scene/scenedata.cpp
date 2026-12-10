//******************************************************************************
///
/// @file core/scene/scenedata.cpp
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

// Unit header file must be the first file included within POV-Ray *.cpp files (pulls in config)
#include "core/scene/scenedata.h"

// C++ variants of C standard header files
//  (none at the moment)

// C++ standard header files
#include <algorithm>
#include <climits>
#include <sstream>

// POV-Ray header files (base module)
#include "base/types.h"
#include "base/version_info.h"
#include "base/image/colourspace.h"

// POV-Ray header files (core module)
#include "core/lighting/subsurface.h"
#include "core/material/noise.h"
#include "core/material/pattern.h"
#include "core/material/texture.h"
#include "core/bounding/boundingbox.h"
#include "core/bounding/bsptree.h"
#include "core/scene/atmosphere.h"
#include "core/scene/object.h"
#include "core/shape/csg.h"
#include "core/shape/portal.h"
#include "core/support/preparedcache.h"

// this must be the last file included
#include "base/povdebug.h"

namespace pov
{

PreparedSet::~PreparedSet()
{
    if (boundingSlabs != nullptr)
        Destroy_BBox_Tree(boundingSlabs);
    delete flatSlabs;
    delete tree;
    for (ObjectPtr view : views)
    {
        static_cast<CompoundObject *>(view)->children.clear();
        delete view;
    }
}

const std::vector<std::string>& EffectiveTags(ConstObjectPtr object, const std::vector<std::string> *inherited,
                                              std::vector<std::string>& merged)
{
    if (!object->inheritTags || (inherited == nullptr) || inherited->empty() ||
        std::includes(object->tags.begin(), object->tags.end(), inherited->begin(), inherited->end()))
        return object->tags;
    merged = object->tags;
    MergeTags(merged, *inherited);
    return merged;
}

void ResolveInheritedTags(ObjectPtr object, const std::vector<std::string> *inherited)
{
    if (object->inheritTags && (inherited != nullptr))
        MergeTags(object->tags, *inherited);
    object->inheritTags = false;
    if (CompoundObject *compound = dynamic_cast<CompoundObject *>(object))
        for (ObjectPtr child : compound->children)
            ResolveInheritedTags(child, &object->tags);
}

namespace
{

// A compound is never judged itself: it holds what remains of its children.
bool Excluded(const CSG *csg, const std::vector<std::string>& tags, const TagFilter& filter)
{
    return (csg == nullptr) && !MatchesTags(tags, filter);
}

TagSelection ExcludedAs(ConstObjectPtr object)
{
    return Test_Flag(object, INVERTED_FLAG) ? TagSelection::Everything : TagSelection::Empty;
}

// Whether a child with this selection is dropped from its parent, and whether it collapses the parent instead.
bool Drops(TagSelection child, bool intersection)
{
    return (child == (intersection ? TagSelection::Everything : TagSelection::Empty));
}

bool Collapses(TagSelection child, bool intersection)
{
    return (child == (intersection ? TagSelection::Empty : TagSelection::Everything));
}

void CollectTree(ObjectPtr object, std::vector<ObjectPtr>& objects)
{
    objects.push_back(object);
    if (CompoundObject *compound = dynamic_cast<CompoundObject *>(object))
        for (ObjectPtr child : compound->children)
            CollectTree(child, objects);
}

void Rebound(CSG *csg)
{
    csg->Drop_Child_Tree();
    if (!csg->Bound.empty())
        return;
    Make_BBox(csg->BBox, -BOUND_HUGE/2, -BOUND_HUGE/2, -BOUND_HUGE/2, BOUND_HUGE, BOUND_HUGE, BOUND_HUGE, false);
    csg->Compute_BBox();
    Update_Infinite_Flag(csg);
}

TagSelection PruneTagged(ObjectPtr object, const TagFilter& filter, const std::vector<std::string> *inherited,
                         TagPruning& pruning)
{
    std::vector<std::string> merged;
    const std::vector<std::string>& tags = EffectiveTags(object, inherited, merged);
    CSG *csg = dynamic_cast<CSG *>(object);
    if (Excluded(csg, tags, filter))
        return ExcludedAs(object);
    if (csg == nullptr)
        return TagSelection::Whole;
    const bool intersection = (dynamic_cast<CSGIntersection *>(csg) != nullptr);
    std::vector<TagSelection> selected;
    selected.reserve(csg->children.size());
    for (ObjectPtr child : csg->children)
    {
        selected.push_back(PruneTagged(child, filter, &tags, pruning));
        if (Collapses(selected.back(), intersection))
            return selected.back();
    }
    std::vector<ObjectPtr> kept;
    bool part = false;
    for (size_t i = 0; i < csg->children.size(); ++i)
    {
        if (Drops(selected[i], intersection))
        {
            CollectTree(csg->children[i], pruning.removed);
            Destroy_Object(csg->children[i]);
            part = true;
        }
        else
        {
            kept.push_back(csg->children[i]);
            part = part || (selected[i] == TagSelection::Part);
        }
    }
    csg->children.swap(kept);
    if (csg->children.empty())
        return intersection ? TagSelection::Everything : TagSelection::Empty;
    if (part)
    {
        Rebound(csg);
        pruning.reshaped.push_back(csg);
    }
    return part ? TagSelection::Part : TagSelection::Whole;
}

CSG *NewView(CSG *original)
{
    CSG *view;
    if (CSGMerge *merge = dynamic_cast<CSGMerge *>(original))
        view = new CSGMerge(*merge, false);
    else if (CSGIntersection *intersection = dynamic_cast<CSGIntersection *>(original))
        view = new CSGIntersection(intersection->isDifference, *intersection, false);
    else
        view = new CSGUnion(original->Type, *original, false);
    view->Type = original->Type;
    view->Trans = Copy_Transform(original->Trans);
    view->do_split = original->do_split;
    view->children.clear();
    return view;
}

// A view of a compound holding only what the filter selects; `key` records the selection for set identity.
ObjectPtr ViewTagged(ObjectPtr object, const TagFilter& filter, const std::vector<std::string> *inherited,
                     std::vector<ObjectPtr>& views, std::ostringstream& key)
{
    std::vector<std::string> merged;
    const std::vector<std::string>& tags = EffectiveTags(object, inherited, merged);
    CSG *original = static_cast<CSG *>(object);
    const bool intersection = (dynamic_cast<CSGIntersection *>(original) != nullptr);
    CSG *view = NewView(original);
    key << '(';
    for (size_t i = 0; i < original->children.size(); ++i)
    {
        ObjectPtr child = original->children[i];
        const TagSelection selected = SelectTagged(child, filter, &tags);
        if (Drops(selected, intersection))
            continue;
        key << i;
        view->children.push_back((selected == TagSelection::Part) ? ViewTagged(child, filter, &tags, views, key) : child);
        key << ',';
    }
    key << ')';
    views.push_back(view);
    return view;
}

}

TagSelection SelectTagged(ConstObjectPtr object, const TagFilter& filter, const std::vector<std::string> *inherited)
{
    if (!filter.specified)
        return TagSelection::Whole;
    std::vector<std::string> merged;
    const std::vector<std::string>& tags = EffectiveTags(object, inherited, merged);
    const CSG *csg = dynamic_cast<const CSG *>(object);
    if (Excluded(csg, tags, filter))
        return ExcludedAs(object);
    if (csg == nullptr)
        return TagSelection::Whole;
    const bool intersection = (dynamic_cast<const CSGIntersection *>(csg) != nullptr);
    bool part = false, kept = false;
    for (ConstObjectPtr child : csg->children)
    {
        const TagSelection selected = SelectTagged(child, filter, &tags);
        if (Collapses(selected, intersection))
            return selected;
        part = part || (selected != TagSelection::Whole);
        kept = kept || !Drops(selected, intersection);
    }
    if (!kept)
        return intersection ? TagSelection::Everything : TagSelection::Empty;
    return part ? TagSelection::Part : TagSelection::Whole;
}

TagSelection PruneTagged(ObjectPtr object, const TagFilter& filter, TagPruning& pruning)
{
    if (!filter.specified)
        return TagSelection::Whole;
    return PruneTagged(object, filter, nullptr, pruning);
}

TagFilter SceneData::EffectiveFilterTags(const TagFilter& requested) const
{
    return requested.specified ? requested : defaultFilterTags;
}

namespace
{
void CollectParticipatingObjects(ObjectPtr object, std::unordered_set<ConstObjectPtr>& objects)
{
    if (!objects.insert(object).second)
        return;
    if (const CompoundObject *compound = dynamic_cast<const CompoundObject *>(object))
        for (ObjectPtr child : compound->children)
            CollectParticipatingObjects(child, objects);
}
}

PreparedSetId SceneData::RegisterPreparedSet(const TagFilter& filter)
{
    auto found = preparedSetFilters.find(filter);
    if (found != preparedSetFilters.end())
        return found->second;
    std::unique_ptr<PreparedSet> set(new PreparedSet());
    std::unordered_set<ConstObjectPtr> participating;
    std::ostringstream key;
    auto appendTags = [&](const std::vector<std::string>& tags) {
        key << ':' << tags.size() << ':';
        for (const std::string& tag : tags)
            key << tag.size() << ':' << tag;
        key << ';';
    };
    for (size_t ordinal = 0; ordinal < objects.size(); ++ordinal)
    {
        ObjectPtr object = objects[ordinal];
        const TagSelection selected = SelectTagged(object, filter);
        if ((selected == TagSelection::Empty) || (selected == TagSelection::Everything))
            continue;
        key << 'o' << ordinal;
        appendTags(object->tags);
        if (selected == TagSelection::Part)
            object = ViewTagged(object, filter, nullptr, set->views, key);
        set->objects.push_back(object);
        CollectParticipatingObjects(object, participating);
    }
    // a media light takes part with the object holding its medium
    auto takesPart = [&](const LightSource *light) {
        return (participating.count(light) != 0) || ((light->emitterContainer != nullptr) && (participating.count(light->emitterContainer) != 0)); };
    for (const auto *sources : { &lightSources, &lightGroupLightSources })
        for (size_t ordinal = 0; ordinal < sources->size(); ++ordinal)
        {
            LightSource *light = (*sources)[ordinal];
            if (takesPart(light))
            {
                set->lights.push_back(light);
                key << (sources == &lightSources ? 'g' : 'l') << ordinal;
                appendTags(light->tags);
            }
        }
    // what each lit_by_tags query selects here decides which lights photons may land by
    for (size_t query = 0; query < litByQueries.size(); ++query)
    {
        key << 'q' << litByQueries[query].expression.size() << ':' << litByQueries[query].expression;
        for (size_t ordinal = 0; ordinal < lightSources.size(); ++ordinal)
            if (takesPart(lightSources[ordinal]) && litByMembers[query][ordinal])
                key << ',' << ordinal;
        for (size_t ordinal = 0; ordinal < lightGroupLightSources.size(); ++ordinal)
            if (takesPart(lightGroupLightSources[ordinal]) && litByGroupMembers[query][ordinal])
                key << ",l" << ordinal;
        key << ';';
    }
    for (size_t i = 0; i < preparedSets.size(); ++i)
        if (preparedSets[i]->photonKey == key.str())
        {
            preparedSetFilters.emplace(filter, i);
            return i;
        }
    set->surfacePhotonMap.minGatherRad = surfacePhotonMinGatherRad;
    set->surfacePhotonMap.minGatherRadMult = surfacePhotonMinGatherRadMult;
    set->mediaPhotonMap.minGatherRad = mediaPhotonMinGatherRad;
    set->mediaPhotonMap.minGatherRadMult = mediaPhotonMinGatherRadMult;
    set->photonKey = key.str();
    set->globalLightIn.assign(lightSources.size(), false);
    set->groupLightIn.assign(lightGroupLightSources.size(), false);
    set->groupPortalImages.resize(lightGroupLightSources.size());
    auto admitted = [&](const LightSource *image) { return participating.count(image->portal) != 0; };
    for (size_t i = 0; i < lightSources.size(); ++i)
        if (takesPart(lightSources[i]))
        {
            set->globalLights.push_back(i);
            set->globalLightIn[i] = true;
        }
    for (const LightSource *light : lightSources)
        if (takesPart(light))
            for (const LightSource *image : light->portalImages)
                if (admitted(image))
                    set->globalPortalImages.push_back(image);
    set->litByLights.resize(litByQueries.size());
    set->litByPortalImages.resize(litByQueries.size());
    for (size_t query = 0; query < litByQueries.size(); ++query)
        for (unsigned int i : set->globalLights)
            if (litByMembers[query][i])
            {
                set->litByLights[query].push_back(i);
                for (const LightSource *image : lightSources[i]->portalImages)
                    if (admitted(image))
                        set->litByPortalImages[query].push_back(image);
            }
    set->litByGroupIn = litByGroupMembers;
    for (size_t i = 0; i < lightGroupLightSources.size(); ++i)
    {
        set->groupLightIn[i] = takesPart(lightGroupLightSources[i]);
        set->groupLightsFiltered = set->groupLightsFiltered || !set->groupLightIn[i];
        if (set->groupLightIn[i])
            for (const LightSource *image : lightGroupLightSources[i]->portalImages)
                if (admitted(image))
                    set->groupPortalImages[i].push_back(image);
    }
    for (const Portal *mouth : portalMouths)
        if (participating.count(mouth) != 0)
            set->portalMouths.push_back(mouth);
    const PreparedSetId id = preparedSets.size();
    preparedSets.push_back(std::move(set));
    preparedSetFilters.emplace(filter, id);
    return id;
}

PreparedSetId SceneData::FindPreparedSet(const TagFilter& filter) const
{
    return preparedSetFilters.at(filter);
}

bool SceneData::LightInPreparedSet(const LightSource& light, PreparedSetId index) const
{
    const LightSource& real = (light.imageOf != nullptr) ? *light.imageOf : light;
    const std::vector<bool>& in = real.lightGroupLight ? GetPreparedSet(index).groupLightIn : GetPreparedSet(index).globalLightIn;
    return (real.index < in.size()) && in[real.index];
}

int SceneData::AddLitByQuery(const TagFilter& filter)
{
    for (size_t query = 0; query < litByQueries.size(); ++query)
        if (litByQueries[query] == filter)
            return int(query);
    litByQueries.push_back(filter);
    return int(litByQueries.size() - 1);
}

void SceneData::ResolveLitByTags()
{
    if (litByMembers.size() == litByQueries.size())
        return;
    litByMembers.assign(litByQueries.size(), std::vector<bool>(lightSources.size(), false));
    litByGroupMembers.assign(litByQueries.size(), std::vector<bool>(lightGroupLightSources.size(), false));
    for (size_t query = 0; query < litByQueries.size(); ++query)
    {
        for (size_t i = 0; i < lightSources.size(); ++i)
            litByMembers[query][i] = MatchesTags(lightSources[i]->tags, litByQueries[query]);
        for (size_t i = 0; i < lightGroupLightSources.size(); ++i)
            litByGroupMembers[query][i] = MatchesTags(lightGroupLightSources[i]->tags, litByQueries[query]);
    }
}

bool SceneData::LitBy(int query, const LightSource& light) const
{
    if (query < 0)
        return true;
    const LightSource& real = (light.imageOf != nullptr) ? *light.imageOf : light;
    const std::vector<bool>& members = (real.lightGroupLight ? litByGroupMembers : litByMembers).at(query);
    return (real.index < members.size()) && members[real.index];
}

int SceneData::SurfaceLitBy(ConstObjectPtr object)
{
    for (const TEXTURE *layer = object->Texture; layer != nullptr; layer = layer->Next)
        if (layer->Finish != nullptr)
            return (layer->Finish->LitByTags >= 0) ? layer->Finish->LitByTags : object->litByTags;
    return object->litByTags;
}

void SceneData::FinalizeScreenCameras()
{
    screenCameras.clear();
    std::unordered_set<const Camera*> seen;
    for (const std::weak_ptr<const Camera>& candidate : screenCameraCandidates)
        if (std::shared_ptr<const Camera> camera = candidate.lock())
            if (seen.insert(camera.get()).second)
                screenCameras.push_back(std::move(camera));
    screenCameraCandidates.clear();
}

SceneData::SceneData() :
    fog(nullptr),
    rainbow(nullptr),
    skysphere(nullptr),
    functionContextFactory()
{
    atmosphereIOR = 1.0;
    atmosphereDispersion = 1.0;
    backgroundColour = ToTransColour(RGBFTColour(0.0, 0.0, 0.0, 0.0, 1.0));
    ambientLight = MathColour(1.0);

    iridWavelengths = MathColour::DefaultWavelengths();

    languageVersion = POV_RAY_VERSION_INT;
    languageVersionSet = false;
    languageVersionLate = false;
    pov4Version = 400;
    warningLevel = 10; // all warnings
    legacyCharset = LegacyCharset::kUnspecified;
    noiseGenerator = kNoiseGen_RangeCorrected;
    explicitNoiseGenerator = false; // scene has not set the noise generator explicitly
    boundingMethod = 0;
    numberOfWaves = 10;
    parsedMaxTraceLevel = MAX_TRACE_LEVEL_DEFAULT;
    parsedAdcBailout = 1.0 / 255.0; // adc bailout sufficient for displays
    workingGamma.reset();
    workingGammaToSRGB.reset();
    inputFileGamma = SRGBGammaCurve::Get();
    gammaMode = kPOVList_GammaMode_None; // default setting for v3.6.2, which in turn is the default for the language

    mmPerUnit = 10;
    useSubsurface = false;
    subsurfaceSamplesDiffuse = 50;
    subsurfaceSamplesSingle = 50;
    subsurfaceUseRadiosity = false;
    subsurfaceMethod = kSubsurfaceMethodSampled;
    explicitSubsurfaceMethod = false;
    mediaBlendModes = false;
    solidBlocksInteriorMedia = true;
    interiorMedia = false;
    fieldRefraction = false;
    legacyIorStack = true;
    iorMixModes = false;
    crossedNonSurface = false;
    interfaceTexture = kInterfaceTextureAuto;
    lightSamplesByContribution = false;
    traceLimitContinues = false;
    refractionAngle = 0.5;
    domainCells = 500000.0;
    lightDomainCells = 500000.0;
    refractionDetail = 0.0;
    refractionDomainCells = 500000.0;
    surfaceDomainCells = 4096.0; // 2D node budget per surface light, independent of volume cells
    surfaceBounceDirections = 8; // default chosen by render comparison: beyond 8 the image stops changing
    machinePhotonMemory = 0.0;
    dielectrics = false;
    anyOpaque = false;
    firstMediaPrecedence = UINT_MAX;
    subsurfaceErrorBound = 0.1;
    subsurfaceMemory = kSubsurfaceUncappedMB;
    subsurfaceInternalPaths = false;

    bspMaxDepth = 0;
    bspObjectIsectCost = bspBaseAccessCost = bspChildAccessCost = bspMissChance = 0.0f;

    Fractal_Iteration_Stack_Length = 0;
    Max_Blob_Components = 1000; // TODO FIXME - this gets set in the parser but allocated *before* that in the scene data, and if it is 0 here, a malloc may fail there because the memory requested is zero [trf]
    Max_Bounding_Cylinders = 100; // TODO FIXME - see note for Max_Blob_Components
    boundingSlabs = nullptr;
    flatSlabs = nullptr;

    splitUnions = false;
    removeBounds = true;

    tree = nullptr;
}

bool SceneData::RendererDeclare(const std::string& name)
{
    static const std::set<std::string> names = { "clock_delta", "final_clock", "final_frame", "frame_number", "image_height",
                                                 "image_width", "initial_clock", "initial_frame", "input_file_name" };
    return names.count(name) != 0;
}

ScatteringFieldSettings::~ScatteringFieldSettings()
{
    if (domain != nullptr)
        Destroy_Object(domain);
}

SceneData::~SceneData()
{
    surfaceMaps.reset(); // its maps sit in the objects' slots, so it goes while they are here
    preparedSets.clear();
    lightSources.clear();
    lightGroupLightSources.clear();
    for (LightSource *light : mediaLights)
        Destroy_Object(light);
    mediaLights.clear();
    for (LightSource *image : portalLights)
        Destroy_Object(image);
    portalLights.clear();
    Destroy_Skysphere(skysphere);
    while (fog != nullptr)
    {
        FOG *next = fog->Next;
        Destroy_Fog(fog);
        fog = next;
    }
    while (rainbow != nullptr)
    {
        RAINBOW *next = rainbow->Next;
        Destroy_Rainbow(rainbow);
        rainbow = next;
    }
    if (boundingSlabs != nullptr)
        Destroy_BBox_Tree(boundingSlabs);
    delete flatSlabs;
    for (std::vector<TrueTypeFont*>::iterator i = TTFonts.begin(); i != TTFonts.end(); ++i)
        delete *i;
    // TODO: perhaps ObjectBase::~ObjectBase would be a better place
    //       to handle cleanup of individual objects ?
    Destroy_Object(objects);

    if (tree != nullptr)
        delete tree;
}

}
// end of namespace pov
