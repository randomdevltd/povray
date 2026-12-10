//******************************************************************************
///
/// @file parser/parser.cpp
///
/// This module implements a parser for the scene description files.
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
#include "parser/parser.h"
#include "parser/pov4.h"
#include "parser/pov4schema.h"

// C++ variants of C standard header files
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>

// C++ standard header files
#include <algorithm>
#include <chrono>
#include <map>
#include <sstream>
#include <unordered_set>

// POV-Ray header files (base module)
#include "base/fileinputoutput.h"
#include "base/fileutil.h"
#include "base/path.h"
#include "base/povassert.h"
#include "base/stringutilities.h"
#include "base/types.h"
#include "base/timer.h"
#include "base/image/colourspace.h"
#include "base/image/image.h"

// POV-Ray header files (core module)
#include "core/bounding/boundingcylinder.h"
#include "core/bounding/boundingsphere.h"
#include "core/lighting/emitter.h"
#include "core/lighting/surfaceemitter.h"
#include "core/lighting/lightgroup.h"
#include "core/lighting/lightsource.h"
#include "core/lighting/photons.h"
#include "core/lighting/scatteringfield.h"
#include "core/lighting/radiosity.h"
#include "core/lighting/progressivephoton.h"
#include "core/lighting/subsurface.h"
#include "core/material/blendmap.h"
#include "core/material/interior.h"
#include "core/material/media.h"
#include "core/material/noise.h"
#include "core/material/normal.h"
#include "core/material/pattern.h"
#include "core/material/pigment.h"
#include "core/material/texture.h"
#include "core/math/matrix.h"
#include "core/math/polynomialsolver.h"
#include "core/math/spline.h"
#include "core/math/vector.h"
#include "core/scene/atmosphere.h"
#include "core/scene/object.h"
#include "core/scene/scenedata.h"
#include "core/scene/tracethreaddata.h"
#include "core/shape/bezier.h"
#include "core/shape/blob.h"
#include "core/shape/box.h"
#include "core/shape/cone.h"
#include "core/shape/csg.h"
#include "core/shape/disc.h"
#include "core/shape/fractal.h"
#include "core/shape/heightfield.h"
#include "core/shape/isosurface.h"
#include "core/shape/lathe.h"
#include "core/shape/lemon.h"
#include "core/shape/mesh.h"
#include "core/shape/ovus.h"
#include "core/shape/parametric.h"
#include "core/shape/plane.h"
#include "core/shape/polynomial.h"
#include "core/shape/polygon.h"
#include "core/shape/portal.h"
#include "core/shape/prism.h"
#include "core/shape/quadric.h"
#include "core/shape/skein.h"
#include "core/shape/sor.h"
#include "core/shape/sphere.h"
#include "core/shape/spheresweep.h"
#include "core/shape/superellipsoid.h"
#include "core/shape/torus.h"
#include "core/shape/triangle.h"
#include "core/shape/truetype.h"
#include "core/support/imageutil.h"
#include "core/support/octree.h"
#include "core/support/statistics.h"

// POV-Ray header files (VM module)
#include "vm/fnpovfpu.h"

// POV-Ray header files (parser module)
//  (none at the moment)

// this must be the last file included
#include "base/povdebug.h"

namespace pov_parser
{

using namespace pov;

using std::min;
using std::max;
using std::shared_ptr;
using std::vector;

struct IsoMeshBuildSource final
{
    std::shared_ptr<IsoSurface> iso;
    std::shared_ptr<GenericScalarFunction> originalFunction;
};

/*****************************************************************************
* Local preprocessor defines
******************************************************************************/

/* Volume that is considered to be infinite. [DB 9/94] */

const DBL INFINITE_VOLUME = BOUND_HUGE;


//******************************************************************************

// A pigment function's pigment runs functions of its own, which a snapshot copies and rebinds; an object test or foreign function it cannot.
static FunctionVM::PrivateFunctions PigmentFunctions()
{
    const FNCODE_PRIVATE_COPY_METHOD pigment = reinterpret_cast<FNCODE_PRIVATE_COPY_METHOD>(Copy_Pigment);
    FunctionVM::PrivateFunctions functions;
    functions.list = [pigment](const FunctionCode& code, std::vector<FUNCTION>& out) -> bool
    {
        if (code.private_copy_method != pigment)
            return true;
        PIGMENT *data = static_cast<PIGMENT *>(code.private_data);
        bool complete = !PigmentTestsObjects(data);
        ForEachPigmentFunction(data, false, [&](GenericScalarFunctionPtr& slot)
        {
            if (const FunctionVM::CustomFunction *custom = dynamic_cast<const FunctionVM::CustomFunction *>(slot))
                out.push_back(custom->Id());
            else
                complete = false;
        });
        return complete;
    };
    functions.rebind = [pigment](FunctionCode& code, const std::function<GenericScalarFunctionPtr(FUNCTION)>& bind)
    {
        if (code.private_copy_method != pigment)
            return;
        ForEachPigmentFunction(static_cast<PIGMENT *>(code.private_data), true, [&](GenericScalarFunctionPtr& slot)
        {
            if (const FunctionVM::CustomFunction *custom = dynamic_cast<const FunctionVM::CustomFunction *>(slot))
            {
                const FUNCTION id = custom->Id();
                delete slot;
                slot = bind(id);
            }
        });
    };
    return functions;
}

Parser::Parser(shared_ptr<SceneData> sd, const Options& opts,
               GenericMessenger& mf, FileResolver& fr, ProgressReporter& pr, TraceThreadData& td) :
    sceneData(sd),
    clockValue(opts.clock),
    useClock(opts.useClock),
    mMessageFactory(mf),
    mFileResolver(fr),
    mProgressReporter(pr),
    mThreadData(td),
    Debug_Message_Buffer(mf),
    mpFunctionVM(new FunctionVM),
    fnVMContext(new FPUContext(mpFunctionVM.get(), GetParserDataPtr())),
    Destroying_Frame(false),
    mTokenCount(0),
    mTokensSinceLastProgressReport(0),
    next_rand(nullptr)
{
    std::tm tmY2K;
    // Field       = Value - Base
    tmY2K.tm_year  =  2000 - 1900;
    tmY2K.tm_mon   =     1 -    1;
    tmY2K.tm_mday  =     1 -    0;
    tmY2K.tm_hour  =     0;
    tmY2K.tm_min   =     0;
    tmY2K.tm_sec   =     0;
    tmY2K.tm_isdst = false;
    // `std::mktime()` doesn't need `tmY2K.tm_wday` nor `tmY2K.yday` to be set.
    mY2K = std::chrono::system_clock::from_time_t(std::mktime(&tmY2K));

    pre_init_tokenizer();
    if (sceneData->realTimeRaytracing)
        mBetaFeatureFlags.realTimeRaytracing = true;

    sceneData->functionContextFactory = mpFunctionVM;
    mpFunctionVM->SetPrivateFunctions(PigmentFunctions());
}

Parser::~Parser()
{
    // NB: We need to keep fnVMContext around until all functions have been destroyed.
    delete fnVMContext;
}

bool Parser::SelfContained(const std::vector<FUNCTION>& roots) const
{
    return mpFunctionVM->ForEachReachable(roots, std::function<void(FUNCTION, const FunctionCode&)>());
}

static bool HasPendingMesh(ObjectPtr object)
{
    if (const Mesh *mesh = dynamic_cast<const Mesh *>(object))
        return mesh->Pending();
    if (const CompoundObject *compound = dynamic_cast<const CompoundObject *>(object))
        for (ObjectPtr child : compound->children)
            if (HasPendingMesh(child))
                return true;
    return false;
}

void Parser::RecordMediaFields(ObjectPtr object, ObjectPtr parent)
{
    if (object == nullptr)
        return;
    // a container's box is final once its top-level object completes, unless a pending mesh still sets it
    if ((object->interior != nullptr) && ((parent == nullptr) || (object->interior != parent->interior)))
    {
        const bool allowEager = sceneData->meshPool && !HasPendingMesh(object);
        for (Media& medium : object->interior->media)
            RecordMediaField(medium, allowEager);
    }
    if (CompoundObject *compound = dynamic_cast<CompoundObject *>(object))
        for (ObjectPtr child : compound->children)
            RecordMediaFields(child, object);
}

// A density a snapshot cannot take is prepared from the finalized scene before tracing.
void Parser::LeaveMediaField(const Media& medium)
{
    if (medium.fastCache)
        sceneData->eagerMediaUnsafe.push_back(medium.fastCache);
}

void Parser::RecordMediaField(Media& medium, bool allowEager)
{
    if ((medium.Sample_Method != 4) || medium.Density.empty())
        return;
    std::shared_ptr<Media> copy(new Media(medium));
    std::vector<std::pair<GenericScalarFunctionPtr *, FUNCTION>> slots;
    for (PIGMENT *pigment : copy->Density)
    {
        if (PigmentTestsObjects(pigment))
            return LeaveMediaField(medium);
        bool known = true;
        ForEachPigmentFunction(pigment, true, [&](GenericScalarFunctionPtr& slot)
        {
            if (const FunctionVM::CustomFunction *custom = dynamic_cast<const FunctionVM::CustomFunction *>(slot))
                slots.push_back(std::make_pair(&slot, custom->Id()));
            else
                known = false;
        });
        if (!known)
            return LeaveMediaField(medium);
    }
    std::vector<FUNCTION> roots;
    for (const auto& slot : slots)
        roots.push_back(slot.second);
    if (!SelfContained(roots))
        return LeaveMediaField(medium);
    // a saved grid is loaded instead, so building it ahead would be wasted
    if (!allowEager || !sceneData->meshPool || !medium.fastCache || sceneData->preparedCachesFound)
        return;
    if (!slots.empty())
    {
        boost::intrusive_ptr<FunctionVM> functionVM = mpFunctionVM->Snapshot(roots);
        for (const auto& slot : slots)
        {
            delete *slot.first;
            *slot.first = new FunctionVM::CustomFunction(functionVM.get(), new FUNCTION(slot.second));
        }
    }
    std::shared_ptr<Media::EagerField> field = medium.PlanEagerField(copy, medium.PreparedCellLimit(), sceneData->cacheBudget);
    if (field == nullptr)
        return;
    // one job per eager thread, all claiming slabs of the same grid
    for (unsigned int i = 0; i < sceneData->meshPool->ThreadCount(); ++i)
    {
        std::shared_ptr<DeferredMeshState> job(new DeferredMeshState());
        job->cancelled = sceneData->meshBuildCancelled;
        job->recordedGlobals.noiseGenerator = sceneData->noiseGenerator;
        job->recordedGlobals.workingGamma = sceneData->workingGamma;
        job->recordedGlobals.numberOfWaves = sceneData->numberOfWaves;
        job->work = [field](TraceThreadData *thread, DeferredMeshState& state) -> std::shared_ptr<Mesh>
        {
            WorkEagerField(*field, thread, [&state]() { return state.Cancelled(); });
            return std::shared_ptr<Mesh>();
        };
        sceneData->eagerMediaFields.push_back(std::make_pair(job, field));
        sceneData->meshPool->Submit(job, sceneData, 0);
    }
}

std::shared_ptr<DeferredMeshState> Parser::RecordMeshBuild(const std::function<std::shared_ptr<Mesh>(TraceThreadData *, DeferredMeshState&)>& work,
                                                          const std::shared_ptr<void>& keepAlive, bool eager)
{
    std::shared_ptr<DeferredMeshState> state(new DeferredMeshState());
    state->work = work;
    state->keepAlive = keepAlive;
    state->cancelled = sceneData->meshBuildCancelled;
    if (HaveCurrentMessageContext())
        state->source = SourceInfo(CurrentMessageContext());
    sceneData->deferredMeshes.push_back(state);
    if (!eager && (sceneData->meshPool != nullptr))
        ++sceneData->deferredMeshesLeftToTask;
    // with a filter known from the start, a build waits until a kept object places the mesh
    if (eager && (sceneData->meshPool != nullptr))
    {
        if (sceneData->parseFilterTags.specified)
            state->awaitingPlacement = true;
        else
            QueueMeshBuild(state);
    }
    return state;
}

void Parser::QueueMeshBuild(const std::shared_ptr<DeferredMeshState>& state)
{
    state->awaitingPlacement = false;
    state->recordedGlobals.noiseGenerator = sceneData->noiseGenerator;
    state->recordedGlobals.workingGamma = sceneData->workingGamma;
    state->recordedGlobals.numberOfWaves = sceneData->numberOfWaves;
    sceneData->meshPool->Submit(state, sceneData, 0);
}

void Parser::QueuePlacedMeshes(ObjectPtr object)
{
    if (object == nullptr)
        return;
    if (Mesh *mesh = dynamic_cast<Mesh *>(object))
    {
        if (mesh->Pending() && mesh->Deferred()->awaitingPlacement && !mesh->Deferred()->reported)
            QueueMeshBuild(mesh->Deferred());
        return;
    }
    if (LightSource *light = dynamic_cast<LightSource *>(object))
        QueuePlacedMeshes(light->Projected_Through_Object);
    if (CompoundObject *compound = dynamic_cast<CompoundObject *>(object))
        for (ObjectPtr child : compound->children)
            QueuePlacedMeshes(child);
}

// A geometry query during parsing joins the mesh's build, running it here unless an eager thread has; the rest waits for the scene sets.
bool Parser::Resolve_Mesh_Geometry(ObjectPtr object)
{
    if (Mesh *mesh = dynamic_cast<Mesh *>(object))
    {
        if (!mesh->Pending())
            return false;
        DeferredMeshState& state = *mesh->Deferred();
        if (!state.reported)
        {
            Timer timer;
            try
            {
                state.Build(GetParserDataPtr());
            }
            catch (const std::exception& error)
            {
                state.Release();
                // a stop cancelled the build: the user's abort is the report, not a parse error
                if (sceneData->meshBuildCancelled->load(std::memory_order_relaxed))
                {
                    state.reported = true;
                    return false;
                }
                Error(state.source, "%s", error.what());
            }
            state.Release();
            state.awaitingPlacement = false;
            if (state.lane > 0)
                ++sceneData->deferredMeshesQueriedBuiltAhead;
            sceneData->meshQueryRealTime += timer.ElapsedRealTime();
            if (timer.HasValidThreadCPUTime())
                sceneData->meshQueryCpuTime += timer.ElapsedThreadCPUTime();
            state.reported = true;
            ++sceneData->deferredMeshesBuiltForQueries;
            for (const std::string& warning : state.warnings)
                Warning("%s", warning.c_str());
            if (!state.debug.empty())
                Debug_Info("%s", state.debug.c_str());
        }
        return mesh->Resolve();
    }
    bool changed = false;
    if (LightSource *light = dynamic_cast<LightSource *>(object))
        if (light->Projected_Through_Object != nullptr)
            Resolve_Mesh_Geometry(light->Projected_Through_Object);
    if (CompoundObject *compound = dynamic_cast<CompoundObject *>(object))
    {
        for (ObjectPtr child : compound->children)
            changed = Resolve_Mesh_Geometry(child) || changed;
        // a child's box changed, so its index in a child tree did
        if (changed)
            if (CSG *csg = dynamic_cast<CSG *>(compound))
                csg->Drop_Child_Tree();
        // CSG bounds only shrink, so a box taken around a pending mesh must be reset before it can grow.
        if (changed && compound->Bound.empty())
        {
            Make_BBox(compound->BBox, -BOUND_HUGE/2, -BOUND_HUGE/2, -BOUND_HUGE/2, BOUND_HUGE, BOUND_HUGE, BOUND_HUGE, false);
            compound->Compute_BBox();
            Update_Infinite_Flag(compound);
        }
    }
    return changed;
}

void Parser::Prepare_Query_Geometry(ObjectPtr object)
{
    // a CSG queried since its last change has its meshes built and its trees made: both walks visit every child
    CSG *csg = dynamic_cast<CSG *>(object);
    if ((csg != nullptr) && csg->childTreesPrepared)
        return;
    Resolve_Mesh_Geometry(object);
    // a CSG asked once, such as a fresh copy in a loop, costs less scanned than indexed: trees wait for its second query
    if ((csg != nullptr) && (csg->parseQueries++ == 0))
        return;
    // the render's policy: Bounding=off and POV_CSG_CHILD_TREE=0 leave every CSG a linear scan
    if (mQueryChildTreeMinimum < 0)
        mQueryChildTreeMinimum = (sceneData->boundingMethod != 0) ? int(CSG_Child_Tree_Minimum()) : 0;
    mQueryChildTrees += Prepare_Query_Child_Trees(object, unsigned(mQueryChildTreeMinimum));
}

void Parser::Drop_Path_Child_Trees()
{
    for (ConstObjectPtr ancestor : mPostProcessPath)
        if (const CSG *csg = dynamic_cast<const CSG *>(ancestor))
            const_cast<CSG *>(csg)->Drop_Child_Tree();
}

/* Parse the file. */
void Parser::Run()
{
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    SourceInfo errorInfo(UCS2String(POV_FILENAME_BUFFER_CHARS, u'\0'), // Pre-claim some memory, so we can handle an out-of-memory error.
                         SourcePosition(-1,-1,-1));

    // Outer try/catch block to handle out-of-memory conditions
    // occurring during regular error handling.
    try
    {
        // Main "try/catch" block to handle most error conditions.
        try
        {
            Init_Random_Generators();

            Initialize_Tokenizer();

            Default_Texture = Create_Texture ();
            Default_Texture->Pigment = Create_Pigment();
            Default_Texture->Tnormal = nullptr;
            Default_Texture->Finish  = Create_Finish();

            defaultsVersion = DefaultsVersion::kLegacy;
            defaultsModified = false;
            solidMediaSeen = false;
            hollowDeprecationWarned = false;
            defaultMix = kMediaBlendAuto;
            interiorSerial = 0;

            // Initialize various defaults depending on language version as per command line / INI settings.
            InitDefaults(sceneData->EffectiveLanguageVersion());

            Not_In_Default = true;
            Ok_To_Declare = true;
            LValue_Ok = false;
            parsingVersionDirective = false;

            Frame_Init ();

            for(SceneData::DeclaredVariablesMap::const_iterator i(sceneData->declaredVariables.begin()); i != sceneData->declaredVariables.end(); i++)
            {
                if(i->second.length() > 0)
                {
                    SYM_ENTRY *Temp_Entry = nullptr;

                    if(i->second[0] == '\"')
                    {
                        std::string tmp(i->second, 1, i->second.length() - 2);
                        Temp_Entry = mSymbolStack.GetGlobalTable()->Add_Symbol(i->first, STRING_ID_TOKEN);
                        Temp_Entry->Data = String_To_UCS2(tmp.c_str());
                    }
                    else
                    {
                        Temp_Entry = mSymbolStack.GetGlobalTable()->Add_Symbol(i->first, FLOAT_ID_TOKEN);
                        Temp_Entry->Data = Create_Float();
                        *(reinterpret_cast<DBL *>(Temp_Entry->Data)) = std::atof(i->second.c_str());
                    }
                    Temp_Entry->readLog = SceneData::RendererDeclare(i->first) ? &sceneData->rendererDeclaresRead : nullptr;
                }
            }

            if (IsPov4File(sceneData->inputFile))
                Run_Pov4();
            else
            {
                IncludeHeader(sceneData->headerFile);
                Parse_Frame();
            }

            // the scene is complete: apply Filter_Tags, settle inherited tags and lit_by_tags, give out group lights, then dissolve the unions split for bounding
            Apply_Filter_Tags();
            for (ObjectPtr object : sceneData->objects)
                ResolveInheritedTags(object);
            Resolve_Lit_By_Tags();
            Assign_Scene_Lights();
            Check_Legacy_Transport();
            Check_Subsurface_Light_Hosts();
            Split_Unions();

            // post process atmospheric media
            for (vector<Media>::iterator i(sceneData->atmosphere.begin()); i != sceneData->atmosphere.end(); i++)
                i->PostProcess();

            // post process global light sources
            for (size_t i = 0; i < sceneData->lightSources.size(); i++)
            {
                sceneData->lightSources[i]->index = i;
                sceneData->lightSources[i]->lightGroupLight = false;
            }

            // post process local light sources
            for (size_t i = 0; i < sceneData->lightGroupLightSources.size(); i++)
            {
                sceneData->lightGroupLightSources[i]->index = i;
                sceneData->lightGroupLightSources[i]->lightGroupLight = true;
            }

            for (LightSource* light : sceneData->mediaLights)
            {
                if (!sceneData->photonSettings.Progressive())
                {
                    Set_Flag(light, PH_RFR_OFF_FLAG);
                    Set_Flag(light, PH_RFL_OFF_FLAG);
                    Clear_Flag(light, PH_RFR_ON_FLAG);
                    Clear_Flag(light, PH_RFL_ON_FLAG);
                    if (light->mediaPhotonOptions)
                        Warning("photons in %s light are ignored by photon method 1.",
                                light->emitter->IsSurface() ? "a surface" : "an interior");
                }
            }
            if (sceneData->photonSettings.Progressive() && mInvalidPhotonTargetLine != 0)
                Error("Photon method 2 reads 'photons { target W }' as a share weight, which must be zero (no target) or a "
                      "positive finite number; line %lld gives %g.", (long long)mInvalidPhotonTargetLine, mInvalidPhotonTarget);
            Make_Portal_Lights();
            if (mQueryChildTrees > 0)
                mMessageFactory.Info("CSG child trees: %u made for parse-time trace() and inside() queries.", mQueryChildTrees);
            mMessageFactory.Info("Preparation: parse finished %.1fs",
                                 std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
        }
        // Make sure any exceptional situations are reported as a parse error (pov_base::Exception)
        // (both to the user interface and "upward" to the calling code)
        catch (const IncompleteCommentException& e)
        {
            Error(e, "Unterminated block comment in input file.");
        }
        catch (const IncompleteStringLiteralException& e)
        {
            Error(e, "Unterminated string literal in input file.");
        }
        catch (const InvalidEncodingException& e)
        {
            if (e.details == nullptr)
                Error(e, "Invalid byte sequence in %s input file.", e.encodingName);
            else
                Error(e, "Invalid byte sequence in %s input file (%s).", e.encodingName, e.details);
        }
        catch (const InvalidCharacterException& e)
        {
            if (e.offendingCharacter <= 0x100u)
                Error(e, "Illegal character %02x in input file.", int(e.offendingCharacter));
            else
                Error(e, "Illegal character U+%04x in input file.", int(e.offendingCharacter));
        }
        catch (const InvalidEscapeSequenceException& e)
        {
            Error(e, "Illegal escape sequence '%s' in string literal.", e.offendingText.c_str());
        }
        catch (pov_base::Exception& e)
        {
            // Error was detected by the parser, and already reported when first thrown
            throw(e);
        }
        catch (std::exception& e)
        {
            // Some other exceptional situation occurred in a library or some such and couldn't be handled gracefully;
            // handle it now by failing with a corresponding parse error
            Error(e.what());
        }
    }
    catch(std::bad_alloc&)
    {
        try
        {
            if (HaveCurrentFile())
            {
                // take a (local) copy of error location prior to freeing token data
                // NB error_filename has been pre-allocated for strings up to POV_FILENAME_BUFFER_CHARS
                errorInfo.fileName = CurrentFileName();
                errorInfo.position = CurrentFilePosition();
            }

            // free up some memory before proceeding with error notification.
            Terminate_Tokenizer();
            Destroy_Textures(Default_Texture);
            Default_Texture = nullptr;
            Destroy_Random_Generators();

            if (errorInfo.position.line != -1)
                mMessageFactory.ErrorAt(POV_EXCEPTION_CODE(kOutOfMemoryErr), errorInfo, "Out of memory.");
            else
                Error("Out of memory.");
        }
        catch (std::bad_alloc&)
        {
            // ran out of memory during processing of bad_alloc above ...
            // not much we can do except return
            return;
        }
        catch(...)
        {
            // other exceptions are OK to re-throw here (in particular, Error/ErrorAt will throw one)
            throw;
        }
    }

    // validate scene contents
    if(sceneData->objects.empty())
        Warning("No objects in scene.");

    Cleanup();

    // Check for experimental features
    char str[512] = "";

    vector<std::string> featureList;
    std::string featureString;

    if(mExperimentalFlags.backsideIllumination) featureList.push_back("backside illumination");
    if(mExperimentalFlags.functionHf)           featureList.push_back("function '.hf'");
    if(mExperimentalFlags.meshCamera)           featureList.push_back("mesh camera");
    if(mExperimentalFlags.objImport)            featureList.push_back("wavefront obj import");
    if(mExperimentalFlags.slopeAltitude)        featureList.push_back("slope pattern altitude");
    if(mExperimentalFlags.spline)               featureList.push_back("spline");
    if(mExperimentalFlags.subsurface)           featureList.push_back("subsurface light transport");
    if(mExperimentalFlags.tiff)                 featureList.push_back("TIFF image support");
    if(mExperimentalFlags.userDefinedCamera)    featureList.push_back("user-defined camera");

    for (vector<std::string>::iterator i = featureList.begin(); i != featureList.end(); ++i)
    {
        if (!featureString.empty())
            featureString += ", ";
        featureString += *i;
    }

    if (!featureString.empty())
        Warning("This rendering uses the following experimental feature(s): %s.\n"
                "The design and implementation of these features is likely to change in future\n"
                "versions of POV-Ray. Backward compatibility with the current implementation is\n"
                "not guaranteed.",
                featureString.c_str());

    // Check for beta features
    featureList.clear();
    featureString.clear();

    if(mBetaFeatureFlags.videoCapture)          featureList.push_back("video capture");
    if(mBetaFeatureFlags.realTimeRaytracing)    featureList.push_back("real-time raytracing render loop");

    for (vector<std::string>::iterator i = featureList.begin(); i != featureList.end(); ++i)
    {
        if (!featureString.empty())
            featureString += ", ";
        featureString += *i;
    }

    if (!featureString.empty())
        Warning("This rendering uses the following beta-test feature(s): %s.\n"
                "The implementation of these features is likely to change or be completely\n"
                "removed in subsequent beta-test versions of POV-Ray. There is no guarantee\n"
                "that they will be available in the next full release version.\n",
                featureString.c_str());

    if ((sceneData->bspMaxDepth != 0) ||
        (sceneData->bspObjectIsectCost != 0.0f) || (sceneData->bspBaseAccessCost != 0.0f) ||
        (sceneData->bspChildAccessCost != 0.0f) || (sceneData->bspMissChance != 0.0f))
    {
        Warning("You have overridden a default BSP tree cost constant. Note that these "
                "INI settings may be removed or changed without notice in future versions.\n");
    }

    // TODO FIXME - review whole if-statement and line after it below [trf]
    // we set this before resetting languageVersion since there's nothing to
    // be gained from disabling the defaulting of the noise generator to
    // something other than compatibility mode.
    if (sceneData->explicitNoiseGenerator == false)
        sceneData->noiseGenerator = (sceneData->EffectiveLanguageVersion() < 350 ?
                                     kNoiseGen_Original : kNoiseGen_RangeCorrected);

    if((sceneData->gammaMode != kPOVList_GammaMode_AssumedGamma36) && (sceneData->gammaMode != kPOVList_GammaMode_AssumedGamma37))
    {
        if (sceneData->EffectiveLanguageVersion() < 370)
        {
            sceneData->gammaMode = kPOVList_GammaMode_None;
            sceneData->workingGamma.reset();
            sceneData->workingGammaToSRGB.reset();
            Warning("assumed_gamma not specified, so gamma_correction is turned off for compatibility\n"
                    "with this pre POV-Ray v3.7 scene. See the documentation for more details.");
        }
        else
        {
            sceneData->gammaMode = kPOVList_GammaMode_AssumedGamma37Implied;
            sceneData->workingGamma = GetGammaCurve(DEFAULT_WORKING_GAMMA_TYPE, DEFAULT_WORKING_GAMMA);
            sceneData->workingGammaToSRGB = TranscodingGammaCurve::Get(sceneData->workingGamma, SRGBGammaCurve::Get());
            PossibleError("assumed_gamma not specified in this POV-Ray v3.7 or later scene. Future\n"
                          "versions of POV-Ray may consider this a fatal error. To avoid this\n"
                          "warning, explicitly specify 'assumed_gamma " DEFAULT_WORKING_GAMMA_TEXT "' in the global_settings\n"
                          "section. See the documentation for more details.");
        }
    }

    if(sceneData->EffectiveLanguageVersion() < 350)
    {
        Warning("The scene finished parsing with a language version set to v3.1 or earlier. Full\n"
                "backward compatibility with scenes requiring support for bugs in POV-Ray\n"
                "version v3.1 or earlier is not guaranteed. Please use POV-Ray v3.5 or earlier if\n"
                "your scene depends on rendering defects caused by these bugs.");

        sceneData->languageVersion = 350;
    }

    if(sceneData->languageVersionLate)
    {
        Warning("This scene had other declarations preceding the first #version directive.\n"
                "Please be aware that as of POV-Ray v3.7, unless already specified via an INI\n"
                "option, a #version is expected as the first declaration in a scene file. If\n"
                "this is not done, POV-Ray may apply compatibility settings to some features\n"
                "that are intended to make pre-v3.7 scenes render as designed. You are strongly\n"
                "encouraged to add a #version statement to the scene to make your intent clear.\n"
                "Future versions of POV-Ray may make the presence of a #version mandatory.");
    }
    else if(sceneData->languageVersionSet == false)
    {
        Warning("This scene did not contain a #version directive. Please be aware that as of\n"
                "POV-Ray v3.7, unless already specified via an INI option, a #version is\n"
                "expected as the first declaration in a scene file. POV-Ray may apply settings\n"
                "to some features that are intended to maintain compatibility with pre-v3.7\n"
                "scenes. You are strongly encouraged to add a #version statement to the scene\n"
                "to make your intent clear. Future versions of POV-Ray may make the presence of\n"
                "a #version statement mandatory.");
    }

    sceneData->solidBlocksInteriorMedia = (sceneData->EffectiveLanguageVersion() < 400);
    if (!atmosphereIorSet)
        SetAtmosphereIor();
    sceneData->legacyIorStack = !sceneData->crossedNonSurface && !sceneData->fieldRefraction;
    if (sceneData->interfaceTexture == kInterfaceTextureAuto)
        sceneData->interfaceTexture = (sceneData->EffectiveLanguageVersion() >= 400) ? kInterfaceTextureBlend : kInterfaceTextureFar;
    sceneData->lightSamplesByContribution = (sceneData->EffectiveLanguageVersion() >= 400);
    sceneData->traceLimitContinues = (sceneData->EffectiveLanguageVersion() >= 400);
    if (solidMediaSeen && sceneData->solidBlocksInteriorMedia)
        Warning("A non-hollow object carries interior media, which before #version 4.0 is not rendered.\n"
                "Add 'hollow' to the object, or use #version 4.0.");

    sceneData->parsedMaxTraceLevel = Max_Trace_Level;
    if (sceneData->multipleCameras)
        sceneData->parsedCamera = sceneData->cameras.front();
    Check_Portal_Cameras();
    if (sceneData->parsedCamera.No_Radiosity || (sceneData->parsedCamera.Radiosity_Width > 0))
        Warning("radiosity_size and no_radiosity apply only to a screen's camera; the render's camera ignores them.");

    if (sceneData->clocklessAnimation == true)
    {
        if (sceneData->cameras.size() < 2)
        {
            Warning("Need at least two cameras for a clockless animation loop - treating\nscene as single frame.");
            sceneData->clocklessAnimation = false;
        }
        else
        {
            Warning("Clockless animation: total of %d cameras will be used.", sceneData->cameras.size());
            sceneData->parsedCamera = sceneData->cameras[0];
        }
    }

    if (sceneData->radiositySettings.pretraceEnd > sceneData->radiositySettings.pretraceStart)
        Error("Radiosity pretrace end must be smaller than or equal to pretrace start.");

    if (sceneData->radiositySettings.minimumReuse > sceneData->radiositySettings.maximumReuse * 0.5)
    {
        if (!sceneData->radiositySettings.minimumReuseSet)
        {
            sceneData->radiositySettings.minimumReuse = sceneData->radiositySettings.maximumReuse * 0.5;
            Warning("Radiosity maximum_reuse should be significantly larger than minimum_reuse.\n"
                    "Decreasing minimum_reuse to %lf instead of the default.",
                    sceneData->radiositySettings.minimumReuse);
        }
        else if (!sceneData->radiositySettings.maximumReuseSet)
        {
            sceneData->radiositySettings.maximumReuse = sceneData->radiositySettings.minimumReuse * 2.0;
            Warning("Radiosity maximum_reuse should be significantly larger than minimum_reuse.\n"
                    "Increasing maximum_reuse to %lf instead of the default.",
                    sceneData->radiositySettings.maximumReuse);
        }
        else if (sceneData->radiositySettings.minimumReuse >= sceneData->radiositySettings.maximumReuse)
        {
            Error("Radiosity maximum_reuse must be larger than minimum_reuse.\n");
        }
        else
        {
            Warning("Radiosity maximum_reuse should be significantly larger than minimum_reuse.\n");
        }
    }
}

void Parser::Cleanup()
{
    // TODO FIXME - cleanup [trf]
    Terminate_Tokenizer();

    Destroy_Textures(Default_Texture);
    Default_Texture = nullptr;

    Destroy_Random_Generators();
}

void Parser::Finish()
{
    Cleanup();
}

//******************************************************************************

void Parser::SetAtmosphereIor()
{
    sceneData->atmosphereIOR = (sceneData->EffectiveLanguageVersion() >= 400) ? 1.00029 : 1.0;
    atmosphereIorSet = true;
}

/* Set up the fields in the frame to default values. */
void Parser::Frame_Init()
{
    Destroying_Frame = false;
    sceneData->parsedCamera = Default_Camera;
    sceneData->lightSources.clear();
    sceneData->atmosphereIOR = 1.0;
    sceneData->atmosphereDispersion = 1.0;
    atmosphereIorSet = false;
    // TODO FIXME Frame.Antialias_Threshold = opts.Antialias_Threshold;

    /* Init atmospheric stuff. [DB 12/94] */

    sceneData->fog = nullptr;
    sceneData->rainbow = nullptr;
    sceneData->skysphere = nullptr;
}

//******************************************************************************

void Parser::InitDefaults(int version)
{
    if (!sceneData->explicitSubsurfaceMethod && !defaultsModified)
        sceneData->subsurfaceMethod = (version >= 400) ? kSubsurfaceMethodPointCloud : kSubsurfaceMethodSampled;
    // Initialize defaults depending on version:
    // As of v3.8...
    //   - pigment defaults to `rgb <1,1,1>`
    //   - `ambient` defaults to 0.0.
    //   - Camera `right` length defaults to output image aspect ratio.
    // Prior to that...
    //   - pigment defaulted to `rgb <0,0,0>`
    //   - `ambient` defaulted to 0.1.
    //   - Camera `right` length defaulted to 1.33.

    unsigned short pigmentType;
    MathColour pigmentColour;
    double ambientLevel;
    double rightLength;
    DefaultsVersion newDefaults;

    if (version >= 380)
        newDefaults = DefaultsVersion::k380;
    else
        newDefaults = DefaultsVersion::kLegacy;

    if (newDefaults == defaultsVersion)
        // nothing to change
        return;

    if (defaultsModified)
    {
        // Don't override defaults if they've already been modified by the user.
        Warning("Scene language version changed after a 'default' statement. "
                "The changes in defaults normally associated with the language "
                "version change are not applied.");
        return;
    }

    switch (newDefaults)
    {
        case DefaultsVersion::k380:
            pigmentType = PLAIN_PATTERN;
            pigmentColour = MathColour(1.0);
            ambientLevel = 0.0;
            rightLength = sceneData->aspectRatio;
            mDefaultRightIsAspect = true;
            break;

        case DefaultsVersion::kLegacy:
            pigmentType = NO_PATTERN;
            pigmentColour = MathColour(0.0);
            ambientLevel = 0.1;
            rightLength = 1.33;
            mDefaultRightIsAspect = false;
            break;

        default:
            POV_PARSER_ASSERT(false);
            break;
    }

    Default_Texture->Pigment->Type = pigmentType;
    Default_Texture->Pigment->colour = TransColour(pigmentColour, 0.0, 0.0);
    Default_Texture->Finish->Ambient = MathColour(ambientLevel);
    Default_Camera.Right = Vector3d(rightLength, 0.0, 0.0);

    defaultsVersion = newDefaults;
}

//******************************************************************************

void Parser::Destroy_Frame()
{
    FOG *Fog, *Next_Fog;
    RAINBOW *Rainbow, *Next_Rainbow;

    // This is necessary as a user who hits CANCEL during any IO performed
    // by this routine (e.g. Destroy_Object(), which can complain about
    // isosurface max_gradient), will cause this routine to be entered again
    // before the relevant data member has been set to `nullptr` (this is able
    // to happen since cancel will invoke a longjmp on most platforms).
    // This causes the currently-executing segment to be destroyed twice,
    // which is a Bad Thing(tm). [CJC 11/01]
    if (Destroying_Frame)
        return;
    Destroying_Frame = true;

    /* Destroy fogs. [DB 12/94] */

    for (Fog = sceneData->fog; Fog != nullptr;)
    {
        Next_Fog = Fog->Next;

        Destroy_Fog(Fog);

        Fog = Next_Fog;
    }

    sceneData->fog = nullptr;

    /* Destroy rainbows. [DB 12/94] */

    for (Rainbow = sceneData->rainbow; Rainbow != nullptr;)
    {
        Next_Rainbow = Rainbow->Next;

        Destroy_Rainbow(Rainbow);

        Rainbow = Next_Rainbow;
    }

    sceneData->rainbow = nullptr;

    /* Destroy skysphere. [DB 12/94] */
    Destroy_Skysphere(sceneData->skysphere);
    sceneData->skysphere = nullptr;

    if(!sceneData->objects.empty())
    {
        Destroy_Object(sceneData->objects);
        sceneData->objects.clear();
        sceneData->lightSources.clear();
    }

    if(!sceneData->lightGroupLightSources.empty())
    {
        for(vector<LightSource *>::iterator i = sceneData->lightGroupLightSources.begin(); i != sceneData->lightGroupLightSources.end(); i++)
            if ((*i)->emitterContainer == nullptr)
                Destroy_Object(*i);
        sceneData->lightGroupLightSources.clear();
    }

    for (LightSource *light : sceneData->mediaLights)
        Destroy_Object(light);
    sceneData->mediaLights.clear();

    for (LightSource *image : sceneData->portalLights)
        Destroy_Object(image);
    sceneData->portalLights.clear();
}

//******************************************************************************

bool Parser::Parse_Begin (TokenId tokenId, bool mandatory)
{
    Get_Token();

    if(CurrentTrueTokenId() == tokenId)
    {
        maBraceStack.emplace_back(mToken);
        return true;
    }
    else
    {
        if (mandatory)
            Expectation_Error(Get_Token_String(tokenId));
        else
            Unget_Token();

        return false;
    }
}

//******************************************************************************

void Parser::Parse_End(TokenId openTokenId, TokenId expectTokenId)
{
    Get_Token();

    if(CurrentTrueTokenId() == expectTokenId)
    {
        POV_PARSER_ASSERT(!maBraceStack.empty());
        POV_PARSER_ASSERT(openTokenId == maBraceStack.back().openToken);

        if (!maIncludeStack.empty() && (maBraceStack.size() <= maIncludeStack.back().braceStackSize))
        {
            BraceStackEntry& braceStackEntry = maBraceStack.back();
            // Include file has closed more braces/parentheses/etc. than it has opened.
            Warning("Unbalanced %s in include file", Get_Token_String(CurrentTrueTokenId()));
        }
        maBraceStack.pop_back();

        return;
    }

    ErrorInfo(maBraceStack.back(), "Unmatched %s", Get_Token_String(maBraceStack.back().openToken));
    Error("No matching %s, %s found instead", Get_Token_String(expectTokenId), Get_Token_String(CurrentTrueTokenId()));
}

// Stops on an item that only a sub-block of block takes, naming that sub-block.
void Parser::Reject_Nested_Item(const char* block, const char* where)
{
    const std::string owners = Pov4NestedOwners(block, CurrentTokenText());
    if (!owners.empty())
        Error("'%s' belongs inside the %s block of %s.", CurrentTokenText().c_str(), owners.c_str(), where);
}

//******************************************************************************

ObjectPtr Parser::Parse_Bicubic_Patch ()
{
    BicubicPatch *Object;
    int i, j;

    Parse_Begin ();

    Object = reinterpret_cast<BicubicPatch *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return (reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new BicubicPatch();

    EXPECT_CAT
        CASE_FLOAT_UNGET
            VersionWarning(150, "Should use keywords for bicubic parameters.");
            Object->Patch_Type = (int)Parse_Float();
            if (Object->Patch_Type == 2 ||
                Object->Patch_Type == 3)
            {
                Object->Flatness_Value = Parse_Float();
            }
            else
            {
                Object->Flatness_Value = 0.1;
            }
            Object->U_Steps = (int)Parse_Float();
            Object->V_Steps = (int)Parse_Float();
            EXIT
        END_CASE

        CASE (TYPE_TOKEN)
            Object->Patch_Type = (int)Parse_Float();
        END_CASE

        CASE (FLATNESS_TOKEN)
            Object->Flatness_Value = Parse_Float();
        END_CASE

        CASE (V_STEPS_TOKEN)
            Object->V_Steps = (int)Parse_Float();
        END_CASE

        CASE (U_STEPS_TOKEN)
            Object->U_Steps = (int)Parse_Float();
        END_CASE

        CASE (ACCURACY_TOKEN)
            Object->accuracy = Parse_Float();
        END_CASE

        CASE(UV_VECTORS_TOKEN)
            /* Store 4 ST coords for quadrilateral  */
            Parse_UV_Vect(Object->ST[0]);  Parse_Comma();
            Parse_UV_Vect(Object->ST[1]);  Parse_Comma();
            Parse_UV_Vect(Object->ST[2]);  Parse_Comma();
            Parse_UV_Vect(Object->ST[3]);

            EXIT
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    if (Object->Patch_Type > 1)
    {
        Object->Patch_Type = 1;
        Warning("Patch type no longer supported. Using type 1.");
    }

    if (Object->Patch_Type < 0)
    {
        Error("Undefined bicubic patch type.");
    }

    Parse_Comma();

    for (i=0;i<4;i++)
    {
        for (j=0;j<4;j++)
        {
            Parse_Vector(Object->Control_Points[i][j]);
            Parse_Comma();
        }
    }

    Object->Precompute_Patch_Values(); /* interpolated mesh coords */

    Object->Compute_BBox();

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}


/*****************************************************************************
*
* FUNCTION
*
*   Parse_Blob
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   Jul 1994 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Blob()
{
    int npoints;
    DBL threshold;
    Vector3d Axis, Base, Apex;
    Blob *Object;
    Blob_List_Struct *blob_components, *blob_component;

    Parse_Begin();

    Object = reinterpret_cast<Blob *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return (reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new Blob();

    blob_components = nullptr;

    npoints = 0;

    threshold = 1.0;

    EXPECT
        CASE (THRESHOLD_TOKEN)
            threshold = Parse_Float();
        END_CASE

        /*************************************************************************
         * Read sperical component (old syntax).
         *************************************************************************/

        CASE (COMPONENT_TOKEN)
            blob_component = Object->Create_Blob_List_Element();

            blob_component->elem.Type = BLOB_SPHERE;

            blob_component->elem.c[2] = Parse_Float();

            Parse_Comma();

            blob_component->elem.rad2 = Parse_Float();

            Parse_Comma();

            blob_component->elem.rad2 = Sqr(blob_component->elem.rad2);

            Parse_Vector(blob_component->elem.O);

            /* Next component. */

            blob_component->next = blob_components;

            blob_components = blob_component;

            npoints++;
        END_CASE

        /*************************************************************************
         * Read sperical component (new syntax).
         *************************************************************************/

        CASE (SPHERE_TOKEN)
            blob_component = Object->Create_Blob_List_Element();

            blob_component->elem.Type = BLOB_SPHERE;

            Parse_Begin();

            Parse_Vector(blob_component->elem.O);

            Parse_Comma();

            blob_component->elem.rad2 = Parse_Float();

            blob_component->elem.rad2 = Sqr(blob_component->elem.rad2);

            Parse_Comma();

            ALLOW(STRENGTH_TOKEN)

            blob_component->elem.c[2] = Parse_Float();

            Parse_Blob_Element_Mods(&blob_component->elem);

            /* Next component. */

            blob_component->next = blob_components;

            blob_components = blob_component;

            npoints++;
        END_CASE

        /*************************************************************************
         * Read cylindrical component.
         *************************************************************************/

        CASE (CYLINDER_TOKEN)
            blob_component = Object->Create_Blob_List_Element();

            blob_component->elem.Type = BLOB_CYLINDER;

            blob_component->elem.Trans = Create_Transform();

            Parse_Begin();

            Parse_Vector(Base);

            Parse_Comma();

            Parse_Vector(Apex);

            Parse_Comma();

            blob_component->elem.rad2 = Parse_Float();

            blob_component->elem.rad2 = Sqr(blob_component->elem.rad2);

            Parse_Comma();

            ALLOW(STRENGTH_TOKEN)

            blob_component->elem.c[2] = Parse_Float();

            /* Calculate cylinder's coordinate system. */

            Axis = Apex - Base;

            blob_component->elem.len = Axis.length();

            if (blob_component->elem.len < EPSILON)
            {
                Error("Degenerate cylindrical component in blob.");
            }

            Axis /= blob_component->elem.len;

            Compute_Coordinate_Transform(blob_component->elem.Trans, Base, Axis, 1.0, 1.0);

            Parse_Blob_Element_Mods(&blob_component->elem);

            /* Next component. */

            blob_component->next = blob_components;

            blob_components = blob_component;

            npoints++;
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    Object->Create_Blob_Element_Texture_List(blob_components, npoints);

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    /* The blob's texture has to be processed before Make_Blob() is called. */

    Post_Textures(Object->Texture);

    /* Finally, process the information */

    int components = Object->Make_Blob(threshold, blob_components, npoints, GetParserDataPtr());
    if (components > sceneData->Max_Blob_Components)
        sceneData->Max_Blob_Components = components;

    return (reinterpret_cast<ObjectPtr>(Object));
}



/*****************************************************************************
*
* FUNCTION
*
*   Parse_Blob_Element_Mods
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   Sep 1994 : Creation.
*
******************************************************************************/

void Parser::Parse_Blob_Element_Mods(Blob_Element *Element)
{
    Vector3d Local_Vector;
    MATRIX Local_Matrix;
    TRANSFORM Local_Trans;
    TEXTURE *Local_Texture;

    EXPECT
        CASE (TRANSLATE_TOKEN)
            Parse_Vector (Local_Vector);
            Blob::Translate_Blob_Element (Element, Local_Vector);
        END_CASE

        CASE (ROTATE_TOKEN)
            Parse_Vector (Local_Vector);
            Blob::Rotate_Blob_Element (Element, Local_Vector);
        END_CASE

        CASE (SCALE_TOKEN)
            Parse_Scale_Vector (Local_Vector);
            Blob::Scale_Blob_Element (Element, Local_Vector);
        END_CASE

        CASE (TRANSFORM_TOKEN)
            Blob::Transform_Blob_Element (Element, Parse_Transform(&Local_Trans));
        END_CASE

        CASE (MATRIX_TOKEN)
            Parse_Matrix (Local_Matrix);
            Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
            Blob::Transform_Blob_Element (Element, &Local_Trans);
        END_CASE

        CASE (TEXTURE_TOKEN)
            Parse_Begin ();
            Local_Texture = Parse_Texture();
            Parse_End ();
            Link_Textures(&Element->Texture, Local_Texture);
        END_CASE

        CASE3 (PIGMENT_TOKEN, NORMAL_TOKEN, FINISH_TOKEN)
            if (Element->Texture == nullptr)
            {
                Element->Texture = Copy_Textures(Default_Texture);
            }
            else
            {
                if (Element->Texture->Type != PLAIN_PATTERN)
                {
                    Link_Textures(&Element->Texture, Copy_Textures(Default_Texture));
                }
            }
            UNGET
            EXPECT
                CASE (PIGMENT_TOKEN)
                    Parse_Begin ();
                    Parse_Pigment(&Element->Texture->Pigment);
                    Parse_End ();
                END_CASE

                CASE (NORMAL_TOKEN)
                    Parse_Begin ();
                    Parse_Tnormal(&Element->Texture->Tnormal);
                    Parse_End ();
                END_CASE

                CASE (FINISH_TOKEN)
                    Parse_Finish(&Element->Texture->Finish);
                END_CASE

                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    Parse_End();

    /* Postprocess to make sure that HAS_FILTER will be set correctly. */

    Post_Textures(Element->Texture);
}

//******************************************************************************

ObjectPtr Parser::Parse_Box ()
{
    Box *Object;
    DBL temp;

    Parse_Begin ();

    Object = reinterpret_cast<Box *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new Box();

    Parse_Vector(Object->bounds[0]);     Parse_Comma();
    Parse_Vector(Object->bounds[1]);

    if (Object->bounds[0][X] > Object->bounds[1][X]) {
        temp = Object->bounds[0][X];
        Object->bounds[0][X] = Object->bounds[1][X];
        Object->bounds[1][X] = temp;
    }
    if (Object->bounds[0][Y] > Object->bounds[1][Y]) {
        temp = Object->bounds[0][Y];
        Object->bounds[0][Y] = Object->bounds[1][Y];
        Object->bounds[1][Y] = temp;
    }
    if (Object->bounds[0][Z] > Object->bounds[1][Z]) {
        temp = Object->bounds[0][Z];
        Object->bounds[0][Z] = Object->bounds[1][Z];
        Object->bounds[1][Z] = temp;
    }

    Object->Compute_BBox();

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

void Parser::Parse_Mesh_Camera (Camera& Cam)
{
    Cam.Type = MESH_CAMERA;
    Parse_Begin ();

    // Get the rays per pixel
    Cam.Rays_Per_Pixel = (unsigned int) Parse_Float();
    if (Cam.Rays_Per_Pixel == 0)
        Error("Rays per pixel may not be 0");

    // Now get the distribution type.
    Cam.Face_Distribution_Method = (unsigned int) Parse_Float();
    if (Cam.Face_Distribution_Method > 3)
        Error("Unrecognized distribution method");
    if (Cam.Face_Distribution_Method == 2 || Cam.Face_Distribution_Method == 3)
        if (Cam.Rays_Per_Pixel != 1)
            Error("Rays per pixel must be 1 for distribution method #2 or #3");

    // Now the optional maximum ray length
    Cam.Max_Ray_Distance = Allow_Float(0.0);

    EXPECT
        CASE2 (MESH_TOKEN, MESH2_TOKEN)
            Cam.Meshes.push_back(Parse_Mesh());
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    ALLOW(SMOOTH_TOKEN);
    Cam.Smooth = (CurrentTrueTokenId() == SMOOTH_TOKEN);
    if (Cam.Smooth && Cam.Face_Distribution_Method != 3)
        Error("Smooth can only be used with distribution method #3");

    Parse_End ();

    if (Cam.Meshes.size() == 0)
        Expectation_Error("mesh or mesh2");
    if ((Cam.Face_Distribution_Method) == 0)
        if (Cam.Rays_Per_Pixel > Cam.Meshes.size())
            Error("Rays per pixel must be <= number of meshes for distribution method #0");

    unsigned int faces = 0;
    for (std::vector<ObjectPtr>::const_iterator it = Cam.Meshes.begin(); it != Cam.Meshes.end(); it++)
    {
        Resolve_Mesh_Geometry(*it);
        Cam.Mesh_Index.push_back(faces += static_cast<const Mesh *>(*it)->Data->Number_Of_Triangles);
    }

    if (Cam.Face_Distribution_Method == 3)
    {
        if (Cam.Meshes.size() > 1)
            Warning("Additional meshes after the first are ignored for distribution method #3");

        // build a 10 row and 10 column index relating faces to UV co-ordinates. each face is represented
        // by a single bit at each node of the index. to determine which faces cover a given pair of
        // co-ordinates, we just need to AND the two columns together.
        const Mesh *mesh = static_cast<const Mesh *>(Cam.Meshes[0]);
        unsigned int size = (mesh->Data->Number_Of_Triangles + 31) / 32;
        for (int i = 0; i < 10; i++) {
            Cam.U_Xref[i].resize(size);
            Cam.V_Xref[i].resize(size);
        }

        Mesh_Triangle_Struct *tr(mesh->Data->Triangles);
        for (int i = 0, idx = 0, bit = 1; i < mesh->Data->Number_Of_Triangles; i++, tr++)
        {
            int P1u(mesh->Data->UVCoords[mesh->UV_Index(tr, 0)][U] * 10);
            int P2u(mesh->Data->UVCoords[mesh->UV_Index(tr, 1)][U] * 10);
            int P3u(mesh->Data->UVCoords[mesh->UV_Index(tr, 2)][U] * 10);
            int P1v(mesh->Data->UVCoords[mesh->UV_Index(tr, 0)][V] * 10);
            int P2v(mesh->Data->UVCoords[mesh->UV_Index(tr, 1)][V] * 10);
            int P3v(mesh->Data->UVCoords[mesh->UV_Index(tr, 2)][V] * 10);

            int minU = min(min(P1u, min(P2u, P3u)), 9);
            int minV = min(min(P1v, min(P2v, P3v)), 9);
            int maxU = min(max(P1u, max(P2u, P3u)), 9);
            int maxV = min(max(P1v, max(P2v, P3v)), 9);

            for (int u = minU; u <= maxU; u++)
                Cam.U_Xref[u][idx] |= bit;
            for (int v = minV; v <= maxV; v++)
                Cam.V_Xref[v][idx] |= bit;

            if ((bit <<= 1) == 0)
            {
                idx++;
                bit = 1;
            }
        }
    }
}

void Parser::Parse_User_Defined_Camera (Camera& Cam)
{
    Cam.Type = USER_DEFINED_CAMERA;

    EXPECT
        CASE (LOCATION_TOKEN)
            if (Parse_Begin(false))
            {
                Cam.Location = Vector3d(0.0);
                Parse_FunctionOrContentList(Cam.Location_Fn, 3);
                Parse_End();
            }
            else
            {
                for(unsigned int i = 0; i < 3; ++i)
                {
                    if (Cam.Location_Fn[i] != nullptr)
                    {
                        delete Cam.Location_Fn[i];
                        Cam.Location_Fn[i] = nullptr;
                    }
                }
                Parse_Vector(Cam.Location);
            }
        END_CASE

        CASE (DIRECTION_TOKEN)
            if (Parse_Begin(false))
            {
                Cam.Direction = Vector3d(0.0);
                Parse_FunctionOrContentList(Cam.Direction_Fn, 3);
                Parse_End();
            }
            else
            {
                for(unsigned int i = 0; i < 3; ++i)
                {
                    if (Cam.Direction_Fn[i] != nullptr)
                    {
                        delete Cam.Direction_Fn[i];
                        Cam.Direction_Fn[i] = nullptr;
                    }
                }
                Parse_Vector(Cam.Direction);
            }
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT
}

//******************************************************************************

void Parser::Parse_Camera (Camera& Cam)
{
    int i;
    DBL Direction_Length = 1.0, Up_Length, Right_Length, Handedness;
    DBL k1, k2, k3;
    Vector3d tempv;
    MATRIX Local_Matrix;
    TRANSFORM Local_Trans;
    bool only_mods = false;

    Parse_Begin ();

    if (AllowToken(CAMERA_ID_TOKEN))
    {
        Cam = CurrentTokenData<Camera>();
        if (sceneData->EffectiveLanguageVersion() >= 350)
            only_mods = true;
    }

    Camera& New = Cam;

    if ((sceneData->EffectiveLanguageVersion() >= 350) && (only_mods == true))
    {
        // keep a copy and clear it because this is a copy of a camera
        // and this will prevent that transforms are applied twice [trf]
        TRANSFORM Backup_Trans = *New.Trans;
        Destroy_Transform(New.Trans);
        New.Trans = Create_Transform();

        EXPECT
            CASE (TRANSLATE_TOKEN)
                Parse_Vector (tempv);
                Compute_Translation_Transform(&Local_Trans, tempv);
                Compose_Transforms(New.Trans, &Local_Trans);
            END_CASE

            CASE (ROTATE_TOKEN)
                Parse_Vector (tempv);
                Compute_Rotation_Transform(&Local_Trans, tempv);
                Compose_Transforms(New.Trans, &Local_Trans);
            END_CASE

            CASE (SCALE_TOKEN)
                Parse_Scale_Vector(tempv);
                Compute_Scaling_Transform(&Local_Trans, tempv);
                Compose_Transforms(New.Trans, &Local_Trans);
            END_CASE

            CASE (TRANSFORM_TOKEN)
                Parse_Transform(&Local_Trans);
                Compose_Transforms(New.Trans, &Local_Trans);
            END_CASE

            CASE (MATRIX_TOKEN)
                Parse_Matrix(Local_Matrix);
                Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
                Compose_Transforms(New.Trans, &Local_Trans);
            END_CASE

            CASE (RADIOSITY_SIZE_TOKEN)
                Parse_Camera_Radiosity_Size(New);
            END_CASE

            CASE (NO_RADIOSITY_TOKEN)
                New.No_Radiosity = true;
            END_CASE

            CASE (TAGS_TOKEN)
                Parse_Tags(New.tags);
            END_CASE

            CASE (FILTER_TAGS_TOKEN)
                Parse_Filter_Tags(New.filterTags);
            END_CASE

            CASE (LOOK_AT_TOKEN)
                Parse_Camera_Look_At(New);
                if (!New.frameBounds)
                    Error("A declared camera can take look_at an object or tagged selection, not a point.");
            END_CASE

            OTHERWISE
                if (CurrentTokenText() == "output")
                    Parse_Camera_Output(New);
                else
                {
                    UNGET
                    EXIT
                }
            END_CASE
        END_EXPECT

        // apply camera transformations
        New.Transform(New.Trans);
        if (New.frameBounds)
            New.PlaceFrame(New.Trans);
        Compose_Transforms(&Backup_Trans, New.Trans);
    }
    else if (sceneData->EffectiveLanguageVersion() >= 350)
    {

        /*
         * The camera statement in version v3.5 is a tiny bit more restrictive
         * than in previous versions (Note: Backward compatibility is available
         * with the version switch!).  It will always apply camera modifiers in
         * the same order, regardless of the order in which they appeared in the
         * camera statement.  The order is as follows:
         *
         * right
         * direction
         * angle (depends on right, changes direction-length)
         * up
         * sky
         * location
         * look_at (depends on location, right, direction, up, sky, changes right, up, direction)
         * focal_point (depends on location)
         *
         * VERIFY: Is there a need to modify look_at to consider angle, right, up and/or direction??? [trf]
         * VERIFY: Is there a need to modify angle to consider direction??? [trf]
         */

        bool had_angle = false, had_up = false, had_right = false;
        Vector3d old_look_at, old_up, old_right, old_focal_point;
        DBL old_angle;

        old_look_at     = New.Look_At;
        New.Look_At     = Vector3d(HUGE_VAL);
        old_up          = New.Up;
        New.Up          = Vector3d(HUGE_VAL);
        old_right       = New.Right;
        New.Right       = Vector3d(HUGE_VAL);
        old_focal_point = New.Focal_Point;
        New.Focal_Point = Vector3d(HUGE_VAL);
        old_angle       = New.Angle;
        New.Angle       = HUGE_VAL;

        EXPECT
            CASE (PERSPECTIVE_TOKEN)
                New.Type = PERSPECTIVE_CAMERA;
            END_CASE

            CASE (ORTHOGRAPHIC_TOKEN)
                New.Type = ORTHOGRAPHIC_CAMERA;
            END_CASE

            CASE (FISHEYE_TOKEN)
                New.Type = FISHEYE_CAMERA;
            END_CASE

            CASE (ULTRA_WIDE_ANGLE_TOKEN)
                New.Type = ULTRA_WIDE_ANGLE_CAMERA;
            END_CASE

            CASE (OMNIMAX_TOKEN)
                New.Type = OMNIMAX_CAMERA;
            END_CASE

            CASE (PANORAMIC_TOKEN)
                New.Type = PANORAMIC_CAMERA;
            END_CASE

            CASE (SPHERICAL_TOKEN)
                New.Type = SPHERICAL_CAMERA;
            END_CASE

            CASE (CYLINDER_TOKEN)
                i = (int)Parse_Float();
                switch (i)
                {
                    case 1: New.Type = CYL_1_CAMERA; break;
                    case 2: New.Type = CYL_2_CAMERA; break;
                    case 3: New.Type = CYL_3_CAMERA; break;
                    case 4: New.Type = CYL_4_CAMERA; break;
                    default: Error("Invalid cylinder camera type, valid are types 1 to 4."); break;
                }
            END_CASE

            CASE (MESH_CAMERA_TOKEN)
                mExperimentalFlags.meshCamera = true;
                Parse_Mesh_Camera(New);
            END_CASE

            CASE (USER_DEFINED_TOKEN)
                mExperimentalFlags.userDefinedCamera = true;
                Parse_User_Defined_Camera(New);
            END_CASE

            OTHERWISE
                UNGET
                EXIT
            END_CASE
        END_EXPECT

        switch(New.Type)
        {
            case PERSPECTIVE_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                        New.Angle = Parse_Float();
                        if (New.Angle < 0.0)
                            Error("Negative viewing angle.");
                    END_CASE

                    CASE5(ORTHOGRAPHIC_TOKEN, FISHEYE_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, OMNIMAX_TOKEN, PANORAMIC_TOKEN)
                    CASE4(SPHERICAL_TOKEN, CYLINDER_TOKEN, MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("perspective camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case ORTHOGRAPHIC_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                        New.Angle = Allow_Float(0.0);
                        if (New.Angle < 0.0)
                            Error("Negative viewing angle.");
                    END_CASE

                    CASE5(PERSPECTIVE_TOKEN, FISHEYE_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, OMNIMAX_TOKEN, PANORAMIC_TOKEN)
                    CASE4(SPHERICAL_TOKEN, CYLINDER_TOKEN, MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("orthographic camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case FISHEYE_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                        New.Angle = Parse_Float();
                        if (New.Angle < 0.0)
                            Error("Negative viewing angle.");
                    END_CASE

                    CASE5(PERSPECTIVE_TOKEN, ORTHOGRAPHIC_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, OMNIMAX_TOKEN, PANORAMIC_TOKEN)
                    CASE4(SPHERICAL_TOKEN, CYLINDER_TOKEN, MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("fisheye camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case ULTRA_WIDE_ANGLE_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                        New.Angle = Parse_Float();
                        if (New.Angle < 0.0)
                            Error("Negative viewing angle.");
                    END_CASE

                    CASE5(PERSPECTIVE_TOKEN, ORTHOGRAPHIC_TOKEN, FISHEYE_TOKEN, OMNIMAX_TOKEN, PANORAMIC_TOKEN)
                    CASE4(SPHERICAL_TOKEN, CYLINDER_TOKEN, MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("ultra_wide_angle camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case OMNIMAX_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                        New.Angle = Parse_Float();
                        if (New.Angle < 0.0)
                            Error("Negative viewing angle.");
                    END_CASE

                    CASE5(PERSPECTIVE_TOKEN, ORTHOGRAPHIC_TOKEN, FISHEYE_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, PANORAMIC_TOKEN)
                    CASE4(SPHERICAL_TOKEN, CYLINDER_TOKEN, MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("omnimax camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case PANORAMIC_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                        New.Angle = Parse_Float();
                        if (New.Angle < 0.0)
                            Error("Negative viewing angle.");
                    END_CASE

                    CASE5(PERSPECTIVE_TOKEN, ORTHOGRAPHIC_TOKEN, FISHEYE_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, OMNIMAX_TOKEN)
                    CASE4(SPHERICAL_TOKEN, CYLINDER_TOKEN, MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("panoramic camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case CYL_1_CAMERA:
            case CYL_2_CAMERA:
            case CYL_3_CAMERA:
            case CYL_4_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                        New.Angle = Parse_Float();
                        if (New.Angle < 0.0)
                            Error("Negative viewing angle.");
                    END_CASE

                    CASE6(PERSPECTIVE_TOKEN, ORTHOGRAPHIC_TOKEN, FISHEYE_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, OMNIMAX_TOKEN, PANORAMIC_TOKEN)
                    CASE3(SPHERICAL_TOKEN, MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("cylinder camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case SPHERICAL_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                        New.H_Angle = Parse_Float();
                        if (New.H_Angle < 0.0)
                            Error("Negative horizontal angle not allowed.");
                        Parse_Comma();
                        New.V_Angle = Allow_Float(New.H_Angle * 0.5);
                        if (New.V_Angle < 0.0)
                            Error("Negative vertical angle not allowed.");
                    END_CASE

                    CASE6(PERSPECTIVE_TOKEN, ORTHOGRAPHIC_TOKEN, FISHEYE_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, OMNIMAX_TOKEN, PANORAMIC_TOKEN)
                    CASE3(CYLINDER_TOKEN, MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("spherical camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case MESH_CAMERA:
                EXPECT
                    CASE6(PERSPECTIVE_TOKEN, ORTHOGRAPHIC_TOKEN, FISHEYE_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, OMNIMAX_TOKEN, PANORAMIC_TOKEN)
                    CASE3(SPHERICAL_TOKEN, CYLINDER_TOKEN, USER_DEFINED_TOKEN)
                        Expectation_Error("mesh camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;

            case USER_DEFINED_CAMERA:
                EXPECT
                    CASE (ANGLE_TOKEN)
                    CASE6(PERSPECTIVE_TOKEN, ORTHOGRAPHIC_TOKEN, FISHEYE_TOKEN, ULTRA_WIDE_ANGLE_TOKEN, OMNIMAX_TOKEN, PANORAMIC_TOKEN)
                    CASE3(SPHERICAL_TOKEN, CYLINDER_TOKEN, MESH_CAMERA_TOKEN)
                        Expectation_Error("user-defined camera modifier");
                    END_CASE

                    OTHERWISE
                        UNGET
                        if(Parse_Camera_Mods(New) == false)
                            EXIT
                    END_CASE
                END_EXPECT
                break;
        }

        // handle "up"
        if (New.Up[X] == HUGE_VAL)
        {
            New.Up = old_up; // restore default up
        }
        else
            had_up = true;

        // handle "right"
        bool derivedRight = false;
        if (New.Right[X] == HUGE_VAL)
        {
            New.Right = old_right; // restore default right
            derivedRight = mDefaultRightIsAspect && (old_right[X] == sceneData->aspectRatio) &&
                           (old_right[Y] == 0.0) && (old_right[Z] == 0.0);
        }
        else
            had_right = true;

        // apply "angle"
        if (New.Angle != HUGE_VAL)
        {
            if ((New.Type == PERSPECTIVE_CAMERA) || (New.Type == ORTHOGRAPHIC_CAMERA))
            {
                if (New.Angle >= 180.0)
                    Error("Viewing angle has to be smaller than 180 degrees.");

                if (New.Angle > 0.0)
                {
                    New.Direction.normalize();
                    Right_Length = New.Right.length();
                    Direction_Length = Right_Length / tan(New.Angle * M_PI_360)/2.0;
                    New.Direction *= Direction_Length;
                }
            }

            had_angle = true;
        }
        else
            New.Angle = old_angle; // restore default angle

        // apply "look_at"
        if (New.Look_At[X] != HUGE_VAL)
        {
            Direction_Length = New.Direction.length();
            Up_Length        = New.Up.length();
            Right_Length     = New.Right.length();
            tempv            = cross(New.Up, New.Direction);
            Handedness       = dot(tempv, New.Right);

            New.Direction    = New.Look_At - New.Location;

            // Check for zero length direction vector.
            if (New.Direction.lengthSqr() < EPSILON)
                Error("Camera location and look_at point must be different.");

            New.Direction.normalize();

            // Save Right vector
            tempv = New.Right;

            New.Right = cross(New.Sky, New.Direction);

            // Avoid DOMAIN error (from Terry Kanakis)
            if((fabs(New.Right[X]) < EPSILON) &&
               (fabs(New.Right[Y]) < EPSILON) &&
               (fabs(New.Right[Z]) < EPSILON))
            {
                Warning("Camera location to look_at direction and sky direction should be different.\n"
                        "Using default/supplied right vector instead.");

                // Restore Right vector
                New.Right = tempv;
            }

            New.Right.normalize();
            New.Up = cross(New.Direction, New.Right);
            New.Direction *= Direction_Length;

            if (Handedness > 0.0)
            {
                New.Right *= Right_Length;
            }
            else
            {
                New.Right *= -Right_Length;
            }

            New.Up *= Up_Length;
        }
        else
            New.Look_At = old_look_at; // restore default look_at

        // apply "orthographic"
        bool orthoResized = false;
        if (New.Type == ORTHOGRAPHIC_CAMERA)
        {
            // only if neither up nor right have been specified
            // or if angle has been specified regardless if up or right have been specified
            if (((had_up == false) && (had_right == false)) || (had_angle == true))
            {
                // resize right and up vector to get the same image
                // area as we get with the perspective camera
                tempv = New.Look_At - New.Location;
                k1 = tempv.length();
                k2 = New.Direction.length();
                if ((k1 > EPSILON) && (k2 > EPSILON))
                {
                    New.Right *= (k1 / k2);
                    New.Up    *= (k1 / k2);
                    orthoResized = true;
                }
            }
        }

        const bool angleApplied = had_angle && (New.Angle > 0.0) && ((New.Type == PERSPECTIVE_CAMERA) || (New.Type == ORTHOGRAPHIC_CAMERA));
        New.aspect = sceneData->aspectRatio;
        if (!derivedRight)
            New.aspectRole = Camera::AspectRole::Fixed;
        else if (orthoResized && angleApplied)
            New.aspectRole = Camera::AspectRole::UpDirection;
        else if (angleApplied && !orthoResized)
            New.aspectRole = Camera::AspectRole::RightDirection;
        else
            New.aspectRole = Camera::AspectRole::Right;

        // apply "focal_point"
        if (New.Focal_Point[X] != HUGE_VAL)
        {
            tempv = New.Focal_Point - New.Location;
            New.Focal_Distance = tempv.length();
            New.focalDefault = false;
        }
        else
            New.Focal_Point = old_focal_point; // restore default focal_point

        // apply camera transformations
        New.Transform(New.Trans);
        if (New.frameBounds)
            New.PlaceFrame(New.Trans);
    }
    else // old style syntax [mesh camera and user-defined camera not supported]
    {
        EXPECT
            CASE (TAGS_TOKEN)
                Parse_Tags(New.tags);
            END_CASE

            CASE (FILTER_TAGS_TOKEN)
                Parse_Filter_Tags(New.filterTags);
            END_CASE

            CASE (PERSPECTIVE_TOKEN)
                New.Type = PERSPECTIVE_CAMERA;
            END_CASE

            CASE (ORTHOGRAPHIC_TOKEN)
                New.Type = ORTHOGRAPHIC_CAMERA;
                // resize right and up vector to get the same image
                // area as we get with the perspective camera
                tempv = New.Look_At - New.Location;
                k1 = tempv.length();
                k2 = New.Direction.length();
                if ((k1 > EPSILON) && (k2 > EPSILON))
                {
                    New.Right *= (k1 / k2);
                    New.Up    *= (k1 / k2);
                }
            END_CASE

            CASE (FISHEYE_TOKEN)
                New.Type = FISHEYE_CAMERA;
            END_CASE

            CASE (ULTRA_WIDE_ANGLE_TOKEN)
                New.Type = ULTRA_WIDE_ANGLE_CAMERA;
            END_CASE

            CASE (OMNIMAX_TOKEN)
                New.Type = OMNIMAX_CAMERA;
            END_CASE

            CASE (PANORAMIC_TOKEN)
                New.Type = PANORAMIC_CAMERA;
            END_CASE

            CASE2 (MESH_CAMERA_TOKEN, USER_DEFINED_TOKEN)
                Error("This camera type not supported for language version < v3.5");
            END_CASE

            CASE (CYLINDER_TOKEN)
                i = (int)Parse_Float();
                switch (i)
                {
                    case 1: New.Type = CYL_1_CAMERA; break;
                    case 2: New.Type = CYL_2_CAMERA; break;
                    case 3: New.Type = CYL_3_CAMERA; break;
                    case 4: New.Type = CYL_4_CAMERA; break;
                }
            END_CASE

            CASE (ANGLE_TOKEN)
                New.Angle = Parse_Float();

                if (New.Angle < 0.0)
                    Error("Negative viewing angle.");

                if (New.Type == PERSPECTIVE_CAMERA)
                {
                    if (New.Angle >= 180.0)
                        Error("Viewing angle has to be smaller than 180 degrees.");

                    New.Direction.normalize();
                    Right_Length = New.Right.length();
                    Direction_Length = Right_Length / tan(New.Angle * M_PI_360)/2.0;
                    New.Direction *= Direction_Length;
                }
            END_CASE

            CASE (NORMAL_TOKEN)
                Parse_Begin ();
                Parse_Tnormal(&(New.Tnormal));
                Parse_End ();
            END_CASE

            CASE (LOCATION_TOKEN)
                Parse_Vector(New.Location);
            END_CASE

            CASE (DIRECTION_TOKEN)
                Parse_Vector(New.Direction);
            END_CASE

            CASE (UP_TOKEN)
                Parse_Vector(New.Up);
            END_CASE

            CASE (RIGHT_TOKEN)
                Parse_Vector(New.Right);
            END_CASE

            CASE (SKY_TOKEN)
                Parse_Vector(New.Sky);
            END_CASE

            CASE (LOOK_AT_TOKEN)
                Direction_Length = New.Direction.length();
                Up_Length        = New.Up.length();
                Right_Length     = New.Right.length();
                tempv            = cross(New.Up, New.Direction);
                Handedness       = dot(tempv, New.Right);

                Parse_Camera_Look_At(New);
                if (!New.frameBounds)
                {
                    New.Direction = New.Look_At - New.Location;

                    // Check for zero length direction vector.
                    if (New.Direction.lengthSqr() < EPSILON)
                        Error("Camera location and look_at point must be different.");

                    New.Direction.normalize();

                    // Save Right vector
                    tempv = New.Right;

                    New.Right = cross(New.Sky, New.Direction);

                    // Avoid DOMAIN error (from Terry Kanakis)
                    if((fabs(New.Right[X]) < EPSILON) &&
                       (fabs(New.Right[Y]) < EPSILON) &&
                       (fabs(New.Right[Z]) < EPSILON))
                    {
                        // Restore Right vector
                        New.Right = tempv;
                    }

                    New.Right.normalize();
                    New.Up = cross(New.Direction, New.Right);
                    New.Direction *= Direction_Length;

                    if (Handedness > 0.0)
                    {
                        New.Right *= Right_Length;
                    }
                    else
                    {
                        New.Right *= -Right_Length;
                    }

                    New.Up *= Up_Length;
                }
            END_CASE

            CASE (TRANSLATE_TOKEN)
                Parse_Vector (tempv);
                New.Translate (tempv);
                Compute_Translation_Transform(&Local_Trans, tempv);
                if (New.frameBounds) New.PlaceFrame(&Local_Trans);
            END_CASE

            CASE (ROTATE_TOKEN)
                Parse_Vector (tempv);
                New.Rotate (tempv);
                Compute_Rotation_Transform(&Local_Trans, tempv);
                if (New.frameBounds) New.PlaceFrame(&Local_Trans);
            END_CASE

            CASE (SCALE_TOKEN)
                Parse_Scale_Vector (tempv);
                New.Scale (tempv);
                Compute_Scaling_Transform(&Local_Trans, tempv);
                if (New.frameBounds) New.PlaceFrame(&Local_Trans);
            END_CASE

            CASE (TRANSFORM_TOKEN)
                New.Transform(Parse_Transform(&Local_Trans));
                if (New.frameBounds) New.PlaceFrame(&Local_Trans);
            END_CASE

            CASE (MATRIX_TOKEN)
                Parse_Matrix (Local_Matrix);
                Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
                New.Transform(&Local_Trans);
                if (New.frameBounds) New.PlaceFrame(&Local_Trans);
            END_CASE

            CASE (BLUR_SAMPLES_TOKEN)
                New.Blur_Samples = Parse_Float();
                if (New.Blur_Samples <= 0)
                    Error("Illegal number of focal blur samples.");
            END_CASE

            CASE (CONFIDENCE_TOKEN)
                k1 = Parse_Float();
                if ((k1 > 0.0) && (k1 < 1.0))
                    New.Confidence = k1;
                else
                    Warning("Illegal confidence value. Default is used.");
            END_CASE

            CASE (VARIANCE_TOKEN)
                k1 = Parse_Float();
                if ((k1 >= 0.0) && (k1 <= 1.0))
                    New.Variance = k1;
                else
                    Warning("Illegal variance value. Default is used.");
            END_CASE

            CASE (APERTURE_TOKEN)
                New.Aperture = Parse_Float();
            END_CASE

            CASE (FOCAL_POINT_TOKEN)
                Parse_Vector(tempv);
                New.Focal_Point = tempv;
                tempv = New.Focal_Point - New.Location;
                New.Focal_Distance = tempv.length();
                New.focalDefault = false;
            END_CASE

            OTHERWISE
                if (CurrentTokenText() == "output")
                    Parse_Camera_Output(New);
                else
                {
                    Reject_Nested_Item("camera", "a camera");
                    UNGET
                    EXIT
                }
            END_CASE
        END_EXPECT
    }

    Parse_End ();

    // Make sure the focal distance hasn't been explicitly given; framing defaults it from the framed direction
    if ((New.Focal_Distance < 0.0) && !New.frameBounds)
    {
        New.Focal_Distance = Direction_Length;
        New.focalDefault = true;
    }
    if (New.Focal_Distance == 0.0)
        New.Focal_Distance = 1.0;

    Apply_Camera_Aspect(New);

    // Print a warning message if vectors are not perpendicular. [DB 10/94]
    k1 = dot(New.Right, New.Up);
    k2 = dot(New.Right, New.Direction);
    k3 = dot(New.Up, New.Direction);

    if ((fabs(k1) > EPSILON) || (fabs(k2) > EPSILON) || (fabs(k3) > EPSILON))
    {
        Warning("Camera vectors are not perpendicular.\n"
                "Making look_at the last statement may help.");
    }
}


// A far mouth is made when its near mouth is placed, so a copy of the near mouth brings its own.
static bool PortalImage(ConstObjectPtr object)
{
    if (!Test_Flag(object, PORTAL_FLAG))
        return false;
    const Portal *portal = static_cast<const Portal *>(object);
    return !portal->farMouth && (portal->partner != nullptr);
}

void Parser::Parse_Camera_Look_At(Camera& camera)
{
    camera.frameBounds = false;
    camera.frameTarget.reset();
    camera.framePlacement.reset();
    camera.frameMultiplier = 0.9;
    Get_Token();
    std::shared_ptr<ObjectBase> target;
    const bool selected = (CurrentTokenText() == "tagged") && Tagged_Selector_Follows();
    const SourceInfo source(CurrentMessageContext());
    if (selected)
    {
        target.reset(Parse_Tagged(false), [](ObjectPtr object) { Destroy_Object(object); });
        if (static_cast<CSG *>(target.get())->children.empty())
            Error("look_at tagged selects nothing: no object placed before this camera matches it, and targets must be "
                  "written before the camera.");
    }
    else if (CurrentTrueTokenId() == OBJECT_ID_TOKEN)
        target = Frame_Target(CurrentTokenDataPtr<ObjectPtr>());
    if (target != nullptr)
    {
        // measured once deferred meshes are built, by the scene's mesh pass
        camera.frameTarget = target;
        if ((sceneData->meshPool != nullptr) && sceneData->parseFilterTags.specified)
            QueuePlacedMeshes(target.get());
        camera.frameSelection = selected;
        camera.frameSource = source;
        camera.frameBounds = true;
        camera.Look_At = Vector3d(HUGE_VAL);
        Parse_Comma();
        camera.frameMultiplier = Allow_Float(0.9);
        if (!(camera.frameMultiplier > 0.0) || !std::isfinite(camera.frameMultiplier))
            Error("look_at frame multiplier must be a finite number greater than 0.");
    }
    else
    {
        UNGET
        Parse_Vector(camera.Look_At);
    }
}

// A declared target is framed as it is: when its declaration goes first, the camera frees it once framed.
std::shared_ptr<ObjectBase> Parser::Frame_Target(ObjectPtr declared)
{
    std::weak_ptr<ObjectBase>& known = mFrameTargets[declared];
    std::shared_ptr<ObjectBase> held = known.lock();
    if (held == nullptr)
    {
        Set_Flag(declared, FRAME_TARGET_FLAG);
        held.reset(declared, [](ObjectPtr object) {
            if (Test_Flag(object, FRAME_TARGET_FLAG))
                object->Flags &= ~FRAME_TARGET_FLAG;
            else
                Destroy_Object(object);
        });
        known = held;
    }
    return held;
}

bool Parser::Tagged_Selector_Follows()
{
    RawToken next;
    return (sceneData->EffectiveLanguageVersion() >= 400) && PeekRawToken(next) &&
           (next.lexeme.category == Lexeme::kOther) && (next.lexeme.text == "{");
}

// The current token is the word tagged: path copies of what the expression selects among the objects placed so far.
ObjectPtr Parser::Parse_Tagged(bool warnEmpty)
{
    TagFilter filter;
    Parse_Filter_Tags(filter, "tagged");
    CSGUnion *selection = new CSGUnion();
    bool lightsOnly = true;
    for (ObjectPtr object : sceneData->objects)
    {
        if (PortalImage(object))
            continue;
        ObjectPtr copy = Copy_Tagged(object, filter, nullptr);
        if (copy == nullptr)
            continue;
        copy->Type |= IS_CHILD_OBJECT;
        selection->Type |= (copy->Type & CHILDREN_FLAGS);
        lightsOnly = lightsOnly && ((copy->Type & LIGHT_SOURCE_OBJECT) != 0);
        Link(copy, selection->children);
    }
    if (selection->children.empty() && warnEmpty)
        Warning("tagged selects no object placed so far, so it is an empty union; objects written after it are not seen.");
    if (lightsOnly && !selection->children.empty())
        selection->Type |= LT_SRC_UNION_OBJECT;
    selection->Compute_BBox();
    return selection;
}

// A copy of what a filter selects in one placed object, each container holding only its selected parts; nullptr if none.
ObjectPtr Parser::Copy_Tagged(ObjectPtr object, const TagFilter& filter, const std::vector<std::string> *inherited)
{
    const TagSelection selection = SelectTagged(object, filter, inherited);
    if ((selection == TagSelection::Empty) || (selection == TagSelection::Everything))
        return nullptr;
    CSG *csg = dynamic_cast<CSG *>(object);
    if ((csg == nullptr) || (selection == TagSelection::Whole))
        return Copy_Object(object);
    std::vector<std::string> merged;
    const std::vector<std::string>& tags = EffectiveTags(object, inherited, merged);
    std::vector<ObjectPtr> children;
    children.swap(csg->children);
    CSG *copy = static_cast<CSG *>(Copy_Object(csg));
    children.swap(csg->children);
    copy->Type &= ~HOLDS_PORTAL_OBJECT;
    for (ObjectPtr child : csg->children)
    {
        ObjectPtr kept = Copy_Tagged(child, filter, &tags);
        if (kept == nullptr)
            continue;
        copy->Type |= (kept->Type & CHILDREN_FLAGS);
        Link(kept, copy->children);
    }
    if (copy->Type & LIGHT_GROUP_OBJECT)
        copy->lightGroupActive = Light_Group_Lights_Something(copy);
    if (copy->Bound.empty())
    {
        Make_BBox(copy->BBox, -BOUND_HUGE/2, -BOUND_HUGE/2, -BOUND_HUGE/2, BOUND_HUGE, BOUND_HUGE, BOUND_HUGE, false);
        copy->Compute_BBox();
        Update_Infinite_Flag(copy);
    }
    return copy;
}

bool Parser::Parse_Camera_Mods(Camera& New)
{
    TRANSFORM Local_Trans;
    PIGMENT *Local_Pigment;
    MATRIX Local_Matrix;
    Vector3d tempv;
    DBL k1;

    EXPECT_ONE
        CASE (TRANSLATE_TOKEN)
            Parse_Vector (tempv);
            Compute_Translation_Transform(&Local_Trans, tempv);
            Compose_Transforms(New.Trans, &Local_Trans);
        END_CASE

        CASE (ROTATE_TOKEN)
            Parse_Vector (tempv);
            Compute_Rotation_Transform(&Local_Trans, tempv);
            Compose_Transforms(New.Trans, &Local_Trans);
        END_CASE

        CASE (SCALE_TOKEN)
            Parse_Scale_Vector(tempv);
            Compute_Scaling_Transform(&Local_Trans, tempv);
            Compose_Transforms(New.Trans, &Local_Trans);
        END_CASE

        CASE (TRANSFORM_TOKEN)
            Parse_Transform(&Local_Trans);
            Compose_Transforms(New.Trans, &Local_Trans);
        END_CASE

        CASE (MATRIX_TOKEN)
            Parse_Matrix(Local_Matrix);
            Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
            Compose_Transforms(New.Trans, &Local_Trans);
        END_CASE

        CASE (NORMAL_TOKEN)
            Parse_Begin();
            Parse_Tnormal(&(New.Tnormal));
            Parse_End();
        END_CASE

        CASE (LOOK_AT_TOKEN)
            Parse_Camera_Look_At(New);
        END_CASE

        CASE (LOCATION_TOKEN)
            Parse_Vector(New.Location);
        END_CASE

        CASE (DIRECTION_TOKEN)
            Parse_Vector(New.Direction);
        END_CASE

        CASE (UP_TOKEN)
            Parse_Vector(New.Up);
        END_CASE

        CASE (RIGHT_TOKEN)
            Parse_Vector(New.Right);
        END_CASE

        CASE (SKY_TOKEN)
            Parse_Vector(New.Sky);
        END_CASE

        CASE (BLUR_SAMPLES_TOKEN)
            New.Blur_Samples_Min = Parse_Float();
            if (New.Blur_Samples_Min <= 0)
                Error("Illegal number of focal blur samples.");
            Parse_Comma();
            New.Blur_Samples = (int)Allow_Float(0.0);
            if (New.Blur_Samples == 0.0)
            {
                // oops, user specified no minimum blur samples
                New.Blur_Samples = New.Blur_Samples_Min;
                New.Blur_Samples_Min = 0;
            }
            else if (New.Blur_Samples_Min > New.Blur_Samples)
                Error("Focal blur samples minimum must not be larger than maximum.");
        END_CASE

        CASE (CONFIDENCE_TOKEN)
            k1 = Parse_Float();
            if ((k1 > 0.0) && (k1 < 1.0))
                New.Confidence = k1;
            else
                Warning("Illegal confidence value. Default is used.");
        END_CASE

        CASE (VARIANCE_TOKEN)
            k1 = Parse_Float();
            if ((k1 >= 0.0) && (k1 <= 1.0))
                New.Variance = k1;
            else
                Warning("Illegal variance value. Default is used.");
        END_CASE

        CASE (APERTURE_TOKEN)
            New.Aperture = Parse_Float();
        END_CASE

        CASE (FOCAL_POINT_TOKEN)
            Parse_Vector(New.Focal_Point);
        END_CASE

        CASE (BOKEH_TOKEN)
            Parse_Begin();

            EXPECT
                CASE (PIGMENT_TOKEN)
                    Local_Pigment = Copy_Pigment(Default_Texture->Pigment);
                    Parse_Begin();
                    Parse_Pigment(&Local_Pigment);
                    Parse_End();
                    Destroy_Pigment(New.Bokeh);
                    New.Bokeh = Local_Pigment;
                END_CASE
                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT

            Parse_End();
        END_CASE

        CASE (RADIOSITY_SIZE_TOKEN)
            Parse_Camera_Radiosity_Size(New);
        END_CASE

        CASE (NO_RADIOSITY_TOKEN)
            New.No_Radiosity = true;
        END_CASE

        CASE (TAGS_TOKEN)
            Parse_Tags(New.tags);
        END_CASE

        CASE (FILTER_TAGS_TOKEN)
            Parse_Filter_Tags(New.filterTags);
        END_CASE

        OTHERWISE
            if (CurrentTokenText() != "output")
            {
                Reject_Nested_Item("camera", "a camera");
                UNGET
                return false;
            }
            Parse_Camera_Output(New);
        END_CASE
    END_EXPECT

    return true;
}

// output, or output { size <w, h> window <sc, sr, ec, er> file "name" }: render this camera as its own view.
void Parser::Parse_Camera_Output(Camera& New)
{
    Camera::Output output;
    output.given = true;
    mOutputWritten = true;
    if (!Peek_Token(LEFT_CURLY_TOKEN))
    {
        New.output = output;
        return;
    }
    Parse_Begin();
    EXPECT
        CASE (SIZE_TOKEN)
        {
            Vector2d size;
            Parse_UV_Vect(size);
            if (!(size.x() >= 1.0) || !(size.y() >= 1.0) || (size.x() > 65535.0) || (size.y() > 65535.0) ||
                (size.x() != std::floor(size.x())) || (size.y() != std::floor(size.y())))
                Error("output size needs a whole width and height from 1 to 65535 pixels.");
            output.width = (unsigned int)size.x();
            output.height = (unsigned int)size.y();
        }
        END_CASE

        OTHERWISE
            if (CurrentTokenText() == "window")
            {
                VECTOR_4D edges;
                Parse_Vector4D(edges);
                for (int i = 0; i < 4; i++)
                {
                    if (!std::isfinite(edges[i]) || (edges[i] < 0.0))
                        Error("output window takes start column, start row, end column and end row, none negative.");
                    output.edges[i] = edges[i];
                }
                output.window = true;
            }
            else if (CurrentTokenText() == "file")
            {
                UCS2 *file = Parse_String(true);
                output.file = UCS2String(file);
                POV_FREE(file);
                if (output.file.empty())
                    Error("output file needs a name.");
            }
            else
            {
                UNGET
                EXIT
            }
        END_CASE
    END_EXPECT
    Parse_End();
    New.output = output;
}

// A camera with an output item renders as its own view, in declaration order with the others.
void Parser::Collect_Output_Camera(const Camera& camera)
{
    if (!sceneData->multipleCameras && (mPlainCameras > 0))
        Warning("%u camera(s) before this one have no output and are not rendered: a scene with camera output items "
                "renders only the cameras that have one.", mPlainCameras);
    sceneData->multipleCameras = true;
    sceneData->cameras.push_back(camera);
}

// A camera whose vectors took the render's aspect takes its own image's instead, as a render at that size derives them.
void Parser::Apply_Camera_Aspect(Camera& New)
{
    if ((New.aspectRole == Camera::AspectRole::Fixed) || !(New.aspect > 0.0))
        return;
    const DBL target = (New.output.width > 0) ? DBL(New.output.width) / DBL(New.output.height) : sceneData->aspectRatio;
    const DBL factor = target / New.aspect;
    if (New.aspectRole == Camera::AspectRole::UpDirection)
        New.Up /= factor;
    else
        New.Right *= factor;
    if (New.aspectRole != Camera::AspectRole::Right)
    {
        New.Direction *= factor;
        if (New.focalDefault)
            New.Focal_Distance *= factor;
    }
    New.aspect = target;
}

void Parser::Parse_Camera_Radiosity_Size(Camera& New)
{
    Vector2d size;
    Parse_UV_Vect(size);
    if ((size.x() < 1.0) || (size.y() < 1.0) || (size.x() > 65535.0) || (size.y() > 65535.0))
        Error("radiosity_size needs a width and height from 1 to 65535 pixels.");
    New.Radiosity_Width = (unsigned int)(size.x() + 0.5);
    New.Radiosity_Height = (unsigned int)(size.y() + 0.5);
}

// A list replaces the parent's tags unless it holds inherit; none or an empty list means no tags at all.
void Parser::Parse_Tags(std::vector<std::string>& tags, bool *inherit)
{
    std::vector<std::string> added;
    bool none = false, inherits = false;
    Parse_Begin();
    while (!Peek_Token(RIGHT_CURLY_TOKEN))
    {
        if (AllowToken(NONE_TOKEN))
            none = true;
        else
        {
            Get_Token();
            if (CurrentTokenText() == "inherit")
                inherits = true;
            else
            {
                Unget_Token();
                char *name = Parse_C_String();
                const std::string value(name);
                POV_FREE(name);
                if (value.empty())
                    Error("A tag cannot be empty.");
                if (value.find('*') != std::string::npos)
                    Error("'*' is a filter wildcard and cannot be assigned as a tag.");
                added.push_back(value);
            }
        }
        if (!AllowToken(COMMA_TOKEN) && !Peek_Token(RIGHT_CURLY_TOKEN))
            Expectation_Error("comma or }");
    }
    Parse_End();
    if (none && (inherits || !added.empty()))
        Error("tags { none } stands alone: it cannot be combined with tag names or inherit.");
    if (inherit != nullptr)
        *inherit = inherits;
    // A later tags block on the same object replaces earlier ones, list and inherit alike.
    std::sort(added.begin(), added.end());
    added.erase(std::unique(added.begin(), added.end()), added.end());
    tags = std::move(added);
}

void Parser::Parse_Filter_Tags(TagFilter& filter, const char *keyword)
{
    std::string expression;
    Parse_Begin();
    while (!AllowToken(RIGHT_CURLY_TOKEN))
    {
        Get_Token();
        switch (CurrentTrueTokenId())
        {
            case ANY_TOKEN: expression += "any"; break;
            case NONE_TOKEN: expression += "none"; break;
            case LEFT_PAREN_TOKEN: expression += '('; break;
            case RIGHT_PAREN_TOKEN: expression += ')'; break;
            case AMPERSAND_TOKEN: expression += '&'; break;
            case BAR_TOKEN: expression += '|'; break;
            case EXCLAMATION_TOKEN: expression += '!'; break;
            case END_OF_FILE_TOKEN: Expectation_Error("filter expression or }"); break;
            default:
            {
                UNGET
                char *value = Parse_C_String();
                expression += '"';
                for (const char *p = value; *p; ++p)
                {
                    switch (*p)
                    {
                        case '\\': expression += "\\\\"; break;
                        case '"': expression += "\\\""; break;
                        case '\n': expression += "\\n"; break;
                        case '\r': expression += "\\r"; break;
                        case '\t': expression += "\\t"; break;
                        case '\b': expression += "\\b"; break;
                        case '\f': expression += "\\f"; break;
                        default:
                            if (static_cast<unsigned char>(*p) < 0x20)
                            {
                                POV_FREE(value);
                                Error("Unsupported control character in filter tag.");
                            }
                            expression += *p;
                    }
                }
                expression += '"';
                POV_FREE(value);
                break;
            }
        }
        expression += ' ';
    }
    Unget_Token();
    Parse_End();
    try
    {
        filter = ParseTagFilter(expression);
    }
    catch (const std::runtime_error& error)
    {
        Error("Invalid %s expression: %s", keyword, error.what());
    }
}

//******************************************************************************

static bool ContainsPortal(ConstObjectPtr object)
{
    return (object->Type & HOLDS_PORTAL_OBJECT) != 0;
}

// A clipped union stamps itself on its hits, hiding a portal inside it.
static bool ClippedUnionHoldsPortal(ConstObjectPtr object)
{
    if (!ContainsPortal(object) || Test_Flag(object, PORTAL_FLAG))
        return false;
    if (!object->Clip.empty() && (dynamic_cast<const CSGUnion *>(object) != nullptr) && (dynamic_cast<const CSGMerge *>(object) == nullptr))
        return true;
    if (const CompoundObject *compound = dynamic_cast<const CompoundObject *>(object))
        for (ConstObjectPtr child : compound->children)
            if (ClippedUnionHoldsPortal(child))
                return true;
    return false;
}

// A portal body's unions become merges, so the faces inside them lead nowhere.
static ObjectPtr MergeUnions(ObjectPtr object)
{
    CSG *csg = dynamic_cast<CSG *>(object);
    if ((csg == nullptr) || (object->Type & (LIGHT_GROUP_OBJECT | LT_SRC_UNION_OBJECT)))
        return object;
    for (ObjectPtr& child : csg->children)
        child = MergeUnions(child);
    CSGUnion *join = dynamic_cast<CSGUnion *>(csg);
    if ((join == nullptr) || (dynamic_cast<CSGMerge *>(csg) != nullptr))
        return object;
    CSGMerge *merge = new CSGMerge(*join, true);
    merge->Type = join->Type;
    merge->do_split = join->do_split;
    Destroy_Object(join);
    return merge;
}

ObjectPtr Parser::Parse_CSG(int CSG_Type)
{
    CSG *Object;
    ObjectPtr Local;
    int Object_Count = 0;
    int Light_Source_Union = true;

    Parse_Begin();

    Object = reinterpret_cast<CSG *>(Parse_Object_Id());
    if(Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    if(CSG_Type & CSG_UNION_TYPE)
        Object = new CSGUnion();
    else if(CSG_Type & CSG_MERGE_TYPE)
        Object = new CSGMerge();
    else
        Object = new CSGIntersection((CSG_Type & CSG_DIFFERENCE_TYPE) != 0);

    while ((Local = Parse_Object()) != nullptr)
    {
        if((CSG_Type & CSG_INTERSECTION_TYPE) && (Local->Type & PATCH_OBJECT))
            Warning("Patch objects not allowed in intersection.");
        if (!(CSG_Type & CSG_UNION_TYPE) && ContainsPortal(Local))
            Error("A portal cannot be part of an intersection, difference or merge.");
        Object_Count++;

        if((CSG_Type & CSG_DIFFERENCE_TYPE) && (Object_Count > 1))
            // warning: Local->Invert will change the pointer if Object is CSG
            Local = Local->Invert();
        Object->Type |= (Local->Type & CHILDREN_FLAGS);
        if(!(Local->Type & LIGHT_SOURCE_OBJECT))
            Light_Source_Union = false;
        Local->Type |= IS_CHILD_OBJECT;
        Link(Local, Object->children);
    }

    if(Light_Source_Union)
        Object->Type |= LT_SRC_UNION_OBJECT;

    if(Object_Count < 2)
        VersionWarning(150, "Should have at least 2 objects in csg.");

    Object->Compute_BBox();
    if (CSGIntersection *intersection = dynamic_cast<CSGIntersection *>(Object))
        intersection->Begin_Cells();

    // if the invert flag is in the object mods, the returned pointer will be
    // different than the passed one, though the object will still be an instance
    // of a CSG. we use dynamic_cast here to aid debugging since the overhead is small.
    Object = dynamic_cast<CSG *>(Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object)));
    POV_PARSER_ASSERT(Object != nullptr);

    if(CSG_Type & CSG_DIFFERENCE_TYPE)
        Object->Type |= CSG_DIFFERENCE_OBJECT;

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Cone ()
{
    Cone *Object;

    Parse_Begin ();

    Object = reinterpret_cast<Cone *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new Cone();

    Parse_Vector(Object->apex);  Parse_Comma ();
    Object->apex_radius = Parse_Float();  Parse_Comma ();

    Parse_Vector(Object->base);  Parse_Comma ();
    Object->base_radius = Parse_Float();

    if (AllowToken(OPEN_TOKEN))
        Clear_Flag(Object, CLOSED_FLAG);

    /* Compute run-time values for the cone */
    Object->Compute_Cone_Data();

    Object->Compute_BBox();

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Cylinder ()
{
    Cone *Object;

    Parse_Begin ();

    Object = reinterpret_cast<Cone *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new Cone();
    Object->Cylinder();

    Parse_Vector(Object->apex);  Parse_Comma();
    Parse_Vector(Object->base);  Parse_Comma();
    Object->apex_radius = Parse_Float();
    Object->base_radius = Object->apex_radius;

    if (AllowToken(OPEN_TOKEN))
        Clear_Flag(Object, CLOSED_FLAG);

    Object->Compute_Cylinder_Data();

    Object->Compute_BBox();

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Disc ()
{
    Disc *Object;
    DBL tmpf;

    Parse_Begin();

    Object = reinterpret_cast<Disc *>(Parse_Object_Id());
    if(Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new Disc();

    Parse_Vector(Object->center); Parse_Comma ();
    Parse_Vector(Object->normal); Parse_Comma ();
    Object->normal.normalize();

    tmpf = Parse_Float(); Parse_Comma ();
    Object->oradius2 = tmpf * tmpf;

    EXPECT_ONE_CAT
        CASE_FLOAT_UNGET
            tmpf = Parse_Float();
            Object->iradius2 = tmpf * tmpf;
        END_CASE

        OTHERWISE
            UNGET
        END_CASE
    END_EXPECT

    /* Calculate info needed for ray-disc intersections */
    tmpf = dot(Object->center, Object->normal);
    Object->d = -tmpf;

    Object->Compute_Disc();

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Portal()
{
    Portal *Object = new Portal();
    Object->origin = "portal at line " + std::to_string(CurrentFilePosition().line);
    if (HaveCurrentFile())
        Object->origin += " of " + UCS2toSysString(CurrentFileName());

    Parse_Begin();
    if (AllowToken(OBJECT_ID_TOKEN))
        Object->body = Copy_Object(CurrentTokenDataPtr<ObjectPtr>());
    else
        Object->body = Parse_Object();
    if (Object->body == nullptr)
        Expectation_Error("object");
    if (ContainsPortal(Object->body) || (Object->body->Type & LIGHT_SOURCE_OBJECT))
        Error("A portal's body cannot be or hold a portal, or be a light source.");
    Object->body = MergeUnions(Object->body);
    Resolve_Mesh_Geometry(Object->body);
    Object->body->Type |= IS_CHILD_OBJECT;

    struct Mouth
    {
        int front = -1, back = -1, lights = -1;
        PIGMENT *pigment = nullptr;
        TagFilter filterTags, frontFilterTags, backFilterTags;
    };
    Mouth outer, nearMouth, farMouth;
    bool haveTarget = false, haveNear = false, haveFarBlock = false, haveFarSwitch = false;
    auto parseMouthOption = [&](Mouth& mouth, const char *where) -> bool
    {
        auto parseSwitch = [&](int& value, const char *name)
        {
            if (value >= 0)
                Error("%s takes only one %s.", where, name);
            value = (Allow_Float(1.0) > 0.0) ? 1 : 0;
        };
        EXPECT_ONE
            CASE (FRONT_TOKEN)
                parseSwitch(mouth.front, "front");
            END_CASE

            CASE (BACK_TOKEN)
                parseSwitch(mouth.back, "back");
            END_CASE

            CASE (NO_LIGHTS_TOKEN)
                if (mouth.lights >= 0)
                    Error("%s takes only one no_lights.", where);
                mouth.lights = (Allow_Float(1.0) > 0.0) ? 0 : 1;
            END_CASE

            CASE (PIGMENT_TOKEN)
                if (mouth.pigment != nullptr)
                    Error("%s takes only one pigment.", where);
                mouth.pigment = Create_Pigment();
                Parse_Begin();
                Parse_Pigment(&mouth.pigment);
                Parse_End();
            END_CASE

            CASE (FILTER_TAGS_TOKEN)
                Parse_Filter_Tags(mouth.filterTags);
            END_CASE

            CASE (FRONT_FILTER_TAGS_TOKEN)
                Parse_Filter_Tags(mouth.frontFilterTags);
            END_CASE

            CASE (BACK_FILTER_TAGS_TOKEN)
                Parse_Filter_Tags(mouth.backFilterTags);
            END_CASE

            OTHERWISE
                UNGET
                return false;
            END_CASE
        END_EXPECT
        return true;
    };
    auto parseMouthBlock = [&](Mouth& mouth, const char *where)
    {
        Parse_Begin();
        while (parseMouthOption(mouth, where))
            ;
        if (!Peek_Token(RIGHT_CURLY_TOKEN))
            Error("%s { } takes only front, back, pigment, no_lights and tag-filter options.", where);
        Parse_End();
    };
    EXPECT
        CASE (NEAR_TOKEN)
            if (haveNear)
                Error("portal takes only one near.");
            haveNear = true;
            parseMouthBlock(nearMouth, "near");
        END_CASE

        CASE (FAR_TOKEN)
            if (Peek_Token(LEFT_CURLY_TOKEN))
            {
                if (haveFarBlock)
                    Error("portal takes only one far { }.");
                haveFarBlock = true;
                parseMouthBlock(farMouth, "far");
            }
            else
            {
                if (haveFarSwitch)
                    Error("portal takes only one far on or far off.");
                haveFarSwitch = true;
                Object->farMouth = (Allow_Float(1.0) > 0.0);
            }
        END_CASE

        CASE (TO_TOKEN)
            if (haveTarget)
                Error("portal takes only one to.");
            haveTarget = true;
            Parse_Transform_Block(&Object->map);
        END_CASE

        CASE (FALLBACK_TOKEN)
            if (Object->fallback != nullptr)
                Error("portal takes only one fallback.");
            Object->fallback = Create_Pigment();
            Parse_Begin();
            Parse_Pigment(&Object->fallback);
            Parse_End();
        END_CASE

        CASE (MAX_TRACE_LEVEL_TOKEN)
            Object->maxDepth = Parse_Int_With_Range(1, MAX_TRACE_LEVEL_LIMIT, "portal max_trace_level");
        END_CASE

        CASE (EXIT_TOKEN)
            if (!IsClosedSolid(Object->body))
                Error("portal exit needs a body that is a finite closed solid.");
            Object->exit = true;
        END_CASE

        CASE (PERTURB_TOKEN)
            if (Object->perturb != nullptr)
                Error("portal takes only one perturb.");
            Parse_Begin();
            GET(NORMAL_TOKEN);
            Parse_Begin();
            Parse_Tnormal(&Object->perturb);
            Parse_End();
            Object->perturbAmount = Allow_Float(1.0);
            if (Object->perturbAmount == 0.0)
                Error("A portal's perturb amount cannot be 0; leave the perturb out instead.");
            Parse_End();
        END_CASE

        CASE (TAGS_TOKEN)
        {
            Parse_Tags(Object->tags, &Object->inheritTags);
        }
        END_CASE

        OTHERWISE
            UNGET
            if (!parseMouthOption(outer, "portal"))
                EXIT
        END_CASE
    END_EXPECT

    if (!haveTarget)
        Error("portal needs a to { } placing the image of its body.");
    if (haveFarBlock && !Object->farMouth)
        Error("far off and a far { } block cannot be combined.");
    if (Object->exit)
    {
        if (haveFarBlock || (haveFarSwitch && Object->farMouth))
            Error("exit and a far mouth cannot be combined.");
        Object->farMouth = false;
    }

    auto pick = [](int mouth, int outerValue, bool byDefault) { return (mouth >= 0) ? (mouth > 0) : (outerValue >= 0) ? (outerValue > 0) : byDefault; };
    Object->front = pick(nearMouth.front, outer.front, true);
    Object->back = pick(nearMouth.back, outer.back, false);
    Object->lights = pick(nearMouth.lights, outer.lights, true);
    Object->farFront = pick(farMouth.front, outer.front, true);
    Object->farBack = pick(farMouth.back, outer.back, false);
    Object->farLights = pick(farMouth.lights, outer.lights, true);
    auto pickGroups = [](const TagFilter& side, const Mouth& mouth, const TagFilter& outerSide,
                         const Mouth& outerMouth)
    {
        if (side.specified)
            return side;
        if (mouth.filterTags.specified)
            return mouth.filterTags;
        if (outerSide.specified)
            return outerSide;
        return outerMouth.filterTags;
    };
    Object->frontFilterTags = pickGroups(nearMouth.frontFilterTags, nearMouth, outer.frontFilterTags, outer);
    Object->backFilterTags = pickGroups(nearMouth.backFilterTags, nearMouth, outer.backFilterTags, outer);
    Object->farFrontFilterTags = pickGroups(farMouth.frontFilterTags, farMouth, outer.frontFilterTags, outer);
    Object->farBackFilterTags = pickGroups(farMouth.backFilterTags, farMouth, outer.backFilterTags, outer);
    if (!Object->farFront && !Object->farBack)
        Object->farMouth = false;
    Object->pigment = (nearMouth.pigment != nullptr) ? nearMouth.pigment : Copy_Pigment(outer.pigment);
    if (Object->farMouth)
        Object->farPigment = (farMouth.pigment != nullptr) ? farMouth.pigment : Copy_Pigment(outer.pigment);
    else
        Destroy_Pigment(farMouth.pigment);
    Destroy_Pigment(outer.pigment);

    if (Object->exit && Object->back)
        Error("exit and back on cannot be combined: a view leaving the body has nowhere to go.");
    if (!Object->AnySideOpen() && (!Object->farMouth || (!Object->farFront && !Object->farBack)))
        Warning("The %s has no open side, so nothing goes through it.", Object->origin.c_str());

    Object->Compute_BBox();
    Parse_Object_Mods(Object);

    if ((Object->Texture != nullptr) || (Object->Interior_Texture != nullptr) || (Object->interior != nullptr))
        Error("portal takes no texture, interior or material, and its pigment goes before any transform; give its look to a "
              "separate object of the same shape.");

    return Object;
}

//******************************************************************************

void Parser::Check_Portal_Cameras()
{
    for (ObjectPtr object : sceneData->objects)
    {
        if (!Test_Flag(object, PORTAL_FLAG) || !IsClosedSolid(static_cast<Portal *>(object)->body))
            continue;
        const Portal *portal = static_cast<Portal *>(object);
        bool inside = Inside_Object(sceneData->parsedCamera.Location, portal->body, &mThreadData);
        for (const Camera& camera : sceneData->cameras)
            inside = inside || Inside_Object(camera.Location, portal->body, &mThreadData);
        for (const std::weak_ptr<const Camera>& candidate : sceneData->screenCameraCandidates)
            if (std::shared_ptr<const Camera> camera = candidate.lock())
                inside = inside || Inside_Object(camera->Location, portal->body, &mThreadData);
        if (inside)
            Warning("A camera is inside the body of the %s, a region that is not there; place the camera at the target instead.",
                    portal->origin.c_str());
    }
}

//******************************************************************************

static bool DropShutPortal(ObjectPtr object)
{
    if (!Test_Flag(object, PORTAL_FLAG) || static_cast<Portal *>(object)->AnySideOpen())
        return false;
    Portal *portal = static_cast<Portal *>(object);
    if (portal->partner != nullptr)
        const_cast<Portal *>(portal->partner)->partner = nullptr;
    Destroy_Object(object);
    return true;
}

static bool DropShutPortals(ObjectPtr object)
{
    if (((object->Type & HOLDS_PORTAL_OBJECT) == 0) || (dynamic_cast<CSGUnion *>(object) == nullptr))
        return false;
    CSGUnion *csg = static_cast<CSGUnion *>(object);
    std::vector<ObjectPtr>& children = csg->children;
    const size_t before = children.size();
    children.erase(std::remove_if(children.begin(), children.end(), DropShutPortal), children.end());
    if (children.size() == before)
        return false;
    csg->Drop_Child_Tree();
    return true;
}

static void CollectPortals(ObjectPtr object, std::vector<const Portal *>& portals)
{
    if (Test_Flag(object, PORTAL_FLAG))
    {
        const Portal *portal = static_cast<const Portal *>(object);
        if (portal->AnySideOpen())
            portals.push_back(portal);
    }
    else if (CompoundObject *compound = dynamic_cast<CompoundObject *>(object))
        for (ObjectPtr child : compound->children)
            CollectPortals(child, portals);
}

void Parser::Make_Portal_Lights()
{
    for (ObjectPtr object : sceneData->objects)
        CollectPortals(object, sceneData->portalMouths);
    std::vector<const Portal *> portals;
    for (const Portal *portal : sceneData->portalMouths)
        if (portal->lights)
            portals.push_back(portal);
    if (portals.empty())
        return;

    bool projected = false;
    for (std::vector<LightSource *> *lights : { &sceneData->lightSources, &sceneData->lightGroupLightSources })
    {
        for (LightSource *light : *lights)
        {
            if (light->Photon_Only || (light->emitter != nullptr))
                continue;
            if (light->Projected_Through_Object != nullptr)
            {
                projected = true;
                continue;
            }
            for (const Portal *portal : portals)
            {
                LightSource *image = portal->LightImage(light);
                // An exit view ends where it leaves the body, so a light reaches through only from inside the body's image.
                if (portal->exit && !light->Area_Light && !Inside_Object(image->Center, portal->body, &mThreadData))
                {
                    Destroy_Object(image);
                    continue;
                }
                image->index = 0x100000 + sceneData->portalLights.size();
                sceneData->portalLights.push_back(image);
                light->portalImages.push_back(image);
            }
        }
    }
    if (projected)
        Warning("A light with projected_through does not shine through portals.");
}

//******************************************************************************

ObjectPtr Parser::Parse_HField ()
{
    Vector3d Local_Vector;
    DBL Temp_Water_Level;
    HField *Object;
    ImageData *image;

    Parse_Begin ();

    Object = reinterpret_cast<HField *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new HField();

    image = Parse_Image (HF_FILE);
    image->Use = USE_NONE;

    Object->bounding_corner1 = Vector3d(0.0, 0.0, 0.0);
    Object->bounding_corner2 = Vector3d(image->width - 1.0, 65536.0, image->height - 1.0);

    Local_Vector = Vector3d(1.0) / Object->bounding_corner2;

    Compute_Scaling_Transform(Object->Trans, Local_Vector);

    EXPECT
        CASE (WATER_LEVEL_TOKEN)
            Temp_Water_Level = Parse_Float();
            if (sceneData->EffectiveLanguageVersion() < 200)
                Temp_Water_Level /=256.0;
            (reinterpret_cast<HField *>(Object))->bounding_corner1[Y] = 65536.0 * Temp_Water_Level;
        END_CASE

        CASE (SMOOTH_TOKEN)
            Set_Flag(Object, SMOOTHED_FLAG);
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    Object->Compute_HField(image);

    Object->Compute_BBox();

    Destroy_Image(image);

    return (reinterpret_cast<ObjectPtr>(Object));
}



/*****************************************************************************
*
* FUNCTION    Parse_Isosurface
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR        R. Suzuki
*
* DESCRIPTION
*
* CHANGES
*
******************************************************************************/

ObjectPtr Parser::Parse_Isosurface()
{
    IsoSurface *Object;

    Parse_Begin();

    Object = reinterpret_cast<IsoSurface *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new IsoSurface();

    Parse_Isosurface_Body(Object, nullptr, nullptr);

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

/// Everything an isosurface_mesh's triangles depend on but the noise generator; false when its function cannot be described.
static bool Describe_Isosurface_Mesh(const IsoSurface& iso, DBL minSize, DBL maxAngle, std::string& out)
{
    out = "isosurface_mesh 1";
    if (!iso.Function->Describe(out))
        return false;
    if (const ContainedByBox *box = dynamic_cast<const ContainedByBox *>(iso.container.get()))
    {
        Describe_Bytes(out, 'b');
        Describe_Bytes(out, box->corner1);
        Describe_Bytes(out, box->corner2);
    }
    else if (const ContainedBySphere *sphere = dynamic_cast<const ContainedBySphere *>(iso.container.get()))
    {
        Describe_Bytes(out, 's');
        Describe_Bytes(out, sphere->center);
        Describe_Bytes(out, sphere->radius);
    }
    else
        return false;
    for (const DBL v : { DBL(iso.max_gradient), iso.gradient, iso.threshold, iso.accuracy, iso.eval_param[0], iso.eval_param[1],
                         iso.eval_param[2], DBL(iso.max_trace), DBL(iso.closed), DBL(iso.eval), DBL(iso.positivePolarity), minSize, maxAngle })
        Describe_Bytes(out, v);
    Describe_Bytes(out, iso.Trans != nullptr);
    if (iso.Trans != nullptr)
        Describe_Bytes(out, *iso.Trans);
    return true;
}

ObjectPtr Parser::Parse_Isosurface_Mesh()
{
    Parse_Begin();

    std::shared_ptr<IsoSurface> iso(new IsoSurface());
    DBL minSize = -1.0, maxAngle = 10.0;
    Parse_Isosurface_Body(iso.get(), &minSize, &maxAngle);
    iso->Compute_BBox();
    const UCS2String cacheDir = mMeshCacheDir;
    FunctionVM::CustomFunction *function = dynamic_cast<FunctionVM::CustomFunction *>(iso->Function);
    POV_PARSER_ASSERT(function != nullptr);
    const FUNCTION functionId = function->Id();
    const bool eager = SelfContained(std::vector<FUNCTION>(1, functionId));
    boost::intrusive_ptr<FunctionVM> functionVM = mpFunctionVM->Snapshot(std::vector<FUNCTION>(1, functionId));
    std::shared_ptr<IsoMeshBuildSource> source(new IsoMeshBuildSource());
    source->iso = iso;
    source->originalFunction.reset(iso->Function);
    iso->Function = new FunctionVM::CustomFunction(functionVM.get(), new FUNCTION(functionId));
    functionVM.reset(); // the build may count references to the snapshot from now on
    std::shared_ptr<DeferredMeshState> deferred = RecordMeshBuild(
        [iso, minSize, maxAngle, cacheDir](TraceThreadData *thread, DeferredMeshState& state) -> std::shared_ptr<Mesh>
        {
            std::string definition;
            if (cacheDir.empty() || !Describe_Isosurface_Mesh(*iso, minSize, maxAngle, definition))
                definition.clear();
            const GeneratedMeshKey key = Generated_Mesh_Key(cacheDir, definition, thread);
            if (std::shared_ptr<Mesh> cached = Read_Generated_Mesh(key, state))
                return cached;
            const size_t firstWarning = state.warnings.size();
            const auto start = std::chrono::steady_clock::now();
            std::shared_ptr<Mesh> object(new Mesh());
            MeshBuilder built(*object, false);
            IsoSurfaceMeshReport report;
            const std::vector<TraceThreadData *> threads(1, thread);
            const std::string problem = iso->Tessellate(threads, minSize, maxAngle, built, report, [&state]()
            {
                if (state.Cancelled())
                    throw std::runtime_error("Mesh build cancelled.");
            });
            if (!problem.empty())
                throw std::runtime_error(problem);
            if (report.missedCells > 0)
            {
                std::ostringstream warning;
                warning << "isosurface_mesh: max_gradient is too low; " << report.missedCells << " cells it ruled out touch the surface.";
                state.warnings.push_back(warning.str());
            }
            if (state.Cancelled())
                throw std::runtime_error("Mesh build cancelled.");
            object->Compute_BBox();
            object->Build_Mesh_BBox_Tree();
            if (state.Cancelled())
                throw std::runtime_error("Mesh build cancelled.");
            const DBL seconds = std::chrono::duration<DBL>(std::chrono::steady_clock::now() - start).count();
            std::ostringstream debug;
            debug << "isosurface_mesh: " << built.Triangles() << " triangles, " << built.Vertices() << " vertices, " << report.openEdges
                  << " open edges, " << built.Bytes() << " bytes (" << (DBL(built.Bytes()) / built.Triangles()) << " per triangle), "
                  << report.peakBytes << " bytes peak, " << seconds << " s wall; " << report.rangeCells << " cells range-checked, "
                  << report.sampledCells << " sampled\n";
            state.debug = debug.str();
            Write_Generated_Mesh(key, *object, state, firstWarning);
            return object;
        }, source, eager);

    Mesh *object = new Mesh();
    object->BBox = iso->BBox;
    object->has_inside_vector = iso->closed;
    if (iso->closed)
        object->Type &= ~PATCH_OBJECT;
    object->SetDeferred(deferred);
    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(object));
    return reinterpret_cast<ObjectPtr>(object);
}

void Parser::Parse_Isosurface_Body(IsoSurface *Object, DBL *minSize, DBL *maxAngle)
{
    GET(FUNCTION_TOKEN);

    Object->Function = new FunctionVM::CustomFunction(fnVMContext->functionvm.get(), Parse_Function());
    if (Object->Function->RequiresRayContext())
        Error("Isosurface geometry cannot sample a screen pigment.");

    EXPECT
        CASE(CONTAINED_BY_TOKEN)
            ParseContainedBy(Object->container, Object);
        END_CASE

        CASE(THRESHOLD_TOKEN)
            Object->threshold = Parse_Float();
        END_CASE

        CASE(ACCURACY_TOKEN)
            Object->accuracy = Parse_Float();
        END_CASE

        CASE(MAX_GRADIENT_TOKEN)
            Object->max_gradient = Parse_Float();
        END_CASE

        CASE(MAX_TRACE_TOKEN)
            Object->max_trace = Parse_Int_With_Range (1, ISOSURFACE_MAXTRACE, "isosurface max_trace");
        END_CASE

        CASE(EVALUATE_TOKEN)
            Object->eval = true;
            Object->eval_param[0] = Parse_Float();
            Parse_Comma();
            Object->eval_param[1] = Parse_Float();
            Parse_Comma();
            Object->eval_param[2] = Parse_Float();
        END_CASE

        CASE(OPEN_TOKEN)
            Object->closed = false;
        END_CASE

        CASE(ALL_INTERSECTIONS_TOKEN)
            Object->max_trace = ISOSURFACE_MAXTRACE;
        END_CASE

        CASE (POLARITY_TOKEN)
            Object->positivePolarity = (Parse_Float() > 0);
        END_CASE

        OTHERWISE
            if ((minSize != nullptr) && (CurrentTokenText() == "min_size"))
            {
                *minSize = Parse_Float();
                if (*minSize < 0.0)
                    Error("isosurface_mesh: min_size cannot be negative.");
            }
            else if ((maxAngle != nullptr) && (CurrentTokenText() == "max_angle"))
            {
                *maxAngle = Parse_Float();
                if (!(*maxAngle > 0.0))
                    Error("isosurface_mesh: max_angle must be above 0.");
            }
            else
            {
                UNGET
                EXIT
            }
        END_CASE
    END_EXPECT

    if (Object->accuracy <= 0.0)
    {
        Warning("Isosurface 'accuracy' is not positive. Using 0.001 (default).");
        Object->accuracy = 0.001;
    }
    if (Object->max_gradient <= 0.0)
    {
        Warning("Isosurface 'max_gradient' is not positive. Using 1.1 (default).");
        Object->max_gradient = 1.1;
    }
}

//******************************************************************************

void Parser::ParseContainedBy(shared_ptr<pov::ContainedByShape>& container, ObjectPtr obj)
{
    DBL temp;

    Parse_Begin();

    EXPECT_ONE
        CASE(BOX_TOKEN)
            {
                shared_ptr<ContainedByBox> box(new ContainedByBox());

                Parse_Begin();

                Parse_Vector(box->corner1);
                Parse_Comma();
                Parse_Vector(box->corner2);

                Parse_End();

                if (box->corner1.x() > box->corner2.x())
                {
                    temp = box->corner1.x();
                    box->corner1.x() = box->corner2.x();
                    box->corner2.x() = temp;
                }
                if (box->corner1.y() > box->corner2.y())
                {
                    temp = box->corner1.y();
                    box->corner1.y() = box->corner2.y();
                    box->corner2.y() = temp;
                }
                if (box->corner1.z() > box->corner2.z())
                {
                    temp = box->corner1.z();
                    box->corner1.z() = box->corner2.z();
                    box->corner2.z() = temp;
                }

                container = box;
                box->ComputeBBox(obj->BBox);

                // TODO REVIEW - where is the bounding box computed when obj->Trans is `nullptr`?
                if (obj->Trans != nullptr)
                    obj->Compute_BBox();
            }
        END_CASE

        CASE(SPHERE_TOKEN)
            {
                shared_ptr<ContainedBySphere> sphere(new ContainedBySphere());

                Parse_Begin();

                Parse_Vector(sphere->center);
                Parse_Comma();
                sphere->radius = Parse_Float();

                Parse_End();

                Make_BBox(obj->BBox,
                          sphere->center.x() - sphere->radius,
                          sphere->center.y() - sphere->radius,
                          sphere->center.z() - sphere->radius,
                          2.0 * sphere->radius,
                          2.0 * sphere->radius,
                          2.0 * sphere->radius);

                container = sphere;

                if (obj->Trans != nullptr)
                    obj->Compute_BBox();
            }
        END_CASE

        OTHERWISE
            UNGET
        END_CASE
    END_EXPECT
    Parse_End();
}

/*****************************************************************************
*
* FUNCTION
*
*   Parse_Julia_Fractal
*
* INPUT None
*
* OUTPUT Fractal Object structure filled
*
* RETURNS
*
*   ObjectPtr  -
*
* AUTHOR
*
*   Pascal Massimino
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   Dec 1994 : Adopted to version v3.0. [DB]
*   Sept 1995 : Total rewrite for new syntax [TW]
*
******************************************************************************/

ObjectPtr Parser::Parse_Julia_Fractal ()
{
    Fractal *Object;
    DBL P;

    Parse_Begin();

    Object = reinterpret_cast<Fractal *>(Parse_Object_Id());
    if (Object != nullptr)
        return(reinterpret_cast<ObjectPtr>(Object));

    Object = new Fractal();

    Parse_Vector4D(Object->Julia_Parm);

    EXPECT

        CASE(MAX_ITERATION_TOKEN)
            Object->Num_Iterations = (int)floor(Parse_Float());

            if (Object->Num_Iterations <= 0)
            {
                Object->Num_Iterations = 1;
            }
        END_CASE

        CASE(SLICE_TOKEN)
            Parse_Vector4D(Object->Slice);
            Parse_Comma();
            Object->SliceDist = Parse_Float();

            /* normalize slice vector */
            V4D_Dot(P,Object->Slice, Object->Slice);
            if (fabs(P) < EPSILON)
            {
                Error("Slice vector is zero.");
            }
            if (fabs(Object->Slice[T]) < EPSILON)
            {
                Error("Slice t component is zero.");
            }
            P = sqrt(P);
            V4D_InverseScaleEq(Object->Slice, P);

        END_CASE

        CASE(PRECISION_TOKEN)
            P = Parse_Float();
            if ( P < 1.0 )
            {
                P = 1.0;
            }
            Object->Precision = 1.0 / P;
        END_CASE

        CASE(EXP_TOKEN)
            Object->Sub_Type = EXP_STYPE;
        END_CASE

        CASE(LN_TOKEN)
            Object->Sub_Type = LN_STYPE;
        END_CASE

        CASE(SIN_TOKEN)
            Object->Sub_Type = SIN_STYPE;
        END_CASE

        CASE(ASIN_TOKEN)
            Object->Sub_Type = ASIN_STYPE;
        END_CASE

        CASE(COS_TOKEN)
            Object->Sub_Type = COS_STYPE;
        END_CASE

        CASE(ACOS_TOKEN)
            Object->Sub_Type = ACOS_STYPE;
        END_CASE

        CASE(TAN_TOKEN)
            Object->Sub_Type = TAN_STYPE;
        END_CASE

        CASE(ATAN_TOKEN)
            Object->Sub_Type = ATAN_STYPE;
        END_CASE

        CASE(COSH_TOKEN)
            Object->Sub_Type = COSH_STYPE;
        END_CASE

        CASE(SINH_TOKEN)
            Object->Sub_Type = SINH_STYPE;
        END_CASE

        CASE(TANH_TOKEN)
            Object->Sub_Type = TANH_STYPE;
        END_CASE

        CASE(ATANH_TOKEN)
            Object->Sub_Type = ATANH_STYPE;
        END_CASE

        CASE(ACOSH_TOKEN)
            Object->Sub_Type = ACOSH_STYPE;
        END_CASE

        CASE(ASINH_TOKEN)
            Object->Sub_Type = ASINH_STYPE;
        END_CASE

        CASE(SQR_TOKEN)
            Object->Sub_Type = SQR_STYPE;
        END_CASE

        CASE(PWR_TOKEN)
            Object->Sub_Type = PWR_STYPE;
            Parse_Float_Param2(&Object->exponent.x,&Object->exponent.y);
        END_CASE

        CASE(CUBE_TOKEN)
            Object->Sub_Type = CUBE_STYPE;
        END_CASE

        CASE(RECIPROCAL_TOKEN)
            Object->Sub_Type = RECIPROCAL_STYPE;
        END_CASE

        CASE(HYPERCOMPLEX_TOKEN)
            Object->Algebra = HYPERCOMPLEX_TYPE;
        END_CASE

        CASE(QUATERNION_TOKEN)
            Object->Algebra = QUATERNION_TYPE;
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE

    END_EXPECT

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    int num_iterations = Object->SetUp_Fractal();
    if (num_iterations > sceneData->Fractal_Iteration_Stack_Length)
    {
        sceneData->Fractal_Iteration_Stack_Length = num_iterations;
        TraceThreadData *td = GetParserDataPtr();
        Fractal::Allocate_Iteration_Stack(td->Fractal_IStack, sceneData->Fractal_Iteration_Stack_Length);
    }

    return(reinterpret_cast<ObjectPtr>(Object));
}
/*****************************************************************************
*
* FUNCTION
*
*   Parse_Lathe
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   ObjectPtr  -
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   Read a lathe primitive.
*
* CHANGES
*
*   Jun 1994 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Lathe()
{
    bool AlreadyWarned;
    int i;
    Lathe *Object;
    Vector2d *Points;

    Parse_Begin();

    Object = reinterpret_cast<Lathe *>(Parse_Object_Id());
    if(Object != nullptr)
        return(reinterpret_cast<ObjectPtr>(Object));

    Object = new Lathe();

    /* Determine kind of spline used and aspect ratio. */

    EXPECT
        CASE(LINEAR_SPLINE_TOKEN)
            Object->Spline_Type = LINEAR_SPLINE;
        END_CASE

        CASE(QUADRATIC_SPLINE_TOKEN)
            Object->Spline_Type = QUADRATIC_SPLINE;
        END_CASE

        CASE(CUBIC_SPLINE_TOKEN)
            Object->Spline_Type = CUBIC_SPLINE;
        END_CASE

        CASE(BEZIER_SPLINE_TOKEN)
            Object->Spline_Type = BEZIER_SPLINE;
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    /* Get number of points. */

    Object->Number = (int)Parse_Float();

    switch (Object->Spline_Type)
    {
        case LINEAR_SPLINE :

            if (Object->Number < 2)
            {
                Error("Lathe with linear splines must have at least two points.");
            }

            break;

        case QUADRATIC_SPLINE :

            if (Object->Number < 3)
            {
                Error("Lathe with quadratic splines must have at least three points.");
            }

            break;

        case CUBIC_SPLINE :

            if (Object->Number < 4)
            {
                Error("Prism with cubic splines must have at least four points.");
            }

            break;

        case BEZIER_SPLINE :

            if ((Object->Number & 3) != 0)
            {
                Error("Lathe with Bezier splines must have four points per segment.");
            }

            break;
    }

    /* Get temporary points describing the rotated curve. */

    Points = reinterpret_cast<Vector2d *>(POV_MALLOC(Object->Number*sizeof(Vector2d), "temporary lathe points"));

    /* Read points (x : radius; y : height; z : not used). */

    Parse_Comma();

    AlreadyWarned = false;
    for (i = 0; i < Object->Number; i++)
    {
        Parse_UV_Vect(Points[i]);

        switch (Object->Spline_Type)
        {
           case LINEAR_SPLINE :

              if (Points[i][X] < 0.0)
              {
                 if ((sceneData->EffectiveLanguageVersion() < 380) && ((i == 0) || (i == Object->Number - 1)))
                     Warning("Lathe with linear spline has a first or last point with an x value < 0.0.\n"
                             "Leads to artifacts, and would be considered an error in v3.8 and later scenes.");
                 else
                     Error("Lathe with linear spline has a point with an x value < 0.0.");
              }

              break;

           case QUADRATIC_SPLINE :

              if ((i > 0) && (Points[i][X] < 0.0))
              {
                 if ((sceneData->EffectiveLanguageVersion() < 380) && (i == Object->Number - 1))
                     Warning("Lathe with quadratic spline has last point with an x value < 0.0.\n"
                             "Leads to artifacts, and would be considered an error in v3.8 and later scenes.");
                 else
                     Error("Lathe with quadratic spline has a point with an x value < 0.0.");
              }

              break;

           case CUBIC_SPLINE :

              if ((i > 0) && (i < Object->Number - 1) && (Points[i][X] < 0.0))
              {
                 Error("Lathe with cubic spline has a point with an x value < 0.0.");
              }

              break;

           case BEZIER_SPLINE :

              if (((i%4 == 0) || (i%4 == 3)) && (Points[i][X] < 0.0))
              {
                 if ((sceneData->EffectiveLanguageVersion() < 380) && ((i == 0) || (i == Object->Number - 1)))
                     Warning("Lathe with Bezier spline has a first or last point with an x value < 0.0.\n"
                             "Leads to artifacts, and would be considered an error in v3.8 and later scenes.");
                 else
                     Error("Lathe with Bezier spline has a point with an x value < 0.0.");
              }
              else if (!AlreadyWarned && (i%4 != 0) && (i%4 != 3) && (Points[i][X] < 0.0))
              {
                 AlreadyWarned = true;
                 Warning("Lathe with negative Bezier spline control point potentially\n"
                         "an issue for normal calculation and shape bounding.");
              }

              break;
        }

        // NB we allow for a trailing comma at the end of the list,
        // to facilitate auto-generation of lists.
        Parse_Comma();
    }

    /* Compute spline segments. */

    Object->Compute_Lathe(Points, GetParserDataPtr()->Stats());

    /* Compute bounding box. */

    Object->Compute_BBox();

    /* Parse object's modifiers. */

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    /* Destroy temporary points. */

    POV_FREE(Points);

    if (Object->Spline->BCyl->number > sceneData->Max_Bounding_Cylinders)
    {
        TraceThreadData *td = GetParserDataPtr();
        sceneData->Max_Bounding_Cylinders = Object->Spline->BCyl->number;
        td->BCyl_Intervals.reserve(4*sceneData->Max_Bounding_Cylinders);
        td->BCyl_RInt.reserve(2*sceneData->Max_Bounding_Cylinders);
        td->BCyl_HInt.reserve(2*sceneData->Max_Bounding_Cylinders);
    }

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Lemon ()
{
    Lemon *Object;
    ObjectPtr ptr;

    Parse_Begin ();

    Object = reinterpret_cast<Lemon *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new Lemon();

    Parse_Vector(Object->apex);  Parse_Comma ();
    Object->apex_radius = Parse_Float();  Parse_Comma ();

    Parse_Vector(Object->base);  Parse_Comma ();
    Object->base_radius = Parse_Float();

    Parse_Comma ();

    Object->inner_radius = Parse_Float();

    if ((Object->apex_radius < 0)||(Object->base_radius < 0)||(Object->inner_radius < 0))
    {
        Error("All radii must be positive");
    }

    if (AllowToken(OPEN_TOKEN))
        Clear_Flag(Object, CLOSED_FLAG);

    /* Compute run-time values for the lemon */
    Object->Compute_Lemon_Data(mMessageFactory, CurrentTokenMessageContext());

    Object->Compute_BBox();
    ptr = reinterpret_cast<ObjectPtr>(Object);

    Parse_Object_Mods(ptr);

    return (ptr);
}


/*****************************************************************************
*
* FUNCTION
*
*   Parse_Light_Group
*
* INPUT
*
*   -
*
* OUTPUT
*
* RETURNS
*
*   Light group object
*
* AUTHOR
*
*   Thorsten Froehlich [trf]
*
* DESCRIPTION
*
*   Parse light_group object
*
* CHANGES
*
*   Jun 2000 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Light_Group()
{
    CSG *Object;
    ObjectPtr Local;
    Vector3d Local_Vector;
    MATRIX Local_Matrix;
    TRANSFORM Local_Trans;

    Parse_Begin();

    Object = new CSGUnion();

    Object->Type |= LIGHT_GROUP_OBJECT;
    Object->photonGroupEnabled = true;
    Set_Flag(Object, NO_GLOBAL_LIGHTS_FLAG);

    while ((Local = Parse_Object()) != nullptr)
    {
        // prevent light sources from being added to Frame.Light_Sources
        if((Local->Type & LIGHT_SOURCE_OBJECT) == LIGHT_SOURCE_OBJECT)
            Local->Type |= LIGHT_GROUP_LIGHT_OBJECT;
        Local->Type |= IS_CHILD_OBJECT;
        Link(Local, Object->children);
        Object->Type |= (Local->Type & HOLDS_PORTAL_OBJECT);
    }

    // its lights are given to its objects when the scene is complete, in Assign_Scene_Lights
    Object->lightGroupActive = Light_Group_Lights_Something(Object);

    Object->Compute_BBox();

    // Note: We cannot use Parse_Object_Mods here because
    // it would allow all kinds of modifiers. However,
    // changing it to not allow those would slow it down,
    // so the bits of code needed are just duplicated
    // here. [trf]
    // Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    EXPECT
        CASE (TRANSLATE_TOKEN)
            Parse_Vector (Local_Vector);
            Compute_Translation_Transform(&Local_Trans, Local_Vector);
            Translate_Object (reinterpret_cast<ObjectPtr>(Object), Local_Vector, &Local_Trans);
        END_CASE

        CASE (ROTATE_TOKEN)
            Parse_Vector (Local_Vector);
            Compute_Rotation_Transform(&Local_Trans, Local_Vector);
            Rotate_Object (reinterpret_cast<ObjectPtr>(Object), Local_Vector, &Local_Trans);
        END_CASE

        CASE (SCALE_TOKEN)
            Parse_Scale_Vector (Local_Vector);
            Compute_Scaling_Transform(&Local_Trans, Local_Vector);
            Scale_Object (reinterpret_cast<ObjectPtr>(Object), Local_Vector, &Local_Trans);
        END_CASE

        CASE (TRANSFORM_TOKEN)
            Transform_Object (reinterpret_cast<ObjectPtr>(Object), Parse_Transform(&Local_Trans));
        END_CASE

        CASE (MATRIX_TOKEN)
            Parse_Matrix (Local_Matrix);
            Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
            Transform_Object (reinterpret_cast<ObjectPtr>(Object), &Local_Trans);
        END_CASE

        CASE (GLOBAL_LIGHTS_TOKEN)
            Bool_Flag (Object, NO_GLOBAL_LIGHTS_FLAG, !(Allow_Float(1.0) > 0.5));
            // TODO FIXME -- shouldn't we set NO_GLOBAL_LIGHTS_SET_FLAG here?
        END_CASE

        CASE (TAGS_TOKEN)
        {
            Parse_Tags(Object->tags, &Object->inheritTags);
        }
        END_CASE

        CASE(PHOTONS_TOKEN)
            Get_Token();
            if (CurrentTrueTokenId() != LEFT_CURLY_TOKEN)
            {
                UNGET
                Object->photonGroupEnabled = Parse_Float() > 0.0;
                break;
            }
            UNGET
            Parse_Begin();
            EXPECT
                CASE(TARGET_TOKEN)
                    Parse_Photon_Target(reinterpret_cast<ObjectPtr>(Object));
                END_CASE

                CASE(REFRACTION_TOKEN)
                    if((int)Parse_Float())
                    {
                        Set_Flag(Object, PH_RFR_ON_FLAG);
                        Clear_Flag(Object, PH_RFR_OFF_FLAG);
                        CheckPassThru(reinterpret_cast<ObjectPtr>(Object), PH_RFR_ON_FLAG);
                    }
                    else
                    {
                        Clear_Flag(Object, PH_RFR_ON_FLAG);
                        Set_Flag(Object, PH_RFR_OFF_FLAG);
                    }
                END_CASE

                CASE(REFLECTION_TOKEN)
                    if((int)Parse_Float())
                    {
                        Set_Flag(Object, PH_RFL_ON_FLAG);
                        Clear_Flag(Object, PH_RFL_OFF_FLAG);
                    }
                    else
                    {
                        Clear_Flag(Object, PH_RFL_ON_FLAG);
                        Set_Flag(Object, PH_RFL_OFF_FLAG);
                    }
                END_CASE

                CASE(PASS_THROUGH_TOKEN)
                    if((int)Allow_Float(1.0))
                    {
                        Set_Flag(Object, PH_PASSTHRU_FLAG);
                        Clear_Flag(Object, PH_PASSTHRU_OFF_FLAG);
                        CheckPassThru(reinterpret_cast<ObjectPtr>(Object), PH_PASSTHRU_FLAG);
                    }
                    else
                    {
                        Clear_Flag(Object, PH_PASSTHRU_FLAG);
                        Set_Flag(Object, PH_PASSTHRU_OFF_FLAG);
                    }
                END_CASE

                CASE(COLLECT_TOKEN)
                    Bool_Flag (Object, PH_IGNORE_PHOTONS_FLAG, !(Allow_Float(1.0) > 0.0));
                END_CASE

                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT
            Parse_End();
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    Set_CSG_Children_Flag(Object, Test_Flag(Object, NO_GLOBAL_LIGHTS_FLAG),
                          NO_GLOBAL_LIGHTS_FLAG, NO_GLOBAL_LIGHTS_SET_FLAG);

    Parse_End();

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Light_Source ()
{
    DBL Len;
    Vector3d Local_Vector;
    MATRIX Local_Matrix;
    TRANSFORM Local_Trans;
    LightSource *Object;
    /* NK ---- */

    Parse_Begin ();

    Object = reinterpret_cast<LightSource *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new LightSource ();

    Parse_Vector(Object->Center);

    Parse_Comma();

    Parse_Colour(Object->colour);

    EXPECT
        /* NK phmap */
        CASE (COLOUR_MAP_TOKEN)
            // TODO - apparently this undocumented syntax was once intended to do something related to dispersion,
            //        but is currently dysfunctional, doing nothing except provide an undocumented means of averaging
            //        different colours. Can we safely drop it?
            Warning("Undocumented syntax ignored (colour_map in light_source);"
                    " future versions of POV-Ray may drop support for it entirely.");
            (void)Parse_Colour_Map<ColourBlendMap> ();
        END_CASE

        CASE(PHOTONS_TOKEN)
            Parse_Begin();
            EXPECT
#ifdef GLOBAL_PHOTONS
                // TODO -- if we ever revive this, we need to choose a different keyword for this
                CASE(GLOBAL_TOKEN)
                    Object->Ph_Density = Allow_Float(1.0);
                    if (Object->Ph_Density > 0)
                    {
                        Set_Flag(Object, PH_TARGET_FLAG);
                        /*CheckPassThru(Object, PH_TARGET_FLAG);*/
                    }
                    else
                    {
                        Clear_Flag(Object, PH_TARGET_FLAG);
                    }
                END_CASE
#endif

                CASE(REFRACTION_TOKEN)
                    if((int)Parse_Float())
                    {
                        Set_Flag(Object, PH_RFR_ON_FLAG);
                        Clear_Flag(Object, PH_RFR_OFF_FLAG);
                    }
                    else
                    {
                        Clear_Flag(Object, PH_RFR_ON_FLAG);
                        Set_Flag(Object, PH_RFR_OFF_FLAG);
                    }
                END_CASE

                CASE(REFLECTION_TOKEN)
                    if((int)Parse_Float())
                    {
                        Set_Flag(Object, PH_RFL_ON_FLAG);
                        Clear_Flag(Object, PH_RFL_OFF_FLAG);
                    }
                    else
                    {
                        Clear_Flag(Object, PH_RFL_ON_FLAG);
                        Set_Flag(Object, PH_RFL_OFF_FLAG);
                    }
                END_CASE

                CASE (AREA_LIGHT_TOKEN)
                    Object->Photon_Area_Light = true;
                END_CASE

                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT
            Parse_End();
        END_CASE

        CASE (LOOKS_LIKE_TOKEN)
            if (!Object->children.empty())
                Error("Only one looks_like allowed per light_source.");
            Parse_Begin ();
            Object->Type &= ~(int)PATCH_OBJECT;
            Object->children.push_back(Parse_Object());
            if (Object->children.empty() || (Object->children[0] == nullptr))
                Expectation_Error("object");
            Compute_Translation_Transform(&Local_Trans, Object->Center);
            Translate_Object(Object->children[0], Object->Center, &Local_Trans);
            Object->children[0] = Parse_Object_Mods (Object->children[0]);
            Set_Flag(Object->children[0], NO_SHADOW_FLAG);
            Set_Flag(Object, NO_SHADOW_FLAG);
            Object->Type |= (Object->children[0]->Type & CHILDREN_FLAGS);
            Set_Flag(Object, PH_PASSTHRU_FLAG);
        END_CASE

        CASE (PROJECTED_THROUGH_TOKEN)
            if (Object->Projected_Through_Object != nullptr)
                Error("Only one projected through allowed per light_source.");
            Parse_Begin ();
            Object->Type &= ~(int)PATCH_OBJECT;
            if ((Object->Projected_Through_Object = Parse_Object ()) == nullptr)
                Expectation_Error ("object");
            Object->Projected_Through_Object = Parse_Object_Mods (Object->Projected_Through_Object);
            Resolve_Mesh_Geometry(Object->Projected_Through_Object);
            Set_Flag(Object, NO_SHADOW_FLAG);
            Set_Flag(Object, PH_PASSTHRU_FLAG);
        END_CASE

        CASE (SHADOWLESS_TOKEN)
            Object->Light_Type = FILL_LIGHT_SOURCE;
        END_CASE

        CASE (PHOTON_ONLY_TOKEN)
            Object->Photon_Only = Allow_Float(1.0) > 0.0;
        END_CASE

        CASE (PARALLEL_TOKEN)
            Object->Parallel= true;
        END_CASE

        CASE (SPOTLIGHT_TOKEN)
            Object->Light_Type = SPOT_SOURCE;
            Object->Radius = cos(30 * M_PI_180);
            Object->Falloff = cos(45 * M_PI_180);
            Object->Coeff = 0;
        END_CASE

        CASE (CYLINDER_TOKEN)
            Object->Light_Type = CYLINDER_SOURCE;
            Object->Radius = 0.75;
            Object->Falloff = 1;
            Object->Coeff = 0;
            Object->Parallel = true;
        END_CASE

        CASE (POINT_AT_TOKEN)
            if ((Object->Light_Type == SPOT_SOURCE) || (Object->Light_Type == CYLINDER_SOURCE) ||
                Object->Parallel)
            {
                Parse_Vector(Object->Points_At);
            }
            else
            {
                Not_With ("point_at","standard light source");
            }
        END_CASE

        CASE (TIGHTNESS_TOKEN)
            if ((Object->Light_Type == SPOT_SOURCE) || (Object->Light_Type == CYLINDER_SOURCE))
                Object->Coeff = Parse_Float();
            else
                Not_With ("tightness","standard light source");
        END_CASE

        CASE (RADIUS_TOKEN)
            if ((Object->Light_Type == SPOT_SOURCE) || (Object->Light_Type == CYLINDER_SOURCE))
            {
                Object->Radius = Parse_Float();
                if (Object->Light_Type == SPOT_SOURCE)
                {
                    Object->Radius  = cos(Object->Radius * M_PI_180);
                }
            }
            else
                Not_With ("radius","standard light source");
        END_CASE

        CASE (FALLOFF_TOKEN)
            if ((Object->Light_Type == SPOT_SOURCE) || (Object->Light_Type == CYLINDER_SOURCE))
            {
                Object->Falloff = Parse_Float();
                if (Object->Light_Type == SPOT_SOURCE)
                {
                    Object->Falloff = cos(Object->Falloff * M_PI_180);
                }
            }
            else
                Not_With ("falloff","standard light source");
        END_CASE

        CASE (FADE_DISTANCE_TOKEN)
            Object->Fade_Distance = Parse_Float();
        END_CASE

        CASE (FADE_POWER_TOKEN)
            Object->Fade_Power = Parse_Float();
        END_CASE

        CASE (AREA_LIGHT_TOKEN)
            Object->Area_Light = true;
            Parse_Vector (Object->Axis1); Parse_Comma ();
            Parse_Vector (Object->Axis2); Parse_Comma ();
            Object->Area_Size1 = (int)Parse_Float();
            if (Object->Area_Size1 == 0)
                Error("Area size must be greater than zero.");
            Parse_Comma ();
            Object->Area_Size2 = (int)Parse_Float();
            if (Object->Area_Size2 == 0)
                Error("Area size must be greater than zero.");
        END_CASE

        CASE (JITTER_TOKEN)
            Object->Jitter = true;
        END_CASE

        /* Orient area lights to the point [ENB 9/97] */
        CASE (ORIENT_TOKEN)
            Object->Orient = true;
            if (!(Object->Area_Light))
            {
                Warning("Orient only affects area_light");
            }
        END_CASE

        /* Circular area lights [ENB 9/97] */
        CASE (CIRCULAR_TOKEN)
            Object->Circular = true;
            if (!(Object->Area_Light))
            {
                Warning("Circular only affects area_light");
            }
        END_CASE

        // JN2007: Full area lighting:
        CASE (AREA_ILLUMINATION_TOKEN)
            Object->Use_Full_Area_Lighting = Allow_Float(1.0) > 0.0;
            if (!(Object->Area_Light))
            {
                Warning("Area_illumination only affects area_light");
            }
        END_CASE

        CASE (ADAPTIVE_TOKEN)
            Object->Adaptive_Level = (int)Parse_Float();
        END_CASE

        CASE (MEDIA_ATTENUATION_TOKEN)
            Object->Media_Attenuation = Allow_Float(1.0) > 0.0;
        END_CASE

        CASE (MEDIA_INTERACTION_TOKEN)
            Object->Media_Interaction = Allow_Float(1.0) > 0.0;
        END_CASE

        CASE (TAGS_TOKEN)
        {
            Parse_Tags(Object->tags, &Object->inheritTags);
        }
        END_CASE

        CASE (TRANSLATE_TOKEN)
            Parse_Vector (Local_Vector);
            Compute_Translation_Transform(&Local_Trans, Local_Vector);
            Translate_Object (reinterpret_cast<ObjectPtr>(Object), Local_Vector, &Local_Trans);
        END_CASE

        CASE (ROTATE_TOKEN)
            Parse_Vector (Local_Vector);
            Compute_Rotation_Transform(&Local_Trans, Local_Vector);
            Rotate_Object (reinterpret_cast<ObjectPtr>(Object), Local_Vector, &Local_Trans);
        END_CASE

        CASE (SCALE_TOKEN)
            Parse_Scale_Vector (Local_Vector);
            Compute_Scaling_Transform(&Local_Trans, Local_Vector);
            Scale_Object (reinterpret_cast<ObjectPtr>(Object), Local_Vector, &Local_Trans);
        END_CASE

        CASE (TRANSFORM_TOKEN)
            Transform_Object (reinterpret_cast<ObjectPtr>(Object), Parse_Transform(&Local_Trans));
        END_CASE

        CASE (MATRIX_TOKEN)
            Parse_Matrix (Local_Matrix);
            Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
            Transform_Object (reinterpret_cast<ObjectPtr>(Object), &Local_Trans);
        END_CASE

        OTHERWISE
            if ((CurrentTokenText() == "light") && Peek_Token(LEFT_CURLY_TOKEN))
                Error("A light block makes a shape's surface a light; a light_source cannot take one.");
            if (CurrentTokenText() == "lit_by_tags")
                Error("lit_by_tags chooses the lights that light an object; a light_source is not lit, so it cannot take one.");
            Reject_Nested_Item("light_source", "a light_source");
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    if ((Object->Fade_Power != 0) && (fabs(Object->Fade_Distance) < EPSILON) && (sceneData->EffectiveLanguageVersion() < 380))
    {
        Warning("fade_power with fade_distance 0 is not supported in legacy (pre-v3.8) scenes; fade_power is ignored.");
        Object->Fade_Power    = 0;
        Object->Fade_Distance = 0;
    }

    Parse_End ();


    Object->Direction = Object->Points_At - Object->Center;

    Len = Object->Direction.length();

    if (Len > EPSILON)
    {
        Object->Direction /= Len;
    }

    /* Make sure that circular light sources are larger than 1 by x [ENB 9/97] */
    if (Object->Circular)
    {
        if ((Object->Area_Size1 <= 1) || (Object->Area_Size2 <= 1))
        {
            Error("Circular area light must have more than 1 point per axis");
        }
    }

    return (reinterpret_cast<ObjectPtr>(Object));
}



/*****************************************************************************
*
* FUNCTION
*
*   Parse_Mesh
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   OBJECT
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   Read a triangle mesh.
*
* CHANGES
*
*   Feb 1995 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Mesh()
{
    Mesh *Object;

    Parse_Begin();

    Object = reinterpret_cast<Mesh *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    /* Create object. */

    Object = new Mesh();

#if POV_PARSER_EXPERIMENTAL_OBJ_IMPORT

    EXPECT_ONE

        CASE4 (VERTEX_VECTORS_TOKEN, NORMAL_VECTORS_TOKEN, UV_VECTORS_TOKEN, TEXTURE_LIST_TOKEN)
        // the following are currently not expected by mesh2 right away, but that may change in the future
        CASE3 (FACE_INDICES_TOKEN, UV_INDICES_TOKEN, NORMAL_INDICES_TOKEN)
            UNGET
            Parse_Mesh2 (Object);
        END_CASE

        CASE (OBJ_TOKEN)
            mExperimentalFlags.objImport = true;
            Parse_Obj (Object);
        END_CASE

        OTHERWISE
            UNGET
            Parse_Mesh1 (Object);
        END_CASE

    END_EXPECT

#else

    Parse_Mesh1 (Object);

#endif

    // Create bounding box.

    Object->Compute_BBox();

    // Parse object modifiers.

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    // Create bounding box tree.

    Object->Build_Mesh_BBox_Tree();

    return Object;
}

void Parser::Parse_Mesh1 (Mesh* Object)
{
    /* NK 1998 - added all sorts of uv variables*/
    int i;
    int number_of_normals, number_of_textures, number_of_triangles, number_of_vertices, number_of_uvcoords;
    int max_normals, max_textures, max_triangles, max_vertices, max_uvcoords;
    DBL l1, l2, l3;
    Vector3d D1, D2, P1, P2, P3, N1, N2, N3;
    Vector2d UV1, UV2, UV3;
    MeshVector *Normals, *Vertices;
    TEXTURE **Textures;
    MeshUVVector *UVCoords;
    MESH_TRIANGLE *Triangles;
    bool fully_textured=true;
    /* NK 1998 */
    Vector3d Inside_Vect;
    TEXTURE *t2, *t3;
    bool foundZeroNormal=false;

    Inside_Vect = Vector3d(0.0, 0.0, 0.0);

    Object->Data = new MESH_DATA();
    Object->Data->References = 1;
    MESH_DATA& Data = *Object->Data;

    /* Allocate temporary normals, textures, triangles and vertices. */

    max_normals = 256;

    max_vertices = 256;

    max_textures = 16;

    max_triangles = 256;

    Normals = reinterpret_cast<MeshVector *>(POV_MALLOC(max_normals*sizeof(MeshVector), "temporary triangle mesh data"));

    Textures = reinterpret_cast<TEXTURE **>(POV_MALLOC(max_textures*sizeof(TEXTURE *), "temporary triangle mesh data"));

    Triangles = reinterpret_cast<MESH_TRIANGLE *>(POV_MALLOC(max_triangles*sizeof(MESH_TRIANGLE), "temporary triangle mesh data"));

    Vertices = reinterpret_cast<MeshVector *>(POV_MALLOC(max_vertices*sizeof(MeshVector), "temporary triangle mesh data"));

    /* Read raw triangle file. */

    number_of_normals = 0;

    number_of_textures = 0;

    number_of_triangles = 0;

    number_of_vertices = 0;

    max_uvcoords = 256;
    UVCoords = reinterpret_cast<MeshUVVector *>(POV_MALLOC(max_uvcoords*sizeof(MeshUVVector), "temporary triangle mesh data"));
    number_of_uvcoords = 0;

    /* Create hash tables. */

    Object->Create_Mesh_Hash_Tables();

    EXPECT
        CASE(TRIANGLE_TOKEN)
            Parse_Begin();

            Parse_Vector(P1);  Parse_Comma();
            Parse_Vector(P2);  Parse_Comma();
            Parse_Vector(P3);

            if (!Object->Degenerate(P1, P2, P3))
            {
                if (number_of_triangles >= max_triangles)
                {
                    if (max_triangles >= std::numeric_limits<int>::max()/2)
                    {
                        Error("Too many triangles in triangle mesh.");
                    }

                    max_triangles *= 2;

                    Triangles = reinterpret_cast<MESH_TRIANGLE *>(POV_REALLOC(Triangles, max_triangles*sizeof(MESH_TRIANGLE), "triangle triangle mesh data"));
                }

                /* Init triangle. */

                MESH_TRIANGLE& Triangle = Triangles[number_of_triangles];
                Object->Init_Mesh_Triangle(&Triangle);

                Triangle.SetP(0, Object->Mesh_Hash_Vertex(&number_of_vertices, &max_vertices, &Vertices, P1));
                Triangle.SetP(1, Object->Mesh_Hash_Vertex(&number_of_vertices, &max_vertices, &Vertices, P2));
                Triangle.SetP(2, Object->Mesh_Hash_Vertex(&number_of_vertices, &max_vertices, &Vertices, P3));

                /* NK 1998 */
                (void)Parse_Three_UVCoords(UV1,UV2,UV3);
                Data.UVInd.Set(number_of_triangles, 0, Object->Mesh_Hash_UV(&number_of_uvcoords, &max_uvcoords, &UVCoords, UV1));
                Data.UVInd.Set(number_of_triangles, 1, Object->Mesh_Hash_UV(&number_of_uvcoords, &max_uvcoords, &UVCoords, UV2));
                Data.UVInd.Set(number_of_triangles, 2, Object->Mesh_Hash_UV(&number_of_uvcoords, &max_uvcoords, &UVCoords, UV3));
                /* NK ---- */

                /* NK */
                /* read possibly three instead of only one texture */
                /* read these before compute!!! */
                t2 = t3 = nullptr;
                const MeshIndex texture = Object->Mesh_Hash_Texture(&number_of_textures, &max_textures, &Textures, Parse_Mesh_Texture(&t2,&t3));
                Data.TextureInd.Set(number_of_triangles, 0, texture);
                if (t2) Data.Texture23Ind.Set(number_of_triangles, 0, Object->Mesh_Hash_Texture(&number_of_textures, &max_textures, &Textures, t2));
                if (t3) Data.Texture23Ind.Set(number_of_triangles, 1, Object->Mesh_Hash_Texture(&number_of_textures, &max_textures, &Textures, t3));
                if (t2 || t3) Triangle.SetThreeTex(true);

                Object->Compute_Mesh_Triangle(&Triangle, number_of_triangles, false, P1, P2, P3);

                if(texture < 0)
                    fully_textured = false;

                number_of_triangles++;
            }
            /* NK degenerate fix */
            else
            {
                /* parse the uv and texture info - even though we'll just throw it
                   away.  why?  if not we get a parse error - we should just ignore the
                   degenerate triangle */
                t2 = t3 = nullptr;
                (void)Parse_Three_UVCoords(UV1,UV2,UV3);
                Parse_Mesh_Texture(&t2,&t3);
            }

            Parse_End();
        END_CASE

        CASE(SMOOTH_TRIANGLE_TOKEN)
            Parse_Begin();

            Parse_Vector(P1);  Parse_Comma();
            Parse_Vector(N1);  Parse_Comma();
            if(fabs(N1[X])<EPSILON && fabs(N1[Y])<EPSILON && fabs(N1[Z])<EPSILON)
            {
                N1[X] = 1.0;  // make it nonzero
                if(!foundZeroNormal)
                    Warning("Normal vector in mesh cannot be zero - changing it to <1,0,0>.");
                foundZeroNormal = true;
            }

            Parse_Vector(P2);  Parse_Comma();
            Parse_Vector(N2);  Parse_Comma();
            if(fabs(N2[X])<EPSILON && fabs(N2[Y])<EPSILON && fabs(N2[Z])<EPSILON)
            {
                N2[X] = 1.0;  // make it nonzero
                if(!foundZeroNormal)
                    Warning("Normal vector in mesh cannot be zero - changing it to <1,0,0>.");
                foundZeroNormal = true;
            }

            Parse_Vector(P3);  Parse_Comma();
            Parse_Vector(N3);
            if(fabs(N3[X])<EPSILON && fabs(N3[Y])<EPSILON && fabs(N3[Z])<EPSILON)
            {
                N3[X] = 1.0;  // make it nonzero
                if(!foundZeroNormal)
                    Warning("Normal vector in mesh cannot be zero - changing it to <1,0,0>.");
                foundZeroNormal = true;
            }

            l1 = N1.length();
            l2 = N2.length();
            l3 = N3.length();

            if ((l1 != 0.0) && (l2 != 0.0) && (l3 != 0.0) && (!Object->Degenerate(P1, P2, P3)))
            {
                if (number_of_triangles >= max_triangles)
                {
                    if (max_triangles >= std::numeric_limits<int>::max()/2)
                        Error("Too many triangles in triangle mesh.");

                    max_triangles *= 2;

                    Triangles = reinterpret_cast<MESH_TRIANGLE *>(POV_REALLOC(Triangles, max_triangles*sizeof(MESH_TRIANGLE), "triangle triangle mesh data"));
                }

                N1 /= l1;
                N2 /= l2;
                N3 /= l3;

                /* Init triangle. */

                MESH_TRIANGLE& Triangle = Triangles[number_of_triangles];
                Object->Init_Mesh_Triangle(&Triangle);

                Triangle.SetP(0, Object->Mesh_Hash_Vertex(&number_of_vertices, &max_vertices, &Vertices, P1));
                Triangle.SetP(1, Object->Mesh_Hash_Vertex(&number_of_vertices, &max_vertices, &Vertices, P2));
                Triangle.SetP(2, Object->Mesh_Hash_Vertex(&number_of_vertices, &max_vertices, &Vertices, P3));

                /* Check for equal normals. */

                D1 = N1 - N2;
                D2 = N1 - N3;

                l1 = D1.lengthSqr();
                l2 = D2.lengthSqr();

                /* NK 1998 */
                (void)Parse_Three_UVCoords(UV1,UV2,UV3);
                Data.UVInd.Set(number_of_triangles, 0, Object->Mesh_Hash_UV(&number_of_uvcoords, &max_uvcoords, &UVCoords, UV1));
                Data.UVInd.Set(number_of_triangles, 1, Object->Mesh_Hash_UV(&number_of_uvcoords, &max_uvcoords, &UVCoords, UV2));
                Data.UVInd.Set(number_of_triangles, 2, Object->Mesh_Hash_UV(&number_of_uvcoords, &max_uvcoords, &UVCoords, UV3));

                /* read possibly three instead of only one texture */
                /* read these before compute!!! */
                t2 = t3 = nullptr;
                const MeshIndex texture = Object->Mesh_Hash_Texture(&number_of_textures, &max_textures, &Textures, Parse_Mesh_Texture(&t2,&t3));
                Data.TextureInd.Set(number_of_triangles, 0, texture);
                if (t2) Data.Texture23Ind.Set(number_of_triangles, 0, Object->Mesh_Hash_Texture(&number_of_textures, &max_textures, &Textures, t2));
                if (t3) Data.Texture23Ind.Set(number_of_triangles, 1, Object->Mesh_Hash_Texture(&number_of_textures, &max_textures, &Textures, t3));
                if (t2 || t3) Triangle.SetThreeTex(true);

                if ((fabs(l1) > EPSILON) || (fabs(l2) > EPSILON))
                {
                    /* Smooth triangle. */

                    Data.NormalInd.Set(number_of_triangles, 0, Object->Mesh_Hash_Normal(&number_of_normals, &max_normals, &Normals, N1));
                    Data.NormalInd.Set(number_of_triangles, 1, Object->Mesh_Hash_Normal(&number_of_normals, &max_normals, &Normals, N2));
                    Data.NormalInd.Set(number_of_triangles, 2, Object->Mesh_Hash_Normal(&number_of_normals, &max_normals, &Normals, N3));

                    Object->Compute_Mesh_Triangle(&Triangle, number_of_triangles, true, P1, P2, P3);
                }
                else
                {
                    /* Flat triangle. */

                    Object->Compute_Mesh_Triangle(&Triangle, number_of_triangles, false, P1, P2, P3);
                }

                if (texture < 0)
                {
                    fully_textured = false;
                }

                number_of_triangles++;
            }
            /* NK degenerate fix */
            else
            {
                /* parse the uv and texture info - even though we'll just throw it
                   away.  why?  if not we get a parse error - we should just ignore the
                   degenerate triangle */
                t2 = t3 = nullptr;
                (void)Parse_Three_UVCoords(UV1,UV2,UV3);
                Parse_Mesh_Texture(&t2,&t3);
            }

            Parse_End();
        END_CASE

        CASE(INSIDE_VECTOR_TOKEN)
            Parse_Vector(Inside_Vect);
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    /* Destroy hash tables. */

    Object->Destroy_Mesh_Hash_Tables();

    /* If there are no triangles something went wrong. */

    if (number_of_triangles == 0)
    {
        Error("No triangles in triangle mesh.");
    }

    if (number_of_vertices >= MESH_MAX_VERTICES)
    {
        Error("Too many vertices in triangle mesh.");
    }

    /* NK 1998 */

    if( (fabs(Inside_Vect[X]) < EPSILON) &&  (fabs(Inside_Vect[Y]) < EPSILON) &&  (fabs(Inside_Vect[Z]) < EPSILON))
    {
        Object->has_inside_vector=false;
        Object->Type |= PATCH_OBJECT;
    }
    else
    {
        Object->Data->Inside_Vect = Inside_Vect.normalized();
        Object->has_inside_vector=true;
        Object->Type &= ~PATCH_OBJECT;
    }

    /* [LSK] Removed "Data->" */
    Object->Textures  = nullptr;

    /* Shrink normals, triangles and vertices to size in place. */

    Object->Number_Of_Textures = number_of_textures;

    Object->Data->Number_Of_Normals = number_of_normals;

    Object->Data->Number_Of_Triangles = number_of_triangles;

    Object->Data->Number_Of_Vertices = number_of_vertices;

    Object->Data->Normals = reinterpret_cast<MeshVector *>(POV_REALLOC(Normals, number_of_normals*sizeof(MeshVector), "triangle mesh data"));

    if (number_of_textures)
    {
        Set_Flag(Object, MULTITEXTURE_FLAG);

        /* [LSK] Removed "Data->" */
        Object->Textures = reinterpret_cast<TEXTURE **>(POV_MALLOC(number_of_textures*sizeof(TEXTURE *), "triangle mesh data"));
    }

    Object->Data->Triangles = reinterpret_cast<MESH_TRIANGLE *>(POV_REALLOC(Triangles, number_of_triangles*sizeof(MESH_TRIANGLE), "triangle mesh data"));

    Object->Data->Vertices = reinterpret_cast<MeshVector *>(POV_REALLOC(Vertices, number_of_vertices*sizeof(MeshVector), "triangle mesh data"));

    Object->Finish_Mesh_Data();
    if (!Object->Vertices_Finite())
        Error("Mesh vertex is infinite or not a number.");

    for (i = 0; i < number_of_textures; i++)
    {
        /* [LSK] Removed "Data->" */
        Object->Textures[i] = Copy_Textures(Textures[i]);
        Post_Textures(Object->Textures[i]);

        /* now free the texture, in order to decrement the reference count */
        Destroy_Textures(Textures[i]);
    }

    if (fully_textured)
    {
        Object->Type |= TEXTURED_OBJECT;
    }

    /* NK 1998 */
    /* do the four steps above, but for UV coordinates*/
    Object->Data->UVCoords  = nullptr;
    Object->Data->Number_Of_UVCoords = number_of_uvcoords;
    Object->Data->UVCoords = reinterpret_cast<MeshUVVector *>(POV_MALLOC(number_of_uvcoords*sizeof(MeshUVVector), "triangle mesh data"));
    for (i = 0; i < number_of_uvcoords; i++)
    {
        Object->Data->UVCoords[i] = UVCoords[i];
    }
    POV_FREE(UVCoords);
    /* NK ---- */

    /* Free temporary memory. */

    POV_FREE(Textures);

/*
    Render_Info("Mesh: %ld bytes: %ld vertices, %ld normals, %ld textures, %ld triangles, %ld uv-coords\n",
        Object->Data->Number_Of_Normals*sizeof(MeshVector)+
        Object->Number_Of_Textures*sizeof(TEXTURE *)+
        Object->Data->Number_Of_Triangles*sizeof(MESH_TRIANGLE)+
        Object->Data->Number_Of_Vertices*sizeof(MeshVector)+
        Object->Data->Number_Of_UVCoords*sizeof(MeshUVVector),
        Object->Data->Number_Of_Vertices,
        Object->Data->Number_Of_Normals,
        Object->Number_Of_Textures,
        Object->Data->Number_Of_Triangles,
        Object->Data->Number_Of_UVCoords);
*/
}

/*****************************************************************************
*
* FUNCTION
*
*   Parse_Mesh2
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   OBJECT
*
* AUTHOR
*
*   Nathan Kopp
*
* DESCRIPTION
*
*   Read a triangle mesh - syntax version 2.
*
* CHANGES
*
*   Feb 1998 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Mesh2()
{
    Mesh *Object;

    Parse_Begin();

    Object = reinterpret_cast<Mesh *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    /* Create object. */

    Object = new Mesh();

    PovmTreeKey povm;
    bool deferredPovm = false;
    if (AllowToken(POVM_TOKEN))
    {
        Parse_Povm (Object, povm);
        deferredPovm = true;
    }
    else
        Parse_Mesh2 (Object);

    // Create bounding box.

    if (!deferredPovm)
        Object->Compute_BBox();

    // Parse object modifiers.

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    // Create bounding box tree.

    if (!deferredPovm && povm.path.empty())
        Object->Build_Mesh_BBox_Tree();
    else if (!deferredPovm)
        Povm_Mesh_Tree (Object, povm);

    return Object;
}

void Parser::Parse_Mesh2 (Mesh* Object)
{
    int i;
    int number_of_normals, number_of_textures, number_of_triangles, number_of_vertices, number_of_uvcoords;
    int number_of_normal_indices;
    int a,b,c;
    int n1, n2, n3;
    bool found_normal_indices = false;
    bool found_uv_indices = false;
    bool fully_textured = true;
    bool foundZeroNormal = false;

    DBL l1, l2;
    Vector3d D1, D2, P1, P2, P3, N1;
    Vector3d Inside_Vect;

    Vector2d UV1;
    MeshVector *Normals = nullptr;
    MeshVector *Vertices = nullptr;
    TEXTURE **Textures = nullptr;
    MeshUVVector *UVCoords = nullptr;
    MESH_TRIANGLE *Triangles;

    Inside_Vect = Vector3d(0.0, 0.0, 0.0);

    Object->Data = new MESH_DATA();
    Object->Data->References = 1;
    MESH_DATA& Data = *Object->Data;

    /* normals, uvcoords, and textures are optional */
    number_of_vertices = 0;
    number_of_uvcoords = 0;
    number_of_textures = 0;
    number_of_normals = 0;
    number_of_normal_indices = 0;


    /* -----------------  Get the Normals & UV Vectors & Textures ------------ */
    EXPECT
        /* -------------------  Get the Vertices ------------------- */
        CASE(VERTEX_VECTORS_TOKEN)
            if (number_of_vertices>0)
            {
                Warning("Duplicate vertex_vectors block; ignoring previous block.");
                POV_FREE(Vertices);
            }

            Parse_Begin();

            number_of_vertices = (int)Parse_Float(); Parse_Comma();

            if (number_of_vertices<=0)
                Error("No vertices in triangle mesh.");
            if (number_of_vertices >= MESH_MAX_VERTICES)
                Error("Too many vertices in triangle mesh.");

            /* allocate memory for vertices */
            Vertices = reinterpret_cast<MeshVector *>(POV_MALLOC(number_of_vertices*sizeof(MeshVector), "triangle mesh data"));

            for(i=0; i<number_of_vertices; i++)
            {
                Parse_Vector(P1); Parse_Comma();
                Vertices[i] = MeshVector(P1);
            }
            Parse_End();
        END_CASE

        CASE(NORMAL_VECTORS_TOKEN)
            if (number_of_normals>0)
            {
                Warning("Duplicate normal_vectors block; ignoring previous block.");
                POV_FREE(Normals);
            }

            Parse_Begin();
            number_of_normals = (int)Parse_Float(); Parse_Comma();

            if (number_of_normals>0)
            {
                Normals = reinterpret_cast<MeshVector *>(POV_MALLOC(number_of_normals*sizeof(MeshVector), "triangle mesh data"));

                /* leave space in the array for the raw triangle normals */
                for(i=0; i<number_of_normals; i++)
                {
                    Parse_Vector(N1); Parse_Comma();
                    if(fabs(N1[X])<EPSILON && fabs(N1[Y])<EPSILON && fabs(N1[Z])<EPSILON)
                    {
                        N1[X] = 1.0;  // make it nonzero
                        if(!foundZeroNormal)
                            Warning("Normal vector in mesh2 cannot be zero - changing it to <1,0,0>.");
                        foundZeroNormal = true;
                    }
                    N1.normalize();
                    Normals[i] = MeshVector(N1);
                }
            }

            Parse_End();
        END_CASE

        CASE(UV_VECTORS_TOKEN)
            if (number_of_uvcoords>0)
            {
                Warning("Duplicate uv_vectors block; ignoring previous block.");
                POV_FREE(UVCoords);
            }

            Parse_Begin();
            number_of_uvcoords = (int)Parse_Float(); Parse_Comma();

            if (number_of_uvcoords>0)
            {
                UVCoords = reinterpret_cast<MeshUVVector *>(POV_MALLOC(number_of_uvcoords*sizeof(MeshUVVector), "triangle mesh data"));

                for(i=0; i<number_of_uvcoords; i++)
                {
                    Parse_UV_Vect(UV1); Parse_Comma();
                    UVCoords[i] = MeshUVVector(UV1);
                }
            }

            Parse_End();
        END_CASE

        /*OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    EXPECT*/
        CASE(TEXTURE_LIST_TOKEN)
            Parse_Begin();

            number_of_textures = (int)Parse_Float();  Parse_Comma();

            if (number_of_textures>0)
            {
                Textures = reinterpret_cast<TEXTURE **>(POV_MALLOC(number_of_textures*sizeof(TEXTURE *), "triangle mesh data"));

                for(i=0; i<number_of_textures; i++)
                {
                    /*
                    GET(TEXTURE_ID_TOKEN)
                    Textures[i] = Copy_Texture_Pointer(CurrentTokenDataPtr<TEXTURE*>());
                    */
                    GET(TEXTURE_TOKEN);
                    Parse_Begin();
                    Textures[i] = Parse_Texture();
                    Post_Textures(Textures[i]);
                    Parse_End();
                    Parse_Comma();
                }
            }

            Parse_End();
            EXIT
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE

    END_EXPECT

    if (number_of_vertices == 0)
        Error("Vertex vectors not found in mesh2");

    /* first make sure we at least have one UV coordinate */
    if (number_of_uvcoords == 0)
    {
        number_of_uvcoords = 1;
        UVCoords = reinterpret_cast<MeshUVVector *>(POV_MALLOC(number_of_uvcoords*sizeof(MeshUVVector), "triangle mesh data"));
        UVCoords[0][U] = 0;
        UVCoords[0][V] = 0;
    }

    /* -------------------  Get the Faces ------------------- */
    GET(FACE_INDICES_TOKEN)
            Parse_Begin();

    /* number faces is mandatory, so we ask how many there are */
    number_of_triangles = Parse_Float(); Parse_Comma();

    if (number_of_triangles == 0)
    {
        Error("No triangles in triangle mesh.");
    }

    /* allocate memory for triangles */
    Triangles = reinterpret_cast<MESH_TRIANGLE *>(POV_MALLOC(number_of_triangles*sizeof(MESH_TRIANGLE), "triangle mesh data"));

    /* start reading triangles */

    for(i=0; i<number_of_triangles; i++)
    {
        /* read in the indices vector */
        Parse_Vector(P1); Parse_Comma();

        /* convert the vector to integers */
        a = (int)P1[X];
        b = (int)P1[Y];
        c = (int)P1[Z];

        /* a--;b--;c--; use this to start external stuff at 1 */
        if ( a<0 || b<0 || c<0 ||
             a>=number_of_vertices || b>=number_of_vertices ||
             c>=number_of_vertices)
        {
            Error("Mesh face index out of range.");
        }

        /* Init triangle. */
        Object->Init_Mesh_Triangle(&Triangles[i]);

        /* assign the vertices */
        Triangles[i].SetP(0, a);
        Triangles[i].SetP(1, b);
        Triangles[i].SetP(2, c);

        /* look for a texture index */
        EXPECT_ONE_CAT
            CASE_FLOAT_UNGET
                a = Parse_Float(); Parse_Comma();
                if (a >= number_of_textures || a < 0)
                    Error("Texture index out of range in mesh2.");
                Data.TextureInd.Set(i, 0, a);
            END_CASE

            OTHERWISE
                fully_textured = false;
                UNGET
            END_CASE
        END_EXPECT
        /* look for a texture index */
        EXPECT_ONE_CAT
            CASE_FLOAT_UNGET
                a = Parse_Float(); Parse_Comma();
                if (a >= number_of_textures || a < 0)
                    Error("Texture index out of range in mesh2.");
                Data.Texture23Ind.Set(i, 0, a);
                Triangles[i].SetThreeTex(true);
            END_CASE
            OTHERWISE
                UNGET
            END_CASE
        END_EXPECT
        /* look for a texture index */
        EXPECT_ONE_CAT
            CASE_FLOAT_UNGET
                a = Parse_Float(); Parse_Comma();
                if (a >= number_of_textures || a < 0)
                    Error("Texture index out of range in mesh2.");
                Data.Texture23Ind.Set(i, 1, a);
                Triangles[i].SetThreeTex(true);
            END_CASE
            OTHERWISE
                UNGET
            END_CASE
        END_EXPECT

    }

    Parse_End();

    /* now we get the uv_indices & normal_indices in either order */

    EXPECT
        CASE(UV_INDICES_TOKEN)
            if (found_uv_indices)
            {
                Error("Only one uv_indices section is allowed in mesh2");
            }
            found_uv_indices = true;
            Parse_Begin();

            if (Parse_Float() != number_of_triangles)
                Error("Number of uv indices must equal number of faces.");
            Parse_Comma();

            for (i=0; i<number_of_triangles; i++)
            {
                /* read in the indices vector */
                Parse_Vector(P1); Parse_Comma();

                /* convert the vector to integers */
                a = (int)P1[X];
                b = (int)P1[Y];
                c = (int)P1[Z];

                /* a--;b--;c--; use this to start external stuff at 1 */
                if ( a<0 || b<0 || c<0 ||
                     a>=number_of_uvcoords || b>=number_of_uvcoords ||
                     c>=number_of_uvcoords)
                {
                    Error("Mesh UV index out of range.");
                }

                /* assign the uv coordinate */
                Data.UVInd.Set(i, 0, a);
                Data.UVInd.Set(i, 1, b);
                Data.UVInd.Set(i, 2, c);
            }
            Parse_End();
            /*EXIT*/
        END_CASE

    /*
        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    EXPECT
    */
        CASE(NORMAL_INDICES_TOKEN)
            if (found_normal_indices)
            {
                Error("Only one normal_indices section is allowed in mesh2");
            }
            found_normal_indices = true;
            Parse_Begin();

            /*
            Change - if fewer normals than triangles, then no problem - the
            rest will be flat triangles.

            if (Parse_Float() != number_of_triangles)
                Error("Number of normal indices must equal number of faces.");
            */
            number_of_normal_indices = Parse_Float();
            if (number_of_normal_indices > number_of_triangles)
                Error("Number of normal indices cannot be more than the number of faces.");

            Parse_Comma();

            for (i=0; i<number_of_normal_indices; i++)
            {
                /* read in the indices vector */
                Parse_Vector(P1); Parse_Comma();

                /* convert the vector to integers */
                a = (int)P1[X];
                b = (int)P1[Y];
                c = (int)P1[Z];

                /* a--;b--;c--; use this to start external stuff at 1 */
                if ( a<0 || b<0 ||
                     c<0 ||
                     a>=number_of_normals || b>=number_of_normals ||
                     c>=number_of_normals)
                {
                    Error("Mesh normal index out of range.");
                }

                /* assign the normal indices */
                Data.NormalInd.Set(i, 0, a);
                Data.NormalInd.Set(i, 1, b);
                Data.NormalInd.Set(i, 2, c);
            }
            Parse_End();
            /*EXIT*/
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    /* ----------------------------------------------------- */
    /* ----------------------------------------------------- */

    EXPECT
        CASE(INSIDE_VECTOR_TOKEN)
            Parse_Vector(Inside_Vect);
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    if (fully_textured)
        Object->Type |= TEXTURED_OBJECT;

    if (!found_uv_indices)
    {
        if (number_of_uvcoords==number_of_vertices)
        {
            Data.UVInd.byVertex = true;
        }
        else if (number_of_uvcoords==1)
        {
            Data.UVInd.fill = 0;
        }
        else
        {
            Error("Missing uv_indicies section in mesh2.");
        }
    }

    if (!found_normal_indices)
    {
        if (number_of_normals==number_of_vertices)
        {
            /* If number of normals matches number of vertices, then assume
               that the normal_indices are the same as the triangle indices
               (left out for file size reasons).
               So, we pretend that we read in some normal_indices
            */
            number_of_normal_indices = number_of_triangles;
            Data.NormalInd.byVertex = true;
        }
        else if (number_of_normals)
        {
            Error("Missing normal_indicies section in mesh2.");
        }
    }

    /* ---------------- Compute Triangle Normals ---------------- */

    for (i=0; i<number_of_triangles; i++)
    {
        a = (int) Triangles[i].P1();
        b = (int) Triangles[i].P2();
        c = (int) Triangles[i].P3();

        P1 = Vector3d(Vertices[a]);
        P2 = Vector3d(Vertices[b]);
        P3 = Vector3d(Vertices[c]);

        /* compute the normal (check for smoothness) */
        /* if number_of_normal_indices > 0, then the first triangles
           are smooth and the rest are flat */
        if (i<number_of_normal_indices)
        {
            n1 = Data.NormalInd.Get(Triangles[i], i, 0);
            n2 = Data.NormalInd.Get(Triangles[i], i, 1);
            n3 = Data.NormalInd.Get(Triangles[i], i, 2);

            /* Check for equal normals. */
            D1 = Vector3d(Normals[n1]) - Vector3d(Normals[n2]);
            D2 = Vector3d(Normals[n1]) - Vector3d(Normals[n3]);

            l1 = D1.lengthSqr();
            l2 = D2.lengthSqr();

            if ((fabs(l1) > EPSILON) || (fabs(l2) > EPSILON))
            {
                /* Smooth triangle. */
                Object->Compute_Mesh_Triangle(&Triangles[i], i, true, P1, P2, P3);
            }
            else
            {
                /* Flat triangle. */
                Object->Compute_Mesh_Triangle(&Triangles[i], i, false, P1, P2, P3);
            }
        }
        else
        {
            /* Flat triangle. */
            Object->Compute_Mesh_Triangle(&Triangles[i], i, false, P1, P2, P3);
        }
    }

    /* ----------------------------------------------------- */

    /* NK 1998 */
    /*YS* 31/12/1999 */

    if( (fabs(Inside_Vect[X]) < EPSILON) &&  (fabs(Inside_Vect[Y]) < EPSILON) &&  (fabs(Inside_Vect[Z]) < EPSILON))
    {
        Object->has_inside_vector=false;
        Object->Type |= PATCH_OBJECT;
    }
    else
    {
        Object->Data->Inside_Vect = Inside_Vect.normalized();
        Object->has_inside_vector=true;
        Object->Type &= ~PATCH_OBJECT;
    }
    /*YS*/

    /* copy pointers to normals, triangles, textures, and vertices. */
    Object->Data->Normals   = Normals;
    Object->Data->Triangles = Triangles;
    Object->Data->Vertices  = Vertices;
    Object->Data->UVCoords  = UVCoords;
    /* [LSK] Removed "Data->" */
    Object->Textures  = Textures;

    /* copy number of for normals, textures, triangles and vertices. */
    Object->Data->Number_Of_Normals = number_of_normals;
    Object->Data->Number_Of_Triangles = number_of_triangles;
    Object->Data->Number_Of_Vertices = number_of_vertices;
    Object->Data->Number_Of_UVCoords  = number_of_uvcoords;
    Object->Number_Of_Textures = number_of_textures;

    Object->Finish_Mesh_Data();
    if (!Object->Vertices_Finite())
        Error("Mesh vertex is infinite or not a number.");

    if (number_of_textures)
    {
        Set_Flag(Object, MULTITEXTURE_FLAG);
    }

/*
    Render_Info("Mesh2: %ld bytes: %ld vertices, %ld normals, %ld textures, %ld triangles, %ld uv-coords\n",
        Object->Data->Number_Of_Normals*sizeof(MeshVector)+
        Object->Number_Of_Textures*sizeof(TEXTURE *)+
        Object->Data->Number_Of_Triangles*sizeof(MESH_TRIANGLE)+
        Object->Data->Number_Of_Vertices*sizeof(MeshVector)+
        Object->Data->Number_Of_UVCoords*sizeof(MeshUVVector),
        Object->Data->Number_Of_Vertices,
        Object->Data->Number_Of_Normals,
        Object->Number_Of_Textures,
        Object->Data->Number_Of_Triangles,
        Object->Data->Number_Of_UVCoords);
*/
}


/*****************************************************************************
*
* FUNCTION
*
*   Parse_Mesh_Texture
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   OBJECT
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   Read an individual triangle mesh texture.
*
* CHANGES
*
*   Feb 1995 : Creation.
*
******************************************************************************/

TEXTURE *Parser::Parse_Mesh_Texture (TEXTURE **t2, TEXTURE **t3)
{
    TEXTURE *Texture;

    Texture = nullptr;

    EXPECT
        CASE(TEXTURE_TOKEN)
            Parse_Begin();

            GET(TEXTURE_ID_TOKEN);

            Texture = CurrentTokenDataPtr<TEXTURE*>();

            Parse_End();
        END_CASE

        /* NK */
        CASE(TEXTURE_LIST_TOKEN)
            Parse_Begin();

            GET(TEXTURE_ID_TOKEN);
            Texture = CurrentTokenDataPtr<TEXTURE*>();

            Parse_Comma();

            GET(TEXTURE_ID_TOKEN);
            *t2 = CurrentTokenDataPtr<TEXTURE*>();

            Parse_Comma();

            GET(TEXTURE_ID_TOKEN);
            *t3 = CurrentTokenDataPtr<TEXTURE*>();

            Parse_End();
            EXIT
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    return(Texture);
}


/*****************************************************************************
*
* FUNCTION
*
*   Parse_Ovus
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   OBJECT
*
* AUTHOR
*
*   Jerome Grimbert
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   Jul 2010 : Creation.
*   Jul 2016 : extension with distance & radius
*
******************************************************************************/

ObjectPtr Parser::Parse_Ovus()
{
    Ovus *Object;

    Parse_Begin();

    Object = reinterpret_cast<Ovus *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return(reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new Ovus();


    Object->BottomRadius = Parse_Float(); /* Bottom radius */
    Parse_Comma();
    Object->TopRadius = Parse_Float(); /* Top radius */
    // default values, for backward compatibility
    Object->VerticalSpherePosition = Object->BottomRadius;
    Object->ConnectingRadius = 2.0 * std::max(Object->BottomRadius, Object->TopRadius);
    EXPECT
        CASE(RADIUS_TOKEN)
            Object->ConnectingRadius = Parse_Float();
        END_CASE
        CASE(DISTANCE_TOKEN)
            Object->VerticalSpherePosition = Parse_Float();
        END_CASE
        CASE(PRECISION_TOKEN)
            Object->RootTolerance = Parse_Float();
        END_CASE
        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    /*
     ** Pre-compute the important values
     */
    if ((Object->TopRadius < 0)||(Object->BottomRadius <= 0))
    {
        Error("Both Ovus radii must be positive, and bottom radius must be strictly positive");
    }
    if (Object->VerticalSpherePosition < Object->BottomRadius)
    {
        Error("distance of Ovus must be greater or equal to bottom radius");
        // in theory, it would be possible to allow VerticalSpherePosition + TopRadius >= BottomRadius
        // (with VerticalSpherePosition > 0)
        // but the computation of BottomVertical & TopVertical would need more work, as the current formula
        // use a simplification based on VerticalSpherePosition >= BottomRadius
    }
    if ( Object->TopRadius + Object->BottomRadius + Object->VerticalSpherePosition > 2*Object->ConnectingRadius)
    {
        Error("Connecting radius of Ovus is too small. Should be at least half the sum of the three other distances. sphere or lemon object could also be considered.");
    }
    /*
     *  b : BottomRadius
     *  r : ConnectingRadius
     *  t : TopRadius
     *  v : VerticalSpherePosition
     *
     * solve (x^2+y^2)=(r-b)^2, (x^2+(y-v)^2)=(r-t)^2, v>=b, t>=0, b>0, 2r>=(b+t+v) for x,y
     *  intersection of two circles:
     *   from the origin (center of bottom sphere), connecting radius - bottom radius
     *   from the center of top sphere, connecting radius - top radius
     *
     * x = +/- 1/2 sqrt( - (b^2-2bt+t^2-v^2)(b^2-4br+2bt+4r^2-4rt+t^2-v^2)/v^2)
     * remaining code expect x >= 0
     */

    Object->HorizontalPosition = sqrt(
            -(Sqr(Object->BottomRadius)-2.0*Object->BottomRadius*Object->TopRadius+Sqr(Object->TopRadius)-Sqr(Object->VerticalSpherePosition))
            *(Sqr(Object->BottomRadius)-4.0*Object->BottomRadius*Object->ConnectingRadius+2.0*Object->BottomRadius*Object->TopRadius+4.0*Sqr(Object->ConnectingRadius)-4.0*Object->ConnectingRadius*Object->TopRadius+Sqr(Object->TopRadius) -Sqr(Object->VerticalSpherePosition))
            )
        /(Object->VerticalSpherePosition*2.0);

    /*
     * for t=b+v and r> (b^2-t^2-v^2)/(2(b-t))
     *
     * y = sqrt( r^2-2rt+t^2-x^2)
     *
     *
     * for t>b+v and r = (b+v+t)/2
     * for b<t<b+v and r> (b^2-t^2-v^2)/(2(b-t))
     * for t=b+v and r> (b^2-t^2-v^2)/(2(b-t))
     *
     * y = sqrt( r^2-2rt+t^2-x^2) +v
     *
     *
     * else
     *
     * y = v- sqrt( r^2-2rt+t^2-x^2)
     */
    if ((Object->TopRadius == (Object->BottomRadius+Object->VerticalSpherePosition))&&(Object->ConnectingRadius > ((Sqr(Object->BottomRadius)-Sqr(Object->TopRadius)-Sqr(Object->VerticalSpherePosition))/(2.0*Object->VerticalSpherePosition))))
    {
        Object->VerticalPosition = sqrt(Sqr(Object->ConnectingRadius-Object->TopRadius)-Sqr(Object->HorizontalPosition));
    }
    else if
        (
         (( Object->TopRadius > (Object->BottomRadius + Object->VerticalSpherePosition ) ) && ( Object->ConnectingRadius == ((Object->BottomRadius+Object->TopRadius+Object->VerticalSpherePosition)/2.0)))
         ||((Object->BottomRadius < Object->TopRadius) && (Object->TopRadius < (Object->BottomRadius+Object->VerticalSpherePosition))&&(Object->ConnectingRadius > ((Sqr(Object->BottomRadius)-Sqr(Object->TopRadius)-Sqr(Object->VerticalSpherePosition))/(2.0*Object->VerticalSpherePosition))))
         ||( (Object->TopRadius == (Object->BottomRadius+Object->VerticalSpherePosition))&&(Object->ConnectingRadius > ((Sqr(Object->BottomRadius)-Sqr(Object->TopRadius)-Sqr(Object->VerticalSpherePosition))/(2.0*Object->VerticalSpherePosition))))
        )
    {
        Object->VerticalPosition = Object->VerticalSpherePosition+sqrt(Sqr(Object->ConnectingRadius-Object->TopRadius)-Sqr(Object->HorizontalPosition));
    }
    else
    {
        Object->VerticalPosition = Object->VerticalSpherePosition-sqrt(Sqr(Object->ConnectingRadius-Object->TopRadius)-Sqr(Object->HorizontalPosition));
    }
    // if not a degenerated sphere, HorizontalPosition is a square root, test only against 0, as negative is not possible
    if (Object->HorizontalPosition != 0.0)
    {
        Object->BottomVertical = -Object->VerticalPosition*Object->BottomRadius/(Object->ConnectingRadius-Object->BottomRadius);
        Object->TopVertical = -( Object->VerticalPosition-Object->VerticalSpherePosition)* Object->TopRadius / (Object->ConnectingRadius - Object->TopRadius)  + Object->VerticalSpherePosition;
    }
    else
    { // replace the ovus with the top sphere, keeping the parsing of option compatible with ovus (sturm)
        Object->VerticalSpherePosition = Object->VerticalPosition;
        Object->TopRadius = Object->ConnectingRadius;
        Object->TopVertical = Object->VerticalSpherePosition-Object->ConnectingRadius;
        Object->BottomVertical = -Object->ConnectingRadius;// low enough
        Object->BottomRadius = 0.0;
        Object->ConnectingRadius = 0.0;
        Warning("Ovus is reduced to a sphere, consider using a real sphere instead");
    }

    Object->Compute_BBox();
    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));
    return (reinterpret_cast<ObjectPtr>(Object));
}

/*****************************************************************************
*
* FUNCTION
*
*   Parse_Parametric
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
* DESCRIPTION
*
* CHANGES
*
******************************************************************************/

ObjectPtr Parser::Parse_Parametric(void)
{
    Parametric  *Object;
    DBL         temp;
    char        PrecompFlag = 0;
    int         PrecompDepth = 1;
    Vector2d    tempUV;

    Parse_Begin();

    Object = reinterpret_cast<Parametric *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new Parametric();

    Parse_FunctionOrContentList(Object->Function, 3);
    for (GenericScalarFunctionPtr function : Object->Function)
        if (function->RequiresRayContext())
            Error("Parametric geometry cannot sample a screen pigment.");

    Parse_UV_Vect(tempUV);
    Object->umin = tempUV[U];
    Object->vmin = tempUV[V];
    Parse_Comma();

    Parse_UV_Vect(tempUV);
    Object->umax = tempUV[U];
    Object->vmax = tempUV[V];

    if(Object->umin>Object->umax)
    {
        temp = Object->umin;
        Object->umin = Object->umax;
        Object->umax = temp;
    }
    if(Object->vmin>Object->vmax)
    {
        temp = Object->vmin;
        Object->vmin = Object->vmax;
        Object->vmax = temp;
    }

    EXPECT
        CASE(ACCURACY_TOKEN)
            Object->accuracy= Parse_Float();
        END_CASE

        CASE(MAX_GRADIENT_TOKEN)
            Object->max_gradient = Parse_Float();
        END_CASE

        CASE(PRECOMPUTE_TOKEN)
            PrecompDepth= Parse_Float();
            Parse_Comma();

            if (AllowToken(X_TOKEN))
                PrecompFlag |= 1;

            Parse_Comma();

            if (AllowToken(Y_TOKEN))
                PrecompFlag |= 2;

            Parse_Comma();

            if (AllowToken(Z_TOKEN))
                PrecompFlag |= 4;
        END_CASE

        CASE(CONTAINED_BY_TOKEN)
            ParseContainedBy(Object->container, Object);
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    if(PrecompFlag != 0)
        Object->Precompute_Parametric_Values(PrecompFlag, PrecompDepth, GetParserDataPtr());

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Plane ()
{
    DBL len;
    Plane *Object;

    Parse_Begin ();

    Object = reinterpret_cast<Plane *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new Plane();

    Parse_Vector(Object->Normal_Vector);   Parse_Comma();
    len = Object->Normal_Vector.length();
    if (len < EPSILON)
    {
        Error("Degenerate plane normal.");
    }
    Object->Normal_Vector /= len;
    Object->Distance = -Parse_Float();

    Object->Compute_BBox();

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Poly (int order)
{
    Poly *Object;

    Parse_Begin ();

    Object = reinterpret_cast<Poly *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    if (order == 0)
    {
        order = (int)Parse_Float();      Parse_Comma();
        if (order < 2 || order > MAX_ORDER)
            Error("Order of poly is out of range.");
    }

    Object = new Poly(order);

    Parse_Coeffs(Object->Order, &(Object->Coeffs[0]));

    Object->Compute_BBox();

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Polynom ()
{
    Poly *Object;
    unsigned int x,y,z;
    int order;
    DBL value;

    Parse_Begin ();

    Object = reinterpret_cast<Poly *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    order = (int)Parse_Float();      Parse_Comma();
    if (order < 2 || order > MAX_ORDER)
    {
        Error("Order of polynom is out of range.");
    }

    Object = new Poly(order);

    EXPECT
        CASE (XYZ_TOKEN)
            Parse_Paren_Begin();
            x = (unsigned int)Parse_Float();
            Parse_Comma();
            y = (unsigned int)Parse_Float();
            Parse_Comma();
            z = (unsigned int)Parse_Float();
            Parse_Paren_End();
            GET (COLON_TOKEN);
            value = Parse_Float();
            if (!Object->Set_Coeff(x,y,z,value))
            {
                Error("Coefficient of polynom is out of range.");
            }
            Parse_Comma();
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    Object->Compute_BBox();

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

/*****************************************************************************
*
* FUNCTION
*
*   Parse_Polygon
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   ObjectPtr  -
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   May 1994 : Creation.
*
*   Oct 1994 : Modified to use new polygon data structure. [DB]
*
******************************************************************************/

ObjectPtr Parser::Parse_Polygon()
{
    int i, closed = false;
    int Number;
    Polygon *Object;
    Vector3d *Points;
    Vector3d P;

    Parse_Begin();

    Object = reinterpret_cast<Polygon *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return(reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new Polygon();

    Number = (int)Parse_Float();

    if (Number < 3)
    {
        Error("Polygon needs at least three points.");
    }

    Points = reinterpret_cast<Vector3d *>(POV_MALLOC((Number+1)*sizeof(Vector3d), "temporary polygon points"));

    Parse_Comma();

    for (i = 0; i < Number; i++)
    {
        Parse_Vector(Points[i]);

        // NB we allow for a trailing comma at the end of the list,
        // to facilitate auto-generation of lists.
        Parse_Comma();
    }

    /* Check for closed polygons. */

    P = Points[0];

    for (i = 1; i < Number; i++)
    {
        closed = false;

        if ((fabs(P[X] - Points[i][X]) < EPSILON) &&
            (fabs(P[Y] - Points[i][Y]) < EPSILON) &&
            (fabs(P[Z] - Points[i][Z]) < EPSILON))
        {
            // force almost-identical vertices to be /exactly/ identical,
            // to make processing easier later
            Points[i] = P;

            i++;

            if (i < Number)
            {
                P = Points[i];
            }

            closed = true;
        }
    }

    if (!closed)
    {
        Warning("Polygon not closed. Closing it.");

        Points[Number] = P;

        Number++;
    }

    Object->Compute_Polygon(Number, Points);

    POV_FREE (Points);

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return(reinterpret_cast<ObjectPtr>(Object));
}



/*****************************************************************************
*
* FUNCTION
*
*   Parse_Prism
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   ObjectPtr  -
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   May 1994 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Prism()
{
    int i, closed = false;
    DBL h;
    int loopStart = 0;

    Prism *Object;
    Vector2d *Points;
    Vector2d P;

    Parse_Begin();

    Object = reinterpret_cast<Prism *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return(reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new Prism();

    /*
     * Determine kind of spline used (linear, quadratic, cubic)
     * and type of sweeping (linear, conic).
     */

    EXPECT
        CASE(LINEAR_SPLINE_TOKEN)
            Object->Spline_Type = LINEAR_SPLINE;
        END_CASE

        CASE(QUADRATIC_SPLINE_TOKEN)
            Object->Spline_Type = QUADRATIC_SPLINE;
        END_CASE

        CASE(CUBIC_SPLINE_TOKEN)
            Object->Spline_Type = CUBIC_SPLINE;
        END_CASE

        CASE(BEZIER_SPLINE_TOKEN)
            Object->Spline_Type = BEZIER_SPLINE;
        END_CASE

        CASE(LINEAR_SWEEP_TOKEN)
            Object->Sweep_Type = LINEAR_SWEEP;
        END_CASE

        CASE(CONIC_SWEEP_TOKEN)
            Object->Sweep_Type = CONIC_SWEEP;
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    /* Read prism heights. */

    Object->Height1 = Parse_Float(); Parse_Comma();
    Object->Height2 = Parse_Float(); Parse_Comma();

    if (Object->Height1 > Object->Height2)
    {
        h = Object->Height1;
        Object->Height1 = Object->Height2;
        Object->Height2 = h;
    }

    /* Get number of points = number of segments. */

    Object->Number = (int)Parse_Float();

    switch (Object->Spline_Type)
    {
        case LINEAR_SPLINE :

            if (Object->Number < 3)
            {
                Error("Prism with linear splines must have at least three points.");
            }

            break;

        case QUADRATIC_SPLINE :

            if (Object->Number < 5)
            {
                Error("Prism with quadratic splines must have at least five points.");
            }

            break;

        case CUBIC_SPLINE :

            if (Object->Number < 6)
            {
                Error("Prism with cubic splines must have at least six points.");
            }

            break;

        case BEZIER_SPLINE :

            if ((Object->Number & 3) != 0)
            {
                Error("Prism with Bezier splines must have four points per segment.");
            }

            break;
    }

    /* Allocate Object->Number points for the prism. */

    Points = reinterpret_cast<Vector2d *>(POV_MALLOC((Object->Number+1) * sizeof(Vector2d), "temporary prism points"));

    /* Read points (x, y : coordinate of 2d point; z : not used). */

    Parse_Comma();

    for (i = 0; i < Object->Number; i++)
    {
        Parse_UV_Vect(Points[i]);

        // NB we allow for a trailing comma at the end of the list,
        // to facilitate auto-generation of lists.
        Parse_Comma();
    }

    /* Closed or not closed that's the question. */

    if (AllowToken(OPEN_TOKEN))
        Clear_Flag(Object, CLOSED_FLAG);

    /* Check for closed prism. */

    if ((Object->Spline_Type == LINEAR_SPLINE) ||
        (Object->Spline_Type == QUADRATIC_SPLINE) ||
        (Object->Spline_Type == CUBIC_SPLINE))
    {
        switch (Object->Spline_Type)
        {
            case LINEAR_SPLINE :

                i = 1;

                P = Points[0];

                break;

            case QUADRATIC_SPLINE :
            case CUBIC_SPLINE :

                i = 2;

                P = Points[1];

                break;
        }

        for (; i < Object->Number; i++)
        {
            closed = false;

            if ((fabs(P[X] - Points[i][X]) < EPSILON) &&
                (fabs(P[Y] - Points[i][Y]) < EPSILON))
            {
                switch (Object->Spline_Type)
                {
                    case LINEAR_SPLINE :

                        i++;

                        if (i < Object->Number)
                        {
                            P = Points[i];
                        }

                        break;

                    case QUADRATIC_SPLINE :

                        i += 2;

                        if (i < Object->Number)
                        {
                            P = Points[i];
                        }

                        break;

                    case CUBIC_SPLINE :

                        i += 3;

                        if (i < Object->Number)
                        {
                            P = Points[i];
                        }

                        break;
                }

                closed = true;
            }
        }
    }
    else
    {
        closed = true;

        loopStart = 0;

        for (i = 4; i < Object->Number; i += 4)
        {
            if ((fabs(Points[i][X] - Points[i-1][X]) > EPSILON) ||
                (fabs(Points[i][Y] - Points[i-1][Y]) > EPSILON))
            {
                //. this is a different point.  Check if we have a loop.
                if ((fabs(Points[i-1][X] - Points[loopStart][X]) > EPSILON) ||
                    (fabs(Points[i-1][Y] - Points[loopStart][Y]) > EPSILON))
                {
                    closed = false;
                    break;
                }

                loopStart = i;
            }
        }
        if ((fabs(Points[Object->Number-1][X] - Points[loopStart][X]) > EPSILON) ||
            (fabs(Points[Object->Number-1][Y] - Points[loopStart][Y]) > EPSILON))
        {
            closed = false;
        }
    }

    if (!closed)
    {
        if (Object->Spline_Type == LINEAR_SPLINE)
        {
            Points[Object->Number] = P;

            Object->Number++;

            Warning("Linear prism not closed. Closing it.");
        }
        else
        {
            Set_Flag(Object, DEGENERATE_FLAG);

            Warning("Prism not closed. Ignoring it.");
        }
    }

    /* Compute spline segments. */

    Object->Compute_Prism(Points, GetParserDataPtr()->Stats());

    /* Compute bounding box. */

    Object->Compute_BBox();

    /* Parse object's modifiers. */

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    /* Destroy temporary points. */

    POV_FREE (Points);

    return(reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Quadric ()
{
    Vector3d Min, Max;
    Quadric *Object;

    Parse_Begin ();

    Object = reinterpret_cast<Quadric *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new Quadric();

    Parse_Vector(Object->Square_Terms);     Parse_Comma();
    Parse_Vector(Object->Mixed_Terms);      Parse_Comma();
    Parse_Vector(Object->Terms);            Parse_Comma();
    Object->Constant = Parse_Float();

    Min = Vector3d(-BOUND_HUGE);
    Max = Vector3d(BOUND_HUGE);

    Object->Compute_BBox(Min, Max);

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Smooth_Triangle ()
{
    SmoothTriangle *Object;
    short degen;
    DBL vlen;

    degen=false;

    Parse_Begin ();

    Object = reinterpret_cast<SmoothTriangle *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new SmoothTriangle();

    Parse_Vector (Object->P1);    Parse_Comma();
    Parse_Vector (Object->N1);    Parse_Comma();

    vlen = Object->N1.length();

    if (vlen == 0.0)
        degen=true;
    else
        Object->N1 /= vlen;

    Parse_Vector (Object->P2);    Parse_Comma();
    Parse_Vector (Object->N2);    Parse_Comma();

    vlen = Object->N2.length();

    if(vlen == 0.0)
        degen=true;
    else
        Object->N2 /= vlen;

    Parse_Vector (Object->P3);    Parse_Comma();
    Parse_Vector (Object->N3);

    vlen = Object->N3.length();

    if(vlen == 0.0)
        degen=true;
    else
        Object->N3.normalize();

    if(!degen)
        degen = !Object->Compute_Triangle();

    if(degen)
        Warning("Degenerate triangle. Please remove.");

    Object->Compute_BBox();

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}



/*****************************************************************************
*
* FUNCTION
*
*   Parse_Sor
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   ObjectPtr  -
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   Read a surface of revolution primitive.
*
* CHANGES
*
*   May 1994 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Sor()
{
    int i;
    Sor *Object;
    Vector2d *Points;

    Parse_Begin();

    Object = reinterpret_cast<Sor *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return(reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new Sor();

    /* Get number of points. */

    Object->Number = (int)Parse_Float();

    if (Object->Number <4)
    {
        Error("Surface of revolution must have at least four points.");
    }

    /* Get temporary points describing the rotated curve. */

    Points = reinterpret_cast<Vector2d *>(POV_MALLOC(Object->Number*sizeof(Vector2d), "temporary surface of revolution points"));

    /* Read points (x : radius; y : height; z : not used). */

    Parse_Comma();

    for (i = 0; i < Object->Number; i++)
    {
        Parse_UV_Vect(Points[i]);

        if ((Points[i][X] < 0.0) ||
            ((i > 1 ) && (i < Object->Number - 1) && (Points[i][Y] <= Points[i-1][Y])))
        {
            Error("Incorrect point in surface of revolution.");
        }

        // NB we allow for a trailing comma at the end of the list,
        // to facilitate auto-generation of lists.
        Parse_Comma();
    }

    /* Closed or not closed that's the question. */

    if (AllowToken(OPEN_TOKEN))
        Clear_Flag(Object, CLOSED_FLAG);

    /* There are Number-3 segments! */

    Object->Number -= 3;

    /* Compute spline segments. */

    Object->Compute_Sor(Points, GetParserDataPtr()->Stats());

    /* Compute bounding box. */

    Object->Compute_BBox();

    /* Parse object's modifiers. */

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    /* Destroy temporary points. */

    POV_FREE (Points);

    if (Object->Spline->BCyl->number > sceneData->Max_Bounding_Cylinders)
    {
        TraceThreadData *td = GetParserDataPtr();
        sceneData->Max_Bounding_Cylinders = Object->Spline->BCyl->number;
        td->BCyl_Intervals.reserve(4*sceneData->Max_Bounding_Cylinders);
        td->BCyl_RInt.reserve(2*sceneData->Max_Bounding_Cylinders);
        td->BCyl_HInt.reserve(2*sceneData->Max_Bounding_Cylinders);
    }

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Sphere()
{
    Sphere *Object;

    Parse_Begin();

    Object = reinterpret_cast<Sphere *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return (reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new Sphere();

    Parse_Vector(Object->Center);

    Parse_Comma();

    Object->Radius = Parse_Float();

    Object->Compute_BBox();

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    return(reinterpret_cast<ObjectPtr>(Object));
}



/*****************************************************************************
*
* FUNCTION
*
*       Parse_Sphere_Sweep
*
* INPUT
*
*   -
*
* OUTPUT
*
*   -
*
* RETURNS
*
*   Object
*
* AUTHOR
*
*       Jochen Lippert
*
* DESCRIPTION
*
* CHANGES
*
******************************************************************************/

ObjectPtr Parser::Parse_Sphere_Sweep()
{
    SphereSweep *Object;
    int i;

    Parse_Begin();

    Object = reinterpret_cast<SphereSweep *>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    Object = new SphereSweep();

    /* Get type of interpolation */
    EXPECT_ONE
        CASE(LINEAR_SPLINE_TOKEN)
            Object->Interpolation = LINEAR_SPHERE_SWEEP;
        END_CASE
        CASE(CUBIC_SPLINE_TOKEN)
            Object->Interpolation = CATMULL_ROM_SPLINE_SPHERE_SWEEP;
        END_CASE
        CASE(B_SPLINE_TOKEN)
            Object->Interpolation = B_SPLINE_SPHERE_SWEEP;
        END_CASE
        OTHERWISE
            UNGET
        END_CASE
    END_EXPECT

    if (Object->Interpolation == -1)
    {
            Error("Invalid type of interpolation.");
    }

    Parse_Comma();

    /* Get number of modeling spheres */
    Object->Num_Modeling_Spheres = (int)Parse_Float();

    if ((Object->Num_Modeling_Spheres < 2) || (Object->Interpolation != LINEAR_SPHERE_SWEEP && Object->Num_Modeling_Spheres < 4))
        Error("Too few modeling spheres for interpolation type.");

    Object->Modeling_Sphere =
        reinterpret_cast<SPHSWEEP_SPH *>(POV_MALLOC(Object->Num_Modeling_Spheres * sizeof(SPHSWEEP_SPH),
        "sphere sweep modeling spheres"));

    Parse_Comma();

    for (i = 0; i < Object->Num_Modeling_Spheres; i++)
    {
        Parse_Vector(Object->Modeling_Sphere[i].Center);
        Parse_Comma();
        Object->Modeling_Sphere[i].Radius = Parse_Float();

        // NB we allow for a trailing comma at the end of the list,
        // to facilitate auto-generation of lists.
        Parse_Comma();
    }

    if (AllowToken(TOLERANCE_TOKEN))
        Object->Depth_Tolerance = Parse_Float();

    Object->Compute();

    Object->Compute_BBox();

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}



/*****************************************************************************
*
* FUNCTION
*
*   Parse_Superellipsoid
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   ObjectPtr  -
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   Read a superellipsoid primitive.
*
* CHANGES
*
*   Oct 1994 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Superellipsoid()
{
    Vector2d V1;
    Superellipsoid *Object;

    Parse_Begin();

    Object = reinterpret_cast<Superellipsoid *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return(reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new Superellipsoid();

    Parse_UV_Vect(V1);

    /* The x component is e, the y component is n. */

    Object->Power[X] = 2.0  / V1[X];
    Object->Power[Y] = V1[X] / V1[Y];
    Object->Power[Z] = 2.0  / V1[Y];

    /* Compute bounding box. */

    Object->Compute_BBox();

    /* Parse object's modifiers. */

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    return(reinterpret_cast<ObjectPtr>(Object));
}


/*****************************************************************************
*
* FUNCTION
*
*   Parse_Torus
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
*   OBJECT
*
* AUTHOR
*
*   Dieter Bayer
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   Jul 1994 : Creation.
*
******************************************************************************/

ObjectPtr Parser::Parse_Torus()
{
    Torus *Object;
    DBL majorRadius, minorRadius;
    bool invert = false;
    SpindleTorus::SpindleMode spindleMode = SpindleTorus::UnionSpindle;
    bool spindleModeSet = false;

    Parse_Begin();

    Object = reinterpret_cast<Torus *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return(reinterpret_cast<ObjectPtr>(Object));
    }

    /* Read in the two radii. */

    majorRadius = Parse_Float(); /* Big radius */
    if (majorRadius < 0)
    {
        Warning("Negative torus major radius has the effect of inverting the object; if this is intentional, use the 'inverse' keyword instead.");
        majorRadius = -majorRadius;
        invert = !invert;
    }

    Parse_Comma();

    minorRadius = Parse_Float(); /* Little radius */
    if (minorRadius < 0)
    {
        Warning("Negative torus minor radius has the effect of inverting the object; if this is intentional, use the 'inverse' keyword instead.");
        minorRadius = -minorRadius;
        invert = !invert;
    }

    bool spindleTorus = (majorRadius < minorRadius);

    EXPECT_ONE
        CASE(DIFFERENCE_TOKEN)
            spindleMode = SpindleTorus::DifferenceSpindle;
        END_CASE
        CASE(INTERSECTION_TOKEN)
            spindleMode = SpindleTorus::IntersectionSpindle;
            if (!spindleTorus)
            {
                PossibleError("Intersection spindle mode specified on non-spindle torus.");
                spindleTorus = true;
            }
        END_CASE
        CASE(MERGE_TOKEN)
            spindleMode = SpindleTorus::MergeSpindle;
        END_CASE
        CASE(UNION_TOKEN)
            spindleMode = SpindleTorus::UnionSpindle;
        END_CASE
        OTHERWISE
            UNGET
        END_CASE
    END_EXPECT

    if (spindleTorus)
    {
        SpindleTorus* temp = new SpindleTorus();
        temp->mSpindleMode = spindleMode;
        Object = temp;
    }
    else
    {
        Object = new Torus();
    }

    Object->MajorRadius = majorRadius;
    Object->MinorRadius = minorRadius;

    Object->Compute_BBox();

    Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    if (invert)
        Object = reinterpret_cast<Torus *>(Object->Invert());

    return (reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_Triangle()
{
    Triangle *Object;

    Parse_Begin();

    Object = reinterpret_cast<Triangle *>(Parse_Object_Id());
    if (Object != nullptr)
    {
        return(reinterpret_cast<ObjectPtr>(Object));
    }

    Object = new Triangle();

    Parse_Vector(Object->P1);    Parse_Comma();
    Parse_Vector(Object->P2);    Parse_Comma();
    Parse_Vector(Object->P3);

    /* Note that Compute_Triangle also computes the bounding box. */

    if(!Object->Compute_Triangle())
        Warning("Degenerate triangle. Please remove.");

    Parse_Object_Mods(reinterpret_cast<ObjectPtr>(Object));

    return(reinterpret_cast<ObjectPtr>(Object));
}

//******************************************************************************

ObjectPtr Parser::Parse_TrueType ()
{
    ObjectPtr Object;
    char *filename = nullptr;
    UCS2 *text_string;
    DBL depth;
    Vector3d offset;
    int builtin_font = 0;
    TRANSFORM Local_Trans;
    POV_UINT32 cmap;
    CharsetID charset;
    LegacyCharset legacyCharset;

#if 0
    if((sceneData->EffectiveLanguageVersion() < 350) && ((sceneData->legacyCharset == LegacyCharset::kUnspecified) ||
                                                         (sceneData->legacyCharset == LegacyCharset::kASCII)))
    {
        PossibleError("Text may not be displayed as expected.\n"
                      "Please refer to the user manual regarding changes\n"
                      "in POV-Ray v3.5 and later.");
    }
#endif

    if (sceneData->EffectiveLanguageVersion() < 380)
    {
        if (sceneData->legacyCharset == LegacyCharset::kUnspecified)
            legacyCharset = LegacyCharset::kASCII;
        else
            legacyCharset = sceneData->legacyCharset;

        PossibleError("Text may not be displayed as expected.\n"
                      "Please refer to the user manual regarding changes "
                      "in POV-Ray v3.8 and later.");
    }
    else
        legacyCharset = LegacyCharset::kUnspecified;

    Parse_Begin ();

    Object = reinterpret_cast<ObjectPtr>(Parse_Object_Id());
    if (Object != nullptr)
        return (reinterpret_cast<ObjectPtr>(Object));

    EXPECT_ONE
        CASE(TTF_TOKEN)
            filename = Parse_C_String(true);
        END_CASE
        CASE(INTERNAL_TOKEN)
            builtin_font = (int)Parse_Float();
        END_CASE
        OTHERWISE
            Expectation_Error ("ttf or internal");
        END_CASE
    END_EXPECT

    cmap = TrueTypeFont::kAnyCMAP;
    charset = CharsetID::kUndefined;
    if (AllowToken(CMAP_TOKEN))
    {
        Warning("Text primitive 'cmap' extension is experimental and may be "
                "subject to future changes.");
        Parse_Begin();
        cmap =  POV_UINT16(Parse_Float()) << 16;
        Parse_Comma();
        cmap += POV_UINT16(Parse_Float());
        charset = CharsetID::kUCS4;
        if (AllowToken(CHARSET_TOKEN))
        {
            charset = CharsetID(POV_UINT16(Parse_Float()));
            if (Charset::Get(charset) == nullptr)
                Error("Unknown character set %i", int(charset));
        }
        Parse_End();
    }

    /*** Object = Create_TTF(); */
    Parse_Comma();

    /* Parse the text string to be rendered */
    text_string = Parse_String();
    Parse_Comma();

    /* Get the extrusion depth */
    depth = Parse_Float(); Parse_Comma ();

    /* Get the offset vector */
    Parse_Vector(offset);

    /* Open the font file */
    TrueTypeFont* font = OpenFontFile(filename, builtin_font, cmap, charset, legacyCharset);

    /* Process all this good info */
    Object = new CSGUnion();
    TrueType::ProcessNewTTF(reinterpret_cast<CSG *>(Object), font, text_string, depth, offset);
    if (filename)
    {
        /* Free up the filename  */
        POV_FREE (filename);
    }

    /* Free up the text string memory */
    POV_FREE (text_string);

    /**** Compute_TTF_BBox(Object); */
    Object->Compute_BBox();

    /* This tiny rotation should fix cracks in text that lies along an axis */
    offset = Vector3d(0.001, 0.001, 0.001); // TODO - try to find a different solution to this hack
    Compute_Rotation_Transform(&Local_Trans, offset);
    Rotate_Object (reinterpret_cast<ObjectPtr>(Object), offset, &Local_Trans);

    /* Get any rotate/translate or texturing stuff */
    Object = Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));

    return (reinterpret_cast<ObjectPtr>(Object));
}


/*****************************************************************************
*
* FUNCTION
*
*   OpenFontFile
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
*   Alexander Enzmann
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   Added support for builtin fonts - Oct 2012 [JG]
*
******************************************************************************/
TrueTypeFont *Parser::OpenFontFile(const char *asciifn, const int font_id, POV_UINT32 cmap, CharsetID charset,
                                   LegacyCharset legacyCharset)
{
    TrueTypeFont *font = nullptr;
    UCS2String ign;
    UCS2String formalFilename;

    if (asciifn != nullptr)
    {
        formalFilename = SysToUCS2String(asciifn);

        // First look to see if we have already opened this font (with the same character mapping).

        for (vector<TrueTypeFont*>::iterator iFont = sceneData->TTFonts.begin(); iFont != sceneData->TTFonts.end(); ++iFont)
        {
            if ((formalFilename == (*iFont)->filename) && (cmap == (*iFont)->cmap) && (charset == (*iFont)->charset) &&
                (legacyCharset == (*iFont)->legacyCharset))
            {
                font = *iFont;
                break;
            }
        }
    }
    if (font != nullptr)
    {
        if (font->file == nullptr)
        {
            /* We have a match, use the previous information */
            font->file = Locate_File(font->filename,POV_File_Font_TTF,ign,true);
            if (font->file == nullptr)
            {
                throw POV_EXCEPTION(kCannotOpenFileErr, "Cannot open font file.");
            }
        }
        else
        {
            #ifdef TTF_DEBUG
            Debug_Info("Using cached font info for %s\n", font->filename.c_str());
            #endif
        }
    }
    else
    {
        /*
         * We haven't looked at this font before, let's allocate a holder for the
         * information and set some defaults
         */

        shared_ptr<IStream> file;

        if (asciifn)
        {
            if ((file = Locate_File(formalFilename,POV_File_Font_TTF,ign,true)) == nullptr)
            {
                throw POV_EXCEPTION(kCannotOpenFileErr, "Cannot open font file.");
            }
        }
        else
        {
            file = shared_ptr<IStream>(Internal_Font_File(font_id));
        }

        font = new TrueTypeFont(formalFilename, file, cmap, charset, legacyCharset);

        sceneData->TTFonts.push_back(font);
    }

    return font;
}

//******************************************************************************

ObjectPtr Parser::Parse_Object ()
{
    ObjectPtr Object = nullptr;

    Get_Token();
    const std::string where = CurrentSourceLine();
    if ((CurrentTokenText() == "tagged") && Tagged_Selector_Follows())
        Object = Parse_Tagged(true);
    else
    {
        Unget_Token();
        EXPECT_ONE

            CASE (ISOSURFACE_TOKEN)
                Object = Parse_Isosurface ();
            END_CASE

            CASE (PARAMETRIC_TOKEN)
                Object = Parse_Parametric ();
            END_CASE

            CASE (JULIA_FRACTAL_TOKEN)
                Object = Parse_Julia_Fractal ();
            END_CASE

            CASE (SPHERE_TOKEN)
                Object = Parse_Sphere ();
            END_CASE

            CASE (SPHERE_SWEEP_TOKEN)
                Object = Parse_Sphere_Sweep ();
            END_CASE

            CASE (PLANE_TOKEN)
                Object = Parse_Plane ();
            END_CASE

            CASE (CONE_TOKEN)
                Object = Parse_Cone ();
            END_CASE

            CASE (CYLINDER_TOKEN)
                Object = Parse_Cylinder ();
            END_CASE

            CASE (DISC_TOKEN)
                Object = Parse_Disc ();
            END_CASE

            CASE (QUADRIC_TOKEN)
                Object = Parse_Quadric ();
            END_CASE

            CASE (CUBIC_TOKEN)
                Object = Parse_Poly (3);
            END_CASE

            CASE (QUARTIC_TOKEN)
                Object = Parse_Poly (4);
            END_CASE

            CASE (POLY_TOKEN)
                Object = Parse_Poly (0);
            END_CASE

            CASE (POLYNOMIAL_TOKEN)
                Object = Parse_Polynom();
            END_CASE

            CASE (OVUS_TOKEN)
                Object = Parse_Ovus();
            END_CASE

            CASE (TORUS_TOKEN)
                Object = Parse_Torus ();
            END_CASE

            CASE (SKEIN_TOKEN)
                Object = Parse_Skein ();
            END_CASE

            CASE (SKEIN_MESH_TOKEN)
                Object = Parse_Skein_Mesh ();
            END_CASE

            CASE (ISOSURFACE_MESH_TOKEN)
                Object = Parse_Isosurface_Mesh ();
            END_CASE

            /* Parse lathe primitive. [DB 8/94] */

            CASE (LATHE_TOKEN)
                Object = Parse_Lathe();
            END_CASE

            CASE (LEMON_TOKEN)
                Object = Parse_Lemon();
            END_CASE

            /* Parse polygon primitive. [DB 8/94] */

            CASE (POLYGON_TOKEN)
                Object = Parse_Polygon();
            END_CASE

            /* Parse prism primitive. [DB 8/94] */

            CASE (PRISM_TOKEN)
                Object = Parse_Prism();
            END_CASE

            /* Parse surface of revolution primitive. [DB 8/94] */

            CASE (SOR_TOKEN)
                Object = Parse_Sor();
            END_CASE

            /* Parse superellipsoid primitive. [DB 11/94] */

            CASE (SUPERELLIPSOID_TOKEN)
                Object = Parse_Superellipsoid();
            END_CASE

            /* Parse triangle mesh primitive. [DB 2/95] */

            CASE (MESH_TOKEN)
                Object = Parse_Mesh();
            END_CASE

            /* NK 1998 Parse triangle mesh primitive - syntax version 2. */
            CASE (MESH2_TOKEN)
                Object = Parse_Mesh2();
            END_CASE
            /* NK ---- */

            CASE (TEXT_TOKEN)
                Object = Parse_TrueType ();
            END_CASE

            CASE (OBJECT_ID_TOKEN)
                Object = Copy_Object(CurrentTokenDataPtr<ObjectPtr>());
            END_CASE

            CASE (UNION_TOKEN)
                Object = Parse_CSG (CSG_UNION_TYPE);
            END_CASE

            CASE (LIGHT_GROUP_TOKEN)
                Object = Parse_Light_Group ();
            END_CASE

            CASE (PORTAL_TOKEN)
                Object = Parse_Portal ();
            END_CASE

            CASE (COMPOSITE_TOKEN)
                VersionWarning(150, "Use union instead of composite.");
                Object = Parse_CSG (CSG_UNION_TYPE);
            END_CASE

            CASE (MERGE_TOKEN)
                Object = Parse_CSG (CSG_MERGE_TYPE);
            END_CASE

            CASE (INTERSECTION_TOKEN)
                Object = Parse_CSG (CSG_INTERSECTION_TYPE);
            END_CASE

            CASE (DIFFERENCE_TOKEN)
                Object = Parse_CSG (CSG_DIFFERENCE_TYPE+CSG_INTERSECTION_TYPE);
            END_CASE

            CASE (BICUBIC_PATCH_TOKEN)
                Object = Parse_Bicubic_Patch ();
            END_CASE

            CASE (TRIANGLE_TOKEN)
                Object = Parse_Triangle ();
            END_CASE

            CASE (SMOOTH_TRIANGLE_TOKEN)
                Object = Parse_Smooth_Triangle ();
            END_CASE

            CASE (HEIGHT_FIELD_TOKEN)
                Object = Parse_HField ();
            END_CASE

            CASE (BOX_TOKEN)
                Object = Parse_Box ();
            END_CASE

            CASE (BLOB_TOKEN)
                Object = Parse_Blob ();
            END_CASE

            CASE (LIGHT_SOURCE_TOKEN)
                Object = Parse_Light_Source ();
            END_CASE

            CASE (OBJECT_TOKEN)
                Parse_Begin ();
                Object = Parse_Object ();
                if (!Object)
                    Expectation_Error ("object");
                Object = Parse_Object_Mods (reinterpret_cast<ObjectPtr>(Object));
            END_CASE

            OTHERWISE
                UNGET
            END_CASE
        END_EXPECT
    }

    if (Object && !Object->Precompute())
        PossibleError("Inconsistent object parameters.");
    if (Object && !Object->source)
        Object->source = std::make_shared<const std::string>(where);

    return Object;
}

//******************************************************************************

void Parser::Parse_Default ()
{
    TEXTURE *Local_Texture;
    PIGMENT *Local_Pigment;
    TNORMAL *Local_Tnormal;
    FINISH  *Local_Finish;

    Not_In_Default = false;
    Parse_Begin();

    defaultsModified = true;

    EXPECT
        CASE (TEXTURE_TOKEN)
            Local_Texture = Default_Texture;
            Parse_Begin ();
            Default_Texture = Parse_Texture();
            Parse_End ();
            if (Default_Texture->Type != PLAIN_PATTERN)
                Error("Default texture cannot be material map or tiles.");
            if (Default_Texture->Next != nullptr)
                Error("Default texture cannot be layered.");
            Destroy_Textures(Local_Texture);
        END_CASE

        CASE (PIGMENT_TOKEN)
            Local_Pigment = Copy_Pigment((Default_Texture->Pigment));
            Parse_Begin ();
            Parse_Pigment (&Local_Pigment);
            Parse_End ();
            Destroy_Pigment(Default_Texture->Pigment);
            Default_Texture->Pigment = Local_Pigment;
        END_CASE

        CASE (NORMAL_TOKEN)
            Local_Tnormal = Copy_Tnormal((Default_Texture->Tnormal));
            Parse_Begin ();
            Parse_Tnormal (&Local_Tnormal);
            Parse_End ();
            Destroy_Tnormal(Default_Texture->Tnormal);
            Default_Texture->Tnormal = Local_Tnormal;
        END_CASE

        CASE (FINISH_TOKEN)
            Local_Finish = Copy_Finish((Default_Texture->Finish));
            Parse_Finish (&Local_Finish);
            if (Default_Texture->Finish)
                delete Default_Texture->Finish;
            Default_Texture->Finish = Local_Finish;
        END_CASE

        CASE (RADIOSITY_TOKEN)
            Parse_Begin ();
            EXPECT
                CASE (IMPORTANCE_TOKEN)
                    sceneData->radiositySettings.defaultImportance = Parse_Float ();
                    if ( (sceneData->radiositySettings.defaultImportance <= 0.0) ||
                         (sceneData->radiositySettings.defaultImportance >  1.0) )
                        Error("Radiosity importance must be greater than 0.0 and at most 1.0.");
                END_CASE
                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT
            Parse_End ();
        END_CASE

        CASE (CAMERA_TOKEN)
            Parse_Camera (Default_Camera);
        END_CASE

        CASE (MEDIA_TOKEN)
            Parse_Begin ();
            EXPECT
                CASE (MIX_TOKEN)
                    defaultMix = Parse_Mix ();
                END_CASE

                OTHERWISE
                    if (CurrentTokenText() == "domain_cells")
                        sceneData->domainCells = Parse_Domain_Cells();
                    else
                    {
                        UNGET
                        EXIT
                    }
                END_CASE
            END_EXPECT
            Parse_End ();
        END_CASE

        CASE (REFRACTION_TOKEN)
            Parse_Begin();
            EXPECT
                OTHERWISE
                    if (CurrentTokenText() == "detail")
                        sceneData->refractionDetail = Parse_Refraction_Detail();
                    else if (CurrentTokenText() == "domain_cells")
                        sceneData->refractionDomainCells = Parse_Domain_Cells();
                    else
                    {
                        UNGET
                        EXIT
                    }
                END_CASE
            END_EXPECT
            Parse_End();
        END_CASE

        CASE (INTERIOR_TOKEN)
            Parse_Begin();
            EXPECT
                OTHERWISE
                    if ((CurrentTokenText() == "light") && Peek_Token(LEFT_CURLY_TOKEN))
                    {
                        Parse_Begin();
                        EXPECT
                            OTHERWISE
                                if (CurrentTokenText() == "domain_cells")
                                    sceneData->lightDomainCells = Parse_Domain_Cells();
                                else
                                {
                                    UNGET
                                    EXIT
                                }
                            END_CASE
                        END_EXPECT
                        Parse_End();
                    }
                    else
                    {
                        UNGET
                        EXIT
                    }
                END_CASE
            END_EXPECT
            Parse_End();
        END_CASE

        OTHERWISE
            // Surface lights have their own two-dimensional node budget.
            if ((CurrentTokenText() == "light") && Peek_Token(LEFT_CURLY_TOKEN))
            {
                Parse_Begin ();
                EXPECT
                    OTHERWISE
                        if (CurrentTokenText() == "domain_cells")
                            sceneData->surfaceDomainCells = Parse_Domain_Cells();
                        else if ((CurrentTokenText() == "bounce") && Peek_Token(LEFT_CURLY_TOKEN))
                        {
                            Parse_Begin();
                            EXPECT
                                OTHERWISE
                                    if (CurrentTokenText() == "view_directions")
                                        sceneData->surfaceBounceDirections = Parse_Bounce_Directions();
                                    else
                                    {
                                        UNGET
                                        EXIT
                                    }
                                END_CASE
                            END_EXPECT
                            Parse_End();
                        }
                        else
                        {
                            UNGET
                            EXIT
                        }
                    END_CASE
                END_EXPECT
                Parse_End ();
            }
            else
            {
                UNGET
                EXIT
            }
        END_CASE
    END_EXPECT

    Parse_End();

    Not_In_Default = true;
}

//******************************************************************************

void Parser::Parse_Frame ()
{
    mHadCamera = false;
    mPlainCameras = 0;
    Parse_Frame_Items();
    // parsedCamera still holds the frame's default, exactly as in a scene without a camera.
    if (!mHadCamera && sceneData->parseFilterTags.specified)
        mMessageFactory.Info("No camera survived Filter_Tags; using the default camera.");
}

void Parser::Parse_Frame_Items ()
{
    ObjectPtr Object;
    RAINBOW  *Local_Rainbow;
    FOG  *Local_Fog;
    SKYSPHERE  *Local_Skysphere;

    EXPECT
        CASE (RAINBOW_TOKEN)
            Local_Rainbow = Parse_Rainbow();
            Local_Rainbow->Next = sceneData->rainbow;
            sceneData->rainbow = Local_Rainbow;
        END_CASE

        CASE (SKYSPHERE_TOKEN)
            Local_Skysphere = Parse_Skysphere();
            if (sceneData->skysphere != nullptr)
            {
                Warning("Only one sky-sphere allowed (last one will be used).");
                Destroy_Skysphere(sceneData->skysphere);
            }
            sceneData->skysphere = Local_Skysphere;
            for (vector<PIGMENT*>::iterator i = Local_Skysphere->Pigments.begin(); i != Local_Skysphere->Pigments.end(); ++ i)
            {
                Post_Pigment(*i);
            }
        END_CASE

        CASE (FOG_TOKEN)
            Local_Fog = Parse_Fog();
            Local_Fog->Next = sceneData->fog;
            sceneData->fog = Local_Fog;
        END_CASE

        CASE (MEDIA_TOKEN)
            Parse_Media(sceneData->atmosphere);
        END_CASE

        CASE (BACKGROUND_TOKEN)
            Parse_Begin();
            Parse_Colour (sceneData->backgroundColour);
            if (sceneData->EffectiveLanguageVersion() < 370)
            {
                if (sceneData->outputAlpha)
                    sceneData->backgroundColour.SetFT(0.0f, 1.0f);
                else
                    sceneData->backgroundColour.SetFT(0.0f, 0.0f);
            }
            else
            {
                if (!sceneData->outputAlpha)
                {
                    // if we're not outputting an alpha channel, precompose the scene background against a black "background behind the background"
                    sceneData->backgroundColour.colour() *= sceneData->backgroundColour.Opacity();
                    sceneData->backgroundColour.SetFT(0.0f, 0.0f);
                }
            }
            Parse_End();
        END_CASE

        CASE (CAMERA_TOKEN)
        {
            Camera candidate = (sceneData->EffectiveLanguageVersion() >= 350) ? Default_Camera : sceneData->parsedCamera;
            candidate.output = Camera::Output();
            Parse_Camera(candidate);
            if (!MatchesTags(candidate.tags, sceneData->parseFilterTags))
                break;
            const bool ownView = candidate.output.given && !sceneData->clocklessAnimation;
            if (!ownView && sceneData->multipleCameras)
                Warning("This camera has no output and is not rendered: a scene with camera output items renders only the "
                        "cameras that have one.");
            else if ((sceneData->EffectiveLanguageVersion() >= 350) && !sceneData->clocklessAnimation && !ownView && mHadCamera)
                Warning("More than one camera in scene. Ignoring previous camera(s).");
            mHadCamera = true;
            mPlainCameras += ownView ? 0 : 1;
            sceneData->parsedCamera = candidate;
            if (ownView)
                Collect_Output_Camera(candidate);
            else if (sceneData->clocklessAnimation)
                sceneData->cameras.push_back(candidate);
        }
        END_CASE

        CASE (DECLARE_TOKEN)
            VersionWarning(295,"Should have '#' before 'declare'.");
            POV_EXPERIMENTAL_ASSERT(IsOkToDeclare());
            Parse_Declare(false, false);
        END_CASE

        CASE (INCLUDE_TOKEN)
            VersionWarning(295,"Should have '#' before 'include'.");
            POV_EXPERIMENTAL_ASSERT(IsOkToDeclare());
            Open_Include();
        END_CASE

        CASE (VERSION_TOKEN)
            VersionWarning(295,"Should have '#' before 'version'.");
            POV_EXPERIMENTAL_ASSERT(IsOkToDeclare());
            Parse_Version();
        END_CASE

        CASE (MAX_TRACE_LEVEL_TOKEN)
            if (sceneData->EffectiveLanguageVersion() >= 350)
            {
                PossibleError("'max_trace_level' should be in global_settings block.\n"
                                "Future versions may not support 'max_trace_level' outside global_settings.");
            }
            Global_Setting_Warn();
            Max_Trace_Level = (int)Parse_Float();
            Max_Trace_Level = max(1, Max_Trace_Level);
            Had_Max_Trace_Level = true;
            if(Max_Trace_Level > MAX_TRACE_LEVEL_LIMIT)
            {
                Warning("Maximum max_trace_level is %d but %d was specified.\n"
                            "Going to use max_trace_level %d.",
                            MAX_TRACE_LEVEL_LIMIT, Max_Trace_Level, MAX_TRACE_LEVEL_LIMIT);
                Max_Trace_Level = MAX_TRACE_LEVEL_LIMIT;
            }
        END_CASE

        CASE (MAX_INTERSECTIONS_TOKEN)
            Parse_Float();
            VersionWarning(370, "'max_intersections' is no longer needed and has no effect in POV-Ray v3.7 or later.");
        END_CASE

        CASE (DEFAULT_TOKEN)
            Parse_Default();
        END_CASE

        CASE (END_OF_FILE_TOKEN)
            EXIT
        END_CASE

        CASE (GLOBAL_SETTINGS_TOKEN)
            Parse_Global_Settings();
        END_CASE

        CASE (SCATTERING_FIELD_TOKEN)
            Parse_Scattering_Field(nullptr);
        END_CASE

        OTHERWISE
            UNGET
            Object = Parse_Object();
            if (Object == nullptr)
                Expectation_Error ("object or directive");
            // Filter_Tags prunes once the parse is over, so an object it will cut records its media, meshes and light emitters then
            const bool cut = (SelectTagged(Object, sceneData->parseFilterTags) != TagSelection::Whole);
            mDeferLightFits = cut;
            Post_Process (Object, nullptr);
            mDeferLightFits = false;
            if (!DropShutPortal(Object))
            {
                Remove_Subsurface_Without_Inside (Object);
                Link_To_Frame (Object);
                if (cut)
                    mFilteredPlacements.insert(Object);
                else
                {
                    RecordMediaFields(Object, nullptr);
                    if ((sceneData->meshPool != nullptr) && sceneData->parseFilterTags.specified)
                        QueuePlacedMeshes(Object);
                }
            }
            for (Portal *image : mPortalImages)
                Link_To_Frame(image);
            mPortalImages.clear();
        END_CASE
    END_EXPECT
}

void Parser::Parse_Snippet(const std::string& text, const UCS2String& fileName, std::vector<POV_LONG> lines)
{
    struct Snippet final
    {
        std::string text;
        IMemStream stream;
        Snippet(const std::string& t, const UCS2String& name) :
            text(t), stream(reinterpret_cast<const unsigned char*>(text.data()), text.size(), name) {}
    };
    auto snippet = std::make_shared<Snippet>(text, fileName);
    std::shared_ptr<IStream> stream(snippet, &snippet->stream);
    SetUncachedInputStream(stream);
    mTokenizer.SetStringEncoding(CharacterEncodingID::kUTF8);
    mTokenizer.SetLineMap(stream, std::move(lines));
    mHavePendingRawToken = false;
    mToken.End_Of_File = false;
    mToken.Unget_Token = false;
    Got_EOF = false;
    InvalidateCurrentToken();
    Parse_Frame_Items();
}

static void SetScatteringFieldMember(ObjectPtr object, bool member)
{
    object->scatteringFieldMember = member;
    if (CSG *csg = dynamic_cast<CSG *>(object))
        for (ObjectPtr child : csg->children)
            SetScatteringFieldMember(child, member);
}

// Two domains cross when they share inside points and neither holds the other: their bounds rule it out, else
// inside tests on a lattice over both bounds (a crossing thinner than a lattice step can pass unseen).
bool Parser::ScatteringDomainsCross(ObjectPtr a, ObjectPtr b)
{
    const BoundingBox &ba = a->BBox, &bb = b->BBox;
    Vector3d lo, hi;
    for (int axis = 0; axis < 3; axis++)
    {
        const DBL alo = ba.lowerLeft[axis], ahi = alo + ba.size[axis], blo = bb.lowerLeft[axis], bhi = blo + bb.size[axis];
        if ((ahi <= blo) || (bhi <= alo))
            return false;
        lo[axis] = std::min(alo, blo);
        hi[axis] = std::max(ahi, bhi);
    }
    constexpr int kSteps = 24;
    bool both = false, onlyA = false, onlyB = false;
    for (int i = 0; i < kSteps; i++)
        for (int j = 0; j < kSteps; j++)
            for (int k = 0; k < kSteps; k++)
            {
                const Vector3d p = lo + (hi - lo) * Vector3d((i + 0.5) / kSteps, (j + 0.5) / kSteps, (k + 0.5) / kSteps);
                const bool inA = Inside_Object(p, a, &mThreadData), inB = Inside_Object(p, b, &mThreadData);
                both = both || (inA && inB);
                onlyA = onlyA || (inA && !inB);
                onlyB = onlyB || (inB && !inA);
                if (both && onlyA && onlyB)
                    return true;
            }
    return false;
}

// A top-level scattering_field block, or with an object that object's own `scattering_field { member off }`.
void Parser::Parse_Scattering_Field(ObjectPtr object)
{
    // an object's block sets one flag; only a scene field needs its settings
    std::unique_ptr<ScatteringFieldSettings> field((object == nullptr) ? new ScatteringFieldSettings : nullptr);
    if (field)
        field->where = CurrentSourceLine();
    bool hadMember = false, hadDomain = false, hadMembers = false, hadModel = false, hadResolution = false,
         hadCells = false, hadSamples = false, hadReach = false, hadOrders = false, hadDirections = false, hadTags = false;
    auto fieldOnly = [&](const char *item) {
        if (object != nullptr)
            Error("'%s' belongs to a top-level scattering_field block; an object's scattering_field block takes only "
                  "'member on' or 'member off'.", item);
    };
    auto once = [&](bool& had, const char *item) {
        if (had)
            Error("A scattering_field block accepts only one '%s'.", item);
        had = true;
    };
    auto count = [&](const char *item, DBL lo, DBL hi) {
        const DBL value = Parse_Float();
        if (!std::isfinite(value) || (value != std::floor(value)) || (value < lo) || (value > hi))
            Error("Scattering field %s must be an integer from %.0f to %.0f.", item, lo, hi);
        return value;
    };

    auto parseDomain = [&]() {
        fieldOnly("domain");
        once(hadDomain, "domain");
        Parse_Begin();
        field->domain = Parse_Object();
        if (field->domain == nullptr)
            Expectation_Error("object");
        Parse_End();
        const ObjectPtr d = field->domain;
        Resolve_Mesh_Geometry(d);
        if (Test_Flag(d, INFINITE_FLAG) || !d->BBox.finite || !d->BBox.finiteInterior ||
            Test_Flag(d, INVERTED_FLAG) || (d->Type & PATCH_OBJECT) || (d->Type & NO_INSIDE_OBJECT))
            Error("A scattering_field domain must be a finite solid with an inside (a box, sphere, union of solids "
                  "and the like); its inside holds the field's members.");
    };

    Parse_Begin();
    if (object == nullptr)
    {
        EXPECT_ONE
            CASE5 (STRING_LITERAL_TOKEN, CHR_TOKEN, SUBSTR_TOKEN, STR_TOKEN, VSTR_TOKEN)
            CASE5 (CONCAT_TOKEN, STRUPR_TOKEN, STRLWR_TOKEN, DATETIME_TOKEN, STRING_ID_TOKEN)
                // a string named domain is the domain block when a brace follows
                if ((CurrentTokenText() == "domain") && Peek_Token(LEFT_CURLY_TOKEN))
                    parseDomain();
                else
                {
                    UNGET
                    char *name = Parse_C_String();
                    field->name = name;
                    POV_FREE(name);
                }
            END_CASE
            OTHERWISE
                UNGET
            END_CASE
        END_EXPECT
    }
    EXPECT
        CASE (SAMPLES_TOKEN)
            fieldOnly("samples");
            once(hadSamples, "samples");
            field->samples = (int)count("samples", 1, 65536);
        END_CASE

        CASE (CELLS_TOKEN)
            fieldOnly("cells");
            once(hadCells, "cells");
            if (hadResolution)
                Error("A scattering_field takes resolution or cells, not both: resolution sets the voxel edge, cells a voxel budget.");
            field->cells = count("cells", 1, 1.0e9);
        END_CASE

        CASE (TAGS_TOKEN)
            fieldOnly("tags");
            once(hadTags, "tags");
            Parse_Tags(field->tags);
        END_CASE

        OTHERWISE
            if (CurrentTokenText() == "member")
            {
                if (object == nullptr)
                    Error("'member' belongs in an object's scattering_field block, to take that object out of every field "
                          "(member off) or keep it in (member on).");
                once(hadMember, "member");
                SetScatteringFieldMember(object, Parse_Float() > 0.0);
            }
            else if (CurrentTokenText() == "domain")
            {
                parseDomain();
            }
            else if (CurrentTokenText() == "members")
            {
                fieldOnly("members");
                once(hadMembers, "members");
                Get_Token();
                if (CurrentTokenText() != "tagged")
                    Expectation_Error("tagged { ... } after members");
                Parse_Filter_Tags(field->members, "tagged");
            }
            else if (CurrentTokenText() == "model")
            {
                fieldOnly("model");
                once(hadModel, "model");
                Get_Token();
                if (CurrentTokenText() == "diffusion")
                    field->model = ScatteringModel::Diffusion;
                else if (CurrentTokenText() == "ordinates")
                    field->model = ScatteringModel::Ordinates;
                else if (CurrentTokenText() == "auto")
                    field->model = ScatteringModel::Auto;
                else
                    Error("Scattering field model must be diffusion (solids such as bricks), ordinates (sheets such as "
                          "leaves) or auto (chosen from the members).");
            }
            else if (CurrentTokenText() == "resolution")
            {
                fieldOnly("resolution");
                once(hadResolution, "resolution");
                if (hadCells)
                    Error("A scattering_field takes resolution or cells, not both: resolution sets the voxel edge, cells a voxel budget.");
                field->resolution = Parse_Float();
                if (!std::isfinite(field->resolution) || !(field->resolution > 0.0))
                    Error("Scattering field resolution is a voxel edge in mm and must be more than 0.");
            }
            else if (CurrentTokenText() == "reach_scale")
            {
                fieldOnly("reach_scale");
                once(hadReach, "reach_scale");
                field->reachScale = Parse_Float();
                if (!std::isfinite(field->reachScale) || !(field->reachScale > 0.0))
                    Error("Scattering field reach_scale must be more than 0; 1 is the physical reach.");
            }
            else if (CurrentTokenText() == "orders")
            {
                fieldOnly("orders");
                once(hadOrders, "orders");
                field->orders = (int)count("orders", 2, 64);
            }
            else if (CurrentTokenText() == "directions")
            {
                fieldOnly("directions");
                once(hadDirections, "directions");
                field->directions = (int)count("directions", 26, 26);
            }
            else
            {
                UNGET
                EXIT
            }
        END_CASE
    END_EXPECT
    Parse_End();

    if (object != nullptr)
    {
        if (!hadMember)
            Error("An object's scattering_field block needs 'member on' or 'member off'.");
        return;
    }
    if (!hadDomain)
        Error("A scattering_field needs a domain { object { ... } }: the shape whose inside holds its members.");
    if ((hadOrders || hadDirections) && (field->model == ScatteringModel::Diffusion))
        Error("orders and directions belong to model ordinates; a diffusion field carries every order at once.");
    if (!MatchesTags(field->tags, sceneData->parseFilterTags))
        return;
    for (const auto& other : sceneData->scatteringFields)
        if (ScatteringDomainsCross(field->domain, other->domain))
            Error("The scattering_field at %s overlaps the one at %s only partly; nest one domain inside the other or "
                  "keep them apart.", field->where.c_str(), other->where.c_str());
    sceneData->scatteringFields.push_back(std::move(field));
}

//******************************************************************************

void Parser::Parse_Global_Settings()
{
    Parse_Begin();
    EXPECT
        CASE (FILTER_TAGS_TOKEN)
            Parse_Filter_Tags(sceneData->defaultFilterTags);
        END_CASE

        CASE (IRID_WAVELENGTH_TOKEN)
            Parse_Wavelengths (sceneData->iridWavelengths);
        END_CASE

        CASE (CHARSET_TOKEN)
            Warning("Encountered 'charset' global setting. As of POV-Ray v3.8, this mechanism "
                    "of specifying character encoding is no longer supported, and future versions "
                    "may treat the presence of the setting as an error.");
            EXPECT_ONE
                CASE (ASCII_TOKEN)
                    sceneData->legacyCharset = LegacyCharset::kASCII;
                    if ((sceneData->EffectiveLanguageVersion() >= 350) &&
                        (sceneData->EffectiveLanguageVersion() <  380))
                    {
                        Warning("Encountered 'charset ascii' in a v3.5 or later legacy scene. "
                                "Behaviour with respect to non-ASCII characters (either encoded as "
                                "extended ASCII or using '\\uXXXX' notation) differs from previous "
                                "versions.");
                    }
                END_CASE
                CASE (UTF8_TOKEN)
                    sceneData->legacyCharset = LegacyCharset::kUTF8;
                END_CASE
                CASE (SYS_TOKEN)
                    sceneData->legacyCharset = LegacyCharset::kSystem;
                    Warning("Encountered 'charset sys'. Behaviour with respect to non-ASCII "
                            "characters (either encoded as extended ASCII or using '\\uXXXX' "
                            "notation) differs from previous versions.");
                END_CASE
                OTHERWISE
                    Expectation_Error ("charset type");
                END_CASE
            END_EXPECT
        END_CASE

        CASE (ASSUMED_GAMMA_TOKEN)
        {
            switch (sceneData->gammaMode)
            {
                case kPOVList_GammaMode_AssumedGamma36:
                case kPOVList_GammaMode_AssumedGamma37:
                    // they have explicitly set assumed_gamma, so we
                    // don't do any of the compatibility checks we normally do. issue a
                    // warning and continue on our way.
                    Warning("New instance of assumed_gamma ignored");
                    Parse_Gamma();
                    break;
                default:
                    if (sceneData->EffectiveLanguageVersion() < 370)
                        sceneData->gammaMode = kPOVList_GammaMode_AssumedGamma36;
                    else
                        sceneData->gammaMode = kPOVList_GammaMode_AssumedGamma37;
                    sceneData->workingGamma = Parse_Gamma();
                    sceneData->workingGammaToSRGB = TranscodingGammaCurve::Get(sceneData->workingGamma, SRGBGammaCurve::Get());
                    break;
            }
        }
        END_CASE

        CASE (MAX_TRACE_LEVEL_TOKEN)
        {
            int Trace_Level = (int)Parse_Float();
            Max_Trace_Level = max(1, Trace_Level);
            Had_Max_Trace_Level = true;
            if(Max_Trace_Level > MAX_TRACE_LEVEL_LIMIT)
            {
                Warning("Maximum max_trace_level is %d but %d was specified.\n"
                        "Going to use max_trace_level %d.",
                        MAX_TRACE_LEVEL_LIMIT, Max_Trace_Level, MAX_TRACE_LEVEL_LIMIT);
                Max_Trace_Level = MAX_TRACE_LEVEL_LIMIT;
            }
        }
        END_CASE

        CASE (ADC_BAILOUT_TOKEN)
            sceneData->parsedAdcBailout = Parse_Float ();
        END_CASE

        CASE (NUMBER_OF_WAVES_TOKEN)
            {
                int numberOfWaves = (int) Parse_Float ();
                if(numberOfWaves <=0)
                {
                    Warning("Illegal Value: number_of_waves must be greater than 0.\nChanged to 1.");
                    numberOfWaves = 1;
                }
                sceneData->numberOfWaves = numberOfWaves;
            }
        END_CASE

        CASE (MAX_INTERSECTIONS_TOKEN)
            Parse_Float();
            VersionWarning(370, "'max_intersections' is no longer needed and has no effect in POV-Ray v3.7 or later.");
        END_CASE

        CASE (NOISE_GENERATOR_TOKEN)
            sceneData->noiseGenerator = (int) Parse_Float();
            if (sceneData->noiseGenerator < kNoiseGen_Min || sceneData->noiseGenerator > kNoiseGen_Max)
                Error ("Value for noise_generator in global_settings must be between %i (inclusive) and %i (inclusive).", kNoiseGen_Min, kNoiseGen_Max);
            sceneData->explicitNoiseGenerator = true;
        END_CASE

        CASE (AMBIENT_LIGHT_TOKEN)
            Parse_Colour (sceneData->ambientLight);
        END_CASE

        CASE (PHOTONS_TOKEN)
            // TODO FIXME PHOTONS
            sceneData->photonSettings.minGatherCount = 20;
            sceneData->photonSettings.maxGatherCount = 100;
            sceneData->photonSettings.adcBailout = -1;  // use the normal adc bailout
            sceneData->photonSettings.Max_Trace_Level = -1; // use the normal max_trace_level

            sceneData->photonSettings.jitter = 0.4;
            sceneData->photonSettings.autoStopPercent = 0.5;

            sceneData->photonSettings.expandTolerance = 0.2;
            sceneData->photonSettings.minExpandCount = 35;

            sceneData->photonSettings.fileName.clear();
            sceneData->photonSettings.loadFile = false;

            sceneData->photonSettings.surfaceSeparation = 1.0;
            sceneData->photonSettings.globalSeparation = 1.0;

            sceneData->photonSettings.maxMediaSteps = 0;  // disable media photons by default
            sceneData->photonSettings.mediaSpacingFactor = 1.0;

            //  sceneData->photonSettings.photonReflectionBlur = false; // off by default

            sceneData->photonSettings.surfaceCount = 0;
            sceneData->photonSettings.method = 1;
            sceneData->photonSettings.quality = 1.0;
            sceneData->photonSettings.classicOptions = false;
            sceneData->photonSettings.qualitySpecified = false;
            sceneData->photonSettings.memory = 0.0;
            //  sceneData->photonSettings.globalCount = 0;

            sceneData->surfacePhotonMinGatherRad = -1;

            Parse_Begin();
            EXPECT
                CASE(METHOD_TOKEN)
                    {
                        const double method = Parse_Float();
                        if (method != 1.0 && method != 2.0)
                            Error("Photon method must be 1 (classic) or 2.");
                        sceneData->photonSettings.method = int(method);
                    }
                END_CASE

                CASE(RADIUS_TOKEN)
                    sceneData->photonSettings.classicOptions = true;
                    sceneData->surfacePhotonMinGatherRad = Allow_Float(-1.0);
                    Parse_Comma();
                    sceneData->surfacePhotonMinGatherRadMult = Allow_Float(1.0);
                    Parse_Comma();
                    sceneData->mediaPhotonMinGatherRad = Allow_Float(-1.0);
                    Parse_Comma();
                    sceneData->mediaPhotonMinGatherRadMult = Allow_Float(1.0);
                END_CASE

                CASE(SPACING_TOKEN)
                    sceneData->photonSettings.classicOptions = true;
                    sceneData->photonSettings.surfaceSeparation = Parse_Float();
                END_CASE

#ifdef GLOBAL_PHOTONS
                // TODO -- if we ever revive this, we need to choose a different keyword for this
                CASE(GLOBAL_TOKEN)
                    sceneData->photonSettings.globalCount = (int)Parse_Float();
                END_CASE
#endif

                CASE (EXPAND_THRESHOLDS_TOKEN)
                    sceneData->photonSettings.classicOptions = true;
                    sceneData->photonSettings.expandTolerance = Parse_Float(); Parse_Comma();
                    sceneData->photonSettings.minExpandCount = Parse_Float();
                    if (sceneData->photonSettings.expandTolerance < 0.0)
                    {
                        VersionWarning(100,"The first parameter of expand_thresholds must be greater than or equal to 0.\nSetting it to 0 now.");
                        sceneData->photonSettings.expandTolerance = 0.0;
                    }
                    if (sceneData->photonSettings.minExpandCount < 0)
                    {
                        VersionWarning(100,"The second parameter of expand_thresholds must be greater than or equal to 0.\nSetting it to 0 now.");
                        sceneData->photonSettings.minExpandCount = 0;
                    }
                END_CASE

                CASE (GATHER_TOKEN)
                    sceneData->photonSettings.classicOptions = true;
                    sceneData->photonSettings.minGatherCount = (int)Parse_Float();
                    Parse_Comma();
                    sceneData->photonSettings.maxGatherCount = (int)Parse_Float();
                END_CASE

                CASE (JITTER_TOKEN)
                    sceneData->photonSettings.classicOptions = true;
                    sceneData->photonSettings.jitter = Parse_Float();
                END_CASE

                CASE (COUNT_TOKEN)
                    sceneData->photonSettings.classicOptions = true;
                    sceneData->photonSettings.surfaceCount = (int)Parse_Float();
                END_CASE

                CASE (AUTOSTOP_TOKEN)
                    sceneData->photonSettings.classicOptions = true;
                    sceneData->photonSettings.autoStopPercent = Parse_Float();
                END_CASE

                CASE (ADC_BAILOUT_TOKEN)
                    sceneData->photonSettings.adcBailout = Parse_Float ();
                END_CASE

                CASE (MAX_TRACE_LEVEL_TOKEN)
                    sceneData->photonSettings.Max_Trace_Level = Parse_Float();
                END_CASE

                CASE(LOAD_FILE_TOKEN)
                    if (!sceneData->photonSettings.fileName.empty())
                    {
                        if(sceneData->photonSettings.loadFile)
                            VersionWarning(100,"Filename already given, using new name");
                        else
                            VersionWarning(100,"Cannot both load and save photon map. Now switching to load mode.");
                    }
                    sceneData->photonSettings.fileName = Parse_SysString(true);
                    sceneData->photonSettings.loadFile = true;
                END_CASE

                CASE(SAVE_FILE_TOKEN)
                    if (!sceneData->photonSettings.fileName.empty())
                    {
                        if(!sceneData->photonSettings.loadFile)
                            VersionWarning(100,"Filename already given, using new name");
                        else
                            VersionWarning(100,"Cannot both load and save photon map. Now switching to save mode.");
                    }
                    sceneData->photonSettings.fileName = Parse_SysString(true);
                    sceneData->photonSettings.loadFile = false;
                END_CASE

                CASE(MEDIA_TOKEN)
                    sceneData->photonSettings.maxMediaSteps = (int)Parse_Float(); Parse_Comma();
                    if (sceneData->photonSettings.maxMediaSteps<0)
                        Error("max media steps must be non-negative.");

                    sceneData->photonSettings.mediaSpacingFactor = Allow_Float(1.0);
                    if (sceneData->photonSettings.mediaSpacingFactor <= 0.0)
                        Error("media spacing factor must be greater than zero.");
                END_CASE

                OTHERWISE
                    if (CurrentTokenText() == "quality")
                    {
                        const double quality = Parse_Float();
                        if (!std::isfinite(quality) || quality <= 0.0 || quality > ProgressivePhotonBudget::maxQuality)
                            Error("Photon quality must be finite, greater than zero and at most 16384.");
                        sceneData->photonSettings.quality = quality;
                        sceneData->photonSettings.qualitySpecified = true;
                    }
                    else if ((CurrentTokenText() == "photon_memory") || (CurrentTokenText() == "memory"))
                    {
                        // the bare word read as a general budget; Max_Cache_Memory is that, and photon_memory names this cap
                        if (CurrentTokenText() == "memory")
                            Warning("'memory' in photons is deprecated: write photon_memory, which takes the same value in GB "
                                    "(10^9 bytes) and caps method 2 photon storage only; Max_Cache_Memory, in MB, sets the memory "
                                    "budget for every render cache.");
                        const double memory = Parse_Float();
                        const float stored = float(memory);
                        if (!std::isfinite(memory) || !std::isfinite(stored) || !(stored > 0.0f))
                            Error("Photon memory must be a finite number of gigabytes greater than zero and within the range of a 32-bit float.");
                        sceneData->photonSettings.memory = memory;
                    }
                    else
                    {
                        UNGET
                        EXIT
                    }
                END_CASE
            END_EXPECT

            // max_gather_count = 0  means no photon maps
            if (sceneData->photonSettings.Progressive() && sceneData->photonSettings.classicOptions)
                Error("Photon method 2 uses quality instead of count, spacing, gather, radius, jitter, autostop or expand_thresholds.");
            if (sceneData->photonSettings.method == 1 && sceneData->photonSettings.qualitySpecified)
                Error("Photon quality requires method 2.");
            if (sceneData->photonSettings.method == 1 && sceneData->photonSettings.memory > 0.0)
                Error("Photon memory requires method 2.");
            if (sceneData->photonSettings.maxGatherCount > 0)
                sceneData->photonSettings.photonsEnabled = true;
            else
                sceneData->photonSettings.photonsEnabled = false;

            if(sceneData->photonSettings.photonsEnabled)
            {
                // check for range errors
                if (sceneData->photonSettings.minGatherCount < 0)
                    Error("min_gather_count cannot be negative.");
                if (sceneData->photonSettings.maxGatherCount < 0)
                    Error("max_gather_count cannot be negative.");
                if (sceneData->photonSettings.minGatherCount > sceneData->photonSettings.maxGatherCount)
                    Error("min_gather_count must be less than max_gather_count.");
            }

            Parse_End();

            if(sceneData->photonSettings.photonsEnabled == false)
            {
                sceneData->photonSettings.photonsEnabled = false;
                Warning("A photons{}-block has been found but photons remain disabled because\n"
                        "the output quality is set to 8 or less.");
            }
        END_CASE


        CASE (RADIOSITY_TOKEN)
            // enable radiosity only if the user includes a "radiosity" token
            if((sceneData->radiositySettings.radiosityEnabled == false) && (sceneData->EffectiveLanguageVersion() < 350))
            {
                Warning("In POV-Ray v3.5 and later a radiosity{}-block will automatically\n"
                        "turn on radiosity if the output quality is set to 9 or higher.\n"
                        "Read the documentation to find out more about radiosity changes!");
            }
            sceneData->radiositySettings.radiosityEnabled = true;

            Parse_Begin();
            EXPECT
                CASE(LOAD_FILE_TOKEN)
                    PossibleError("In POV-Ray v3.7 and later 'load_file' has to be specified as\n"
                                  "an option on the command-line, in an INI file or in a dialog\n"
                                  "(on some platforms). The 'load_file' setting here will be ignored!\n"
                                  "Read the documentation to find out more about radiosity changes!");
                    {
                        char *tstr = Parse_C_String(true);
                        POV_FREE(tstr);
                    }
                END_CASE

                CASE(SAVE_FILE_TOKEN)
                    PossibleError("In POV-Ray v3.7 and later 'save_file' has to be specified as\n"
                                  "an option on the command-line, in an INI file or in a dialog\n"
                                  "(on some platforms). The 'save_file' setting here will be ignored!\n"
                                  "Read the documentation to find out more about radiosity changes!");
                    {
                        char *tstr = Parse_C_String(true);
                        POV_FREE(tstr);
                    }
                END_CASE

                CASE(ALWAYS_SAMPLE_TOKEN)
                    sceneData->radiositySettings.alwaysSample = ((int)Parse_Float() != 0);
                END_CASE

                CASE (PRETRACE_START_TOKEN)
                    sceneData->radiositySettings.pretraceStart = Parse_Float();
                    if ((sceneData->radiositySettings.pretraceStart <= 0.0) ||
                        (sceneData->radiositySettings.pretraceStart >  1.0))
                    {
                        Error("Radiosity pretrace start must be greater than 0 and no higher than 1.");
                    }
                END_CASE

                CASE (PRETRACE_END_TOKEN)
                    sceneData->radiositySettings.pretraceEnd = Parse_Float();
                    if ((sceneData->radiositySettings.pretraceEnd <= 0.0) ||
                        (sceneData->radiositySettings.pretraceEnd >  1.0))
                    {
                        Error("Radiosity pretrace end must be greater than 0 and no higher than 1.");
                    }
                END_CASE

                CASE (BRIGHTNESS_TOKEN)
                    if ((sceneData->radiositySettings.brightness = Parse_Float()) <= 0.0)
                    {
                        Error("Radiosity brightness must be a positive number.");
                    }
                END_CASE

                CASE (COUNT_TOKEN)
                    if (( sceneData->radiositySettings.count = (int)Parse_Float()) <= 0)
                    {
                        Error("Radiosity count must be a positive number.");
                    }
                    Parse_Comma();
                    sceneData->radiositySettings.directionPoolSize = (int)Allow_Float(max((long)RADIOSITY_MAX_SAMPLE_DIRECTIONS,sceneData->radiositySettings.count));
                    if (sceneData->radiositySettings.directionPoolSize < sceneData->radiositySettings.count)
                    {
                        Error("Radiosity count can not be more than direction pool size (count 2nd value).");
                    }
                END_CASE

                CASE (ERROR_BOUND_TOKEN)
                    if (( sceneData->radiositySettings.errorBound = Parse_Float()) <= 0.0)
                    {
                        Error("Radiosity error bound must be a positive number.");
                    }
                END_CASE

                CASE (GRAY_THRESHOLD_TOKEN)
                    sceneData->radiositySettings.grayThreshold = Parse_Float();
                    if (( sceneData->radiositySettings.grayThreshold < 0.0) || ( sceneData->radiositySettings.grayThreshold > 1.0))
                    {
                        Error("Radiosity gray threshold must be from 0.0 to 1.0.");
                    }
                END_CASE

                CASE (LOW_ERROR_FACTOR_TOKEN)
                    if (( sceneData->radiositySettings.lowErrorFactor = Parse_Float()) <= 0.0)
                    {
                        Error("Radiosity low error factor must be a positive number.");
                    }
                END_CASE

                CASE (MAXIMUM_REUSE_TOKEN)
                    sceneData->radiositySettings.maximumReuseSet = true;
                    if (( sceneData->radiositySettings.maximumReuse = Parse_Float()) <= 0.0)
                    {
                        Error("Radiosity maximum reuse must be a positive number.");
                    }
                END_CASE

                CASE (MINIMUM_REUSE_TOKEN)
                    sceneData->radiositySettings.minimumReuseSet = true;
                    if (( sceneData->radiositySettings.minimumReuse = Parse_Float()) < 0.0)
                    {
                        Error("Radiosity minimum reuse can not be a negative number.");
                    }
                END_CASE

                CASE (NEAREST_COUNT_TOKEN)
                    sceneData->radiositySettings.nearestCount = (int)Parse_Float();
                    if (( sceneData->radiositySettings.nearestCount < 1) ||
                        ( sceneData->radiositySettings.nearestCount > RadiosityFunction::MAX_NEAREST_COUNT))
                    {
                        Error("Radiosity nearest count must be a value from 1 to %d.", RadiosityFunction::MAX_NEAREST_COUNT);
                    }
                    Parse_Comma();
                    sceneData->radiositySettings.nearestCountAPT = (int)Allow_Float(0.0);
                    if (( sceneData->radiositySettings.nearestCountAPT < 0) ||
                        ( sceneData->radiositySettings.nearestCountAPT >= sceneData->radiositySettings.nearestCount))
                    {
                        Error("Radiosity nearest count for adaptive pretrace must be non-negative and smaller than general nearest count.");
                    }
                END_CASE

                CASE (RECURSION_LIMIT_TOKEN)
                    sceneData->radiositySettings.recursionLimit = (int)Parse_Float();
                    if ((sceneData->radiositySettings.recursionLimit < 1) || (sceneData->radiositySettings.recursionLimit > RadiosityFunction::DEPTH_MAX))
                    {
                        Error("Radiosity recursion limit must be in the range 1 to %d.", RadiosityFunction::DEPTH_MAX);
                    }
                END_CASE

                CASE (MAX_SAMPLE_TOKEN)
                    sceneData->radiositySettings.maxSample = Parse_Float();
                END_CASE

                CASE (ADC_BAILOUT_TOKEN)
                    if (( sceneData->radiositySettings.adcBailout = Parse_Float()) <= 0)
                    {
                        Error("ADC Bailout must be a positive number.");
                    }
                END_CASE

                CASE (NORMAL_TOKEN)
                    sceneData->radiositySettings.normal = ((int)Parse_Float() != 0);
                END_CASE

                CASE (MEDIA_TOKEN)
                    sceneData->radiositySettings.media = ((int)Parse_Float() != 0);
                END_CASE

                CASE (SUBSURFACE_TOKEN)
                    sceneData->radiositySettings.subsurface = ((int)Parse_Float() != 0);
                END_CASE

                CASE (BRILLIANCE_TOKEN)
                    sceneData->radiositySettings.brilliance = ((int)Parse_Float() != 0);
                END_CASE

                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT
            Parse_End();
        END_CASE
        CASE (HF_GRAY_16_TOKEN)
            Allow_Float(1.0);
            PossibleError("In POV-Ray v3.7 and later 'hf_gray_16' has to be specified as\n"
                          "an option on the command-line (e.g. '+FNg'), in an INI file\n"
                          "(e.g. 'Grayscale_Output=true'), or (on some platforms) in a dialog.\n"
                          "The 'hf_gray_16' setting here is ignored. See the documentation\n"
                          "for more details.");
        END_CASE

        CASE (MM_PER_UNIT_TOKEN)
            sceneData->mmPerUnit = Parse_Float ();
        END_CASE

        CASE (SUBSURFACE_TOKEN)
            sceneData->useSubsurface = true;
            Parse_Begin();
            EXPECT
                CASE(SAMPLES_TOKEN)
                    sceneData->subsurfaceSamplesDiffuse = (int)Parse_Float(); Parse_Comma();
                    sceneData->subsurfaceSamplesSingle = (int)Parse_Float();
                END_CASE

                CASE (RADIOSITY_TOKEN)
                    sceneData->subsurfaceUseRadiosity = ((int)Parse_Float() != 0);
                END_CASE

                CASE (METHOD_TOKEN)
                    sceneData->subsurfaceMethod = Parse_Int_With_Range(kSubsurfaceMethodSampled, kSubsurfaceMethodPointCloud, "subsurface method");
                    sceneData->explicitSubsurfaceMethod = true;
                END_CASE

                CASE (ERROR_BOUND_TOKEN)
                    sceneData->subsurfaceErrorBound = Parse_Float();
                    if (!(sceneData->subsurfaceErrorBound > 0.0))
                        Error("Subsurface error_bound must be greater than 0.");
                END_CASE

                OTHERWISE
                    if (CurrentTokenText() == "memory")
                    {
                        sceneData->subsurfaceMemory = Parse_Float();
                        if (!(sceneData->subsurfaceMemory >= 1.0))
                            Error("Subsurface memory must be at least 1 (MB).");
                    }
                    else if (CurrentTokenText() == "internal_paths")
                        sceneData->subsurfaceInternalPaths = ((int)Parse_Float() != 0);
                    else
                    {
                        UNGET
                        EXIT
                    }
                END_CASE
            END_EXPECT
            Parse_End();
        END_CASE

        CASE (REFRACTION_ANGLE_TOKEN)
            sceneData->refractionAngle = Parse_Float();
            if (!(sceneData->refractionAngle > 0.0) || !(sceneData->refractionAngle <= 45.0))
                Error("refraction_angle must be greater than 0 and at most 45 degrees.");
        END_CASE

        OTHERWISE
            if (CurrentTokenText() == "interface_texture")
            {
                Get_Token();
                const char *names[] = { "far", "near", "blend" };
                sceneData->interfaceTexture = kInterfaceTextureAuto;
                for (int mode = kInterfaceTextureFar; mode <= kInterfaceTextureBlend; mode++)
                    if (CurrentTokenText() == names[mode])
                        sceneData->interfaceTexture = mode;
                if (sceneData->interfaceTexture == kInterfaceTextureAuto)
                    Error("Expected blend, near or far after interface_texture.");
            }
            else if (CurrentTokenText() == "atmospheric_ior")
            {
                if (interiorSerial > 0)
                    Error("atmospheric_ior must come before the first object.");
                sceneData->atmosphereIOR = Parse_Float();
                if (!std::isfinite(sceneData->atmosphereIOR) || !(sceneData->atmosphereIOR > 0.0))
                    Error("atmospheric_ior must be greater than 0.");
                atmosphereIorSet = true;
            }
            else if (CurrentTokenText() == "atmospheric_dispersion")
            {
                if (interiorSerial > 0)
                    Error("atmospheric_dispersion must come before the first object.");
                sceneData->atmosphereDispersion = Parse_Float();
                if (!std::isfinite(sceneData->atmosphereDispersion) || !(sceneData->atmosphereDispersion > 0.0))
                    Error("atmospheric_dispersion must be greater than 0.");
            }
            else if (CurrentTokenText() == "mesh_cache")
            {
                UCS2 *dir = Parse_String(true);
                mMeshCacheDir = UCS2String(dir);
                POV_FREE(dir);
            }
            else
            {
                Reject_Nested_Item("global_settings", "global_settings");
                UNGET
                EXIT
            }
        END_CASE
    END_EXPECT
    Parse_End();
}

//******************************************************************************

// Method 1 reads the value as a spacing multiplier, method 2 as a share weight; either way zero or less clears the flag.
void Parser::Parse_Photon_Target(ObjectPtr Object)
{
    const DBL value = Allow_Float(1.0);
    Object->Ph_Density = value;
    if (!(std::isfinite(Object->Ph_Density) && Object->Ph_Density >= 0) && mInvalidPhotonTargetLine == 0)
    {
        mInvalidPhotonTarget = value;
        mInvalidPhotonTargetLine = std::max<POV_LONG>(1, CurrentFilePosition().line);
    }
    if (Object->Ph_Density > 0)
    {
        Set_Flag(Object, PH_TARGET_FLAG);
        CheckPassThru(Object, PH_TARGET_FLAG);
    }
    else
        Clear_Flag(Object, PH_TARGET_FLAG);
}

// be aware that this method may change the address of Object
// (this will only happen if Object is CSG and the invert_object keyword is parsed)
ObjectPtr Parser::Parse_Object_Mods (ObjectPtr Object)
{
    DBL V1, V2;
    Vector3d Min, Max;
    Vector3d Local_Vector;
    MATRIX Local_Matrix;
    TRANSFORM Local_Trans;
    BoundingBox BBox;
    TEXTURE *Local_Texture;
    TEXTURE *Local_Int_Texture;
    MATERIAL Local_Material;
    TransColour Local_Colour;
    char *s;

    EXPECT_CAT
        CASE(TAGS_TOKEN)
        {
            Parse_Tags(Object->tags, &Object->inheritTags);
        }
        END_CASE

        CASE(UV_MAPPING_TOKEN)
            /* if no texture than allow uv_mapping
               otherwise, warn user */
            if (Object->Texture == nullptr)
            {
                Set_Flag(Object, UV_FLAG);
            }
            else
            {
                Error ("uv_mapping must be specified before texture.");
            }
        END_CASE

        CASE(SPLIT_UNION_TOKEN)
            if (dynamic_cast<CSGUnion *>(Object) == nullptr) // FIXME
                Error("split_union found in non-union object.\n");

            (reinterpret_cast<CSG *>(Object))->do_split = (int)Parse_Float();
        END_CASE

        CASE(PHOTONS_TOKEN)
            Parse_Begin();
            EXPECT
                CASE(TARGET_TOKEN)
                    Parse_Photon_Target(Object);
                END_CASE

                CASE(REFRACTION_TOKEN)
                    if((int)Parse_Float())
                    {
                        Set_Flag(Object, PH_RFR_ON_FLAG);
                        Clear_Flag(Object, PH_RFR_OFF_FLAG);
                        CheckPassThru(Object, PH_RFR_ON_FLAG);
                    }
                    else
                    {
                        Clear_Flag(Object, PH_RFR_ON_FLAG);
                        Set_Flag(Object, PH_RFR_OFF_FLAG);
                    }
                END_CASE

                CASE(REFLECTION_TOKEN)
                    if((int)Parse_Float())
                    {
                        Set_Flag(Object, PH_RFL_ON_FLAG);
                        Clear_Flag(Object, PH_RFL_OFF_FLAG);
                    }
                    else
                    {
                        Clear_Flag(Object, PH_RFL_ON_FLAG);
                        Set_Flag(Object, PH_RFL_OFF_FLAG);
                    }
                END_CASE

                CASE(PASS_THROUGH_TOKEN)
                    if((int)Allow_Float(1.0))
                    {
                        Set_Flag(Object, PH_PASSTHRU_FLAG);
                        Clear_Flag(Object, PH_PASSTHRU_OFF_FLAG);
                        CheckPassThru(Object, PH_PASSTHRU_FLAG);
                    }
                    else
                    {
                        Clear_Flag(Object, PH_PASSTHRU_FLAG);
                        Set_Flag(Object, PH_PASSTHRU_OFF_FLAG);
                    }
                END_CASE

                CASE(COLLECT_TOKEN)
                    Bool_Flag (Object, PH_IGNORE_PHOTONS_FLAG, !(Allow_Float(1.0) > 0.0));
                END_CASE

                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT
            Parse_End();

        END_CASE

        CASE(CUTAWAY_TEXTURES_TOKEN)
            if (dynamic_cast<CSGIntersection *>(Object) == nullptr) // FIXME
                Error("cutaway_textures can only be used with intersection and difference.");
            Set_Flag(Object, CUTAWAY_TEXTURES_FLAG);
        END_CASE

        CASE_COLOUR_UNGET
            Parse_Colour (Local_Colour);
            if (sceneData->EffectiveLanguageVersion() < 150)
            {
                if (Object->Texture != nullptr)
                {
                    if (Object->Texture->Type == PLAIN_PATTERN)
                    {
                        Object->Texture->Pigment->Quick_Colour = Local_Colour;
                        END_CASE
                    }
                }
            }
            Warning("Quick color belongs in texture. Color ignored.");
        END_CASE

        CASE (TRANSLATE_TOKEN)
            Parse_Vector (Local_Vector);
            Compute_Translation_Transform(&Local_Trans, Local_Vector);
            Translate_Object (Object, Local_Vector, &Local_Trans);
        END_CASE

        CASE (ROTATE_TOKEN)
            Parse_Vector (Local_Vector);
            Compute_Rotation_Transform(&Local_Trans, Local_Vector);
            Rotate_Object (Object, Local_Vector, &Local_Trans);
        END_CASE

        CASE (SCALE_TOKEN)
            Parse_Scale_Vector (Local_Vector);
            Compute_Scaling_Transform(&Local_Trans, Local_Vector);
            Scale_Object (Object, Local_Vector, &Local_Trans);
        END_CASE

        CASE (TRANSFORM_TOKEN)
            Transform_Object(Object, Parse_Transform(&Local_Trans));
        END_CASE

        CASE (MATRIX_TOKEN)
            Parse_Matrix (Local_Matrix);
            Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
            Transform_Object (Object, &Local_Trans);
        END_CASE

        CASE (BOUNDED_BY_TOKEN)
            Leave_Lineage(Object);
            Parse_Begin ();
            if(!Object->Bound.empty())
                if(Object->Clip == Object->Bound)
                    Error ("Cannot add bounds after linking bounds and clips.");

            if (AllowToken(CLIPPED_BY_TOKEN))
            {
                if (!Object->Bound.empty())
                    Error("Cannot link clips with previous bounds.");
                Object->Bound = Object->Clip;
            }
            else
                Parse_Bound_Clip(Object->Bound);

            Parse_End ();
        END_CASE

        CASE (CLIPPED_BY_TOKEN)
            Leave_Lineage(Object);
            Parse_Begin ();
            if(!Object->Clip.empty())
                if(Object->Clip == Object->Bound)
                    Error ("Cannot add clips after linking bounds and clips.");

            if (AllowToken(BOUNDED_BY_TOKEN))
            {
                if (!Object->Clip.empty())
                    Error("Cannot link bounds with previous clips.");
                Object->Clip = Object->Bound;
            }
            else
            {
                Parse_Bound_Clip(Object->Clip);

                /* Compute quadric bounding box before transformations. [DB 8/94] */

                if (dynamic_cast<Quadric *>(Object) != nullptr)
                {
                    Min = Vector3d(-BOUND_HUGE);
                    Max = Vector3d(BOUND_HUGE);

                    (dynamic_cast<Quadric *>(Object))->Compute_BBox(Min, Max);
                }
            }

            Parse_End ();
        END_CASE

        CASE (TEXTURE_TOKEN)
            Object->Type |= TEXTURED_OBJECT;
            Parse_Begin ();
            Local_Texture = Parse_Texture ();
            Parse_End ();
            Link_Textures(&(Object->Texture), Local_Texture);
        END_CASE

        CASE (INTERIOR_TEXTURE_TOKEN)
            Object->Type |= TEXTURED_OBJECT;
            Parse_Begin ();
            Local_Int_Texture = Parse_Texture ();
            Parse_End ();
            Link_Textures(&(Object->Interior_Texture), Local_Int_Texture);
        END_CASE

        CASE (INTERIOR_TOKEN)
            Parse_Interior(Object->interior);
        END_CASE

        CASE (MATERIAL_TOKEN)
            Local_Material.Texture  = Object->Texture;
            Local_Material.Interior_Texture  = Object->Interior_Texture;
            Local_Material.interior = Object->interior;
            Parse_Material(&Local_Material);
            Object->Texture  = Local_Material.Texture;
            if ( Object->Texture )
            {
                Object->Type |= TEXTURED_OBJECT;
            }
            Object->Interior_Texture  = Local_Material.Interior_Texture;
            Object->interior = Local_Material.interior;
        END_CASE

        CASE3 (PIGMENT_TOKEN, NORMAL_TOKEN, FINISH_TOKEN)
            Object->Type |= TEXTURED_OBJECT;
            if (Object->Texture == nullptr)
                Object->Texture = Copy_Textures(Default_Texture);
            else
                if (Object->Texture->Type != PLAIN_PATTERN)
                    Link_Textures(&(Object->Texture), Copy_Textures(Default_Texture));
            UNGET
            EXPECT
                CASE (PIGMENT_TOKEN)
                    Parse_Begin ();
                    Parse_Pigment ( &(Object->Texture->Pigment) );
                    Parse_End ();
                END_CASE

                CASE (NORMAL_TOKEN)
                    Parse_Begin ();
                    Parse_Tnormal ( &(Object->Texture->Tnormal) );
                    Parse_End ();
                END_CASE

                CASE (FINISH_TOKEN)
                    Parse_Finish ( &(Object->Texture->Finish) );
                END_CASE

                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT
        END_CASE

        CASE (INVERSE_TOKEN)
            if (Object->Type & PATCH_OBJECT)
                Warning("Cannot invert a patch object.");

            // warning: Object->Invert will change the pointer if Object is CSG
            Object = Object->Invert();
            Leave_Lineage(Object);
        END_CASE

        CASE (STURM_TOKEN)
            if (!(Object->Type & STURM_OK_OBJECT))
                Not_With ("sturm","this object");
            Bool_Flag (Object, STURM_FLAG, (Allow_Float(1.0) > 0.0));
            Leave_Lineage(Object);
        END_CASE

        /* Object-Ray Options
           Do not intersect with camera rays [ENB 9/97] */
        CASE (NO_IMAGE_TOKEN)
            Bool_Flag (Object, NO_IMAGE_FLAG, (Allow_Float(1.0) > 0.0));
        END_CASE

        /* Object-Ray Options
           Do not intersect with reflection rays [ENB 9/97] */
        CASE (NO_REFLECTION_TOKEN)
            Bool_Flag (Object, NO_REFLECTION_FLAG, (Allow_Float(1.0) > 0.0));
        END_CASE

        /* Object-Ray Options
           Do not intersect with radiosity rays [CLi 5/09] */
        CASE (NO_RADIOSITY_TOKEN)
            Bool_Flag (Object, NO_RADIOSITY_FLAG, (Allow_Float(1.0) > 0.0));
        END_CASE

        CASE (NO_SHADOW_TOKEN)
            Set_Flag(Object, NO_SHADOW_FLAG);
        END_CASE

        CASE (LIGHT_SOURCE_TOKEN)
            Error("Light source must be defined using new syntax.");
        END_CASE

        CASE(HIERARCHY_TOKEN)
            if (!(Object->Type & HIERARCHY_OK_OBJECT))
                Not_With ("hierarchy", "this object");
            Bool_Flag (Object, HIERARCHY_FLAG, (Allow_Float(1.0) > 0.0));
        END_CASE

        CASE(HOLLOW_TOKEN)
            if ((sceneData->EffectiveLanguageVersion() >= 400) && !hollowDeprecationWarned)
            {
                Warning("'hollow' is deprecated from #version 4.0 in favour of media { mix add }, which it now sets where an\n"
                        "object's first medium gives no mix. It still lets fog and atmospheric media into the object.");
                hollowDeprecationWarned = true;
            }
            Bool_Flag (Object, HOLLOW_FLAG, (Allow_Float(1.0) > 0.0));
            Set_Flag (Object, HOLLOW_SET_FLAG);
            if ((dynamic_cast<CSGIntersection *>(Object) != nullptr) ||
                (dynamic_cast<CSGMerge *>(Object) != nullptr) ||
                (dynamic_cast<CSGUnion *>(Object) != nullptr))
            {
                Set_CSG_Children_Flag(Object, Test_Flag(Object, HOLLOW_FLAG), HOLLOW_FLAG, HOLLOW_SET_FLAG);
            }
        END_CASE

        CASE(DOUBLE_ILLUMINATE_TOKEN)
            Bool_Flag (Object, DOUBLE_ILLUMINATE_FLAG, (Allow_Float(1.0) > 0.0));
            if ((dynamic_cast<CSGIntersection *>(Object) != nullptr) ||
                (dynamic_cast<CSGMerge *>(Object) != nullptr) ||
                (dynamic_cast<CSGUnion *>(Object) != nullptr))
            {
                Set_CSG_Tree_Flag(Object, DOUBLE_ILLUMINATE_FLAG,Test_Flag(Object, DOUBLE_ILLUMINATE_FLAG));
            }
        END_CASE

        CASE(RADIOSITY_TOKEN)
#if 0
            Bool_Flag (Object, IGNORE_RADIOSITY_FLAG, !(Allow_Float(1.0) > 0.0));
#else
            Parse_Begin ();
            EXPECT
                CASE (IMPORTANCE_TOKEN)
                    Object->RadiosityImportance = Parse_Float ();
                    Object->RadiosityImportanceSet = true;
                    if ( (Object->RadiosityImportance <= 0.0) ||
                         (Object->RadiosityImportance >  1.0) )
                        Error("Radiosity importance must be greater than 0.0 and at most 1.0.");
                END_CASE

                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT
            Parse_End ();
#endif
        END_CASE

        CASE(SCATTERING_FIELD_TOKEN)
            Parse_Scattering_Field(Object);
        END_CASE

        CASE(SUBSURFACE_TOKEN)
            // the object's own subsurface point budget; the scene's #default otherwise; and the air gaps its light bridges
            Parse_Begin();
            EXPECT
                OTHERWISE
                    if (CurrentTokenText() == "domain_cells")
                        Object->subsurfaceDomainCells = Parse_Domain_Cells();
                    else if (CurrentTokenText() == "bridge_gaps")
                        Object->subsurfaceBridgeGaps = Parse_Bridge_Gaps();
                    else
                    {
                        UNGET
                        EXIT
                    }
                END_CASE
            END_EXPECT
            Parse_End();
        END_CASE

        CASE(DEBUG_TAG_TOKEN)
            s = Parse_C_String ();
#ifdef OBJECT_DEBUG_HELPER
            Object->Debug.Tag = s;
#endif
            POV_FREE (s);
        END_CASE

        OTHERWISE
            if (CurrentTokenText() == "lit_by_tags")
            {
                if (Object->Type & LIGHT_SOURCE_OBJECT)
                    Error("lit_by_tags chooses the lights that light an object; a light_source is not lit, so it cannot take one.");
                Object->litByTags = Parse_Lit_By_Tags();
            }
            else if (CurrentTokenText() == "light")
            {
                if (Object->Type & LIGHT_SOURCE_OBJECT)
                    Error("A light block makes a shape's surface a light; a light_source cannot take one.");
                if (Object->surfaceLight != nullptr)
                    Error("Only one surface light block allowed on an object.");
                Object->surfaceLight = Parse_Light(true);
            }
            else
            {
                Reject_Nested_Item("object", "an object");
                UNGET
                EXIT
            }
        END_CASE
    END_EXPECT

    /*
     * Assign bounding objects' bounding box to object
     * if object's bounding box is larger. [DB 9/94]
     */

    if ((!Object->Bound.empty() || !Object->Clip.empty()))
        Resolve_Mesh_Geometry(Object);
    for (ObjectPtr bound : Object->Bound)
        Resolve_Mesh_Geometry(bound);
    for (ObjectPtr clip : Object->Clip)
        Resolve_Mesh_Geometry(clip);

    if(!Object->Bound.empty())
    {
        /* Get bounding objects bounding box. */

        Min = Vector3d(-std::numeric_limits<DBL>::infinity());
        Max = Vector3d(std::numeric_limits<DBL>::infinity());
        bool bounded = false;

        for(vector<ObjectPtr>::iterator Sib = Object->Bound.begin(); Sib != Object->Bound.end(); Sib++)
        {
            if(!Test_Flag((*Sib), INVERTED_FLAG) && (*Sib)->BBox.finiteInterior)
            {
                bounded = true;
                Min[X] = max(Min[X], (DBL)((*Sib)->BBox.lowerLeft[X]));
                Min[Y] = max(Min[Y], (DBL)((*Sib)->BBox.lowerLeft[Y]));
                Min[Z] = max(Min[Z], (DBL)((*Sib)->BBox.lowerLeft[Z]));
                Max[X] = min(Max[X], (DBL)((*Sib)->BBox.lowerLeft[X] + (*Sib)->BBox.size[X]));
                Max[Y] = min(Max[Y], (DBL)((*Sib)->BBox.lowerLeft[Y] + (*Sib)->BBox.size[Y]));
                Max[Z] = min(Max[Z], (DBL)((*Sib)->BBox.lowerLeft[Z] + (*Sib)->BBox.size[Z]));
            }
        }

        Make_BBox_from_min_max(BBox, Min, Max, bounded);

        /* Get bounding boxes' volumes. */

        // TODO - Area is probably a better measure to decide which box is better.
        // TODO - Doesn't this mechanism prevent users from reliably overriding broken default boxes?
        BOUNDS_VOLUME(V1, BBox);
        BOUNDS_VOLUME(V2, Object->BBox);

        if (bounded && !Object->BBox.finiteInterior && (!Object->BBox.finite || V1 < V2))
        {
            BBox.finiteInterior = Object->BBox.finiteInterior;
            Object->BBox = BBox;
        }
    }

    /*
     * Assign clipping objects' bounding box to object
     * if object's bounding box is larger. [DB 9/94]
     */

    if(!Object->Clip.empty())
    {
        /* Get clipping objects bounding box. */

        Min = Vector3d(-std::numeric_limits<DBL>::infinity());
        Max = Vector3d(std::numeric_limits<DBL>::infinity());
        bool bounded = false;

        for(vector<ObjectPtr>::iterator Sib = Object->Clip.begin(); Sib != Object->Clip.end(); Sib++)
        {
            if(!Test_Flag((*Sib), INVERTED_FLAG) && (*Sib)->BBox.finiteInterior)
            {
                bounded = true;
                Min[X] = max(Min[X], (DBL)((*Sib)->BBox.lowerLeft[X]));
                Min[Y] = max(Min[Y], (DBL)((*Sib)->BBox.lowerLeft[Y]));
                Min[Z] = max(Min[Z], (DBL)((*Sib)->BBox.lowerLeft[Z]));
                Max[X] = min(Max[X], (DBL)((*Sib)->BBox.lowerLeft[X] + (*Sib)->BBox.size[X]));
                Max[Y] = min(Max[Y], (DBL)((*Sib)->BBox.lowerLeft[Y] + (*Sib)->BBox.size[Y]));
                Max[Z] = min(Max[Z], (DBL)((*Sib)->BBox.lowerLeft[Z] + (*Sib)->BBox.size[Z]));
            }
        }

        Make_BBox_from_min_max(BBox, Min, Max, bounded);

        /* Get bounding boxes' volumes. */

        // TODO - Area is probably a better measure to decide which box is better.
        BOUNDS_VOLUME(V1, BBox);
        BOUNDS_VOLUME(V2, Object->BBox);

        if (bounded && (!Object->BBox.finiteInterior || V1 < V2))
        {
            Object->BBox = BBox;
        }
    }

    if ((Object->Texture == nullptr) && (Object->Interior_Texture != nullptr))
        Error("Interior texture requires an exterior texture.");

    Parse_End ();

    return Object;
}

//******************************************************************************

void Parser::Parse_Matrix(MATRIX Matrix)
{
    int i, j;

    Parse_Angle_Begin();

    for (i = 0; i < 4; i++)
    {
        for (j = 0; j < 3; j++)
        {
            Matrix[i][j] = Parse_Float();
            Parse_Comma();
        }

        Matrix[i][3] = (i != 3 ? 0.0 : 1.0);
    }

    Parse_Angle_End();

    /* Check to see that we aren't scaling any dimension by zero */
    for (i = 0; i < 3; i++)
    {
        if (fabs(Matrix[0][i]) < EPSILON && fabs(Matrix[1][i]) < EPSILON &&
            fabs(Matrix[2][i]) < EPSILON)
        {
            Warning("Illegal matrix column: Scale by 0.0. Changed to 1.0.");
            Matrix[i][i] = 1.0;
        }
    }
}

//******************************************************************************

TRANSFORM *Parser::Parse_Transform(TRANSFORM *Trans)
{
    Get_Token();
    if(CurrentTrueTokenId() == TRANSFORM_ID_TOKEN)
    {
        /* using old "transform TRANS_IDENT" syntax */
        if (Trans == nullptr)
            Trans=Create_Transform();
        else
        {
            MIdentity (Trans->matrix);
            MIdentity (Trans->inverse);
        }
        Compose_Transforms(Trans, CurrentTokenDataPtr<TRANSFORM*>());
    }
    else
    {
        /* using new "transform {TRANS}" syntax */
        Unget_Token();
        Trans = Parse_Transform_Block(Trans);
    }
    return Trans;
}

//******************************************************************************

TRANSFORM *Parser::Parse_Transform_Block(TRANSFORM *New)
{
    MATRIX Local_Matrix;
    TRANSFORM Local_Trans;
    Vector3d Local_Vector;
    bool isInverse = false;

    Parse_Begin();
    if (New == nullptr)
        New = Create_Transform();
    else
    {
        MIdentity (New->matrix);
        MIdentity (New->inverse);
    }

    EXPECT
        CASE(INVERSE_TOKEN)
            isInverse = true;
        END_CASE

        CASE(TRANSFORM_ID_TOKEN)
            Compose_Transforms(New, CurrentTokenDataPtr<TRANSFORM*>());
        END_CASE

        CASE (TRANSFORM_TOKEN)
            Compose_Transforms(New, Parse_Transform(&Local_Trans));
        END_CASE

        CASE (TRANSLATE_TOKEN)
            Parse_Vector(Local_Vector);
            Compute_Translation_Transform(&Local_Trans, Local_Vector);
            Compose_Transforms(New, &Local_Trans);
        END_CASE

        CASE (ROTATE_TOKEN)
            Parse_Vector(Local_Vector);
            Compute_Rotation_Transform(&Local_Trans, Local_Vector);
            Compose_Transforms(New, &Local_Trans);
        END_CASE

        CASE (SCALE_TOKEN)
            Parse_Scale_Vector(Local_Vector);
            Compute_Scaling_Transform(&Local_Trans, Local_Vector);
            Compose_Transforms(New, &Local_Trans);
        END_CASE

        CASE (MATRIX_TOKEN)
            Parse_Matrix(Local_Matrix);
            Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
            Compose_Transforms(New, &Local_Trans);
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    Parse_End();

    if(isInverse == true)
    {
        MInvers(New->matrix, New->matrix);
        MInvers(New->inverse, New->inverse);
    }

    return (New);
}

//******************************************************************************

void Parser::Parse_Bound_Clip(vector<ObjectPtr>& dest, bool notexture)
{
    Vector3d Local_Vector;
    MATRIX Local_Matrix;
    TRANSFORM Local_Trans;
    ObjectPtr Current;
    vector<ObjectPtr> objects;

    while ((Current = Parse_Object()) != nullptr)
    {
        if((notexture == true) && (Current->Type & (TEXTURED_OBJECT+PATCH_OBJECT)))
            Error ("Illegal texture or patch in clip, bound, object or potential pattern.");
        objects.push_back(Current);
    }

    EXPECT
        CASE (TRANSLATE_TOKEN)
            Parse_Vector(Local_Vector);
            Compute_Translation_Transform(&Local_Trans, Local_Vector);
            for(vector<ObjectPtr>::iterator i = objects.begin(); i != objects.end(); i++)
            {
                Translate_Object(*i, Local_Vector, &Local_Trans);
            }
        END_CASE

        CASE (ROTATE_TOKEN)
            Parse_Vector(Local_Vector);
            Compute_Rotation_Transform(&Local_Trans, Local_Vector);
            for(vector<ObjectPtr>::iterator i = objects.begin(); i != objects.end(); i++)
            {
                Rotate_Object(*i, Local_Vector, &Local_Trans);
            }
        END_CASE

        CASE (SCALE_TOKEN)
            Parse_Scale_Vector(Local_Vector);
            Compute_Scaling_Transform(&Local_Trans, Local_Vector);
            for(vector<ObjectPtr>::iterator i = objects.begin(); i != objects.end(); i++)
            {
                Scale_Object(*i, Local_Vector, &Local_Trans);
            }
        END_CASE

        CASE (TRANSFORM_TOKEN)
            Parse_Transform(&Local_Trans);

            for(vector<ObjectPtr>::iterator i = objects.begin(); i != objects.end(); i++)
            {
                Transform_Object(*i, &Local_Trans);
            }
        END_CASE

        CASE (MATRIX_TOKEN)
            Parse_Matrix(Local_Matrix);
            Compute_Matrix_Transform(&Local_Trans, Local_Matrix);
            for(vector<ObjectPtr>::iterator i = objects.begin(); i != objects.end(); i++)
            {
                Transform_Object(*i, &Local_Trans);
            }
        END_CASE

        OTHERWISE
            UNGET
            EXIT
        END_CASE
    END_EXPECT

    if(objects.empty())
        Expectation_Error("object");

    for (ObjectPtr object : objects)
        Resolve_Mesh_Geometry(object);
    dest.insert(dest.end(), objects.begin(), objects.end());
}


/*****************************************************************************
*
* FUNCTION
*
*   Parse_Three_UVCoords
*
* INPUT
*
* OUTPUT
*
*   UV1..UV3 are the uv
*
* RETURNS
*
*   1 for successful read, 0 if UV_VECTORS_TOKEN not found
*
* AUTHOR
*
*   Nathan Kopp
*
* DESCRIPTION
*
*   Look for UV_VECTORS_TOKEN and then read in three UV coordinates
*
******************************************************************************/

bool Parser::Parse_Three_UVCoords(Vector2d& UV1, Vector2d& UV2, Vector2d& UV3)
{
    if (AllowToken(UV_VECTORS_TOKEN))
    {
        Parse_UV_Vect(UV1);  Parse_Comma();
        Parse_UV_Vect(UV2);  Parse_Comma();
        Parse_UV_Vect(UV3);
        return true;
    }
    else
    {
        UV1[0] = UV1[1] = 0.0;
        UV2[0] = UV2[1] = 0.0;
        UV3[0] = UV3[1] = 0.0;
        return false;
    }
}

//******************************************************************************

bool Parser::Parse_Comma (void)
{
    Get_Token();
    if (CurrentTrueTokenId() != COMMA_TOKEN)
    {
        UNGET
        return false;
    }
    else
        return true;
}

//******************************************************************************

bool Parser::AllowToken(TokenId tokenId)
{
    Get_Token();
    bool tokenMatches = (CurrentTrueTokenId() == tokenId);
    if (!tokenMatches)
        Unget_Token();
    return tokenMatches;
}

//******************************************************************************

bool Parser::Peek_Token (TokenId tokenId)
{
    Get_Token();
    bool tokenMatches = (CurrentTrueTokenId() == tokenId);
    Unget_Token();
    return tokenMatches;
}

//******************************************************************************

void Parser::Parse_Semi_Colon (bool force_semicolon)
{
    Get_Token();
    if (CurrentTrueTokenId() != SEMI_COLON_TOKEN)
    {
        UNGET
        if ((sceneData->EffectiveLanguageVersion() >= 350) && (force_semicolon == true))
        {
            Error("All #declares of float, vector, and color require semi-colon ';' at end if the\n"
                  "language version is set to v3.5 or higher.\n"
                  "Either add the semi-colon or set the language version to v3.1 or lower.");
        }
        else if (sceneData->EffectiveLanguageVersion() >= 310)
        {
            PossibleError("All #version and #declares of float, vector, and color require semi-colon ';' at end.");
        }
    }
}

//******************************************************************************

void Parser::Parse_Coeffs(int order, DBL *Coeffs)
{
    int i;

    Parse_Angle_Begin();

    Coeffs[0] = Parse_Float();
    for (i = 1; i < term_counts(order); i++)
    {
        Parse_Comma();
        Coeffs[i] = Parse_Float();
    }

    Parse_Angle_End();
}

//******************************************************************************

ObjectPtr Parser::Parse_Object_Id ()
{
    ObjectPtr Object = nullptr;

    if (AllowToken(OBJECT_ID_TOKEN))
    {
        Warn_State(OBJECT_TOKEN);
        const std::string where = "'" + CurrentTokenText() + "', " + CurrentSourceLine();
        Object = Copy_Object(CurrentTokenDataPtr<ObjectPtr>());
        Object->source = std::make_shared<const std::string>(where);
        Object = Parse_Object_Mods(Object);
    }

    return (Object);
}

//******************************************************************************

void Parser::Parse_Declare(bool is_local, bool after_hash)
{
    vector<LValue> lvalues;
    bool deprecated = false;
    bool deprecated_once = false;
    TokenId Previous;
    int Local_Index;
    SYM_ENTRY *Temp_Entry;
    bool allow_redefine = true;
    UCS2 *deprecation_message;
    bool tupleDeclare = false;
    bool lvectorDeclare = false;
    bool larrayDeclare = false;
    const bool semicolonOptional = after_hash && (Cond_Stack.size() == mOptionalSemicolonLevel);
    TokenId* numberPtr = nullptr;
    void** dataPtr = nullptr;
    bool optional = false;

    POV_EXPERIMENTAL_ASSERT(IsOkToDeclare());
    SetOkToDeclare(false);

    if ((sceneData->EffectiveLanguageVersion() >= 350) && (after_hash == false))
    {
        PossibleError("'declare' should be changed to '#declare'.\n"
                      "Future versions may not support 'declare' and may require '#declare'.");
    }

    if (is_local)
    {
        Local_Index = mSymbolStack.GetLocalTableIndex();
    }
    else
    {
        Local_Index = mSymbolStack.GetGlobalTableIndex();
    }

    LValue_Ok = true;

    EXPECT_ONE
        CASE (LEFT_PAREN_TOKEN)
            UNGET
            tupleDeclare = true;
        END_CASE
        CASE (LEFT_ANGLE_TOKEN)
            UNGET
            lvectorDeclare = true;
        END_CASE
        CASE (LEFT_CURLY_TOKEN)
            UNGET
            larrayDeclare = true;
        END_CASE
        OTHERWISE
            UNGET
        END_CASE
    END_EXPECT

    if (tupleDeclare)
    {
        Parse_Paren_Begin();
    }
    else if (lvectorDeclare)
    {
        Parse_Angle_Begin();
    }
    else if (larrayDeclare)
    {
        Parse_Begin();
    }

    for (bool more = true; more; /* body-controlled loop */)
    {
        deprecated = false;
        deprecated_once = false;
        numberPtr = nullptr;
        dataPtr = nullptr;
        optional = false;

        EXPECT
            CASE (DEPRECATED_TOKEN)
                deprecated = true;
                ALLOW(ONCE_TOKEN);
                if (CurrentTrueTokenId() == ONCE_TOKEN)
                    deprecated_once = true;
                deprecation_message = Parse_String(false, false);
            END_CASE

            CASE (OPTIONAL_TOKEN)
                optional = true;
            END_CASE

            OTHERWISE
                UNGET
                EXIT
            END_CASE
        END_EXPECT

        Previous = NOT_A_TOKEN;
        Temp_Entry = nullptr;

        EXPECT_ONE
            CASE (IDENTIFIER_TOKEN)
                POV_PARSER_ASSERT(!CurrentTokenIsHomogenousArrayElement());
                allow_redefine = true; // should actually be irrelevant downstream, thanks to Previous==IDENTIFIER_TOKEN
                if (CurrentTokenIsArrayElement())
                {
                    numberPtr = mToken.NumberPtr;
                    dataPtr   = mToken.DataPtr;
                    Previous  = CurrentTrueTokenId();
                }
                else
                {
                    if (CurrentTokenIsDictionaryElement())
                    {
                        if (is_local && !mSymbolStack.IsLocalTableIndex(mToken.context))
                            Error("Cannot use '#local' to assign a non-local array or dictionary element.");
                        Temp_Entry = mToken.table->Add_Symbol (CurrentTokenText(), IDENTIFIER_TOKEN);
                    }
                    else
                        Temp_Entry = mSymbolStack.Add_Symbol (Local_Index, CurrentTokenText(), IDENTIFIER_TOKEN);
                    numberPtr = &(Temp_Entry->Token_Number);
                    dataPtr   = &(Temp_Entry->Data);
                    Previous  = CurrentTrueTokenId();
                    if (deprecated)
                    {
                        Temp_Entry->deprecated = true;;
                        if (deprecated_once)
                            Temp_Entry->deprecatedOnce = true;
                        if (deprecation_message != nullptr)
                        {
                            UCS2String str(deprecation_message);
                            POV_FREE(deprecation_message);
                            Temp_Entry->Deprecation_Message = POV_STRDUP(UCS2toSysString(str).c_str());
                        }
                        else
                        {
                            char str[256];
                            sprintf(str, "Identifier '%.128s' was declared deprecated.", CurrentTokenText().c_str());
                            Temp_Entry->Deprecation_Message = POV_STRDUP(str);
                        }
                    }
                }
            END_CASE

            CASE3 (FILE_ID_TOKEN, MACRO_ID_TOKEN, PARAMETER_ID_TOKEN)
                // TODO - We should allow assignment if `is_local` is set and the identifier is non-local.
                Parse_Error(IDENTIFIER_TOKEN);
            END_CASE

            CASE2 (FUNCT_ID_TOKEN, VECTFUNCT_ID_TOKEN)
                // Issue an error, _except_ when assigning to a still-empty element of a function array.
                // TODO - We should allow assignment if `is_local` is set and the identifier is non-local.
                if ((!mToken.is_array_elem) || (*(mToken.DataPtr) != nullptr))
                    Error("Redeclaring functions is not allowed - #undef the function first!");
                // FALLTHROUGH

            // These are also used in Parse_Directive UNDEF_TOKEN section, Parse_Macro, and and Parse_For_Param,
            // and all these functions should accept exactly the same identifiers! [trf]
            CASE4 (NORMAL_ID_TOKEN, FINISH_ID_TOKEN, TEXTURE_ID_TOKEN, OBJECT_ID_TOKEN)
            CASE4 (COLOUR_MAP_ID_TOKEN, TRANSFORM_ID_TOKEN, CAMERA_ID_TOKEN, PIGMENT_ID_TOKEN)
            CASE4 (SLOPE_MAP_ID_TOKEN, NORMAL_MAP_ID_TOKEN, TEXTURE_MAP_ID_TOKEN, COLOUR_ID_TOKEN)
            CASE4 (PIGMENT_MAP_ID_TOKEN, MEDIA_ID_TOKEN, STRING_ID_TOKEN, INTERIOR_ID_TOKEN)
            CASE4 (DENSITY_MAP_ID_TOKEN, ARRAY_ID_TOKEN, DENSITY_ID_TOKEN, UV_ID_TOKEN)
            CASE4 (VECTOR_4D_ID_TOKEN, RAINBOW_ID_TOKEN, FOG_ID_TOKEN, SKYSPHERE_ID_TOKEN)
            CASE3 (MATERIAL_ID_TOKEN, SPLINE_ID_TOKEN, DICTIONARY_ID_TOKEN)
            CASE2 (VECTOR_ID_TOKEN, FLOAT_ID_TOKEN)
                if (is_local && !mSymbolStack.IsLocalTableIndex(mToken.context))
                {
                    if (CurrentTokenIsContainerElement())
                        Error ("Cannot use '#local' to assign a non-local array or dictionary element.");
                    allow_redefine = true; // should actually be irrelevant downstream, thanks to Previous==IDENTIFIER_TOKEN
                    Temp_Entry = mSymbolStack.Add_Symbol (Local_Index, CurrentTokenText(), IDENTIFIER_TOKEN);
                    numberPtr = &(Temp_Entry->Token_Number);
                    dataPtr   = &(Temp_Entry->Data);
                    Previous  = IDENTIFIER_TOKEN;
                }
                else
                {
                    allow_redefine = !CurrentTokenIsHomogenousArrayElement();
                    numberPtr = mToken.NumberPtr;
                    dataPtr   = mToken.DataPtr;
                    Previous  = CurrentTrueTokenId();
                }
            END_CASE

            CASE (EMPTY_ARRAY_TOKEN)
                POV_PARSER_ASSERT(mToken.is_array_elem);
                allow_redefine = true; // should actually be irrelevant downstream, thanks to Previous==EMPTY_ARRAY_TOKEN
                numberPtr = mToken.NumberPtr;
                dataPtr   = mToken.DataPtr;
                Previous  = CurrentTrueTokenId();
            END_CASE

            CASE4 (COMMA_TOKEN, RIGHT_PAREN_TOKEN, RIGHT_ANGLE_TOKEN, RIGHT_CURLY_TOKEN)
                if (tupleDeclare || lvectorDeclare || larrayDeclare)
                {
                    // when using tuple-style declare, it is legal to omit individual identifiers,
                    // in which case we evaluate the corresponding expression element but ignore
                    // the resulting value.
                    // We do this by assigning the resulting value to a dummy symbol entry.
                    allow_redefine = true; // should actually be irrelevant downstream, thanks to Previous=IDENTIFIER_TOKEN
                    Temp_Entry = SymbolTable::Create_Entry ("", DUMMY_SYMBOL_TOKEN);
                    numberPtr = &(Temp_Entry->Token_Number);
                    dataPtr = &(Temp_Entry->Data);
                    optional = true;
                    Previous = IDENTIFIER_TOKEN;
                    UNGET
                    END_CASE
                }
                // fall through

            OTHERWISE
                Parse_Error(IDENTIFIER_TOKEN);
            END_CASE
        END_EXPECT

        POV_PARSER_ASSERT((numberPtr != nullptr) || (mToken.NumberPtr == nullptr));
        POV_PARSER_ASSERT((dataPtr != nullptr) || (mToken.DataPtr == nullptr));

        LValue lvalue;
        lvalue.numberPtr = numberPtr;
        lvalue.dataPtr = dataPtr;
        lvalue.symEntry = Temp_Entry;
        lvalue.previous = Previous;
        lvalue.allowRedefine = allow_redefine;
        lvalue.optional = optional;
        lvalues.push_back(lvalue);

        if (lvectorDeclare && (lvalues.size() >= 5))
            more = false;
        else if (tupleDeclare || lvectorDeclare || larrayDeclare)
            more = AllowToken(COMMA_TOKEN);
        else
            more = false;
    }

    if (tupleDeclare)
    {
        Parse_Paren_End();
    }
    else if (lvectorDeclare)
    {
        Parse_Angle_End();
    }
    else if (larrayDeclare)
    {
        Parse_End();
    }

    LValue_Ok = false;

    GET (EQUALS_TOKEN)
    SetOkToDeclare(true);

    if (lvectorDeclare)
    {
        EXPRESS expr;
        int terms = 5;
        Parse_Express(expr, &terms);
        Promote_Express(expr,&terms,lvalues.size());
        for (int i = 0; i < lvalues.size(); ++i)
        {
            numberPtr = lvalues[i].numberPtr;
            dataPtr = lvalues[i].dataPtr;
            Previous = lvalues[i].previous;
            Temp_Entry = lvalues[i].symEntry;
            allow_redefine = lvalues[i].allowRedefine;

            *numberPtr = FLOAT_ID_TOKEN;
            Test_Redefine(Previous, numberPtr, *dataPtr, allow_redefine);
            *dataPtr = reinterpret_cast<void *>(Create_Float());
            *(reinterpret_cast<DBL *>(*dataPtr)) = expr[i];
        }
    }
    else if (larrayDeclare)
    {
        SYM_ENTRY *rvalue = SymbolTable::Create_Entry ("", DUMMY_SYMBOL_TOKEN);
        if (!Parse_RValue (IDENTIFIER_TOKEN, &(rvalue->Token_Number), &(rvalue->Data), nullptr, false, false, true, true, false, MAX_NUMBER_OF_TABLES) ||
            (rvalue->Token_Number != ARRAY_ID_TOKEN))
            Expectation_Error("array RValue");
        POV_ARRAY *a = reinterpret_cast<POV_ARRAY *>(rvalue->Data);
        if (a->maxDim != 0)
            Error ("cannot bulk-assign from multi-dimensional array");
        if (lvalues.size() > a->Sizes[0])
            Error ("array size mismatch");
        if (a->DataPtrs.empty())
            Error ("cannot assign from uninitialized array");

        for (int i = 0; i < lvalues.size(); ++i)
        {
            if (!a->HasElement(i))
                Error ("cannot assign from partially uninitialized array");

            numberPtr = lvalues[i].numberPtr;
            dataPtr = lvalues[i].dataPtr;
            Previous = lvalues[i].previous;
            Temp_Entry = lvalues[i].symEntry;
            allow_redefine = lvalues[i].allowRedefine;

            *numberPtr = a->ElementType(i);
            Test_Redefine(Previous, numberPtr, *dataPtr, allow_redefine);
            *dataPtr = SymbolTable::Copy_Identifier(a->DataPtrs[i], a->ElementType(i));
        }

        SymbolTable::Destroy_Entry (rvalue);
    }
    else
    {
        if (tupleDeclare)
        {
            Parse_Paren_Begin();
        }
        for (int i = 0; i < lvalues.size(); ++i)
        {
            numberPtr = lvalues[i].numberPtr;
            dataPtr = lvalues[i].dataPtr;
            Previous = lvalues[i].previous;
            Temp_Entry = lvalues[i].symEntry;
            allow_redefine = lvalues[i].allowRedefine;
            optional = lvalues[i].optional;

            if (i > 0)
            {
                GET (COMMA_TOKEN)
            }
            bool finalParameter = (i == lvalues.size()-1);
            if (!Parse_RValue (Previous, numberPtr, dataPtr, Temp_Entry, false, !tupleDeclare && !semicolonOptional, is_local, allow_redefine, true, MAX_NUMBER_OF_TABLES))
            {
                EXPECT_ONE
                    CASE (IDENTIFIER_TOKEN)
                        // an uninitialized identifier was passed
                        if (!optional)
                            Error("Cannot pass uninitialized identifier to non-optional LValue.");
                    END_CASE

                    CASE (RIGHT_PAREN_TOKEN)
                        if (!finalParameter)
                            // the parameter list was closed prematurely
                            Error("Expected %d RValues but only %d found.",lvalues.size(),i);
                        // the parameter was left empty
                        if (!optional)
                            Error("Cannot omit RValue for non-optional LValue.");
                        UNGET
                    END_CASE

                    CASE (COMMA_TOKEN)
                        // the parameter was left empty
                        if (!optional)
                            Error("Cannot omit RValue for non-optional LValue.");
                        UNGET
                    END_CASE

                    OTHERWISE
                        Expectation_Error("RValue to declare");
                    END_CASE
                END_EXPECT
            }
        }
        if (tupleDeclare)
        {
            Parse_Paren_End();
        }
    }

    // discard any dummy symbol entries we may have created as stand-in for omitted identifiers
    // in tuple-style declarations
    for (vector<LValue>::iterator i = lvalues.begin(); i != lvalues.end(); ++i)
    {
        if ((i->symEntry != nullptr) && (i->symEntry->Token_Number == DUMMY_SYMBOL_TOKEN))
            SymbolTable::Destroy_Entry (i->symEntry);
    }

    if ( after_hash )
    {
        POV_EXPERIMENTAL_ASSERT(IsOkToDeclare());
        SetOkToDeclare(false);
        ALLOW(SEMI_COLON_TOKEN);
        SetOkToDeclare(true);
    }
}

bool Parser::PassParameterByReference (int callingContext)
{
    if (mToken.is_dictionary_elem)
    {
        return true;
    }
    else
    {
        return (mToken.context <= callingContext);
    }
}

bool Parser::Parse_RValue (TokenId Previous, TokenId *NumberPtr, void **DataPtr, SYM_ENTRY *sym, bool ParFlag, bool SemiFlag, bool is_local, bool allow_redefine, bool allowUndefined, int old_table_index)
{
    EXPRESS Local_Express;
    RGBFTColour *Local_Colour;
    PIGMENT *Local_Pigment;
    TNORMAL *Local_Tnormal;
    FINISH *Local_Finish;
    TEXTURE *Local_Texture, *Temp_Texture;
    TRANSFORM *Local_Trans;
    ObjectPtr Local_Object;
    Camera *Local_Camera;
    vector<Media> Local_Media;
    PIGMENT *Local_Density;
    InteriorPtr* Local_Interior;
    MATERIAL *Local_Material;
    void *Temp_Data;
    POV_PARAM *New_Par;
    bool Found=true;
    POV_LONG Temp_Count = -1; // tokens are counted only when this is set to mTokenCount
    bool oldOkToDeclare = IsOkToDeclare();
    int Terms;
    bool function_identifier;
    bool callable_identifier;
    bool had_callable_identifier;
    SYM_ENTRY* symbol_entry;
    SymbolTable* symbol_entry_table;

    bool oldParseOptionalRVaue = parseOptionalRValue;
    parseOptionalRValue = allowUndefined;

    Get_Token();
    const bool taggedSelector = (CurrentTokenText() == "tagged") && Tagged_Selector_Follows();
    Unget_Token();
    if (taggedSelector)
    {
        Local_Object = Parse_Object();
        *NumberPtr = OBJECT_ID_TOKEN;
        Test_Redefine(Previous, NumberPtr, *DataPtr, allow_redefine);
        *DataPtr = reinterpret_cast<void *>(Local_Object);
        SetOkToDeclare(oldOkToDeclare);
        parseOptionalRValue = oldParseOptionalRVaue;
        return true;
    }

    EXPECT_ONE_CAT
        CASE4 (NORMAL_ID_TOKEN, FINISH_ID_TOKEN, TEXTURE_ID_TOKEN, OBJECT_ID_TOKEN)
        CASE4 (COLOUR_MAP_ID_TOKEN, TRANSFORM_ID_TOKEN, CAMERA_ID_TOKEN, PIGMENT_ID_TOKEN)
        CASE4 (SLOPE_MAP_ID_TOKEN,NORMAL_MAP_ID_TOKEN,TEXTURE_MAP_ID_TOKEN,ARRAY_ID_TOKEN)
        CASE4 (PIGMENT_MAP_ID_TOKEN, MEDIA_ID_TOKEN,INTERIOR_ID_TOKEN,DENSITY_ID_TOKEN)
        CASE4 (DENSITY_MAP_ID_TOKEN, RAINBOW_ID_TOKEN, FOG_ID_TOKEN, SKYSPHERE_ID_TOKEN)
        CASE4 (MATERIAL_ID_TOKEN, STRING_ID_TOKEN, DICTIONARY_ID_TOKEN, EXPRESSIONS_ID_TOKEN)
            if ((ParFlag) && PassParameterByReference (old_table_index))
            {
                // pass by reference
                New_Par            = reinterpret_cast<POV_PARAM *>(POV_MALLOC(sizeof(POV_PARAM),"parameter"));
                New_Par->NumberPtr = mToken.NumberPtr;
                New_Par->DataPtr   = mToken.DataPtr;
                *NumberPtr = PARAMETER_ID_TOKEN;
                *DataPtr   = reinterpret_cast<void *>(New_Par);
            }
            else
            {
                // pass by value
                Temp_Data  = SymbolTable::Copy_Identifier(*mToken.DataPtr, *mToken.NumberPtr);
                *NumberPtr = *mToken.NumberPtr;
                Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                *DataPtr   = Temp_Data;
            }
        END_CASE

        CASE (IDENTIFIER_TOKEN)
            if (CurrentTokenText() == "expressions")
            {
                Temp_Data  = Parse_Skein_Group();
                *NumberPtr = EXPRESSIONS_ID_TOKEN;
                Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                *DataPtr   = Temp_Data;
            }
            else if (allowUndefined)
            {
                Found = false;
                UNGET
            }
            else
            {
                Error("Cannot assign uninitialized identifier.");
            }
        END_CASE

        CASE_COLOUR_RAW // no UNGET here
            if ((CurrentTrueTokenId() != COLOUR_ID_TOKEN) || (sceneData->EffectiveLanguageVersion() < 350))
            {
                UNGET
                Local_Colour  = Create_Colour();
                SetOkToDeclare(false);
                Parse_Colour (*Local_Colour);
                if (SemiFlag)
                {
                    Parse_Semi_Colon(true);
                }
                *NumberPtr    = COLOUR_ID_TOKEN;
                Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                *DataPtr      = reinterpret_cast<void *>(Local_Colour);
                END_CASE
            }
            // intentional to allow color dot expressions as macro parameters if #version is 3.5 or higher [trf]
            // FALLTHROUGH
        FALLTHROUGH_CASE

        CASE_VECTOR_UNGET
            // It seems very few people understand what is going on here, so let me try to
            // explain it. All comments below [1] are mine [2] and they are based on how I think it
            // works and understand it. As I didn't write most of the code I cannot really
            // tell for sure, so if anybody finds incorrect comments please let me know!
            // BTW, when saying #declare it always implies "or #local" :-)

            // [1] That's most certainly no longer true. [CLi]
            // [2] Who is "me" anyway? [CLi]

            // determine the type of the first identifier
            function_identifier = (CurrentTrueTokenId() == FUNCT_ID_TOKEN) ||
                                  (CurrentTrueTokenId() == VECTFUNCT_ID_TOKEN);
            callable_identifier = function_identifier ||
                                  (CurrentTrueTokenId() == SPLINE_ID_TOKEN);

            // don't allow #declares from here
            SetOkToDeclare(false);

            // if what follows could be a function/spline call or
            // is a macro parameter taking a float, vector or ids
            // of a float, vector or color then count the tokens
            // found between now and the time when the function
            // Parse_Unknown_Vector returns
            if (callable_identifier || (ParFlag && ((CurrentTrueTokenId()==FLOAT_ID_TOKEN)     ||
                                                    (CurrentTrueTokenId()==VECTOR_ID_TOKEN)    ||
                                                    (CurrentTrueTokenId()==VECTOR_4D_ID_TOKEN) ||
                                                    (CurrentTrueTokenId()==UV_ID_TOKEN)        ||
                                                    (CurrentTrueTokenId()==COLOUR_ID_TOKEN))))
            {
                Temp_Count = mTokenCount;
            }

            // assume no callable identifier (that is a function or spline identifier) has been found
            had_callable_identifier = false;

            // [CLi] If we're dealing with a local symbol, Parse_Unknown_Vector may cause it to drop out of scope,
            // so we claim dibs on it until we're done.
            // TODO - this is a bit hackish; ideally, if the Token is a symbol we should have it store the SYM_ENTRY pointer,
            // so we don't need to look it up again via name.
            if ((CurrentTrueTokenId() == FUNCT_ID_TOKEN)     || (CurrentTrueTokenId() == VECTFUNCT_ID_TOKEN) ||
                (CurrentTrueTokenId() == SPLINE_ID_TOKEN)    || (CurrentTrueTokenId() == UV_ID_TOKEN)        ||
                (CurrentTrueTokenId() == VECTOR_4D_ID_TOKEN) || (CurrentTrueTokenId() == COLOUR_ID_TOKEN))
            {
                symbol_entry = mToken.table->Find_Symbol (CurrentTokenText().c_str());
                if (symbol_entry)
                {
                    symbol_entry_table = mToken.table;
                    SymbolTable::Acquire_Entry_Reference(symbol_entry);
                }
            }
            else
            {
                symbol_entry = nullptr;
            }

            // parse the expression and determine if it was a callable identifier
            Terms = Parse_Unknown_Vector (Local_Express, true, &had_callable_identifier);

            // if in a #declare force a semicolon at the end
            // (but don't "eat" it yet, `Parse_Declare` will take care of that)
            if (SemiFlag)
            {
                Parse_Semi_Colon(true);
                UNGET
            }

            // get the number of tokens found
            Temp_Count = (Temp_Count < 0) ? 0 : mTokenCount - Temp_Count;

            if ((Temp_Count != 1) && had_callable_identifier)
                // no tokens have been found or a function call had no parameters in parenthesis
                Error("Identifier expected, incomplete function call or spline call found instead.");

            if ((Temp_Count == 1) && PassParameterByReference (old_table_index))
            {
                // only one identifier token has been found so pass it by reference
                // It is important that functions are passed by value and not by reference! [trf]
                if(!ParFlag || function_identifier)
                {
                    // pass by value
                    Temp_Data  = SymbolTable::Copy_Identifier(*mToken.DataPtr, *mToken.NumberPtr);
                    *NumberPtr = *mToken.NumberPtr;
                    Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                    *DataPtr   = Temp_Data;
                }
                else
                {
                    // pass by reference
                    New_Par            = reinterpret_cast<POV_PARAM *>(POV_MALLOC(sizeof(POV_PARAM),"parameter"));
                    New_Par->NumberPtr = mToken.NumberPtr;
                    New_Par->DataPtr   = mToken.DataPtr;

                    *NumberPtr = PARAMETER_ID_TOKEN;
                    *DataPtr   = reinterpret_cast<void *>(New_Par);
                }
            }
            else // an expression has been found, so create a new identifier
            {
                switch(Terms)
                {
                    case 1:
                        *NumberPtr = FLOAT_ID_TOKEN;
                        Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                        *DataPtr   = reinterpret_cast<void *>(Create_Float());
                        *(reinterpret_cast<DBL *>(*DataPtr))  = Local_Express[X];
                        break;

                    case 2:
                        *NumberPtr = UV_ID_TOKEN;
                        Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                        *DataPtr   = reinterpret_cast<void *>(new Vector2d(Local_Express));
                        break;

                    case 3:
                        *NumberPtr = VECTOR_ID_TOKEN;
                        Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                        *DataPtr   = reinterpret_cast<void *>(new Vector3d(Local_Express));
                        break;

                    case 4:
                        *NumberPtr = VECTOR_4D_ID_TOKEN;
                        Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                        *DataPtr   = reinterpret_cast<void *>(Create_Vector_4D());
                        Assign_Vector_4D(reinterpret_cast<DBL *>(*DataPtr), Local_Express);
                        break;

                    case 5:
                        *NumberPtr    = COLOUR_ID_TOKEN;
                        Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                        *DataPtr      = reinterpret_cast<void *>(Create_Colour());
                        (*reinterpret_cast<RGBFTColour *>(*DataPtr)).Set(Local_Express, 5);
                        break;
                }
            }
            if (symbol_entry)
                SymbolTable::Release_Entry_Reference (symbol_entry);
        END_CASE

        CASE (PIGMENT_TOKEN)
            Local_Pigment = Copy_Pigment(Default_Texture->Pigment);
            Parse_Begin ();
            Parse_Pigment (&Local_Pigment);
            Parse_End ();
            *NumberPtr = PIGMENT_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = reinterpret_cast<void *>(Local_Pigment);
        END_CASE

        CASE (NORMAL_TOKEN)
            Local_Tnormal = Copy_Tnormal(Default_Texture->Tnormal);
            Parse_Begin ();
            Parse_Tnormal (&Local_Tnormal);
            Parse_End ();
            *NumberPtr = NORMAL_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = reinterpret_cast<void *>(Local_Tnormal);
        END_CASE

        CASE (FINISH_TOKEN)
            Local_Finish = Copy_Finish(Default_Texture->Finish);
            Parse_Finish (&Local_Finish);
            *NumberPtr = FINISH_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = reinterpret_cast<void *>(Local_Finish);
        END_CASE

        CASE (CAMERA_TOKEN)
            Local_Camera = new Camera(Default_Camera);
            Parse_Camera (*Local_Camera);
            *NumberPtr = CAMERA_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = reinterpret_cast<void *>(Local_Camera);
        END_CASE

        CASE (TEXTURE_TOKEN)
            Parse_Begin ();
            Local_Texture = Parse_Texture ();
            Parse_End ();
            Temp_Texture = nullptr;
            Link_Textures(&Temp_Texture, Local_Texture);
            SetOkToDeclare(false);
            EXPECT
                CASE (TEXTURE_TOKEN)
                    Parse_Begin ();
                    Local_Texture = Parse_Texture ();
                    Parse_End ();
                    Link_Textures(&Temp_Texture, Local_Texture);
                END_CASE

                OTHERWISE
                    UNGET
                    EXIT
                END_CASE
            END_EXPECT

            *NumberPtr    = TEXTURE_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr      = reinterpret_cast<void *>(Temp_Texture);
        END_CASE

        CASE (COLOUR_MAP_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(new ColourBlendMapPtr(Parse_Colour_Map<ColourBlendMap> ()));
            *NumberPtr = COLOUR_MAP_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (PIGMENT_MAP_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(new PigmentBlendMapPtr(Parse_Blend_Map<PigmentBlendMap> (kBlendMapType_Pigment,NO_PATTERN)));
            *NumberPtr = PIGMENT_MAP_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (SPLINE_TOKEN)
            mExperimentalFlags.spline = true;
            Parse_Begin();
            Temp_Data  = reinterpret_cast<void *>(Parse_Spline());
            Parse_End();
            *NumberPtr = SPLINE_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (DENSITY_MAP_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(new PigmentBlendMapPtr(Parse_Blend_Map<PigmentBlendMap> (kBlendMapType_Density,NO_PATTERN)));
            *NumberPtr = DENSITY_MAP_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (SLOPE_MAP_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(new SlopeBlendMapPtr(Parse_Blend_Map<SlopeBlendMap> (kBlendMapType_Slope,NO_PATTERN)));
            *NumberPtr = SLOPE_MAP_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (TEXTURE_MAP_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(new TextureBlendMapPtr(Parse_Blend_Map<TextureBlendMap> (kBlendMapType_Texture,NO_PATTERN)));
            *NumberPtr = TEXTURE_MAP_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (NORMAL_MAP_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(new NormalBlendMapPtr(Parse_Blend_Map<NormalBlendMap> (kBlendMapType_Normal,NO_PATTERN)));
            *NumberPtr = NORMAL_MAP_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (RAINBOW_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(Parse_Rainbow());
            *NumberPtr = RAINBOW_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (FOG_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(Parse_Fog());
            *NumberPtr = FOG_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (MEDIA_TOKEN)
            Parse_Media(Local_Media);
            Temp_Data  = reinterpret_cast<void *>(new Media(Local_Media.front()));
            *NumberPtr = MEDIA_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (DENSITY_TOKEN)
            Local_Density = nullptr;
            Parse_Begin ();
            Parse_Media_Density_Pattern (&Local_Density);
            Parse_End ();
            *NumberPtr = DENSITY_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = reinterpret_cast<void *>(Local_Density);
        END_CASE

        CASE (INTERIOR_TOKEN)
            Local_Interior = new InteriorPtr;
            Parse_Interior(*Local_Interior);
            Temp_Data  = reinterpret_cast<void *>(Local_Interior);
            *NumberPtr = INTERIOR_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (MATERIAL_TOKEN)
            Local_Material = Create_Material();
            Parse_Material(Local_Material);
            Temp_Data  = reinterpret_cast<void *>(Local_Material);
            *NumberPtr = MATERIAL_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (SKYSPHERE_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(Parse_Skysphere());
            *NumberPtr = SKYSPHERE_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (FUNCTION_TOKEN)
            // Do NOT allow to redefine functions! [trf]
            //   #declare foo = function(x) { x }
            //   #declare foo = function(x) { foo(x) } // Error!
            // Reason: Code like this would be unreadable but possible. Is it
            // a recursive function or not? - It is not recursive because the
            // foo in the second line refers to the first function, which is
            // not logical. Further, recursion is not supported in current POV-Ray
            // anyway. However, allowing such code now would cause problems
            // implementing recursive functions in future versions!
            if (sym != nullptr)
                Temp_Data  = reinterpret_cast<void *>(new AssignableFunction(
                    Parse_DeclareFunction(NumberPtr, sym->name.c_str(), is_local),
                    mpFunctionVM));
            else
                Temp_Data  = reinterpret_cast<void *>(new AssignableFunction(
                    Parse_DeclareFunction(NumberPtr, nullptr, is_local),
                    mpFunctionVM));
            Test_Redefine(Previous, NumberPtr, *DataPtr, false);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (TRANSFORM_TOKEN)
            Local_Trans = Parse_Transform ();
            *NumberPtr  = TRANSFORM_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr    = reinterpret_cast<void *>(Local_Trans);
        END_CASE

        CASE5 (STRING_LITERAL_TOKEN,CHR_TOKEN,SUBSTR_TOKEN,STR_TOKEN,VSTR_TOKEN)
        CASE4 (CONCAT_TOKEN,STRUPR_TOKEN,STRLWR_TOKEN,DATETIME_TOKEN)
            UNGET
            Temp_Data  = Parse_String();
            *NumberPtr = STRING_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (ARRAY_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(Parse_Array_Declare());
            *NumberPtr = ARRAY_ID_TOKEN;
            Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        CASE (DICTIONARY_TOKEN)
            Temp_Data  = reinterpret_cast<void *>(Parse_Dictionary_Declare());
            *NumberPtr = DICTIONARY_ID_TOKEN;
            Test_Redefine (Previous,NumberPtr,*DataPtr, allow_redefine);
            *DataPtr   = Temp_Data;
        END_CASE

        OTHERWISE
            UNGET
            Local_Object = Parse_Object ();
            Found = (Local_Object != nullptr);
            if (Found)
            {
                *NumberPtr   = OBJECT_ID_TOKEN;
                Test_Redefine(Previous,NumberPtr,*DataPtr, allow_redefine);
                *DataPtr     = reinterpret_cast<void *>(Local_Object);
            }
        END_CASE

    END_EXPECT

    SetOkToDeclare(oldOkToDeclare);
    parseOptionalRValue = oldParseOptionalRVaue;
    return(Found);
}

//******************************************************************************

void Parser::Link(ObjectPtr New_Object, vector<ObjectPtr>& Object_List_Root)
{
    Object_List_Root.push_back(New_Object);
}

//******************************************************************************

void Parser::Link_Textures (TEXTURE **Old_Textures, TEXTURE *New_Textures)
{
    TEXTURE *Layer;

    if (New_Textures == nullptr)
        return;

    if (*Old_Textures != nullptr)
    {
        if ((*Old_Textures)->Type != PLAIN_PATTERN)
        {
            Error("Cannot layer over a patterned texture.");
        }
    }
    for (Layer = New_Textures; Layer->Next != nullptr; Layer = Layer->Next)
    {
        /* NK layers - 1999 June 10 - for backwards compatibility with layered textures */
        if(sceneData->EffectiveLanguageVersion() <= 310)
            Convert_Filter_To_Transmit(Layer->Pigment);
    }

    /* NK layers - 1999 Nov 16 - for backwards compatibility with layered textures */
    if ((sceneData->EffectiveLanguageVersion() <= 310) && (*Old_Textures != nullptr))
        Convert_Filter_To_Transmit(Layer->Pigment);

    Layer->Next = *Old_Textures;
    *Old_Textures = New_Textures;

    if ((New_Textures->Type != PLAIN_PATTERN) && (New_Textures->Next != nullptr))
    {
        Error("Cannot layer a patterned texture over another.");
    }
}

/*****************************************************************************
*
* FUNCTION
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
* DESCRIPTION
*
* CHANGES
*
*    Changed macro ALLOW_REDEFINE to parameter which defaults to true [trf]
*
******************************************************************************/

void Parser::Test_Redefine(TokenId Previous, TokenId *NumberPtr, void *Data, bool allow_redefine)
{
    if ((Previous == IDENTIFIER_TOKEN) || (Previous == EMPTY_ARRAY_TOKEN))
    {
        return;
    }
    /* NK 1998 - allow user to redefine all identifiers! */
    if( allow_redefine)
    {
        SymbolTable::Destroy_Ident_Data(Data, Previous);
    }
    else
    {
        if (Previous == *NumberPtr)
        {
            SymbolTable::Destroy_Ident_Data(Data,*NumberPtr);
        }
        else
        {
            const char *oldt, *newt;

            oldt = Get_Token_String (Previous);
            newt = Get_Token_String (*NumberPtr);
            *NumberPtr = Previous;

            Error ("Attempted to redefine %s as %s.", oldt, newt);
        }
    }
}

//******************************************************************************

void Parser::Parse_Error(TokenId Token_Id)
{
    Expectation_Error(Get_Token_String(Token_Id));
}

//******************************************************************************

void Parser::Found_Instead_Error(const char *exstr, const char *extokstr)
{
    const char *found;

    switch (CurrentCategorizedTokenId())
    {
        case IDENTIFIER_TOKEN:
            Error("%s '%s', undeclared identifier '%s' found instead", exstr, extokstr, CurrentTokenText().c_str());
            break;
        case VECTOR_TOKEN_CATEGORY:
            found = Get_Token_String(CurrentTrueTokenId());
            Error("%s '%s', vector function '%s' found instead", exstr, extokstr, found);
            break;
        case FLOAT_TOKEN_CATEGORY:
            found = Get_Token_String(CurrentTrueTokenId());
            Error("%s '%s', float function '%s' found instead", exstr, extokstr, found);
            break;
        case COLOUR_TOKEN_CATEGORY:
            found = Get_Token_String(CurrentTrueTokenId());
            Error("%s '%s', color keyword '%s' found instead", exstr, extokstr, found);
            break;
        default:
            found = Get_Token_String(CurrentTrueTokenId());
            Error("%s '%s', %s found instead", exstr, extokstr, found);
    }
}

//******************************************************************************

void Parser::Warn_State(TokenId Type)
{
    char *str;

    if(sceneData->EffectiveLanguageVersion() >= 150)
        return;

    str = reinterpret_cast<char *>(POV_MALLOC(160, "global setting warning string"));

    strcpy(str, "Found '");
    strcat(str, Get_Token_String (CurrentTrueTokenId()));
    strcat(str, "' that should be in '");
    strcat(str, Get_Token_String (Type));
    strcat(str, "' statement.");
    Warning(str);
    POV_FREE(str);
}

//******************************************************************************

void Parser::MAError (const char *, long)
{
    throw std::bad_alloc();
}

//******************************************************************************

// Gives an object and everything in it a light of its light group.
static void Add_Local_Light(ObjectPtr object, LightSource *light)
{
    object->LLights.push_back(light);
    object->PhotonLights.push_back(light);
    if (object->Type & IS_COMPOUND_OBJECT)
        for (ObjectPtr child : reinterpret_cast<CompoundObject *>(object)->children)
            Add_Local_Light(child, light);
}

LightSource *Parser::Add_Media_Light(ObjectPtr container, const MediaLight& settings, bool surface)
{
    LightSource *light = new LightSource();
    light->emitterContainer = container;
    light->Area_Light = true;
    light->Use_Full_Area_Lighting = true;
    light->Jitter = true;
    light->Area_Size1 = settings.samples;
    light->Area_Size2 = 1;
    if (!surface)
    {
        light->attenuationScale = settings.attenuationScale;
        light->attenuationPower = settings.attenuationPower;
    }
    light->cutoff = settings.cutoff;
    light->sourceDomainCells = settings.domainCells;
    light->Media_Interaction = settings.mediaInteraction;
    light->Media_Attenuation = settings.mediaAttenuation;
    if (settings.shadowless)
        light->Light_Type = FILL_LIGHT_SOURCE;
    light->mediaPhotonOptions = settings.photonOptions;
    if (settings.photonRefraction >= 0)
        Set_Flag(light, settings.photonRefraction ? PH_RFR_ON_FLAG : PH_RFR_OFF_FLAG);
    if (settings.photonReflection >= 0)
        Set_Flag(light, settings.photonReflection ? PH_RFL_ON_FLAG : PH_RFL_OFF_FLAG);
    sceneData->mediaLights.push_back(light);
    if (mLightGroups.empty())
        sceneData->lightSources.push_back(light);
    else
    {
        light->Type |= LIGHT_GROUP_LIGHT_OBJECT;
        light->photonGroupEnabled = mLightGroups.back()->photonGroupEnabled;
        sceneData->lightGroupLightSources.push_back(light);
        mGroupMediaLights.emplace_back(mLightGroups.back(), light);
    }
    return light;
}

bool Parser::Fit_Media_Light(LightSource *light, bool surface)
{
    // the light records its container read-only; the parser owns it and builds the emitter on it
    const ObjectPtr container = const_cast<ObjectPtr>(light->emitterContainer);
    if (surface)
    {
        try
        {
            light->emitter = std::make_shared<GeometrySurfaceEmitter>(container, container->surfaceLight);
        }
        catch (const std::exception& failure)
        {
            Error("%s", failure.what());
        }
    }
    else
    {
        std::string failure;
        std::shared_ptr<const Emitter> emitter = MakeInteriorEmitter(*container->interior, container, &mThreadData, failure);
        if (!emitter)
        {
            Warning("An interior light gives no light because %s.", failure.c_str());
            return false;
        }
        light->emitter = emitter;
        // POV's diffuse reflects E without the Lambertian 1/pi, so a light of radiant intensity I renders a white
        // surface facing it I/d^2 bright; dividing by pi makes that L, the radiance the light was stated as.
        light->colour = emitter->Intensity() / M_PI;
    }
    light->Center = light->emitter->Centre();
    light->lawRadius = light->emitter->Radius();
    return true;
}

void Parser::Drop_Media_Light(LightSource *light)
{
    for (std::vector<LightSource *> *lights : { &sceneData->mediaLights, &sceneData->lightSources, &sceneData->lightGroupLightSources })
        lights->erase(std::remove(lights->begin(), lights->end(), light), lights->end());
    mGroupMediaLights.erase(std::remove_if(mGroupMediaLights.begin(), mGroupMediaLights.end(),
        [light](const std::pair<ObjectPtr, LightSource *>& added) { return added.second == light; }), mGroupMediaLights.end());
    Destroy_Object(light);
}

static bool Holds_Pending_Mesh(ConstObjectPtr object)
{
    if (const Mesh *mesh = dynamic_cast<const Mesh *>(object))
        return mesh->Pending();
    if (object->Type & IS_COMPOUND_OBJECT)
        for (ConstObjectPtr child : static_cast<const CompoundObject *>(object)->children)
            if (Holds_Pending_Mesh(child))
                return true;
    return false;
}

// A light block in a placement Filter_Tags will cut takes its place among the lights now and its emitter after the cut.
void Parser::Make_Surface_Light(ObjectPtr container)
{
    LightSource *light = Add_Media_Light(container, *container->surfaceLight, true);
    // a container without an unbuilt mesh is checked now, as without the filter; one with a mesh waits so an excluded mesh is never built
    if (!mDeferLightFits || !Holds_Pending_Mesh(container))
        Fit_Media_Light(light, true);
    if (mDeferLightFits)
        mDeferredLights[container].emplace_back(light, true);
}

void Parser::Make_Interior_Light(Interior& interior, ObjectPtr container)
{
    LightSource *light = Add_Media_Light(container, *interior.light, false);
    if (mDeferLightFits)
        mDeferredLights[container].emplace_back(light, false);
    else if (!Fit_Media_Light(light, false))
        Drop_Media_Light(light);
}

// Gives an object without a lit_by_tags query its parent's, and its interior's media without one of their own its query.
void Parser::Resolve_Lit_By_Tags(ObjectPtr object, int inherited, const Interior *parentInterior, std::unordered_set<const Media *>& resolved)
{
    if (object->litByTags < 0)
        object->litByTags = inherited;
    // an interior a CSG hands its children is the CSG's, and so takes the CSG's query
    if ((object->interior != nullptr) && (object->interior.get() != parentInterior))
        for (Media& medium : object->interior->media)
        {
            const int query = (medium.litByTags >= 0) ? medium.litByTags : object->litByTags;
            // a media shared through a declared interior is resolved once; no query (-1) differs from any query
            if (!resolved.insert(&medium).second && (medium.litBy != query))
                Error("A media shared by objects with different lit_by_tags cannot take both; give the media its own lit_by_tags.");
            medium.litBy = query;
        }
    if (object->Type & IS_COMPOUND_OBJECT)
        for (ObjectPtr child : reinterpret_cast<CompoundObject *>(object)->children)
            Resolve_Lit_By_Tags(child, object->litByTags, object->interior.get(), resolved);
}

void Parser::Resolve_Lit_By_Tags()
{
    std::unordered_set<const Media *> resolved;
    for (ObjectPtr object : sceneData->objects)
        Resolve_Lit_By_Tags(object, -1, nullptr, resolved);
    for (Media& medium : sceneData->atmosphere)
        medium.litBy = medium.litByTags;
    // a light made from an object, its surface or its interior's medium, answers to that object's tags
    for (LightSource *light : sceneData->mediaLights)
        if ((light->emitterContainer != nullptr) && light->tags.empty())
            light->tags = light->emitterContainer->tags;
}

void Parser::Assign_Scene_Lights()
{
    std::unordered_set<ConstObjectPtr> lit;
    for (ObjectPtr object : sceneData->objects)
        Assign_Light_Groups(object, lit);
    for (const std::pair<ObjectPtr, LightSource *>& added : mGroupMediaLights)
        Add_Local_Light(added.first, added.second);
    mGroupMediaLights.clear();
}

// The first finish in these textures that uses subsurface method 1, or null.
static const FINISH *Legacy_Subsurface(const TEXTURE *textures, int sceneMethod)
{
    for (const TEXTURE *layer = textures; layer != nullptr; layer = layer->Next)
    {
        if ((layer->Finish != nullptr) && layer->Finish->UseSubsurface &&
            ((layer->Finish->SubsurfaceMethod ? layer->Finish->SubsurfaceMethod : sceneMethod) == kSubsurfaceMethodSampled))
            return layer->Finish;
        for (const TEXTURE *material : layer->Materials)
            if (const FINISH *finish = Legacy_Subsurface(material, sceneMethod))
                return finish;
        if (layer->Blend_Map != nullptr)
            for (const TextureBlendMapEntry& entry : layer->Blend_Map->Blend_Map_Entries)
                if (const FINISH *finish = Legacy_Subsurface(entry.Vals, sceneMethod))
                    return finish;
    }
    return nullptr;
}

// The first subsurface method 1 finish on this object's own textures, including per-face and per-component ones.
static const FINISH *Object_Legacy_Subsurface(ConstObjectPtr object, int sceneMethod)
{
    const FINISH *finish = Legacy_Subsurface(object->Texture, sceneMethod);
    if (finish == nullptr)
        finish = Legacy_Subsurface(object->Interior_Texture, sceneMethod);
    if (const Mesh *mesh = dynamic_cast<const Mesh *>(object))
        for (MeshIndex i = 0; (finish == nullptr) && (i < mesh->Number_Of_Textures); i++)
            finish = Legacy_Subsurface(mesh->Textures[i], sceneMethod);
    if (const Blob *blob = dynamic_cast<const Blob *>(object))
        for (size_t i = 0; (finish == nullptr) && (i < blob->Element_Texture.size()); i++)
            finish = Legacy_Subsurface(blob->Element_Texture[i], sceneMethod);
    return finish;
}

static void Collect_Scene_Objects(ObjectPtr object, std::vector<ObjectPtr>& objects)
{
    objects.push_back(object);
    if (CompoundObject *compound = dynamic_cast<CompoundObject *>(object))
        for (ObjectPtr child : compound->children)
            Collect_Scene_Objects(child, objects);
}

bool Parser::Fit_Deferred_Lights(ObjectPtr object, std::unordered_set<const LightSource *>& dark)
{
    // as in Post_Process: the container's mesh first, its own lights, then its children, then the box above a built mesh
    bool resolved = false;
    const auto deferred = mDeferredLights.find(object);
    if (deferred != mDeferredLights.end())
    {
        resolved = Resolve_Mesh_Geometry(object);
        for (const std::pair<LightSource *, bool>& entry : deferred->second)
            if (!Fit_Media_Light(entry.first, entry.second))
                dark.insert(entry.first);
    }
    if ((object->Type & IS_COMPOUND_OBJECT) == 0)
        return resolved;
    CompoundObject *compound = static_cast<CompoundObject *>(object);
    bool below = false;
    for (ObjectPtr child : compound->children)
        below = Fit_Deferred_Lights(child, dark) || below;
    if (below)
    {
        if (CSG *csg = dynamic_cast<CSG *>(object))
            csg->Drop_Child_Tree();
        if (compound->Bound.empty())
        {
            Make_BBox(compound->BBox, -BOUND_HUGE/2, -BOUND_HUGE/2, -BOUND_HUGE/2, BOUND_HUGE, BOUND_HUGE, BOUND_HUGE, false);
            compound->Compute_BBox();
            Update_Infinite_Flag(compound);
        }
    }
    return resolved || below;
}

void Parser::Recompute_Placed_State(const std::unordered_set<const Interior *>& cutInteriors)
{
    sceneData->anyOpaque = false;
    sceneData->crossedNonSurface = false;
    sceneData->dielectrics = false;
    sceneData->fieldRefraction = false;
    sceneData->interiorMedia = false;
    sceneData->firstMediaPrecedence = UINT_MAX;
    sceneData->iorMixModes = false;
    sceneData->mediaBlendModes = false;
    solidMediaSeen = false;
    std::unordered_set<const Interior *> seen;
    // the same walk and the same tests as Post_Process, on the objects left
    std::function<void(ObjectPtr, ObjectPtr)> visit = [&](ObjectPtr object, ObjectPtr parent) {
        const bool compound = ((object->Type & IS_COMPOUND_OBJECT) != 0);
        if (object->Type & LT_SRC_UNION_OBJECT)
        {
            for (ObjectPtr child : static_cast<CompoundObject *>(object)->children)
                visit(child, object);
            return;
        }
        if (Test_Flag(object, PORTAL_FLAG))
            return;
        Interior *interior = object->interior.get();
        const bool own = (interior != nullptr) && ((parent == nullptr) || (object->interior != parent->interior));
        if ((interior != nullptr) && seen.insert(interior).second)
        {
            // an interior's own modes count once, and bounds the cut changed are gathered again from what is left
            if (cutInteriors.count(interior) != 0)
            {
                interior->boundsLow = Vector3d(HUGE_VAL);
                interior->boundsHigh = Vector3d(-HUGE_VAL);
            }
            if (!(object->Type & LIGHT_SOURCE_OBJECT))
            {
                sceneData->iorMixModes = sceneData->iorMixModes || (interior->iorMix != kIorMixMean);
                bool blends = interior->clears;
                for (const Media& medium : interior->media)
                    blends = blends || (medium.mix != kMediaBlendAdd) || (medium.priority != 0);
                sceneData->mediaBlendModes = sceneData->mediaBlendModes || blends;
            }
        }
        if ((interior != nullptr) && !(object->Type & LIGHT_SOURCE_OBJECT))
        {
            interior->hollow = Test_Flag(object, HOLLOW_FLAG);
            sceneData->fieldRefraction = sceneData->fieldRefraction || interior->refracting;
            const bool visibleMedia = std::any_of(interior->media.begin(), interior->media.end(), [](const Media& medium) {
                return !medium.Absorption.IsZero() || !medium.Emission.IsZero() || !medium.Scattering.IsZero(); });
            if (visibleMedia)
            {
                sceneData->interiorMedia = true;
                sceneData->firstMediaPrecedence = std::min(sceneData->firstMediaPrecedence, interior->precedence);
                solidMediaSeen = solidMediaSeen || !interior->hollow;
            }
            sceneData->dielectrics = sceneData->dielectrics || interior->refracting || (interior->iorState != kIorOff) ||
                                     (interior->Dispersion != SNGL(sceneData->atmosphereDispersion));
        }
        if (compound)
            for (ObjectPtr child : static_cast<CompoundObject *>(object)->children)
                visit(child, object);
        if (own && (cutInteriors.count(interior) != 0))
        {
            Vector3d low, high;
            Make_min_max_from_BBox(low, high, object->BBox);
            interior->boundsLow = min(interior->boundsLow, low);
            interior->boundsHigh = max(interior->boundsHigh, high);
        }
        if (Test_Flag(object, OPAQUE_FLAG))
            sceneData->anyOpaque = true;
        else if ((interior != nullptr) && ((interior->iorMix != kIorMixSurface) || (mVersionCrossings.count(object) != 0)))
            sceneData->crossedNonSurface = true;
    };
    for (ObjectPtr object : sceneData->objects)
        visit(object, nullptr);
}

// Filter_Tags takes out what the render leaves out only now the scene is complete, so no parse-time query saw it gone.
void Parser::Apply_Filter_Tags()
{
    const TagFilter& filter = sceneData->parseFilterTags;
    if (!filter.specified)
        return;
    std::vector<ObjectPtr> before;
    for (ObjectPtr object : sceneData->objects)
        Collect_Scene_Objects(object, before);
    std::vector<Portal *> mouths;
    // removed objects are compared by address only, never read, so their interiors are noted while they exist
    std::unordered_map<ConstObjectPtr, const Interior *> interiorOf;
    for (ObjectPtr object : before)
    {
        if (Test_Flag(object, PORTAL_FLAG))
            mouths.push_back(static_cast<Portal *>(object));
        if (object->interior != nullptr)
            interiorOf.emplace(object, object->interior.get());
    }
    TagPruning pruning;
    std::vector<ObjectPtr> kept;
    for (ObjectPtr object : sceneData->objects)
    {
        const TagSelection selection = PruneTagged(object, filter, pruning);
        if ((selection == TagSelection::Empty) || (selection == TagSelection::Everything))
        {
            Collect_Scene_Objects(object, pruning.removed);
            Destroy_Object(object);
        }
        else
            kept.push_back(object);
    }
    std::unordered_set<ConstObjectPtr> gone(pruning.removed.begin(), pruning.removed.end());
    for (Portal *mouth : mouths)
    {
        if ((gone.count(mouth) != 0) || (mouth->partner == nullptr) || (gone.count(mouth->partner) == 0))
            continue;
        // a mouth whose partner went has no far side; a far mouth goes with its near mouth
        mouth->partner = nullptr;
        if (!mouth->farMouth)
        {
            kept.erase(std::remove(kept.begin(), kept.end(), mouth), kept.end());
            gone.insert(mouth);
            Destroy_Object(mouth);
        }
    }
    sceneData->objects.swap(kept);
    // the light blocks of cut placements get their emitters on what is left of their containers
    std::unordered_set<const LightSource *> dark;
    for (ObjectPtr object : sceneData->objects)
        if (mFilteredPlacements.count(object) != 0)
            Fit_Deferred_Lights(object, dark);
    mDeferredLights.clear();
    auto lost = [&](const LightSource *light) {
        // a light block left without an emitter has no placed container to emit from
        return (gone.count(light) != 0) || (dark.count(light) != 0) ||
               ((light->emitterContainer != nullptr) && ((gone.count(light->emitterContainer) != 0) || (light->emitter == nullptr)));
    };
    for (std::vector<LightSource *> *lights : { &sceneData->lightSources, &sceneData->lightGroupLightSources })
        lights->erase(std::remove_if(lights->begin(), lights->end(), lost), lights->end());
    mGroupMediaLights.erase(std::remove_if(mGroupMediaLights.begin(), mGroupMediaLights.end(),
        [&](const std::pair<ObjectPtr, LightSource *>& added) { return (gone.count(added.first) != 0) || lost(added.second); }),
        mGroupMediaLights.end());
    std::vector<LightSource *> mediaLights;
    for (LightSource *light : sceneData->mediaLights)
    {
        if (lost(light))
            Destroy_Object(light);
        else
            mediaLights.push_back(light);
    }
    sceneData->mediaLights.swap(mediaLights);
    if (!gone.empty() || !pruning.reshaped.empty())
    {
        std::unordered_set<const Interior *> cutInteriors;
        for (ConstObjectPtr object : gone)
        {
            const auto found = interiorOf.find(object);
            if (found != interiorOf.end())
                cutInteriors.insert(found->second);
        }
        // a cut placement's boxes changed with the cut and with the meshes its light blocks built after it
        std::vector<ObjectPtr> cut;
        for (ObjectPtr object : sceneData->objects)
            if (mFilteredPlacements.count(object) != 0)
                Collect_Scene_Objects(object, cut);
        for (ConstObjectPtr object : cut)
            if (object->interior != nullptr)
                cutInteriors.insert(object->interior.get());
        Recompute_Placed_State(cutInteriors);
    }
    for (ObjectPtr object : sceneData->objects)
    {
        if (mFilteredPlacements.count(object) == 0)
            continue;
        RecordMediaFields(object, nullptr);
        if (sceneData->meshPool != nullptr)
            QueuePlacedMeshes(object);
    }
    mFilteredPlacements.clear();
    mVersionCrossings.clear();
}

// Media methods 1 to 3 and subsurface method 1 stay as they were: they absorb and glow, but never make, scatter, bounce
// or receive the light of a light block. See "Light Blocks and Classic Transport" in the manual.
void Parser::Check_Legacy_Transport()
{
    std::vector<ObjectPtr> objects;
    for (ObjectPtr object : sceneData->objects)
        Collect_Scene_Objects(object, objects);
    for (ObjectPtr object : objects)
    {
        const Interior *interior = object->interior.get();
        const MediaLight *block = (interior != nullptr) ? interior->light.get() : nullptr;
        if (block != nullptr)
            for (const Media& medium : interior->media)
                if (medium.Sample_Method != 4)
                    Error("The %s light block at %s holds the method %d medium at %s; a light block needs "
                          "method 4 media.", ShapeName(object), block->where.c_str(), int(medium.Sample_Method),
                          medium.where.c_str());
        for (const MediaLight *light : { static_cast<const MediaLight *>(object->surfaceLight.get()), block })
        {
            if ((light == nullptr) || !sceneData->useSubsurface)
                continue;
            std::vector<ObjectPtr> parts;
            Collect_Scene_Objects(object, parts);
            for (ObjectPtr part : parts)
                if (Object_Legacy_Subsurface(part, sceneData->subsurfaceMethod))
                    Error("The %s light block at %s is on a subsurface method 1 finish; a light block needs "
                          "subsurface method 2.", ShapeName(object), light->where.c_str());
        }
    }
    auto blockOf = [](const LightSource *light) {
        const ConstObjectPtr owner = light->emitterContainer;
        return light->emitter->IsSurface() ? owner->surfaceLight.get() : owner->interior->light.get();
    };
    if (!sceneData->mediaLights.empty() && sceneData->useSubsurface)
    {
        const LightSource *first = sceneData->mediaLights.front();
        for (ObjectPtr object : objects)
        {
            if (const FINISH *finish = Object_Legacy_Subsurface(object, sceneData->subsurfaceMethod))
                Error("The subsurface method 1 finish at %s on the %s is lit by the %s light block at %s; "
                      "only subsurface method 2 carries a light block's light.", finish->SubsurfaceWhere.c_str(),
                      ShapeName(object), ShapeName(first->emitterContainer), blockOf(first)->where.c_str());
        }
    }
    const LightSource *lighting = nullptr;
    for (const LightSource *light : sceneData->mediaLights)
        if (light->Media_Interaction)
        {
            lighting = light;
            break;
        }
    if (lighting == nullptr)
        return;
    const ConstObjectPtr owner = lighting->emitterContainer;
    const MediaLight *block = blockOf(lighting);
    auto reject = [&](const Media& medium, const std::string& where) {
        if ((medium.Sample_Method != 4) && !medium.Scattering.IsZero())
            Error("The method %d medium at %s %s scatters, and the %s light block at %s lights media; "
                  "only method 4 media scatter a light block's light.", int(medium.Sample_Method), medium.where.c_str(),
                  where.c_str(), ShapeName(owner), block->where.c_str());
    };
    for (const Media& medium : sceneData->atmosphere)
        reject(medium, "in the atmosphere");
    for (ObjectPtr object : objects)
        if (object->interior != nullptr)
            for (const Media& medium : object->interior->media)
                reject(medium, std::string("in the ") + ShapeName(object));
}

void Parser::Post_Process (ObjectPtr Object, ObjectPtr Parent)
{
    DBL Volume;
    FINISH *Finish;

    if (Object == nullptr)
    {
        return;
    }
    if (Object->Type & LT_SRC_UNION_OBJECT)
    {
        for (vector<ObjectPtr>::iterator Sib = (reinterpret_cast<CSG *>(Object))->children.begin(); Sib != (reinterpret_cast<CSG *>(Object))->children.end(); Sib++)
        {
            Post_Process(*Sib, Object);
        }
        if (DropShutPortals(Object))
            Drop_Path_Child_Trees();
        return;
    }

    if (Test_Flag(Object, PORTAL_FLAG))
    {
        Portal *portal = static_cast<Portal *>(Object);
        if (Parent != nullptr)
        {
            Object->Flags |= Parent->Flags & (NO_IMAGE_FLAG | NO_REFLECTION_FLAG | NO_RADIOSITY_FLAG);
        }
        Portal *image = portal->farMouth ? portal->MakeImage() : nullptr;
        if (image != nullptr)
        {
            // the far mouth is placed on its own, so it takes the tags the near mouth answers to
            std::vector<std::string> merged;
            image->tags.clear();
            for (ConstObjectPtr ancestor : mPostProcessPath)
                image->tags = EffectiveTags(ancestor, &image->tags, merged);
            image->tags = EffectiveTags(portal, &image->tags, merged);
            image->inheritTags = false;
            for (const Portal *other : mPortalImagesMade)
                if ((other->origin == image->origin) && ((other->BBox.lowerLeft - image->BBox.lowerLeft).lengthSqr() == 0.0) &&
                    ((other->BBox.size - image->BBox.size).lengthSqr() == 0.0))
                {
                    Warning("The %s is placed more than once with the same target, so its far mouths coincide.", portal->origin.c_str());
                    break;
                }
            portal->partner = image;
            mPortalImages.push_back(image);
            mPortalImagesMade.push_back(image);
        }
        for (Portal *mouth : { portal, image })
        {
            if (mouth == nullptr)
                continue;
            for (PIGMENT *pigment : { mouth->pigment, mouth->fallback })
                if (pigment != nullptr)
                    Post_Pigment(pigment);
            if (mouth->perturb != nullptr)
                Post_Tnormal(mouth->perturb);
        }
        return;
    }

    // Promote texture etc. from parent to children.

    if (Parent != nullptr)
    {
        if (Object->Texture == nullptr)
        {
            Object->Texture = Copy_Texture_Pointer(Parent->Texture);
            // NK 1998 copy uv_mapping flag if and only if we copy the texture
            if (Test_Flag(Parent, UV_FLAG))
                Set_Flag(Object, UV_FLAG);
        }
        if (Object->Interior_Texture == nullptr)
        {
            Object->Interior_Texture = Copy_Texture_Pointer(Parent->Interior_Texture);
            if(Test_Flag(Parent, UV_FLAG))
                Set_Flag(Object, UV_FLAG);
        }
        if (Object->interior == nullptr)
        {
            // TODO - may need to copy the interior, as we may need to modify a few of its fields.
            Object->interior = Parent->interior;
        }

        if (Test_Flag(Parent, NO_REFLECTION_FLAG))
        {
            Set_Flag(Object, NO_REFLECTION_FLAG);
        }
        if (Test_Flag(Parent, NO_RADIOSITY_FLAG))
        {
            Set_Flag(Object, NO_RADIOSITY_FLAG);
        }
        if (Test_Flag(Parent, NO_IMAGE_FLAG))
        {
            Set_Flag(Object, NO_IMAGE_FLAG);
        }
        if (Test_Flag(Parent, NO_SHADOW_FLAG))
        {
            Set_Flag(Object, NO_SHADOW_FLAG);
        }
        if (Test_Flag(Parent, CUTAWAY_TEXTURES_FLAG))
        {
            Set_Flag(Object, CUTAWAY_TEXTURES_FLAG);
        }

        // NK phmap
        // promote photon mapping flags to child
        if (Test_Flag(Parent, PH_TARGET_FLAG))
        {
            Set_Flag(Object, PH_TARGET_FLAG);
            Object->Ph_Density = Parent->Ph_Density;
            CheckPassThru(Object, PH_TARGET_FLAG);
        }

        // promote object-specific radiosity settings to child
        if (!Object->RadiosityImportanceSet)
        {
            if (Parent->RadiosityImportanceSet)
                Object->RadiosityImportance = Parent->RadiosityImportance;
            else
                Object->RadiosityImportance = sceneData->radiositySettings.defaultImportance;
            Object->RadiosityImportanceSet = true;
        }

        if(Test_Flag(Parent, PH_PASSTHRU_FLAG))
        {
            Set_Flag(Object, PH_PASSTHRU_FLAG);
            CheckPassThru(Object, PH_PASSTHRU_FLAG);
        }
        else if (Test_Flag(Parent, PH_PASSTHRU_OFF_FLAG) && !Test_Flag(Object, PH_PASSTHRU_FLAG))
        {
            Set_Flag(Object, PH_PASSTHRU_OFF_FLAG);
        }

        if (Test_Flag(Parent, PH_RFL_ON_FLAG))
        {
            Set_Flag(Object, PH_RFL_ON_FLAG);
            Clear_Flag(Object, PH_RFL_OFF_FLAG);
        }
        else if (Test_Flag(Parent, PH_RFL_OFF_FLAG))
        {
            Set_Flag(Object, PH_RFL_OFF_FLAG);
            Clear_Flag(Object, PH_RFL_ON_FLAG);
        }

        if (Test_Flag(Parent, PH_RFR_ON_FLAG))
        {
            Set_Flag(Object, PH_RFR_ON_FLAG);
            Clear_Flag(Object, PH_RFR_OFF_FLAG);
            CheckPassThru(Object, PH_RFR_ON_FLAG);
        }
        else if (Test_Flag(Parent, PH_RFR_OFF_FLAG))
        {
            Set_Flag(Object, PH_RFR_OFF_FLAG);
            Clear_Flag(Object, PH_RFR_ON_FLAG);
        }

        if(Test_Flag(Parent, PH_IGNORE_PHOTONS_FLAG))
        {
            Set_Flag(Object, PH_IGNORE_PHOTONS_FLAG);
        }
    }

    if (Object->interior != nullptr)
        Object->interior->PostProcess();

    if ((Object->interior != nullptr) && ((Parent == nullptr) || (Object->interior != Parent->interior)))
    {
        // an interior light's table needs the container's geometry, so a deferred mesh is built now and boxes above it redone
        if (Object->interior->light && !mDeferLightFits)
            mMeshResolvedBelow = Resolve_Mesh_Geometry(Object) || mMeshResolvedBelow;
        for (Media& medium : Object->interior->media)
        {
            medium.SetFastContainer(Object);
        }
        if (Object->interior->light)
            Make_Interior_Light(*Object->interior, Object);
    }

    if ((Object->Texture == nullptr) &&
        !(Object->Type & TEXTURED_OBJECT) &&
        !(Object->Type & LIGHT_SOURCE_OBJECT))
    {
        if (Parent)
        {
            if ((dynamic_cast<CSGIntersection *>(Parent) == nullptr) ||
                !Test_Flag(Parent, CUTAWAY_TEXTURES_FLAG))
            {
                Object->Texture = Copy_Textures(Default_Texture);
            }
        }
        else
            Object->Texture = Copy_Textures(Default_Texture);
    }

    if(!(Object->Type & LIGHT_GROUP_OBJECT) &&
       !(Object->Type & LIGHT_GROUP_LIGHT_OBJECT))
    {
        Post_Textures(Object->Texture);  //moved cey 6/97

        if (Object->Interior_Texture)
        {
            Post_Textures(Object->Interior_Texture);
        }
    }

    if (Object->surfaceLight)
    {
        if (!mDeferLightFits)
            mMeshResolvedBelow = Resolve_Mesh_Geometry(Object) || mMeshResolvedBelow;
        Make_Surface_Light(Object);
    }

    if(Object->Type & LIGHT_SOURCE_OBJECT)
    {
        DBL len1,len2;
        LightSource *Light = reinterpret_cast<LightSource *>(Object);


        // check some properties of the orient light sources
        if (Light->Orient)
        {
            if(!Light->Circular)
            {
                Light->Circular = true;
                Warning("Orient can only be used with circular area lights. This area light is now circular.");
            }

            len1 = Light->Axis1.length();
            len2 = Light->Axis2.length();

            if(fabs(len1-len2)>EPSILON)
            {
                Warning("When using orient, the two axes of the area light must be of equal length.\nOnly the length of the first axis will be used.");

                // the equalization is actually done in the lighting code, since only the length of
                // Axis1 will be used

            }

            if(Light->Area_Size1 != Light->Area_Size2)
            {
                Warning("When using orient, the two sample sizes for the area light should be equal.");
            }
        }

        // Make sure that circular light sources are larger than 1 by x [ENB 9/97]
        if (Light->Circular)
        {
            if ((Light->Area_Size1 <= 1) || (Light->Area_Size2 <= 1))
            {
                Warning("Circular area lights must have more than one sample along each axis.");
                Light->Circular = false;
            }
        }
    }

    if (Object->Type & LIGHT_SOURCE_OBJECT)
    {
        // post-process the light source
        if ((reinterpret_cast<LightSource *>(Object))->Projected_Through_Object != nullptr)
        {
            if ((reinterpret_cast<LightSource *>(Object))->Projected_Through_Object->interior != nullptr)
            {
                (reinterpret_cast<LightSource *>(Object))->Projected_Through_Object->interior.reset();
                Warning("Projected through objects can not have interior, interior removed.");
            }
            if ((reinterpret_cast<LightSource *>(Object))->Projected_Through_Object->Texture != nullptr)
            {
                Destroy_Textures((reinterpret_cast<LightSource *>(Object))->Projected_Through_Object->Texture);
                (reinterpret_cast<LightSource *>(Object))->Projected_Through_Object->Texture = nullptr;
                Warning("Projected through objects can not have texture, texture removed.");
            }
        }

        // only global light sources are in Frame.Light_Sources list [trf]
        if(!(Object->Type & LIGHT_GROUP_LIGHT_OBJECT))
            // add this light to the frame's list of global light sources
            sceneData->lightSources.push_back(reinterpret_cast<LightSource *>(Object));
        else
            // Put it into the frame's list of light-group lights
            sceneData->lightGroupLightSources.push_back(reinterpret_cast<LightSource *>(Object));
    }
    else
    {
        // post-process the object
        if (!atmosphereIorSet)
            SetAtmosphereIor();

        // If there is no interior create one.

        if (Object->interior == nullptr)
        {
            Object->interior = InteriorPtr(new Interior());
        }
        Interior& interior = *Object->interior;
        if (interior.precedence == 0)
        {
            interior.precedence = ++interiorSerial;
            interior.shape = ShapeName(Object);
            if (interior.iorMix == kIorMixAuto)
                interior.iorMix = (sceneData->EffectiveLanguageVersion() >= 400) ? kIorMixMean : kIorMixSurface;
            sceneData->iorMixModes = sceneData->iorMixModes || (interior.iorMix != kIorMixMean);
            int first = Test_Flag(Object, HOLLOW_FLAG) ? kMediaBlendAdd : defaultMix;
            if (first == kMediaBlendAuto)
                first = (sceneData->EffectiveLanguageVersion() >= 400) ? kMediaBlendReplace : kMediaBlendAdd;
            interior.clears = interior.media.empty() && !interior.refraction && !interior.light &&
                              (first == kMediaBlendReplace);
            bool blends = interior.clears;
            for (size_t i = 0; i < interior.media.size(); i++)
            {
                Media& medium = interior.media[i];
                if (medium.mix == kMediaBlendAuto)
                    medium.mix = (i == 0) ? first : kMediaBlendAdd;
                blends = blends || (medium.mix != kMediaBlendAdd) || (medium.priority != 0);
            }
            sceneData->mediaBlendModes = sceneData->mediaBlendModes || blends;
        }

        // Promote hollow flag to interior.

        Object->interior->hollow = (Test_Flag(Object, HOLLOW_FLAG) != false);
        const bool visibleMedia = std::any_of(interior.media.begin(), interior.media.end(), [](const Media& medium) {
            return !medium.Absorption.IsZero() || !medium.Emission.IsZero() || !medium.Scattering.IsZero(); });
        sceneData->fieldRefraction = sceneData->fieldRefraction || Object->interior->refracting;
        if (visibleMedia)
        {
            sceneData->interiorMedia = true;
            sceneData->firstMediaPrecedence = std::min(sceneData->firstMediaPrecedence, interior.precedence);
            solidMediaSeen = solidMediaSeen || !Object->interior->hollow;
        }

        // Promote finish's IOR to interior IOR.

        if (Object->Texture != nullptr)
        {
            if (Object->Texture->Type == PLAIN_PATTERN)
            {
                Finish = Object->Texture->Finish;
                if (Finish != nullptr)
                {
                    if (Finish->Temp_IOR >= 0.0)
                    {
                        Object->interior->IOR = Finish->Temp_IOR;
                        Object->interior->Dispersion = Finish->Temp_Dispersion;
                        Object->interior->iorState = kIorNumber;
                    }
                    if (Finish->Temp_Caustics >= 0.0)
                    {
                        Object->interior->Caustics = Finish->Temp_Caustics;
                    }

                    Object->interior->Old_Refract = Finish->Temp_Refract;
                }
            }
        }

        // If there is no IOR specified use the atmopshere ior.

        if ((Object->interior->IOR == 0.0) || (Object->interior->iorState != kIorNumber))
        {
            Object->interior->IOR = sceneData->atmosphereIOR;
            Object->interior->Dispersion = sceneData->atmosphereDispersion;
        }
        sceneData->dielectrics = sceneData->dielectrics || Object->interior->refracting || (Object->interior->iorState != kIorOff) ||
                                 (Object->interior->Dispersion != SNGL(sceneData->atmosphereDispersion));

        // If object has subsurface light transport enabled, precompute some necessary information
        /* if(!Object->Texture->Finish->SubsurfaceTranslucency.IsZero()) */
        if (sceneData->useSubsurface)
        {
            Object->interior->subsurface = shared_ptr<SubsurfaceInterior>(new SubsurfaceInterior(Object->interior->IOR));
        }
    }

    if (Object->Type & IS_COMPOUND_OBJECT)
    {
        const bool group = ((Object->Type & LIGHT_GROUP_OBJECT) != 0);
        if (group)
            mLightGroups.push_back(Object);
        const bool resolvedBefore = mMeshResolvedBelow;
        mMeshResolvedBelow = false;
        mPostProcessPath.push_back(Object);
        for (vector<ObjectPtr>::iterator Sib = (reinterpret_cast<CSG *>(Object))->children.begin(); Sib != (reinterpret_cast<CSG *>(Object))->children.end(); Sib++)
        {
            Post_Process(*Sib, Object);
        }
        mPostProcessPath.pop_back();
        CompoundObject *compound = dynamic_cast<CompoundObject *>(Object);
        if (mMeshResolvedBelow)
            if (CSG *csg = dynamic_cast<CSG *>(Object))
                csg->Drop_Child_Tree();
        if (mMeshResolvedBelow && (compound != nullptr) && compound->Bound.empty())
        {
            Make_BBox(compound->BBox, -BOUND_HUGE/2, -BOUND_HUGE/2, -BOUND_HUGE/2, BOUND_HUGE, BOUND_HUGE, BOUND_HUGE, false);
            compound->Compute_BBox();
            Update_Infinite_Flag(compound);
        }
        mMeshResolvedBelow = mMeshResolvedBelow || resolvedBefore;
        if (group)
            mLightGroups.pop_back();
        if (DropShutPortals(Object))
            Drop_Path_Child_Trees();
    }

    // Test whether the object is finite or infinite. [DB 9/94]
    // CJC TODO FIXME: see if this can be improved, and/or if it is appropriate for all bounding systems

    BOUNDS_VOLUME(Volume, Object->BBox);
    if ((Object->interior != nullptr) && ((Parent == nullptr) || (Object->interior != Parent->interior)))
    {
        Vector3d low, high;
        Make_min_max_from_BBox(low, high, Object->BBox);
        Object->interior->boundsLow = min(Object->interior->boundsLow, low);
        Object->interior->boundsHigh = max(Object->interior->boundsHigh, high);
    }

    if (Volume > INFINITE_VOLUME)
    {
        Set_Flag(Object, INFINITE_FLAG);
    }

    // Test if the object is opaque or not. [DB 8/94]

    if (Object->IsOpaque())
    {
        Set_Flag(Object, OPAQUE_FLAG);
        sceneData->anyOpaque = true;
    }
    else if ((Object->interior != nullptr) && ((Object->interior->iorMix != kIorMixSurface) ||
                                               ((Object->interior->iorState == kIorOff) && (sceneData->EffectiveLanguageVersion() >= 400))))
    {
        sceneData->crossedNonSurface = true;
        // the #version in force here decided it, so a recount after Filter_Tags reads it from this note
        if (sceneData->parseFilterTags.specified && (Object->interior->iorMix == kIorMixSurface))
            mVersionCrossings.insert(Object);
    }
}

namespace
{

bool Uses_Subsurface(const TEXTURE *Textures)
{
    for (const TEXTURE *Layer = Textures; Layer != nullptr; Layer = Layer->Next)
    {
        if ((Layer->Finish != nullptr) && Layer->Finish->UseSubsurface)
            return true;
        for (const TEXTURE *Material : Layer->Materials)
            if (Uses_Subsurface(Material))
                return true;
        if (Layer->Blend_Map != nullptr)
            for (const TextureBlendMapEntry& Entry : Layer->Blend_Map->Blend_Map_Entries)
                if (Uses_Subsurface(Entry.Vals))
                    return true;
    }
    return false;
}

// A new copy of textures with subsurface off in every finish, sharing the parts that use none.
TEXTURE *Copy_Without_Subsurface(TEXTURE *Textures)
{
    TEXTURE *New = Copy_Textures(Textures);
    for (TEXTURE *Layer = New; Layer != nullptr; Layer = Layer->Next)
    {
        if (Layer->Finish != nullptr)
            Layer->Finish->UseSubsurface = false;
        for (TEXTURE *& Material : Layer->Materials)
        {
            if (!Uses_Subsurface(Material))
                continue;
            TEXTURE *Old = Material;
            Material = Copy_Without_Subsurface(Old);
            Destroy_Textures(Old);
        }
        if (Layer->Blend_Map != nullptr)
        {
            TextureBlendMapPtr Map = std::make_shared<TextureBlendMap>();
            Map->Type = Layer->Blend_Map->Type;
            Map->Blend_Map_Entries = Layer->Blend_Map->Blend_Map_Entries;
            for (TextureBlendMapEntry& Entry : Map->Blend_Map_Entries)
                Entry.Vals = Uses_Subsurface(Entry.Vals) ? Copy_Without_Subsurface(Entry.Vals) : Copy_Texture_Pointer(Entry.Vals);
            Layer->Blend_Map = Map;
        }
    }
    return New;
}

/// Textures already stripped of subsurface, each key and copy holding a reference, and the first piece stripped.
struct SubsurfaceStrip final
{
    std::map<TEXTURE *, TEXTURE *> copies;
    const char *kind = nullptr;
    const char *missing = nullptr;

    ~SubsurfaceStrip()
    {
        for (auto& copy : copies)
        {
            Destroy_Textures(copy.first);
            Destroy_Textures(copy.second);
        }
    }

    bool Strip(TEXTURE *& Texture)
    {
        auto found = copies.find(Texture);
        if (found == copies.end())
        {
            if (!Uses_Subsurface(Texture))
                return false;
            found = copies.emplace(Copy_Texture_Pointer(Texture), Copy_Without_Subsurface(Texture)).first;
        }
        Destroy_Textures(Texture);
        Texture = Copy_Texture_Pointer(found->second);
        return true;
    }
};

// Whether an object has no inside: a sheet, or a compound of only sheets. Subsurface is stripped from each sheet.
bool Strip_Subsurface_Without_Inside(ObjectPtr Object, SubsurfaceStrip& Strip)
{
    const char *Kind = nullptr, *Missing = "inside";
    Mesh *AsMesh = dynamic_cast<Mesh *>(Object);
    if (CompoundObject *Compound = dynamic_cast<CompoundObject *>(Object))
    {
        bool None = !Compound->children.empty();
        for (ObjectPtr Child : Compound->children)
            None = Strip_Subsurface_Without_Inside(Child, Strip) && None;
        if (!None)
            return false;
    }
    else if (AsMesh != nullptr)
    {
        if (AsMesh->has_inside_vector)
            return false;
        Kind = "mesh";
        Missing = "inside_vector";
    }
    else if (dynamic_cast<SmoothTriangle *>(Object) != nullptr)
        Kind = "smooth_triangle";
    else if (dynamic_cast<Triangle *>(Object) != nullptr)
        Kind = "triangle";
    else if (dynamic_cast<Polygon *>(Object) != nullptr)
        Kind = "polygon";
    else if (dynamic_cast<BicubicPatch *>(Object) != nullptr)
        Kind = "bicubic_patch";
    else if (dynamic_cast<Parametric *>(Object) != nullptr)
        Kind = "parametric";
    else if (Skein *AsSkein = dynamic_cast<Skein *>(Object))
    {
        if (AsSkein->data && AsSkein->data->closed)
            return false;
        Kind = "open skein";
    }
    else
        return false;

    bool Stripped = Strip.Strip(Object->Texture);
    Stripped = Strip.Strip(Object->Interior_Texture) || Stripped;
    for (MeshIndex i = 0; (AsMesh != nullptr) && (i < AsMesh->Number_Of_Textures); i++)
        Stripped = Strip.Strip(AsMesh->Textures[i]) || Stripped;
    if (Stripped && (Kind != nullptr) && (Strip.kind == nullptr))
    {
        Strip.kind = Kind;
        Strip.missing = Missing;
    }
    return true;
}

}

// A part that cannot enclose a volume: a disc that does not cut, or a mesh with an inside_vector whose triangles leave a
// border open. Such a part is a subsurface sheet, with no inside for light to diffuse through or to emit from.
static const char *Open_Part(ConstObjectPtr part, bool cutter)
{
    if (!cutter && (dynamic_cast<const Disc *>(part) != nullptr))
        return "disc";
    if (const Mesh *mesh = dynamic_cast<const Mesh *>(part))
        if (mesh->has_inside_vector && !mesh->Pending() && (mesh->Data != nullptr) && (mesh->Data->ClosedTopology == 0))
            return "mesh with an open border";
    return nullptr;
}

static bool Object_Uses_Subsurface(ConstObjectPtr object)
{
    if (Uses_Subsurface(object->Texture) || Uses_Subsurface(object->Interior_Texture))
        return true;
    if (const Mesh *mesh = dynamic_cast<const Mesh *>(object))
        for (MeshIndex i = 0; i < mesh->Number_Of_Textures; i++)
            if (Uses_Subsurface(mesh->Textures[i]))
                return true;
    return false;
}

// Each part with its own finish's subsurface (or its parent's when it has no texture) and whether it cuts.
static void Collect_Light_Host_Parts(ConstObjectPtr object, bool subsurface, bool cutter,
                                     std::vector<std::pair<ConstObjectPtr, std::pair<bool, bool>>>& parts)
{
    if (object->Texture != nullptr)
        subsurface = Object_Uses_Subsurface(object);
    else if (Object_Uses_Subsurface(object))
        subsurface = true;
    parts.emplace_back(object, std::make_pair(subsurface, cutter));
    if (const CompoundObject *compound = dynamic_cast<const CompoundObject *>(object))
    {
        const bool cuts = cutter || (dynamic_cast<const CSGIntersection *>(object) != nullptr);
        for (ConstObjectPtr child : compound->children)
            Collect_Light_Host_Parts(child, subsurface, cuts, parts);
    }
}

static std::string Light_Host_Where(ConstObjectPtr object)
{
    return std::string(ShapeName(object)) + (object->source ? " at " + *object->source : std::string());
}

// A volume light inside a subsurface host lights it from within, which needs the host to enclose a volume, and a light
// block needs a volume to emit from. A part that cannot enclose one would otherwise drop that light silently or fail
// mid-render, so either stops the parse, naming the part and where the scene wrote it.
void Parser::Check_Subsurface_Light_Hosts()
{
    std::vector<const LightSource *> volumes;
    for (const LightSource *light : sceneData->mediaLights)
        if (light->emitter && !light->emitter->IsSurface() && light->emitterContainer && light->emitterContainer->interior &&
            light->emitterContainer->interior->light)
            volumes.push_back(light);
    if (volumes.empty())
        return;
    for (const LightSource *light : volumes)
    {
        std::vector<std::pair<ConstObjectPtr, std::pair<bool, bool>>> parts;
        Collect_Light_Host_Parts(light->emitterContainer, false, false, parts);
        for (const auto& part : parts)
            if (const char *kind = Open_Part(part.first, part.second.second))
                Error("The volume light block at %s is on the %s, a %s, which encloses no volume to emit from.",
                      light->emitterContainer->interior->light->where.c_str(), Light_Host_Where(part.first).c_str(), kind);
    }
    auto overlaps = [](const BoundingBox& a, const BoundingBox& b) {
        for (int axis = X; axis <= Z; axis++)
            if ((a.lowerLeft[axis] > b.lowerLeft[axis] + b.size[axis]) || (b.lowerLeft[axis] > a.lowerLeft[axis] + a.size[axis]))
                return false;
        return true;
    };
    // An open part claims a volume only as a mesh's inside_vector parity does; a disc claims none. A light's container
    // lies within it when a point of the container, on a lattice over its box, is inside both; any other open part
    // hosts no internal source, as the subsurface cloud treats it.
    auto within = [&](ConstObjectPtr part, ConstObjectPtr container) {
        if ((dynamic_cast<const Disc *>(part) != nullptr) || !overlaps(part->BBox, container->BBox))
            return false;
        const BoundingBox& box = container->BBox;
        constexpr int kLattice = 6;
        for (int i = 0; i <= kLattice * kLattice * kLattice; i++)
        {
            // the box centre first, then the lattice
            const Vector3d at = (i == 0) ? Vector3d(0.5) :
                Vector3d(((i - 1) % kLattice + 0.5) / kLattice, (((i - 1) / kLattice) % kLattice + 0.5) / kLattice,
                         ((i - 1) / (kLattice * kLattice) + 0.5) / kLattice);
            const Vector3d point(box.lowerLeft[X] + at[X] * box.size[X], box.lowerLeft[Y] + at[Y] * box.size[Y],
                                 box.lowerLeft[Z] + at[Z] * box.size[Z]);
            if (Inside_Object(point, const_cast<ObjectPtr>(container), &mThreadData) &&
                Inside_Object(point, const_cast<ObjectPtr>(part), &mThreadData))
                return true;
        }
        return false;
    };
    for (ConstObjectPtr object : sceneData->objects)
    {
        std::vector<std::pair<ConstObjectPtr, std::pair<bool, bool>>> parts;
        Collect_Light_Host_Parts(object, false, false, parts);
        for (const auto& part : parts)
        {
            const char *kind = part.second.first ? Open_Part(part.first, part.second.second) : nullptr;
            if (kind == nullptr)
                continue;
            for (const LightSource *light : volumes)
                if (within(part.first, light->emitterContainer))
                    Error("The volume light block at %s lies within the subsurface %s, a %s, which cannot enclose it: light "
                          "from inside a subsurface host needs a closed solid around it.",
                          light->emitterContainer->interior->light->where.c_str(), Light_Host_Where(part.first).c_str(), kind);
        }
    }
}

// Subsurface light needs a volume under the surface; on a sheet it would also switch off the ordinary diffuse light.
void Parser::Remove_Subsurface_Without_Inside(ObjectPtr Object)
{
    if (!sceneData->useSubsurface)
        return;
    SubsurfaceStrip Strip;
    Strip_Subsurface_Without_Inside(Object, Strip);
    if (Strip.kind == nullptr)
        return;
    if (dynamic_cast<CompoundObject *>(Object) == nullptr)
        Warning("Subsurface scattering needs a solid object; this %s has no %s, so subsurface is ignored.",
                Strip.kind, Strip.missing);
    else
        Warning("Subsurface scattering needs a solid object; this object's %s parts have no %s, so subsurface is ignored on them.",
                Strip.kind, Strip.missing);
}



/*****************************************************************************
*
* FUNCTION
*
*   Link_To_Frame
*
* INPUT
*
*   Object - Pointer to object
*
* OUTPUT
*
*   Object
*
* RETURNS
*
* AUTHOR
*
*   POV-Ray Team
*
* DESCRIPTION
*
*   -
*
* CHANGES
*
*   Sep 1994 : Added optional splitting of bounded unions if children are
*              finite. Added removing of unnecessary bounding. [DB]
*
******************************************************************************/

void Parser::Link_To_Frame(ObjectPtr Object)
{
    if (Object == nullptr)
        return;

    if (ClippedUnionHoldsPortal(Object))
        Error("A union holding a portal cannot be clipped.");

    Prepare_Link(Object);
    Link(Object, sceneData->objects);
}

// What linking does to an object and, through the unions Split_Unions will dissolve, to each member it will place.
void Parser::Prepare_Link(ObjectPtr Object)
{
    /* Remove bounding object if object is cheap to intersect. [DB 8/94]  */

    if ((Object->Bound.empty() == false) && (sceneData->removeBounds == true))
    {
        if ((dynamic_cast<CSGUnion *>(Object) == nullptr)        && // FIXME
            (dynamic_cast<CSGIntersection *>(Object) == nullptr) && // FIXME
            (dynamic_cast<CSGMerge *>(Object) == nullptr)        && // FIXME
            (dynamic_cast<Poly *>(Object) == nullptr)            && // FIXME
            (dynamic_cast<TrueType *>(Object) == nullptr)        && // FIXME
            ((dynamic_cast<Quadric *>(Object) == nullptr) || (dynamic_cast<Quadric *>(Object)->Automatic_Bounds)))
        {
            /* Destroy only, if bounding object is not used as clipping object. */

            if(Object->Bound != Object->Clip)
                Destroy_Object(Object->Bound);
            Object->Bound.clear();
            Warning("Unnecessary bounding object removed.");
        }
    }

    /*
     * [CJC 8/01]
     *
     * if all children of a union have the no_shadow flag, then the union should
     * have it as well.
     */
    if ((dynamic_cast<CSGUnion *>(Object) != nullptr) && (dynamic_cast<CSGMerge *>(Object) == nullptr))
    {
        vector<ObjectPtr>::iterator This_Sib = (dynamic_cast<CSG *>(Object))->children.begin();
        while (This_Sib != (dynamic_cast<CSG *>(Object))->children.end())
        {
            if ((dynamic_cast<LightSource *>(*This_Sib) == nullptr) && !Test_Flag ((*This_Sib), NO_SHADOW_FLAG)) // FIXME
                break;
            This_Sib++;
        }
        if(This_Sib == (dynamic_cast<CSG *>(Object))->children.end())
            Set_Flag(Object, NO_SHADOW_FLAG);
    }

    if (Splits_Union(Object, true))
        for (ObjectPtr child : static_cast<CSG *>(Object)->children)
            Prepare_Link(child);
}

// Every alternative material must carry method 2; a method 1 layer keeps the legacy body semantics.
static bool Point_Cloud_Texture(const TEXTURE *textures, int sceneMethod, std::unordered_set<const TextureBlendMap *>& maps)
{
    bool subsurface = false;
    for (const TEXTURE *layer = textures; layer != nullptr; layer = layer->Next)
    {
        if ((layer->Finish != nullptr) && layer->Finish->UseSubsurface)
        {
            const int method = layer->Finish->SubsurfaceMethod ? layer->Finish->SubsurfaceMethod : sceneMethod;
            if (method != kSubsurfaceMethodPointCloud)
                return false;
            subsurface = true;
        }
        for (const TEXTURE *material : layer->Materials)
        {
            if (!Point_Cloud_Texture(material, sceneMethod, maps))
                return false;
            subsurface = true;
        }
        if (layer->Blend_Map != nullptr)
        {
            if (maps.count(layer->Blend_Map.get()) == 0)
            {
                for (const TextureBlendMapEntry& entry : layer->Blend_Map->Blend_Map_Entries)
                    if (!Point_Cloud_Texture(entry.Vals, sceneMethod, maps))
                        return false;
                maps.insert(layer->Blend_Map.get());
            }
            subsurface = subsurface || !layer->Blend_Map->Blend_Map_Entries.empty();
        }
    }
    return subsurface;
}

// Whether every leaf's effective textures carry active method 2, including inherited textures.
static bool Point_Cloud_Members(ConstObjectPtr Object, const TEXTURE *inherited, int method,
                                std::unordered_set<const TextureBlendMap *>& maps)
{
    if (Object->Type & LIGHT_SOURCE_OBJECT)
        return false;
    const TEXTURE *texture = (Object->Texture != nullptr) ? Object->Texture : inherited;
    if (Object->Type & IS_COMPOUND_OBJECT)
    {
        const std::vector<ObjectPtr>& children = static_cast<const CompoundObject *>(Object)->children;
        return !children.empty() &&
               std::all_of(children.begin(), children.end(), [texture, method, &maps](ConstObjectPtr child) { return Point_Cloud_Members(child, texture, method, maps); });
    }
    bool subsurface = Point_Cloud_Texture(texture, method, maps);
    if ((texture != nullptr) && !subsurface)
        return false;
    if ((Object->Interior_Texture != nullptr) && !Point_Cloud_Texture(Object->Interior_Texture, method, maps))
        return false;
    if (const Mesh *mesh = dynamic_cast<const Mesh *>(Object))
        for (MeshIndex i = 0; i < mesh->Number_Of_Textures; i++)
            if (mesh->Textures[i] != nullptr)
            {
                if (!Point_Cloud_Texture(mesh->Textures[i], method, maps))
                    return false;
                subsurface = true;
            }
    if (const Blob *blob = dynamic_cast<const Blob *>(Object))
        for (const TEXTURE *material : blob->Element_Texture)
            if (material != nullptr)
            {
                if (!Point_Cloud_Texture(material, method, maps))
                    return false;
                subsurface = true;
            }
    return subsurface;
}

bool Parser::Subsurface_Members(ConstObjectPtr Object, const TEXTURE *inherited)
{
    if (!sceneData->useSubsurface)
        return false;
    std::unordered_set<const TextureBlendMap *> maps;
    return Point_Cloud_Members(Object, inherited, sceneData->subsurfaceMethod, maps);
}

// Whether a placed object is a union whose members are placed in its stead, warning as it is placed when asked.
bool Parser::Splits_Union(ObjectPtr Object, bool warn, bool *subsurfaceBody)
{
    if (subsurfaceBody != nullptr)
        *subsurfaceBody = false;
    // Only an unclipped union that is not a merge splits. TODO FIXME - check if bound is used
    if ((dynamic_cast<CSGUnion *>(Object) == nullptr) ||
        (dynamic_cast<CSGMerge *>(Object) != nullptr))
        return false;

    // A union whose every member is of a subsurface material diffuses light as one body, so it stays whole.
    const bool body = Subsurface_Members(Object, nullptr);
    if (subsurfaceBody != nullptr)
        *subsurfaceBody = body;
    if (body || !Object->Clip.empty())
        return false;

    // A medium prepared over the union, or a light made from it, keeps a pointer to the union, so the union stays whole.
    if (Object->surfaceLight || ((Object->interior != nullptr) &&
        (Object->interior->light ||
         std::any_of(Object->interior->media.begin(), Object->interior->media.end(),
                     [Object](const Media& medium) { return medium.PreparedFor(Object); }))))
        return false;

    /*
     * [DB 8/94]
     *
     * The object is a CSG union object. It will be split if all siblings are
     * finite, i.e. the volume of the bounding box doesn't exceed a threshold.
     */

    /* NK phmap - added code so union is not split up if it is
                  flagged for hi-density photon mapping...
              maybe we SHOULD split it anyways... do speed tests later */
    if((reinterpret_cast<CSGUnion *>(Object))->do_split == false)
        return false;

    if(!Object->Bound.empty())
    {
        /* Test if all children are finite. */
        bool finite = true;
        DBL Volume;
        for(vector<ObjectPtr>::iterator This_Sib = (reinterpret_cast<CSG *>(Object))->children.begin(); This_Sib != (reinterpret_cast<CSG *>(Object))->children.end(); This_Sib++)
        {
            BOUNDS_VOLUME(Volume, (*This_Sib)->BBox);
            if (Volume > BOUND_HUGE)
            {
                finite = false;
                break;
            }
        }

        /*
         * If the union has infinite children or splitting is not used and
         * the object is not a light group link the union to the frame.
         */

        if (((finite == false) || (sceneData->splitUnions == false)) && ((Object->Type & LIGHT_GROUP_OBJECT) != LIGHT_GROUP_OBJECT))
        {
            if (finite && warn)
                Warning("CSG union unnecessarily bounded.");
            return false;
        }

        if (warn)
            Warning("Bounded CSG union split.");
    }
    return true;
}

// Placed unions stay whole while the scene runs; once it is complete, each that splits leaves its members in its place.
void Parser::Split_Unions()
{
    std::vector<ObjectPtr> placed;
    placed.swap(sceneData->objects);
    sceneData->objects.reserve(placed.size());
    for (ObjectPtr object : placed)
        Split_Union(object);
}

// Names a union of subsurface members as the body of every object within it.
static void Mark_Subsurface_Body(ObjectPtr Object, ObjectPtr Body)
{
    Object->subsurfaceBody = Body;
    if (Object->Type & IS_COMPOUND_OBJECT)
        for (ObjectPtr child : static_cast<CompoundObject *>(Object)->children)
            Mark_Subsurface_Body(child, Body);
}

void Parser::Split_Union(ObjectPtr Object)
{
    bool subsurfaceBody;
    if (!Splits_Union(Object, false, &subsurfaceBody))
    {
        if (subsurfaceBody)
            for (ObjectPtr child : static_cast<CSG *>(Object)->children)
                Mark_Subsurface_Body(child, Object);
        Link(Object, sceneData->objects);
        return;
    }

    std::shared_ptr<const PhotonTargetGroup> group = Object->photonTargetGroup;
    if (!group && Test_Flag(Object, PH_TARGET_FLAG))
        group = std::make_shared<PhotonTargetGroup>(PhotonTargetGroup{ Object->BBox });
    // Link all children of a union to the frame; their tags already hold what they inherited from it.
    for (ObjectPtr child : static_cast<CSG *>(Object)->children)
    {
        // Child is no longer inside a CSG object.
        child->Type &= ~IS_CHILD_OBJECT;
        if (Test_Flag(child, PH_TARGET_FLAG))
            child->photonTargetGroup = group;
        Split_Union(child);
    }

    (reinterpret_cast<CSG *>(Object))->children.clear();
    Destroy_Object(Object);
}

//******************************************************************************

void Parser::Only_In(const  char *s1, const char *s2)
{
    Error("Keyword '%s' can only be used in a %s statement.",s1,s2);
}

//******************************************************************************

void Parser::Not_With(const char *s1, const char *s2)
{
    Error("Keyword '%s' cannot be used with %s.",s1,s2);
}

void Parser::Warn_Compat(bool definite, const char *syn)
{
    char isNotText[] = "is not";
    char mayNotText[] = "may not be";
    char *text;

    if (definite)
    {
        text = isNotText;
    }
    else
    {
        text = mayNotText;
    }

    Warning("%s\n"
            "  Use of this syntax %s backwards compatible with earlier versions of POV-Ray.\n"
            "  The #version directive or +MV switch will not help.",
            syn, text);
}

/*****************************************************************************
*
* FUNCTION
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
* DESCRIPTION
*
* CHANGES
*
*   Mar 1996 : Add line number info to warning message  [AED]
*
******************************************************************************/

void Parser::Global_Setting_Warn()
{
    if (sceneData->EffectiveLanguageVersion() >= 300)
        PossibleError("'%s' should be in 'global_settings{...}' statement.", CurrentTokenText().c_str());
}

/*****************************************************************************
*
* FUNCTION
*
*  Set_CSG_Children_Hollow
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
* DESCRIPTION
*
* CHANGES
*
******************************************************************************/

void Parser::Set_CSG_Children_Flag(ObjectPtr Object, unsigned int f, unsigned int  flag, unsigned int  set_flag)
{
    for(vector<ObjectPtr>::iterator Sib = (reinterpret_cast<CSG *>(Object))->children.begin(); Sib != (reinterpret_cast<CSG *>(Object))->children.end(); Sib++)
    {
        ObjectPtr p = *Sib;
        if(!Test_Flag (p, set_flag))
        {
            if ((dynamic_cast<CSGUnion *> (p) != nullptr) || // FIXME
                (dynamic_cast<CSGIntersection *> (p) != nullptr) || // FIXME
                (dynamic_cast<CSGMerge *> (p) != nullptr)) // FIXME
            {
                Set_CSG_Children_Flag(p, f, flag, set_flag);
            }
            else
            {
                p->Flags = (p->Flags & (~flag)) | f;
            }
        }
    }
}



/*****************************************************************************
*
* FUNCTION
*
*  Set_CSG_Tree_Flag
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
* DESCRIPTION
*
* CHANGES
*
******************************************************************************/

void Parser::Set_CSG_Tree_Flag(ObjectPtr Object, unsigned int f, int val)
{
    for(vector<ObjectPtr>::iterator Sib = (reinterpret_cast<CSG *>(Object))->children.begin(); Sib != (reinterpret_cast<CSG *>(Object))->children.end(); Sib++)
    {
        ObjectPtr p = *Sib;
        if ((dynamic_cast<CSGUnion *>(p) != nullptr) || // FIXME
            (dynamic_cast<CSGIntersection *>(p) != nullptr) || // FIXME
            (dynamic_cast<CSGMerge *>(p) != nullptr)) // FIXME
        {
            Set_CSG_Tree_Flag(p, f, val);
        }
        Bool_Flag (p, f, val);
    }
}

//******************************************************************************

/* NK layers - 1999 June 10 - for backwards compatibility with layered textures */
void Parser::Convert_Filter_To_Transmit(PIGMENT *Pigment)
{
    if (!Pigment)
        return;

    switch (Pigment->Type)
    {
        case PLAIN_PATTERN:
            Pigment->colour.SetFT(0.0, 1.0 - Pigment->colour.Opacity());
            break;

        default:
            Convert_Filter_To_Transmit(Pigment->Blend_Map.get());
            break;
    }
}

// NK layers - 1999 July 10 - for backwards compatibility with layered textures
void Parser::Convert_Filter_To_Transmit(GenericPigmentBlendMap *pBlendMap)
{
    if (!pBlendMap)
        return;

    if (PigmentBlendMap* pPBlendMap = dynamic_cast<PigmentBlendMap*>(pBlendMap))
    {
        POV_BLEND_MAP_ASSERT((pPBlendMap->Type == kBlendMapType_Pigment) ||
                             (pPBlendMap->Type == kBlendMapType_Density));
        for (PigmentBlendMap::Vector::iterator i = pPBlendMap->Blend_Map_Entries.begin(); i != pPBlendMap->Blend_Map_Entries.end(); i++)
        {
            Convert_Filter_To_Transmit(i->Vals);
        }
    }
    else if (ColourBlendMap* pCBlendMap = dynamic_cast<ColourBlendMap*>(pBlendMap))
    {
        for (ColourBlendMap::Vector::iterator i = pCBlendMap->Blend_Map_Entries.begin(); i != pCBlendMap->Blend_Map_Entries.end(); i++)
        {
            i->Vals.SetFT(0.0, 1.0 - i->Vals.Opacity());
        }
    }
    else
        POV_BLEND_MAP_ASSERT(false);
}

//******************************************************************************

void Parser::Expectation_Error(const char *s)
{
    Found_Instead_Error("Expected", s);
}

void Parser::SendFatalError(Exception& e)
{
    // if the front-end has been told about this exception already, we don't tell it again
    if (e.frontendnotified(true))
        return;

    PossibleError("%s", e.what());
}

void Parser::Warning(const char *format,...)
{
    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    Warning(kWarningGeneral, localvsbuffer);
}

void Parser::Warning(const MessageContext& loc, const char *format, ...)
{
    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    Warning(kWarningGeneral, loc, localvsbuffer);
}

void Parser::Warning(WarningLevel level, const char *format,...)
{
    POV_PARSER_ASSERT(level >= kWarningGeneral);

    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    if (HaveCurrentMessageContext())
        mMessageFactory.WarningAt(level, CurrentMessageContext(), "%s", localvsbuffer);
    else
        mMessageFactory.Warning(level, "%s", localvsbuffer);
}

void Parser::Warning(WarningLevel level, const MessageContext& loc, const char *format, ...)
{
    POV_PARSER_ASSERT(level >= kWarningGeneral);

    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    mMessageFactory.WarningAt(level, loc, "%s", localvsbuffer);
}

void Parser::VersionWarning(unsigned int sinceVersion, const char *format,...)
{
    if(sceneData->EffectiveLanguageVersion() >= sinceVersion)
    {
        va_list marker;
        char localvsbuffer[1024];

        va_start(marker, format);
        std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
        va_end(marker);

        Warning(kWarningLanguage, localvsbuffer);
    }
}

void Parser::PossibleError(const char *format,...)
{
    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    if (HaveCurrentMessageContext())
        mMessageFactory.PossibleErrorAt(CurrentMessageContext(), "%s", localvsbuffer);
    else
        mMessageFactory.PossibleError("%s", localvsbuffer);
}

void Parser::Error(const char *format,...)
{
#if POV_BOMB_ON_ERROR
    POV_ASSERT_HARD(false);
#endif

    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    if (HaveCurrentMessageContext())
        mMessageFactory.ErrorAt(POV_EXCEPTION(kParseErr, localvsbuffer), CurrentMessageContext(), "%s", localvsbuffer);
    else
        mMessageFactory.Error(POV_EXCEPTION(kParseErr, localvsbuffer), "%s", localvsbuffer);
}

void Parser::Error(const MessageContext& loc, const char *format, ...)
{
#if POV_BOMB_ON_ERROR
    POV_ASSERT_HARD(false);
#endif

    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    mMessageFactory.ErrorAt(POV_EXCEPTION(kParseErr, localvsbuffer), loc, "%s", localvsbuffer);
}

void Parser::ErrorInfo(const MessageContext& loc, const char *format,...)
{
    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    mMessageFactory.PossibleErrorAt(loc, "%s", localvsbuffer);
}

int Parser::Debug_Info(const char *format,...)
{
    va_list marker;
    char localvsbuffer[1024];

    va_start(marker, format);
    std::vsnprintf(localvsbuffer, sizeof(localvsbuffer), format, marker);
    va_end(marker);

    Debug_Message_Buffer.printf("%s", localvsbuffer);

    return 0;
}

void Parser::FlushDebugMessageBuffer()
{
    Debug_Message_Buffer.flush();
}

Parser::DebugTextStreamBuffer::DebugTextStreamBuffer(GenericMessenger& m) :
    TextStreamBuffer (1024*8, 160),
    mMessenger(m)
{
    // do nothing
}

Parser::DebugTextStreamBuffer::~DebugTextStreamBuffer()
{
    // do nothing
}

void Parser::DebugTextStreamBuffer::lineoutput(const char *str, unsigned int chars)
{
    char buffer[256];

    buffer[0] = 0;
    strncat(buffer, str, min((unsigned int)255, chars));

    mMessenger.UserDebug(buffer);
}

void Parser::DebugTextStreamBuffer::directoutput(const char *, unsigned int)
{
    // do nothing
}

/*****************************************************************************

 FUNCTION

   CheckPassThru()

   Checks to make sure that pass-through, high-density, and refraction
   are not simultaneously selected.  If all three are turned on, we need
   to choose an appropriate one to turn off.

  Preconditions:
    'o' is an initialized object
    'flag' is PH_PASSTHRU_FLAG, PH_TARGET_FLAG, or PH_RFR_ON_FLAG
         (this is which flag was set most recently)

  Postconditions:
    One of these flags in 'o' is turned off, since they cannot all be turned on.

******************************************************************************/

void Parser::CheckPassThru(ObjectPtr o, int flag)
{
    if( Test_Flag(o, PH_PASSTHRU_FLAG) &&
        Test_Flag(o, PH_TARGET_FLAG) &&
        !Test_Flag(o, PH_RFR_OFF_FLAG) )
    {
        switch (flag)
        {
            case PH_PASSTHRU_FLAG:
                Warning("Cannot use pass_through with refraction & target.\nTurning off refraction.");
                Set_Flag(o, PH_RFR_OFF_FLAG);
                Clear_Flag(o, PH_RFR_ON_FLAG);
                break;

            case PH_TARGET_FLAG:
                if(Test_Flag(o, PH_RFR_ON_FLAG))
                {
                    Warning("Cannot use pass_through with refraction & target.\nTurning off pass_through.");
                    Clear_Flag(o,PH_PASSTHRU_FLAG);
                }
                else
                {
                    Warning("Cannot use pass_through with refraction & target.\nTurning off refraction.");
                    Set_Flag(o, PH_RFR_OFF_FLAG);
                    Clear_Flag(o, PH_RFR_ON_FLAG);
                }
                break;

            case PH_RFR_ON_FLAG:
                Warning("Cannot use pass_through with refraction & target.\nTurning off pass_through.");
                Clear_Flag(o, PH_PASSTHRU_FLAG);
                break;
        }
    }
}

/*****************************************************************************
*
* FUNCTION
*
*   Locate_File
*
* INPUT
*
* OUTPUT
*
* RETURNS
*
* AUTHOR
*
*   POV-Ray Team
*
* DESCRIPTION
*
*   Find a file in the search path.
*
* CHANGES
*
*   Apr 1996: Don't add trailing FILENAME_SEPARATOR if we are immediately
*             following DRIVE_SEPARATOR because of Amiga probs.  [AED]
*
******************************************************************************/

shared_ptr<IStream> Parser::Locate_File(const UCS2String& filename, unsigned int stype, UCS2String& buffer, bool err_flag)
{
    UCS2String fn(filename);
    UCS2String foundfile(mFileResolver.FindFile(fn, stype));

    if(foundfile.empty() == true)
    {
        if(err_flag == true)
            PossibleError("Cannot find file '%s', even after trying to append file type extension.", UCS2toSysString(fn).c_str());

        return nullptr;
    }

    if(fn.find('.') == UCS2String::npos)
    {
        // the passed-in filename didn't have an extension, but a file has been found,
        // which means one of the appended extensions worked. we need to work out which
        // one and append it to the original filename so we can store it in the cache
        // (since it's that name that the cache search routine looks for).
        UCS2String ext = GetFileExtension(Path(foundfile));
        if (ext.size() != 0)
            fn += ext;
    }

    // ReadFile will store both fn and foundfile in the cache for next time round
    shared_ptr<IStream> result(mFileResolver.ReadFile(fn, foundfile.c_str(), stype));

    if ((result == nullptr) && (err_flag == true))
        PossibleError("Cannot open file '%s'.", UCS2toSysString(foundfile).c_str());

    buffer = foundfile;

    return result;
}
/* TODO FIXME - code above should not be there, this is how it should work but this has bugs [trf]
shared_ptr<IStream> Parser::Locate_File(const UCS2String& filename, unsigned int stype, UCS2String& buffer, bool err_flag)
{
    UCS2String foundfile(mFileResolver.FindFile(filename, stype));

    if(foundfile.empty() == true)
    {
        if(err_flag == true)
            PossibleError("Cannot find file '%s', even after trying to append file type extension.", UCS2toSysString(filename).c_str());

        return nullptr;
    }

    shared_ptr<IStream> result(mFileResolver.ReadFile(foundfile.c_str(), stype));

    if ((result == nullptr) && (err_flag == true))
        PossibleError("Cannot open file '%s'.", UCS2toSysString(foundfile).c_str());

    buffer = foundfile;

    return result;
}
*/

//******************************************************************************

OStream *Parser::CreateFile(const UCS2String& filename, unsigned int stype, bool append)
{
    return mFileResolver.CreateFile(filename, stype, append);
}

//******************************************************************************

Image *Parser::Read_Image(int filetype, const UCS2 *filename, const ImageReadOptions& options)
{
    unsigned int stype;
    Image::ImageFileType type;
    UCS2String ign;

    switch(filetype)
    {
        case GIF_FILE:
            stype = POV_File_Image_GIF;
            type = Image::GIF;
            break;
        case POT_FILE:
            stype = POV_File_Image_GIF;
            type = Image::POT;
            break;
        case SYS_FILE:
            stype = POV_File_Image_System;
            type = Image::SYS;
            break;
        case IFF_FILE:
            stype = POV_File_Image_IFF;
            type = Image::IFF;
            break;
        case TGA_FILE:
            stype = POV_File_Image_Targa;
            type = Image::TGA;
            break;
        case PGM_FILE:
            stype = POV_File_Image_PGM;
            type = Image::PGM;
            break;
        case PPM_FILE:
            stype = POV_File_Image_PPM;
            type = Image::PPM;
            break;
        case PNG_FILE:
            stype = POV_File_Image_PNG;
            type = Image::PNG;
            break;
        case JPEG_FILE:
            stype = POV_File_Image_JPEG;
            type = Image::JPEG;
            break;
        case TIFF_FILE:
            stype = POV_File_Image_TIFF;
            type = Image::TIFF;
            break;
        case BMP_FILE:
            stype = POV_File_Image_BMP;
            type = Image::BMP;
            break;
        case EXR_FILE:
            stype = POV_File_Image_EXR;
            type = Image::EXR;
            break;
        case HDR_FILE:
            stype = POV_File_Image_HDR;
            type = Image::HDR;
            break;
        default:
            throw POV_EXCEPTION(kDataTypeErr, "Unknown file type.");
    }

    shared_ptr<IStream> file = Locate_File(filename, stype, ign, true);

    if (file == nullptr)
        throw POV_EXCEPTION(kCannotOpenFileErr, "Cannot find image file.");

    return Image::Read(type, file.get(), options);
}

//******************************************************************************

RGBFTColour *Parser::Create_Colour ()
{
    return new RGBFTColour();
}

//******************************************************************************

bool Parser::POV_ARRAY::IsInitialized() const
{
    POV_PARSER_ASSERT(resizable || !DataPtrs.empty());
    return !DataPtrs.empty();
}

bool Parser::POV_ARRAY::HasElement(size_t i) const
{
    return ((i < DataPtrs.size()) && (DataPtrs[i] != nullptr));
}

const TokenId& Parser::POV_ARRAY::ElementType(size_t i) const
{
    POV_PARSER_ASSERT(resizable || (i < DataPtrs.size()));
    return (mixedType ? Types[i] : Type_);
}

TokenId& Parser::POV_ARRAY::ElementType(size_t i)
{
    POV_PARSER_ASSERT(resizable || (i < DataPtrs.size()));
    return (mixedType ? Types[i] : Type_);
}

size_t Parser::POV_ARRAY::GetLinearSize() const
{
    POV_PARSER_ASSERT(!resizable || ((maxDim == 0) && (Sizes[0] == DataPtrs.size())));
    POV_PARSER_ASSERT(!mixedType || (Types.size() == DataPtrs.size()));
    return DataPtrs.size();
}

void Parser::POV_ARRAY::Grow()
{
    POV_PARSER_ASSERT(resizable && (maxDim == 0));
    ++Sizes[0];
    DataPtrs.push_back(nullptr);
    POV_PARSER_ASSERT(DataPtrs.size() == Sizes[0]);
    if (mixedType)
    {
        Types.push_back(IDENTIFIER_TOKEN);
        POV_PARSER_ASSERT(Types.size() == Sizes[0]);
    }
}

void Parser::POV_ARRAY::GrowBy(size_t delta)
{
    POV_PARSER_ASSERT(resizable && (maxDim == 0));
    Sizes[0] += delta;
    DataPtrs.insert(DataPtrs.end(), delta, nullptr);
    if (mixedType)
    {
        Types.insert(Types.end(), delta, IDENTIFIER_TOKEN);
        POV_PARSER_ASSERT(Types.size() == Sizes[0]);
    }
}

void Parser::POV_ARRAY::GrowTo(size_t delta)
{
    POV_PARSER_ASSERT(resizable && (maxDim == 0));
    POV_PARSER_ASSERT(delta > Sizes[0]);
    GrowBy(delta - Sizes[0]);
}

void Parser::POV_ARRAY::Shrink()
{
    POV_PARSER_ASSERT(resizable && (maxDim == 0));
    POV_PARSER_ASSERT(Sizes[0] > 0);
    --Sizes[0];
    POV_PARSER_ASSERT(DataPtrs.back() == nullptr);
    DataPtrs.pop_back();
    POV_PARSER_ASSERT(DataPtrs.size() == Sizes[0]);
    if (mixedType)
    {
        POV_PARSER_ASSERT(Types.back() == IDENTIFIER_TOKEN);
        Types.pop_back();
        POV_PARSER_ASSERT(Types.size() == Sizes[0]);
    }
}

Parser::POV_ARRAY::POV_ARRAY(const POV_ARRAY& obj)
{
    maxDim = obj.maxDim;
    Type_ = obj.Type_;
    resizable = obj.resizable;
    mixedType = obj.mixedType;
    for (int i = 0; i < POV_ARRAY::kMaxDimensions; ++i)
    {
        Sizes[i] = obj.Sizes[i];
        Mags[i] = obj.Mags[i];
    }
    DataPtrs.resize(obj.DataPtrs.size());
    for (int i = 0; i < obj.DataPtrs.size(); i++)
        DataPtrs[i] = SymbolTable::Copy_Identifier(obj.DataPtrs[i], obj.ElementType(i));
    Types = obj.Types;
}

Parser::POV_ARRAY::~POV_ARRAY()
{
    for (int i = 0; i < this->DataPtrs.size(); ++i)
        SymbolTable::Destroy_Ident_Data(this->DataPtrs[i], this->ElementType(i));
}

Parser::POV_ARRAY* Parser::POV_ARRAY::Clone() const
{
    return new POV_ARRAY(*this);
}

//******************************************************************************

Parser::AssignableFunction::AssignableFunction(const AssignableFunction& obj) :
    fn(obj.vm->CopyFunction(obj.fn)),
    vm(obj.vm)
{}

Parser::AssignableFunction::AssignableFunction(FUNCTION_PTR fn, boost::intrusive_ptr<FunctionVM> vm) :
    fn(fn),
    vm(vm)
{}

Parser::AssignableFunction::~AssignableFunction()
{
    vm->DestroyFunction(fn);
}

//******************************************************************************

UCS2String Parser::BraceStackEntry::GetFileName() const
{
    return file->Name();
}

//******************************************************************************

}
// end of namespace pov_parser
