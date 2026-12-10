//******************************************************************************
///
/// @file backend/control/scene.cpp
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
#include "backend/control/scene.h"

// C++ variants of C standard header files
//  (none at the moment)

// C++ standard header files
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <sstream>

// Boost header files
#include <boost/bind.hpp>

// POV-Ray header files (base module)
#include "base/image/colourspace.h"
#include "base/stringutilities.h"

// POV-Ray header files (core module)
#include "core/scene/tracethreaddata.h"
#include "core/shape/mesh.h"
#include "core/shape/portal.h"
#include "core/support/cachebudget.h"
#include "core/support/preparedcache.h"

// POV-Ray header files (POVMS module)
#include "povms/povmscpp.h"
#include "povms/povmsid.h"

// POV-Ray header files (parser module)
#include "parser/parsertypes.h"

// POV-Ray header files (backend module)
#include "backend/bounding/boundingtask.h"
#include "backend/control/parsertask.h"
#include "backend/povray.h"
#include "backend/scene/backendscenedata.h"
#include "backend/scene/view.h"

// this must be the last file included
#include "base/povdebug.h"

namespace pov
{

using std::min;
using std::max;

Scene::Scene(POVMSAddress backendAddr, POVMSAddress frontendAddr, RenderBackend::SceneId sid) :
    sceneData(new BackendSceneData()),
    stopRequsted(false),
    parserControlThread(nullptr)
{
    sceneData->tree = nullptr;
    sceneData->sceneId = sid;
    sceneData->backendAddress = backendAddr;
    sceneData->frontendAddress = frontendAddr;
}

Scene::~Scene()
{
    stopRequsted = true; // NOTE: Order is important here, set this before stopping the queue!
    parserTasks.Stop();

    if (parserControlThread != nullptr)
        parserControlThread->join();
    delete parserControlThread;
    StopMeshPool();

    for(std::vector<TraceThreadData*>::iterator i(sceneThreadData.begin()); i != sceneThreadData.end(); i++)
        delete (*i);
    sceneThreadData.clear();
}

void Scene::StartParser(POVMS_Object& parseOptions)
{
    size_t seed = 0; // TODO

    // A scene can only be parsed once
    if (parserControlThread == nullptr)
        parserControlThread = new std::thread(boost::bind(&Scene::ParserControlThread, this));
    else
        return;

    if (parseOptions.Exist(kPOVAttrib_Version))
    {
        sceneData->languageVersion = clip(int(parseOptions.GetFloat(kPOVAttrib_Version) * 100.0f + .5f), 100, 10000);
        sceneData->languageVersionSet = true;
    }

    sceneData->warningLevel = clip(parseOptions.TryGetInt(kPOVAttrib_WarningLevel, 9), 0, 9);

    // the frontend has checked it is a positive number; it overrides POV_PHOTON_MEMORY and the scene's photon_memory
    sceneData->machinePhotonMemory = parseOptions.TryGetFloat(kPOVAttrib_PhotonMemory, 0.0);

    // Max_Cache_Memory, else POV_CACHE_MEMORY, in whole MB (MiB): one budget for every large cache, spilling past it; none by default
    long long cacheMemory = parseOptions.TryGetInt(kPOVAttrib_MaxCacheMemory, 0);
    if (cacheMemory <= 0)
    {
        const char *text = std::getenv("POV_CACHE_MEMORY");
        if ((text != nullptr) && (*text != '\0'))
        {
            char *end = nullptr;
            errno = 0;
            cacheMemory = std::strtoll(text, &end, 10);
            if ((end == text) || (*end != '\0') || (errno != 0) || (cacheMemory <= 0))
                throw POV_EXCEPTION(kParamErr, "POV_CACHE_MEMORY must be a whole number of MB (MiB) greater than zero.");
        }
    }
    if (cacheMemory > 0)
    {
        // the spill file's live sections are capped by Cache_Max_Size, as the saved caches are; 0 leaves both uncapped
        const float spillGiB = parseOptions.TryGetFloat(kPOVAttrib_CacheMaxSize, float(PreparedCaches::kDefaultMaxBytes >> 30));
        const std::uint64_t spillCap = (spillGiB > 0.0f) ? std::uint64_t(double(spillGiB) * double(std::uint64_t(1) << 30)) : 0;
        sceneData->cacheBudget = std::make_shared<CacheBudget>(CacheBudget::FromMegabytes(cacheMemory),
                                                               UCS2toSysString(parseOptions.TryGetUCS2String(kPOVAttrib_SpillPath, "spill")),
                                                               false, spillCap,
                                                               unsigned(clip<int>(parseOptions.TryGetInt(kPOVAttrib_MaxRenderThreads, 1), 1, SIGNED16_MAX)));
    }

    sceneData->inputFile = parseOptions.TryGetUCS2String(kPOVAttrib_InputFile, "object.pov");
    sceneData->headerFile = parseOptions.TryGetUCS2String(kPOVAttrib_IncludeHeader, "");
    sceneData->pov4LoweredFile = parseOptions.TryGetUCS2String(kPOVAttrib_Pov4LoweredFile, "");
    if (parseOptions.Exist(kPOVAttrib_Pov4Version))
        sceneData->pov4Version = clip(int(parseOptions.GetFloat(kPOVAttrib_Pov4Version) * 100.0f + .5f), 100, 400);

    DBL outputWidth  = parseOptions.TryGetFloat(kPOVAttrib_Width, 160);
    DBL outputHeight = parseOptions.TryGetFloat(kPOVAttrib_Height, 120);
    sceneData->aspectRatio = outputWidth / outputHeight;

    sceneData->defaultFileType = parseOptions.TryGetInt(kPOVAttrib_OutputFileType, DEFAULT_OUTPUT_FORMAT); // TODO - should get DEFAULT_OUTPUT_FORMAT from the front-end
    sceneData->clocklessAnimation = parseOptions.TryGetBool(kPOVAttrib_ClocklessAnimation, false); // TODO - experimental code

    sceneData->splitUnions = parseOptions.TryGetBool(kPOVAttrib_SplitUnions, false);
    sceneData->removeBounds = parseOptions.TryGetBool(kPOVAttrib_RemoveBounds, true);
    sceneData->boundingMethod = clip<int>(parseOptions.TryGetInt(kPOVAttrib_BoundingMethod, 1), 1, 2);
    if(parseOptions.TryGetBool(kPOVAttrib_Bounding, true) == false)
        sceneData->boundingMethod = 0;

    sceneData->outputAlpha = parseOptions.TryGetBool(kPOVAttrib_OutputAlpha, false);
    if (!sceneData->outputAlpha)
        // if we're not outputting an alpha channel, precompose the scene background against a black "background behind the background"
        // (NB: Here, background color is still at its default of <0,0,0,0,1> = full transparency; we're changing that to opaque black.)
        sceneData->backgroundColour.Clear();

    // NB a value of '0' for any of the BSP parameters tells the BSP code to use its internal default
    sceneData->bspMaxDepth = parseOptions.TryGetInt(kPOVAttrib_BSP_MaxDepth, 0);
    sceneData->bspObjectIsectCost = clip<float>(parseOptions.TryGetFloat(kPOVAttrib_BSP_ISectCost, 0.0f), 0.0f, HUGE_VAL);
    sceneData->bspBaseAccessCost = clip<float>(parseOptions.TryGetFloat(kPOVAttrib_BSP_BaseAccessCost, 0.0f), 0.0f, HUGE_VAL);
    sceneData->bspChildAccessCost = clip<float>(parseOptions.TryGetFloat(kPOVAttrib_BSP_ChildAccessCost, 0.0f), 0.0f, HUGE_VAL);
    sceneData->bspMissChance = clip<float>(parseOptions.TryGetFloat(kPOVAttrib_BSP_MissChance, 0.0f), 0.0f, 1.0f - EPSILON);

    sceneData->realTimeRaytracing = parseOptions.TryGetBool(kPOVAttrib_RealTimeRaytracing, false);
    if (parseOptions.Exist(kPOVAttrib_FilterTags))
    {
        try
        {
            sceneData->parseFilterTags = ParseTagFilter(parseOptions.GetString(kPOVAttrib_FilterTags));
        }
        catch (const std::runtime_error& error)
        {
            throw POV_EXCEPTION(kParamErr, std::string("Invalid Filter_Tags: ") + error.what());
        }
    }

    if(parseOptions.Exist(kPOVAttrib_Declare) == true)
    {
        POVMS_List ds;

        parseOptions.Get(kPOVAttrib_Declare, ds);
        for(int i = 1; i <= ds.GetListSize(); i++)
        {
            std::ostringstream sstr;
            POVMS_Attribute a;
            POVMS_Object d;

            ds.GetNth(i, d);
            d.Get(kPOVAttrib_Value, a);
            switch (a.Type())
            {
                case kPOVMSType_CString:
                    sstr << "\"" + d.TryGetString(kPOVAttrib_Value, "") + "\"";
                    break;

                case kPOVMSType_Float:
                    if (d.Exist(kPOVAttrib_ValueText))
                        sstr << d.TryGetString(kPOVAttrib_ValueText, "0");
                    else
                    {
                        const float f = d.TryGetFloat(kPOVAttrib_Value, 0.0);
                        for (int digits = 6; digits <= 9; ++digits)
                        {
                            sstr.str("");
                            sstr << std::setprecision(digits) << f;
                            if (std::strtof(sstr.str().c_str(), nullptr) == f)
                                break;
                        }
                    }
                    break;

                default:
                    // shouldn't happen unless we make a coding error
                    throw POV_EXCEPTION(kParamErr, "Invalid type passed in declare list");
            }

            sceneData->declaredVariables.insert(make_pair(d.GetString(kPOVAttrib_Identifier), sstr.str()));
        }
    }

    // a directory each scattering field writes its grid to, for tools/scattering-field; the environment variable is the older form
    if (parseOptions.Exist(kPOVAttrib_ScatteringFieldDump))
        sceneData->scatteringFieldDump = UCS2toSysString(parseOptions.GetUCS2String(kPOVAttrib_ScatteringFieldDump));
    else if (const char* dump = std::getenv("POV_SCATTERING_FIELD_DUMP"))
        sceneData->scatteringFieldDump = dump;

    // Save_Caches, or a Cache_Path, saves prepared caches and loads those a render of the same inputs saved before
    if (parseOptions.TryGetBool(kPOVAttrib_SaveCaches, parseOptions.Exist(kPOVAttrib_CachePath)) && parseOptions.Exist(kPOVAttrib_CachePath))
    {
        sceneData->preparedCacheDirectory = UCS2toSysString(parseOptions.GetUCS2String(kPOVAttrib_CachePath));
        sceneData->preparedCacheVerify = parseOptions.TryGetBool(kPOVAttrib_CacheVerify, false);
        // what the parse reads besides its files' contents and declares; paths, thread counts and view settings are left out
        std::ostringstream settings;
        settings << "version " << parseOptions.TryGetFloat(kPOVAttrib_Version, 0.0f) << " pov4 " << parseOptions.TryGetFloat(kPOVAttrib_Pov4Version, 0.0f)
                 << " clock " << parseOptions.Exist(kPOVAttrib_Clock) << " " << parseOptions.TryGetFloat(kPOVAttrib_Clock, 0.0f)
                 << " tags " << parseOptions.TryGetString(kPOVAttrib_FilterTags, "")
                 << " bounding " << sceneData->boundingMethod << " " << parseOptions.TryGetInt(kPOVAttrib_BoundingThreshold, DEFAULT_AUTO_BOUNDINGTHRESHOLD)
                 << " " << sceneData->splitUnions << " " << sceneData->removeBounds << " bsp " << sceneData->bspMaxDepth << " "
                 << sceneData->bspObjectIsectCost << " " << sceneData->bspBaseAccessCost << " " << sceneData->bspChildAccessCost << " "
                 << sceneData->bspMissChance << " alpha " << sceneData->outputAlpha << " clockless " << sceneData->clocklessAnimation
                 << " realtime " << sceneData->realTimeRaytracing;
        sceneData->preparedCacheSettings = settings.str();
        const float maxSize = parseOptions.TryGetFloat(kPOVAttrib_CacheMaxSize, float(PreparedCaches::kDefaultMaxBytes >> 30));
        sceneData->preparedCacheMaxBytes = (maxSize > 0.0f) ? std::uint64_t(double(maxSize) * double(std::uint64_t(1) << 30)) : 0;
        // known before the parse: the build, settings, every declare and the scene file's name
        CacheKey preKey(BuildHash());
        preKey.Add(ImageLibraryVersions()).Add(sceneData->preparedCacheSettings).Add(UCS2toSysString(sceneData->inputFile));
        for (const auto& declare : sceneData->declaredVariables)
            preKey.Add(declare.first).Add(declare.second);
        sceneData->preparedCachePreKey = preKey.Value();
        // an earlier parse's manifest, its inputs unchanged, predicts this parse's key; only its media caches skip eager builds
        std::uint64_t predicted = 0;
        std::vector<CacheInput> inputs;
        if (ReadSceneManifest(sceneData->preparedCacheDirectory, sceneData->preparedCachePreKey, predicted, inputs))
        {
            bool unchanged = true;
            for (CacheInput& input : inputs)
            {
                InputStamp now;
                std::uint64_t hash = 0;
                if (StampFile(input.path, now) && (now == input.stamp))
                    continue;
                if (!HashFile(input.path, hash, now) || (hash != input.hash))
                {
                    unchanged = false;
                    break;
                }
                input.stamp = now;
            }
            if (unchanged)
            {
                for (const CacheInput& input : inputs)
                    sceneData->knownInputs[input.path] = input;
                sceneData->preparedCachesFound = !sceneData->preparedCacheVerify &&
                                                 HasSavedCaches(sceneData->preparedCacheDirectory, "media", predicted);
            }
        }
    }

    // the parser holds one of the +WT threads, so +WT1 leaves none for eager builds
    const int eagerThreads = clip<int>(parseOptions.TryGetInt(kPOVAttrib_MaxRenderThreads, 1), 1, SIGNED16_MAX) - 1;
    if (parseOptions.TryGetBool(kPOVAttrib_EagerPreparation, true) && (eagerThreads > 0))
        sceneData->meshPool = std::make_shared<DeferredMeshPool>(unsigned(eagerThreads));

    // do parsing
    sceneThreadData.push_back(dynamic_cast<TraceThreadData *>(parserTasks.AppendTask(new ParserTask(
        sceneData, pov_parser::ParserOptions(bool(parseOptions.Exist(kPOVAttrib_Clock)), parseOptions.TryGetFloat(kPOVAttrib_Clock, 0.0), seed,
                                             clip<int>(parseOptions.TryGetInt(kPOVAttrib_MaxRenderThreads, 1), 1, SIGNED16_MAX))
        ))));

    // wait for parsing
    parserTasks.AppendSync();

    const unsigned int boundingThreshold = clip<int>(parseOptions.TryGetInt(kPOVAttrib_BoundingThreshold,
        DEFAULT_AUTO_BOUNDINGTHRESHOLD), 1, SIGNED16_MAX);
    const unsigned int workers = clip<int>(parseOptions.TryGetInt(kPOVAttrib_MaxRenderThreads, 1), 1, SIGNED16_MAX);
    parserTasks.AppendFunction(boost::bind(&Scene::PrepareSetBounds, this, _1, boundingThreshold, seed, workers));
}

void Scene::PrepareSetBounds(TaskQueue& taskq, unsigned int boundingThreshold, size_t seed, unsigned int workers)
{
    sceneData->workThreads = workers;
    // Parser teardown has released rejected roots, unused declarations and default materials.
    sceneData->FinalizeScreenCameras();
    // every light's tags are final: match each lit_by_tags query against them once, for the sets to share
    sceneData->ResolveLitByTags();
    sceneData->RegisterPreparedSet(sceneData->EffectiveFilterTags(sceneData->parsedCamera.filterTags));
    for (const Camera& camera : sceneData->cameras)
        sceneData->RegisterPreparedSet(sceneData->EffectiveFilterTags(camera.filterTags));
    for (const std::shared_ptr<const Camera>& camera : sceneData->screenCameras)
        sceneData->RegisterPreparedSet(sceneData->EffectiveFilterTags(camera->filterTags));
    for (const Portal *portal : sceneData->portalMouths)
    {
        portal->frontPreparedSetId = sceneData->RegisterPreparedSet(sceneData->EffectiveFilterTags(portal->frontFilterTags));
        portal->backPreparedSetId = sceneData->RegisterPreparedSet(sceneData->EffectiveFilterTags(portal->backFilterTags));
    }

    // Every filter is known now, so only meshes some set uses get built; parse-time geometry queries built theirs already.
    TraceThreadData *parseData = sceneThreadData.front();
    sceneThreadData.push_back(dynamic_cast<TraceThreadData *>(taskq.AppendTask(new MeshBuildTask(sceneData, seed, workers, parseData))));
    taskq.AppendSync();
    sceneThreadData.push_back(dynamic_cast<TraceThreadData *>(taskq.AppendTask(new CameraFramingTask(sceneData, seed, parseData))));
    taskq.AppendSync();

    for (size_t view = 0; view < sceneData->preparedSets.size(); ++view)
    {
        sceneThreadData.push_back(dynamic_cast<TraceThreadData *>(taskq.AppendTask(new BoundingTask(
            sceneData, boundingThreshold, seed + view, view))));
        if (((view + 1) % workers) == 0)
            taskq.AppendSync();
    }
    if ((sceneData->preparedSets.size() % workers) != 0)
        taskq.AppendSync();
    taskq.AppendFunction(boost::bind(&Scene::FinishSetBounds, this, _1, seed, parseData));
}

void Scene::FinishSetBounds(TaskQueue& taskq, size_t seed, TraceThreadData *parseData)
{
    PreparedSet& mainView = sceneData->GetPreparedSet(0);
    sceneData->numberOfFiniteObjects = mainView.numberOfFiniteObjects;
    sceneData->numberOfInfiniteObjects = mainView.numberOfInfiniteObjects;
    sceneData->nodes = mainView.nodes;
    sceneData->splitNodes = mainView.splitNodes;
    sceneData->objectNodes = mainView.objectNodes;
    sceneData->emptyNodes = mainView.emptyNodes;
    sceneData->maxObjects = mainView.maxObjects;
    sceneData->maxDepth = mainView.maxDepth;
    sceneData->aborts = mainView.aborts;
    sceneData->averageObjects = mainView.averageObjects;
    sceneData->averageDepth = mainView.averageDepth;
    sceneData->averageAborts = mainView.averageAborts;
    sceneData->averageAbortObjects = mainView.averageAbortObjects;
    for (const std::unique_ptr<PreparedSet>& view : sceneData->preparedSets)
        sceneData->maxPreparedSetFiniteObjects = max(sceneData->maxPreparedSetFiniteObjects, view->numberOfFiniteObjects);
    // Field preparation traces rays, so it follows the bounds and sizes its mailboxes by them.
    sceneThreadData.push_back(dynamic_cast<TraceThreadData *>(taskq.AppendTask(new FieldPreparationTask(sceneData, seed, parseData))));
    taskq.AppendSync();
    taskq.AppendFunction(boost::bind(&Scene::SendStatistics, this, _1));
    taskq.AppendFunction(boost::bind(&Scene::SendDoneMessage, this, _1));
}

void Scene::StopMeshPool()
{
    if (sceneData->meshPool != nullptr)
    {
        sceneData->meshPool->Stop();
        sceneData->meshPool->Dispose();
    }
}

void Scene::StopParser()
{
    if (sceneData->meshPool != nullptr)
    {
        // a mesh build task helper runs a build inline, without cooperating, so it must see the stop as well
        sceneData->meshBuildCancelled->store(true, std::memory_order_relaxed);
        sceneData->meshPool->Stop();
    }
    parserTasks.Stop();

    RenderBackend::SendSceneFailedResult(sceneData->sceneId, kUserAbortErr, sceneData->frontendAddress);
}

void Scene::PauseParser()
{
    parserTasks.Pause();
    if (sceneData->meshPool != nullptr)
        sceneData->meshPool->Pause();
}

void Scene::ResumeParser()
{
    if (sceneData->meshPool != nullptr)
        sceneData->meshPool->Resume();
    parserTasks.Resume();
}

bool Scene::IsParsing()
{
    return parserTasks.IsRunning();
}

bool Scene::IsPaused()
{
    return parserTasks.IsPaused();
}

bool Scene::Failed()
{
    return parserTasks.Failed();
}

std::shared_ptr<View> Scene::NewView(unsigned int width, unsigned int height, RenderBackend::ViewId vid)
{
    if(parserTasks.IsDone() == false)
        throw POV_EXCEPTION_CODE(kNotNowErr);

    if((parserTasks.IsDone() == false) || (parserTasks.Failed() == true))
        throw POV_EXCEPTION_CODE(kNotNowErr);

    return std::shared_ptr<View>(new View(sceneData, width, height, vid));
}

POVMSAddress Scene::GetFrontendAddress() const
{
    return sceneData->frontendAddress;
}

void Scene::GetStatistics(POVMS_Object& parserStats)
{
    struct TimeData final
    {
        POV_LONG cpuTime;
        POV_LONG realTime;
        size_t samples;

        TimeData() : cpuTime(0), realTime(0), samples(0) { }
    };

    TimeData timeData[TraceThreadData::kMaxTimeType];

    for(std::vector<TraceThreadData*>::iterator i(sceneThreadData.begin()); i != sceneThreadData.end(); i++)
    {
        timeData[(*i)->timeType].realTime = max(timeData[(*i)->timeType].realTime, (*i)->realTime);
        if ((*i)->cpuTime >= 0)
            timeData[(*i)->timeType].cpuTime += (*i)->cpuTime;
        else
            timeData[(*i)->timeType].cpuTime = -1;
        timeData[(*i)->timeType].samples++;
    }

    for(size_t i = TraceThreadData::kUnknownTime; i < TraceThreadData::kMaxTimeType; i++)
    {
        if(timeData[i].samples > 0)
        {
            POVMS_Object elapsedTime(kPOVObjectClass_ElapsedTime);

            elapsedTime.SetLong(kPOVAttrib_RealTime, timeData[i].realTime);
            if (timeData[i].cpuTime >= 0)
                elapsedTime.SetLong(kPOVAttrib_CPUTime, timeData[i].cpuTime);
            elapsedTime.SetInt(kPOVAttrib_TimeSamples, POVMSInt(timeData[i].samples));

            switch(i)
            {
                case TraceThreadData::kParseTime:
                    parserStats.Set(kPOVAttrib_ParseTime, elapsedTime);
                    break;
                case TraceThreadData::kBoundingTime:
                    parserStats.Set(kPOVAttrib_BoundingTime, elapsedTime);
                    break;
            }
        }
    }

    parserStats.SetInt(kPOVAttrib_FiniteObjects, sceneData->numberOfFiniteObjects);
    parserStats.SetInt(kPOVAttrib_InfiniteObjects, sceneData->numberOfInfiniteObjects);
    parserStats.SetInt(kPOVAttrib_LightSources, POVMSInt(sceneData->lightSources.size()));
    parserStats.SetInt(kPOVAttrib_Cameras, POVMSInt(sceneData->cameras.size()));

    if(sceneData->boundingMethod == 2)
    {
        parserStats.SetInt(kPOVAttrib_BSPNodes, sceneData->nodes);
        parserStats.SetInt(kPOVAttrib_BSPSplitNodes, sceneData->splitNodes);
        parserStats.SetInt(kPOVAttrib_BSPObjectNodes, sceneData->objectNodes);
        parserStats.SetInt(kPOVAttrib_BSPEmptyNodes, sceneData->emptyNodes);
        parserStats.SetInt(kPOVAttrib_BSPMaxObjects, sceneData->maxObjects);
        parserStats.SetFloat(kPOVAttrib_BSPAverageObjects, sceneData->averageObjects);
        parserStats.SetInt(kPOVAttrib_BSPMaxDepth, sceneData->maxDepth);
        parserStats.SetFloat(kPOVAttrib_BSPAverageDepth, sceneData->averageDepth);
        parserStats.SetInt(kPOVAttrib_BSPAborts, sceneData->aborts);
        parserStats.SetFloat(kPOVAttrib_BSPAverageAborts, sceneData->averageAborts);
        parserStats.SetFloat(kPOVAttrib_BSPAverageAbortObjects, sceneData->averageAbortObjects);
    }
}

void Scene::SendStatistics(TaskQueue&)
{
    POVMS_Message parserStats(kPOVObjectClass_ParserStatistics, kPOVMsgClass_SceneOutput, kPOVMsgIdent_ParserStatistics);

    GetStatistics(parserStats);

    parserStats.SetInt(kPOVAttrib_SceneId, sceneData->sceneId);
    parserStats.SetSourceAddress(sceneData->backendAddress);
    parserStats.SetDestinationAddress(sceneData->frontendAddress);

    POVMS_SendMessage(parserStats);

    for(std::vector<TraceThreadData*>::iterator i(sceneThreadData.begin()); i != sceneThreadData.end(); i++)
        delete (*i);
    sceneThreadData.clear();
}

void Scene::SendDoneMessage(TaskQueue&)
{
    POVMS_Message doneMessage(kPOVObjectClass_ResultData, kPOVMsgClass_SceneOutput, kPOVMsgIdent_Done);
    doneMessage.SetInt(kPOVAttrib_SceneId, sceneData->sceneId);
    doneMessage.SetSourceAddress(sceneData->backendAddress);
    doneMessage.SetDestinationAddress(sceneData->frontendAddress);
    doneMessage.SetInt(kPOVAttrib_LegacyGammaMode, sceneData->gammaMode);
    if (sceneData->multipleCameras)
    {
        POVMS_List outputs;
        for (const Camera& camera : sceneData->cameras)
        {
            POVMS_Object output(kPOVMSType_WildCard);
            if (camera.output.width > 0)
            {
                output.SetInt(kPOVAttrib_Width, POVMSInt(camera.output.width));
                output.SetInt(kPOVAttrib_Height, POVMSInt(camera.output.height));
            }
            if (camera.output.window)
            {
                output.SetFloat(kPOVAttrib_Left, POVMSFloat(camera.output.edges[0]));
                output.SetFloat(kPOVAttrib_Top, POVMSFloat(camera.output.edges[1]));
                output.SetFloat(kPOVAttrib_Right, POVMSFloat(camera.output.edges[2]));
                output.SetFloat(kPOVAttrib_Bottom, POVMSFloat(camera.output.edges[3]));
            }
            if (!camera.output.file.empty())
                output.SetUCS2String(kPOVAttrib_OutputFile, camera.output.file.c_str());
            outputs.Append(output);
        }
        doneMessage.Set(kPOVAttrib_CameraOutputs, outputs);
    }
    if (sceneData->workingGamma)
    {
        doneMessage.SetInt(kPOVAttrib_WorkingGammaType, sceneData->workingGamma->GetTypeId());
        doneMessage.SetFloat(kPOVAttrib_WorkingGamma, sceneData->workingGamma->GetParam());
    }
    POVMS_SendMessage(doneMessage);
}

void Scene::ParserControlThread()
{
    bool sentFailedResult = false;

    while(stopRequsted == false)
    {
        while((parserTasks.Process() == true) && (stopRequsted == false)) { }

        if((parserTasks.IsDone() == true) && (parserTasks.Failed() == true) && (sentFailedResult == false))
        {
            StopMeshPool();
            const std::string text = parserTasks.FailureText();
            if (text.empty())
                RenderBackend::SendSceneFailedResult(sceneData->sceneId, parserTasks.FailureCode(kUncategorizedError), sceneData->frontendAddress);
            else
                RenderBackend::SendSceneFailedResult(sceneData->sceneId, POV_EXCEPTION(parserTasks.FailureCode(kUncategorizedError), text), sceneData->frontendAddress);
            sentFailedResult = true;
        }

        if(stopRequsted == false)
        {
            std::this_thread::yield();
            Delay(10);
        }
    }
}

}
// end of namespace pov
