//******************************************************************************
///
/// @file core/lighting/photons.cpp
///
/// Implementations related to Photon Mapping.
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
#include "core/lighting/photons.h"
#include "core/lighting/emitter.h"
#include "core/math/finite.h"

// C++ variants of C standard header files
#include <cstdlib>

// C++ standard header files
#include <algorithm>
#include <cmath>
#include <limits>

// POV-Ray header files (base module)
#include "base/povassert.h"

// POV-Ray header files (core module)
#include "core/bounding/boundingbox.h"
#include "core/lighting/lightgroup.h"
#include "core/lighting/lightsource.h"
#include "core/material/interior.h"
#include "core/material/normal.h"
#include "core/material/pattern.h"
#include "core/material/pigment.h"
#include "core/material/texture.h"
#include "core/material/warp.h"
#include "core/math/matrix.h"
#include "core/render/ray.h"
#include "core/scene/object.h"
#include "core/scene/scenedata.h"
#include "core/scene/tracethreaddata.h"
#include "core/shape/csg.h"
#include "core/shape/portal.h"
#include "core/support/octree.h"
#include "core/support/statistics.h"

// this must be the last file included
#include "base/povdebug.h"

// behavior of pass_through objects
#define PT_FILTER_BEFORE_TARGET     // pass_through objects encountered before target do affect photons color
//#define PT_AMPLIFY_BUG              // replicate bogus v3.6 "photon amplifier" effect

namespace pov
{

using std::min;
using std::max;
using std::vector;

/* ------------------------------------------------------ */
/* global variables */
/* ------------------------------------------------------ */
SinCosOptimizations sinCosData;

/* ------------------------------------------------------ */
/* external variables */
/* ------------------------------------------------------ */
//extern int Trace_Level;
//extern int disp_elem;
//extern int disp_nelems;

/* ------------------------------------------------------ */
/* static variables */
/* ------------------------------------------------------ */

constexpr int PHOTON_BLOCK_POWER = 14;
constexpr int PHOTON_BLOCK_SIZE = 1 << PHOTON_BLOCK_POWER;
constexpr int PHOTON_BLOCK_MASK = PHOTON_BLOCK_SIZE - 1;

static_assert(PHOTON_BLOCK_POWER < std::numeric_limits<decltype(PHOTON_BLOCK_SIZE)>::digits, "PHOTON_BLOCK_POWER too large");

/// Method 2: a deposit's weight at path length depth from its light, so photons deliver the light's direct irradiance.
static double PhotonPathWeight(const LightSource* light, double depth)
{
    return light != nullptr ? Light_Photon_Path_Weight(light, depth) : 1.0;
}

class PhotonMap::PhotonBlock final
{
public:
    inline Photon& operator[](size_t i)
    {
        POV_PHOTONS_ASSERT(i < PHOTON_BLOCK_SIZE); return mData[i];
    }
    inline const Photon& operator[](size_t i) const
    {
        POV_PHOTONS_ASSERT(i < PHOTON_BLOCK_SIZE); return mData[i];
    }
private:
    Photon mData[PHOTON_BLOCK_SIZE];
};


//******************************************************************************

PhotonTrace::PhotonTrace(std::shared_ptr<SceneData> sd, TraceThreadData *td, const QualityFlags& qf, Trace::CooperateFunctor& cf) :
    Trace(sd, td, qf, cf, mediaPhotons, noRadiosity),
    mediaPhotons(sd, td, this, nullptr)
{
}

PhotonTrace::~PhotonTrace()
{
}

bool PhotonTrace::PhotonLightAffectsObject(ConstObjectPtr object) const
{
    const LightSource* light = threadData->photonSourceLight;
    if (sceneData->photonSettings.Progressive())
        return pov::PhotonLightAffectsObject(light, object) && sceneData->LightsSurface(*light, object);
    if (!light->lightGroupLight)
        return !Test_Flag(object, NO_GLOBAL_LIGHTS_FLAG) && sceneData->LightsSurface(*light, object);
    return (std::find(object->LLights.begin(), object->LLights.end(), light) != object->LLights.end()) && sceneData->LightsSurface(*light, object);
}

class PhotonOriginQuery final : public RayRootQuery, public RayObjectCondition
{
public:
    explicit PhotonOriginQuery(const Ray& ray) : ray(ray) {}
    bool Admit(ConstObjectPtr object, double depth) const override
    { return !ray.MatchesSurfaceOrigin(object, depth); }
    bool operator()(const Ray&, ConstObjectPtr object, double depth) const override
    { return Admit(object, depth); }
private:
    const Ray& ray;
};

DBL PhotonTrace::TraceRay(Ray& ray, MathColour& colour, ColourChannel&, COLC weight, bool continuedRay, DBL maxDepth, bool, const Vector3d *)
{
    Intersection bestisect;
    bool found;
    NoSomethingFlagRayObjectCondition precond;
    PhotonOriginQuery postcond(ray);
    const RayRootQueryDisabled restoreQuery(ray);
    if (ray.HasSurfaceOrigin())
        ray.SetRootQuery(&postcond);

#if POV_RENDER_STATS
    POV_ULONG nrays = threadData->Stats()[Number_Of_Rays]++;
#else
    POV_ULONG nrays = cooperateCounter++;
#endif
    if(((unsigned char) nrays & 0x0f) == 0x00)
        cooperate();

    // Check for max. trace level or ADC bailout.
    if((ray.GetTicket().traceLevel >= ray.GetTicket().maxAllowedTraceLevel) || (weight < ray.GetTicket().adcBailout))
    {
        if(weight < ray.GetTicket().adcBailout)
            threadData->Stats()[ADC_Saves]++;
        colour.Clear();
        return BOUND_HUGE;
    }

    // Set highest level traced.

    ray.GetTicket().traceLevel++;
    ray.GetTicket().maxFoundTraceLevel = max(ray.GetTicket().maxFoundTraceLevel, ray.GetTicket().traceLevel);

    if (maxDepth >= EPSILON)
        bestisect.Depth = maxDepth;

    if (sceneData->fieldRefraction && (maxDepth < EPSILON) && RefractingRay(ray))
    {
        RefractionField field(ray.GetInteriors());
        if (field.Varies())
        {
            const double base = MixedIor(ray.GetInteriors(), nullptr, nullptr);
            Ray chord(ray);
            chord.hasDifferentials = false;
            CurvedPath path;
            found = (MarchCurvedRay(chord, field, base, bestisect, path) > 0);
            if (found)
            {
                // Method 2 weights by path length, so each chord starts at the length travelled before it.
                const bool carry = sceneData->photonSettings.Progressive();
                const double startDepth = threadData->photonDepth;
                for (size_t k = 0; k + 1 < path.size(); k++)
                {
                    chord.Origin = path[k].origin;
                    chord.Direction = path[k].direction;
                    Intersection segment;
                    segment.Depth = path[k].length;
                    segment.Object = nullptr;
                    ComputeInteriorMedia(chord, segment, colour);
                    if (carry)
                        threadData->photonDepth += path[k].length;
                }
                chord.Origin = path.back().origin;
                chord.Direction = path.back().direction;
                found = ShadePhoton(chord, bestisect, colour, weight);
                threadData->photonDepth = startDepth;
            }
            ray.GetTicket().traceLevel--;
            return found ? bestisect.Depth : HUGE_VAL;
        }
    }

    found = FindIntersection(bestisect, ray, precond, postcond);
    if (found && !ShadePhoton(ray, bestisect, colour, weight))
    {
        ray.GetTicket().traceLevel--;
        return BOUND_HUGE;
    }

    ray.GetTicket().traceLevel--;

    if(found == false)
        return HUGE_VAL;
    else
        return bestisect.Depth;
}

bool PhotonTrace::ShadePhoton(Ray& ray, Intersection& bestisect, MathColour& colour, COLC weight)
{
    const auto* source = threadData->photonSourceLight;
    const bool ownEmitter = sceneData->photonSettings.Progressive() && source->emitterContainer && source->emitter && !source->emitter->IsSurface() &&
                            IsObjectInCSG(bestisect.Object, source->emitterContainer);
    if (sceneData->photonSettings.Progressive() && (ray.GetTicket().traceLevel == 1 || threadData->passThruThis) &&
        Test_Flag(bestisect.Object, PH_TARGET_FLAG) && !PhotonLightAffectsObject(bestisect.Object))
        return false;
    if ((bestisect.Csg != nullptr) && Test_Flag(bestisect.Csg, PORTAL_FLAG))
    {
        ColourChannel transm = 0.0;
        TracePortal(*static_cast<const Portal *>(bestisect.Csg), bestisect, ray, colour, transm, weight);
        return true;
    }
    if (MergesSurfaces() && !Test_Flag(bestisect.Object, OPAQUE_FLAG))
    {
        Vector3d rawnormal;
        bestisect.Object->Normal(rawnormal, &bestisect, threadData);
        (void)TakeCoincident(ray, bestisect, rawnormal, weight);
    }
    {
        // NK phmap
        int oldptflag = threadData->passThruPrev;
        threadData->passThruPrev = threadData->passThruThis;

        // if this is the photonPass and we're shooting at a target
        if (threadData->photonTargetObject != nullptr)
        {
            // start with this assumption
            threadData->passThruThis = false;

            // if either this is the first ray or the last thing we hit was a pass-through object
            if((ray.GetTicket().traceLevel==1) || threadData->passThruPrev)
            {
                if (Test_Flag(bestisect.Object, PH_TARGET_FLAG))
                {
                    // We hit *some* photon target object

                    if (!sceneData->photonSettings.Progressive() && !IsObjectInCSG(bestisect.Object,threadData->photonTargetObject))
                    {
                        // We did *not* hit *the* photon target

                        if ( (Photon_Pass_Through(bestisect.Object) || ownEmitter) //||
                        //  ( Check_No_Shadow_Group(Best_Intersection.Object, photonOptions.Light) &&
                        //  !Check_Light_Group(Best_Intersection.Object, photonOptions.Light) )
                        )
                            // Hit some passthrough object; just carry on tracing.
                        {
                            threadData->passThruThis = true;
                        }
                        else
                        {
                            // Hit some non-passthrough object other than our target; do *not* follow the ray any further.

                            threadData->passThruThis = threadData->passThruPrev;
                            threadData->passThruPrev = oldptflag;
                            return false;
                        }
                    }
                    else
                    {
                        threadData->hitObject = true;  // we need to know that we hit it
                    }
                }
                else
                {
                    // We did *not* hit a photon target

                    if ( (Photon_Pass_Through(bestisect.Object) || ownEmitter) //||
                    //  ( Check_No_Shadow_Group(Best_Intersection.Object, photonOptions.Light) &&
                    //  !Check_Light_Group(Best_Intersection.Object, photonOptions.Light) )
                    )
                        threadData->passThruThis = true;
                    else
                    {
                        // Hit some non-passthrough non-target object; do *not* follow the ray any further.

                        threadData->passThruThis = threadData->passThruPrev;
                        threadData->passThruPrev = oldptflag;
                        return false;
                    }
                }
            }
        }

        ColourChannel dummyTransm;
        ComputeTextureColour(bestisect, colour, dummyTransm, ray, weight, true);

        // NK phmap
        threadData->passThruThis = threadData->passThruPrev;
        threadData->passThruPrev = oldptflag;
    }
    return true;
}

// Calculates participating media effects up to the hit, and deposits photons in media as it goes.
void PhotonTrace::ComputeInteriorMedia(Ray& ray, Intersection& isect, MathColour& LightCol)
{
    if(qualityFlags.media && !ray.GetInteriors().empty() && InteriorMediaReach(ray))
    {
        MediaVector medialist;
        MediaModifierVector mods;
        CollectInteriorMedia(ray.GetInteriors(), medialist, sceneData->mediaBlendModes ? &mods : nullptr);

/*  TODO FIXME lightgroups
        if ((Trace_Level > 1) &&
            !threadData->passThruPrev && sceneData->photonSettings.maxMediaSteps>0 &&
            !Test_Flag(isect.Object,PH_IGNORE_PHOTONS_FLAG) &&
            Check_Light_Group(isect.Object,photonOptions.Light))
*/
        if(!medialist.empty())
        {
            if((ray.GetTicket().traceLevel > 1) && !threadData->passThruPrev && (sceneData->photonSettings.maxMediaSteps > 0))
                mediaPhotons.ComputeMediaAndDepositPhotons(medialist, &mods, ray, isect, LightCol);
            else
            {
                // compute media WITHOUT depositing photons
                ColourChannel dummyTransm;
                if (sceneData->photonSettings.Progressive())
                {
                    Ray attenuation(ray);
                    attenuation.SetFlags(Ray::OtherRay, true, true, false, ray.IsMonochromaticRay());
                    mediaPhotons.ComputeMedia(medialist, &mods, attenuation, isect, LightCol, dummyTransm);
                }
                else
                    mediaPhotons.ComputeMedia(medialist, &mods, ray, isect, LightCol, dummyTransm);
            }
        }
    }
}

void PhotonTrace::ComputeLightedTexture(MathColour& LightCol, ColourChannel&, const TEXTURE *Texture, vector<const TEXTURE *>& warps, const Vector3d& ipoint, const Vector3d& rawnormal,
                                        Ray& ray, COLC weight, Intersection& isect)
{
    int i;
    int layer_number;
    int one_colour_found, colour_found;
    DBL w1;
    DBL New_Weight, TempWeight;
    DBL Att, Trans;
    Vector3d LayNormal, TopNormal;
    TransColour LayCol;
    MathColour FilCol;
    MathColour AttCol, ResCol;
    MathColour TmpCol;
    Interior *interior;
    const TEXTURE *Layer;
    Ray NewRay(ray);
    NewRay.SetKey(ray.NextChildKey(kDrawReflection));
    int doReflection, doDiffuse, doRefraction;
    DBL reflectionWeight, refractionWeight, diffuseWeight, dieWeight, totalWeight;
    DBL choice;
    DBL Cos_Angle_Incidence;
    int TIR_occured;
    struct ObjectRestore { ConstObjectPtr &slot, value; ~ObjectRestore() { slot = value; } } objectRestore{ hitObject, hitObject };
    hitObject = isect.Object;

    double relativeIor = 1.0;
    if (NeedsRelativeIor(Texture, isect.Object))
        ComputeRelativeIOR(ray, isect.Object->interior.get(), isect.IPoint, rawnormal, relativeIor);

    WNRXVector listWNRX(wnrxPool);
    POV_REFPOOL_ASSERT(listWNRX->empty()); // verify that the WNRXVector pulled from the pool is in a cleaned-up condition

    // LightCol is the color of the light beam.

    // result color for doing diffuse
    ResCol.Clear();

    // NK 1998 - switched transmit component to zero
    FilCol = MathColour(1.0);

    Trans = 1.0;

    // initialize the new ray... we will probably end up using it
    NewRay.Origin = isect.IPoint;

    // In the future, we could enhance this so that users can determine
    // how and when photons are deposited into different media.

    // TODO FIXME - [CLi] for the sake of performance, this should be handled in the calling function, in case we're dealing with averaged textures!
    ComputeInteriorMedia(ray, isect, LightCol);

    // Get distance based attenuation.
    interior = isect.Object->interior.get();

    if (interior != nullptr)
    {
        AttCol = MathColour(interior->Old_Refract);
        if (ray.IsInterior(interior) == true)
        {
            if ((interior->Fade_Power > 0.0) && (fabs(interior->Fade_Distance) > EPSILON))
            {
                // NK attenuate
                if (interior->Fade_Power>=1000)
                {
                    AttCol *= Exp( -(1.0 - interior->Fade_Colour) * isect.Depth/interior->Fade_Distance );
                }
                else
                {
                    Att = 1.0 + pow(isect.Depth / interior->Fade_Distance, (DBL) interior->Fade_Power);
                    AttCol *= (interior->Fade_Colour + (1.0 - interior->Fade_Colour) / Att);
                }
            }
        }
        LightCol *= AttCol;
    }

    // set size here
    threadData->photonDepth += isect.Depth;


    // First, we should save this photon!

    bool progressiveReceiver = !sceneData->photonSettings.Progressive();
    for (const TEXTURE* layer = Texture; !progressiveReceiver && layer; layer = layer->Next)
        progressiveReceiver = layer->Finish->Diffuse != 0.0 || layer->Finish->DiffuseBack != 0.0 ||
                              layer->Finish->Phong != 0.0 || layer->Finish->Specular != 0.0 ||
                              (sceneData->useSubsurface && layer->Finish->UseSubsurface);
    if (progressiveReceiver && (ray.GetTicket().traceLevel > 1) && !threadData->passThruPrev &&
        !Test_Flag(isect.Object,PH_IGNORE_PHOTONS_FLAG) &&
        PhotonLightAffectsObject(isect.Object))
    {
        if (sceneData->photonSettings.Progressive())
        {
            ProgressivePhoton photon;
            photon.point = isect.IPoint;
            photon.direction = -ray.Direction;
            if (!isect.Object->FaceNormal(photon.normal, &isect))
                photon.normal = rawnormal;
            else if (dot(photon.normal, ray.Direction) > 0.0)
                photon.normal.invert();
            photon.flux = LightCol * PhotonPathWeight(threadData->photonSourceLight, threadData->photonDepth);
            if (threadData->photonSourceLight->ownSurface != nullptr &&
                IsObjectInCSG(isect.Object, threadData->photonSourceLight->ownSurface))
                photon.flux *= threadData->photonSelfShare;
            photon.physicalFlux = threadData->photonSourceLight->emitter != nullptr;
            photon.object = isect.Object;
            photon.set = ray.GetPreparedSetId();
            threadData->progressiveSurface.push_back(photon);
            threadData->Stats()[Number_Of_Photons_Stored]++;
        }
        else
            addSurfacePhoton(isect.IPoint, ray.Origin, LightCol, ray.GetPreparedSetId());
    }

#ifndef PT_FILTER_BEFORE_TARGET
    if (threadData->passThruThis)
    {
        Ray NRay(ray);
        NRay.SetKey(ray.NextChildKey(kDrawRefraction));

        NRay.Origin = isect.IPoint;
        NRay.Direction = ray.Direction;

#ifndef PT_AMPLIFY_BUG
        // Make sure we get insideness right
        if (interior != nullptr)
        {
            if (!NRay.RemoveInterior(interior))
                NRay.AppendInterior(interior);
        }
#endif // PT_AMPLIFY_BUG

        ColourChannel dummyTransm;
        TraceRay(NRay, LightCol, dummyTransm, weight, true);

#ifndef PT_AMPLIFY_BUG
        return;
#endif // PT_AMPLIFY_BUG
    }
#endif // PT_FILTER_BEFORE_TARGET

    // Loop through the layers and compute the ambient, diffuse,
    // phong and specular for these textures.
    one_colour_found = false;
    for (layer_number = 0, Layer = Texture;
         (Layer != nullptr) && (Trans > ray.GetTicket().adcBailout);
         layer_number++, Layer = Layer->Next)
    {
        // Get perturbed surface normal.
        LayNormal = rawnormal;
        isect.PNormal = rawnormal;

        if (qualityFlags.normals && (Layer->Tnormal != nullptr))
        {
            for(vector<const TEXTURE *>::iterator i(warps.begin()); i != warps.end(); i++)
                Warp_Normal(LayNormal, LayNormal, *i, Test_Flag(*i, DONT_SCALE_BUMPS_FLAG));

            Perturb_Normal(LayNormal, Layer->Tnormal, ipoint, &isect, &ray, threadData);

            if((Test_Flag(Layer->Tnormal, DONT_SCALE_BUMPS_FLAG)))
                LayNormal.normalize();

            // TODO - Reverse iterator may be less performant than forward iterator; we might want to
            //        compare performance with using forward iterators and decrement, or using random access.
            for(vector<const TEXTURE *>::reverse_iterator i(warps.rbegin()); i != warps.rend(); i++)
                UnWarp_Normal(LayNormal, LayNormal, *i, Test_Flag(*i, DONT_SCALE_BUMPS_FLAG));
        }

        // Store top layer normal.
        if (!layer_number)
        {
            TopNormal = LayNormal;
        }

        // Get surface colour.
        New_Weight = weight * Trans;
        colour_found = Compute_Pigment(LayCol, Layer->Pigment, ipoint, &isect, &ray, threadData);

        Att = Trans * max(0.0, (DBL)LayCol.Opacity());

        LayCol.colour() *= FilCol;

        ResCol += LayCol.colour() * Att;

        // If a valid color was returned set one_colour_found to true.
        // An invalid color is returned if a surface point is outside
        // an image map used just once.
        if (colour_found)
        {
            one_colour_found = true;
        }

        listWNRX->push_back(WNRX(New_Weight, LayNormal, MathColour(), Layer->Finish->Reflect_Exp));

        // angle-dependent reflectivity
        Cos_Angle_Incidence = -dot(ray.Direction, LayNormal);

        if ((isect.Object->interior == nullptr) && Layer->Finish->Reflection_Fresnel)
            throw POV_EXCEPTION_STRING("fresnel reflection used with no interior."); // TODO FIXME - wrong place to report this [trf]

        ComputeReflectivity (listWNRX->back().weight, listWNRX->back().reflec,
                             Layer->Finish->Reflection_Max, Layer->Finish->Reflection_Min,
                             Layer->Finish->Reflection_Fresnel, Layer->Finish->Reflection_Falloff,
                             Cos_Angle_Incidence, relativeIor);

        ComputeMetallic (listWNRX->back().reflec, Layer->Finish->Reflect_Metallic, LayCol.colour(), Cos_Angle_Incidence);

        // Get new filter color.
        if (colour_found)
        {
            FilCol *= LayCol.TransmittedColour();
            if(Layer->Finish->Conserve_Energy)
            {
                // adjust filcol based on reflection
                // this would work so much better with r,g,b,rt,gt,bt
                FilCol *= (1.0-listWNRX->back().reflec).ClippedUpper(1.0);
            }
        }

        // Get new remaining translucency.
        Trans = min(1.0f, fabs(FilCol.Greyscale()));
    }

    //******************
    // now that we have color info, we can determine what we want to do next
    //*******************

    if (threadData->photonTargetObject)
    {
        // if photon is for caustic map, then do
        //   reflection/refraction always
        //   diffuse never
        doReflection = 1;
        doRefraction = 1;
        doDiffuse = 0;
    }
    else
    {
        // if photon is for global map, then decide which we want to do
        diffuseWeight = ResCol.WeightAbsGreyscale();
        // use top-layer finish only
        if(Texture->Finish)
            diffuseWeight*=Texture->Finish->Diffuse * Texture->Finish->BrillianceAdjust;
        refractionWeight = Trans;
        // reflection only for top layer!!!!!!
        // TODO is "rend()" the top layer or the bottom layer???
        reflectionWeight = listWNRX->rend()->reflec.WeightAbsGreyscale();
        dieWeight = max(0.0,(1.0-diffuseWeight));

        // normalize weights: make sum be 1.0
        totalWeight = reflectionWeight + refractionWeight + diffuseWeight + dieWeight;
        if ((reflectionWeight + refractionWeight + diffuseWeight) > ray.GetTicket().adcBailout)
        {
            diffuseWeight /= totalWeight;
            refractionWeight /= totalWeight;
            reflectionWeight /= totalWeight;
            dieWeight /= totalWeight;

            // now, determine which we want to use
            choice = DrawUnit(ray.NextChildKey(kDrawPhotonChoice));
            if (choice<diffuseWeight)
            {
                // do diffuse
                ResCol /= diffuseWeight;
                // debugging code left here for future use when global photons are fully implemented...
                //if (diffuseWeight<.999)
                //{
                //  ResCol *= 20.0;
                //}
                //else
                //{
                //  ResCol *= 2.0;
                //}
                doReflection = 0;
                doRefraction = 0;
                doDiffuse = 1;
                threadData->passThruPrev = false;
            }
            else if (choice<diffuseWeight+refractionWeight)
            {
                // do refraction
                FilCol /= refractionWeight;
                doReflection = 0;
                doRefraction = 1;
                doDiffuse = 0;
                threadData->passThruPrev = true;
            }
            else if (choice<diffuseWeight+refractionWeight+reflectionWeight)
            {
                // do reflection
                // TODO again, is "rend()" the top layer?
                listWNRX->rend()->reflec /= reflectionWeight;
                doReflection = 1;
                doRefraction = 0;
                doDiffuse = 0;
                threadData->passThruPrev = true;
            }
            else
            {
                // die
                doReflection = 0;
                doRefraction = 0;
                doDiffuse = 0;
            }
        }
        else
        {
            doReflection = 0;
            doRefraction = 0;
            doDiffuse = 0;
        }

    }

#ifdef PT_FILTER_BEFORE_TARGET
    if (threadData->passThruThis)
    {
        w1 = FilCol.WeightMax();
        New_Weight = weight * max(w1, 0.0);
        // TODO FIXME - replace the two lines above with:
        //  w1 = FilCol.weightMaxAbs();
        //  New_Weight = weight * w1;

        // Trace refracted ray.
        threadData->GFilCol = FilCol;

        Ray NRay(ray);
        NRay.SetKey(ray.NextChildKey(kDrawRefraction));

        NRay.Origin = isect.IPoint;
        NRay.Direction = ray.Direction;

        MathColour CurLightCol;
        MathColour GFilCol = threadData->GFilCol;
        CurLightCol = LightCol * GFilCol;

#ifndef PT_AMPLIFY_BUG
        // Make sure we get insideness right
        if (interior != nullptr)
        {
            if (!NRay.RemoveInterior(interior))
                NRay.AppendInterior(interior);
        }
#endif // PT_AMPLIFY_BUG

        ColourChannel dummyTransm = 0.0; // Shouldn't matter, but placates static code analysis.
        const RayLeavingScope leaving(NRay, hitObject);
        TraceRay(NRay, CurLightCol, dummyTransm, (float)New_Weight, true);

#ifndef PT_AMPLIFY_BUG
        return;
#endif // PT_AMPLIFY_BUG
    }
#endif // PT_FILTER_BEFORE_TARGET

    // Shoot diffusely scattered photons.

    if (doDiffuse)
    {
        //ChooseRay(Ray &NewRay, Vector3d& Normal, Vector3d& Raw_Normal, int WhichRay)
        ChooseRay(NewRay, LayNormal, rawnormal, int(Draw(NewRay.GetKey(), kDrawPhotonBounce, 0) * 400)); // TODO - magic number

        MathColour CurLightCol;
        CurLightCol = LightCol * ResCol;

        // don't trace if < EPSILON

        // now trace it
        ColourChannel dummyTransm;
        TraceRay(NewRay, CurLightCol, dummyTransm, 1.0, false);
    }

    // Shoot refracted photons.

    TIR_occured = false;

    // only really do refraction if...
    //  (1) We have already reached the target, -and-
    //  (2) (a) photon refraction is turned on for the object, and not explicitly turned off for the light, -or-
    //      (b) photon refraction is turned on for the light, and not explicitly turned off for the object
    doRefraction = doRefraction &&
                   ( ( Test_Flag(isect.Object, PH_RFR_ON_FLAG) && !(threadData->photonSourceLight->Flags & PH_RFR_OFF_FLAG) ) ||
                     ( !Test_Flag(isect.Object, PH_RFR_OFF_FLAG) && (threadData->photonSourceLight->Flags & PH_RFR_ON_FLAG) ) ||
                     threadData->passThruThis );

    // If the surface is translucent a transmitted ray is traced
    // and its illumination is filtered by FilCol.
    if (doRefraction && ((interior = isect.Object->interior.get()) != nullptr) && (Trans > ray.GetTicket().adcBailout) && qualityFlags.refractions)
    {
        w1 = FilCol.WeightMax();
        New_Weight = weight * max(w1, 0.0);
        // TODO FIXME - replace the two lines above with:
        //  w1 = FilCol.weightMaxAbs();
        //  New_Weight = weight * w1;

        // Trace refracted ray.
        threadData->GFilCol = FilCol;

        TIR_occured = ComputeRefractionForPhotons(Texture->Finish, interior, isect.IPoint, ray, TopNormal, rawnormal, LightCol, New_Weight);
    }

    // Shoot reflected photons.

    // If total internal reflection occurred all reflections using
    // TopNormal are skipped.

    // only really do reflection if...
    //  (1) We have already reached the target, -and-
    //  (2) (a) photon reflection is turned on for the object, and not explicitly turned off for the light, -or-
    //      (b) photon reflection is turned on for the light, and not explicitly turned off for the object
    doReflection = doReflection &&
                   ( ( ( Test_Flag(isect.Object, PH_RFL_ON_FLAG) && !(threadData->photonSourceLight->Flags & PH_RFL_OFF_FLAG) ) ||
                       ( !Test_Flag(isect.Object, PH_RFL_OFF_FLAG) && (threadData->photonSourceLight->Flags & PH_RFL_ON_FLAG) ) ) &&
                     !threadData->passThruThis );

    if(doReflection && qualityFlags.reflections)
    {
        Layer = Texture;
        for (i = 0; i < layer_number; i++)
        {
            if ((!TIR_occured) ||
                (fabs(TopNormal[X]-(*listWNRX)[i].normal[X]) > EPSILON) ||
                (fabs(TopNormal[Y]-(*listWNRX)[i].normal[Y]) > EPSILON) ||
                (fabs(TopNormal[Z]-(*listWNRX)[i].normal[Z]) > EPSILON))
            {
                if (!(*listWNRX)[i].reflec.IsZero())
                {
                    // Added by MBP for metallic reflection
                    TmpCol = LightCol;

                    if ((*listWNRX)[i].reflex != 1.0)
                    {
                        TmpCol = (*listWNRX)[i].reflec * Pow(TmpCol, (*listWNRX)[i].reflex);
                    }
                    else
                    {
                        TmpCol = (*listWNRX)[i].reflec * TmpCol;
                    }

                    TempWeight = (*listWNRX)[i].weight * (*listWNRX)[i].reflec.WeightMax();

                    ComputeReflection(Layer->Finish, isect.IPoint, ray, LayNormal, rawnormal, TmpCol, TempWeight);
                }
            }

            // if global photons, then stop after first layer
            if (threadData->photonTargetObject == nullptr)
                break;

            Layer = Layer->Next;
        }
    }

    // now reset the depth!
    threadData->photonDepth -= isect.Depth;
}


bool PhotonTrace::ComputeRefractionForPhotons(const FINISH* finish, Interior *interior, const Vector3d& ipoint, Ray& ray, const Vector3d& normal, const Vector3d& rawnormal, MathColour& colour, COLC weight)
{
    Ray nray(ray);
    Vector3d localnormal;
    double n, ior, dispersion;
    unsigned int dispersionelements = interior->Disp_NElems;
    POV_ASSERT(dispersionelements >= DISPERSION_ELEMENTS_MIN);
    bool totalReflection = false;

    nray.SetFlags(Ray::RefractionRay, ray);
    const std::uint64_t refractionKey = ray.NextChildKey(kDrawRefraction);
    nray.SetKey(refractionKey);

    // Set up new ray.
    nray.Origin = ipoint;

    InterfaceIor sides;
    ComputeInterfaceIor(nray, interior, ipoint, rawnormal, sides);
    ior = sides.ior;
    dispersion = sides.dispersion;
    dispersionelements = sides.dispersionElements;

    bool haveDispersion = (fabs(dispersion - 1.0) >= EPSILON);

    // Do the two mediums traversed have the same indices of refraction?
    if((fabs(ior - 1.0) < EPSILON) && !haveDispersion)
    {
        // Only transmit the ray.
        nray.Direction = ray.Direction;
        nray.Origin = ipoint + sides.leave * nray.Direction;
        // Trace a transmitted ray.
        threadData->Stats()[Transmitted_Rays_Traced]++;

        MathColour lc(colour * MathColour(threadData->GFilCol));

        ColourChannel dummyTransm;
        const RayLeavingScope leaving(nray, hitObject);
        TraceRay(nray, lc, dummyTransm, weight, true);
    }
    else
    {
        // Refract the ray.
        n = dot(ray.Direction, normal);

        if(n <= 0.0)
        {
            localnormal = normal;
            n = -n;
        }
        else
            localnormal = -normal;

        if(!haveDispersion)
            totalReflection = TraceRefractionRayForPhotons(finish, ipoint, ray, nray, ior, n, normal, rawnormal, localnormal, colour, weight, sides.leave);
        else if(ray.IsMonochromaticRay())
            totalReflection = TraceRefractionRayForPhotons(finish, ipoint, ray, nray, ray.GetSpectralBand().GetDispersionIOR(ior, dispersion), n, normal, rawnormal, localnormal, colour, weight, sides.leave);
        else
        {
            for(unsigned int i = 0; i < dispersionelements; i++)
            {
                MathColour tempColour;

                // NB setting the dispersion factor also causes the MonochromaticRay flag to be set
                SpectralBand spectralBand(i, dispersionelements);
                nray.SetSpectralBand(spectralBand);
                nray.SetKey(DeriveKey(refractionKey, kDrawRefraction, i));

                tempColour = colour * spectralBand.GetHue() / DBL(dispersionelements);

                (void)TraceRefractionRayForPhotons(finish, ipoint, ray, nray, spectralBand.GetDispersionIOR(ior, dispersion), n, normal, rawnormal, localnormal, tempColour, weight, sides.leave);
            }
        }
    }

    return totalReflection;
}

bool PhotonTrace::TraceRefractionRayForPhotons(const FINISH* finish, const Vector3d& ipoint, Ray& ray, Ray& nray, DBL ior, DBL n, const Vector3d& normal, const Vector3d& rawnormal, const Vector3d& localnormal, MathColour& colour, COLC weight, DBL leave)
{
    // Compute refracted ray direction using Heckbert's method.
    DBL t = 1.0 + Sqr(ior) * (Sqr(n) - 1.0);

    if(t < 0.0)
    {
        // Total internal reflection occurred.
        threadData->Stats()[Internal_Reflected_Rays_Traced]++;
        ComputeReflection(finish, ipoint, ray, normal, rawnormal, colour, weight);

        return true;
    }

    t = ior * n - sqrt(t);

    nray.Direction = ior * ray.Direction + t * localnormal;

    // Trace a refracted ray.
    threadData->Stats()[Refracted_Rays_Traced]++;

    MathColour lc;
    MathColour GFilCol = threadData->GFilCol;
    lc = colour * GFilCol;

    ColourChannel dummyTransm;
    nray.Origin = ipoint + leave * nray.Direction;
    const RayLeavingScope leaving(nray, hitObject);
    TraceRay(nray, lc, dummyTransm, weight, false);

    return false;
}



/*****************************************************************************

  FUNCTION

  addSurfacePhoton()

  Adds a photon to the array of photons.

  Preconditions:
    InitBacktraceEverything() was called
    'Point' is the intersection point to store the photon
    'Origin' is the origin of the light ray
    'LightCol' is the color of the light propagated through the scene
    'RawNorm' is the raw normal of the surface intersected

  Postconditions:
    Another photon is allocated (by AllocatePhoton())
    The information passed in (as well as renderer->sceneData->photonSettings.photonDepth)
      is stored in the photon data structure.

******************************************************************************/

void PhotonTrace::addSurfacePhoton(const Vector3d& Point, const Vector3d& Origin, const MathColour& LightCol, PreparedSetId preparedSetId)
{
    // TODO FIXME - this seems to have a lot in common with addMediaPhoton()
    Photon *photon;
    MathColour LightCol2;
    DBL Attenuation;
    Vector3d d;
    DBL d_len, phi, theta;
    PhotonMap *map;

    // first, compensate for POV's weird light attenuation
    LightSource *photonLight = threadData->photonSourceLight;
    if ((photonLight->Fade_Power > 0.0) && (fabs(photonLight->Fade_Distance) > EPSILON))
    {
        Attenuation = 2.0 / (1.0 + pow(threadData->photonDepth / photonLight->Fade_Distance, photonLight->Fade_Power));
    }
    else
        Attenuation = 1;

    LightCol2 = LightCol * (Attenuation * threadData->photonSpread*threadData->photonSpread);
    if(!photonLight->Parallel)
        LightCol2 *= (threadData->photonDepth*threadData->photonDepth);

    // if too dark, maybe we should stop here

#ifdef GLOBAL_PHOTONS
    if (threadData->photonObject == nullptr)
    {
        map = &globalPhotonMap;
        threadData->Stats()[Number_Of_Global_Photons_Stored]++;
    }
    else
#endif
    {
        map = &threadData->SurfacePhotonMap(preparedSetId);
        threadData->Stats()[Number_Of_Photons_Stored]++;
    }


    // allocate the photon
    photon = map->AllocatePhoton();

    // convert photon from three floats to 4 bytes
    photon->colour = PhotonColour(ToRGBColour(LightCol2));

    // store the location
    photon->Loc = PhotonVector3d(Point);

    // now determine rotation angles
    d = (Origin - Point).normalized();
    d_len = sqrt(d[X]*d[X]+d[Z]*d[Z]);

    phi = acos(d[X]/d_len);
    if (d[Z]<0) phi = -phi;

    theta = acos(d_len);
    if (d[Y]<0) theta = -theta;

    // cram these rotation angles into two signed bytes
    photon->theta=(signed char)(theta*127.0/M_PI);
    photon->phi=(signed char)(phi*127.0/M_PI);

}

PhotonMediaFunction::PhotonMediaFunction(std::shared_ptr<SceneData> sd, TraceThreadData *td, Trace *t, PhotonGatherer *pg) :
    MediaFunction(td, t, pg),
    sceneData(sd)
{
}

/*****************************************************************************

  FUNCTION

  addMediaPhoton()

  Adds a photon to the array of photons.

  Preconditions:
    InitBacktraceEverything() was called
    'Point' is the intersection point to store the photon
    'Origin' is the origin of the light ray
    'LightCol' is the color of the light propagated through the scene

  Postconditions:
    Another photon is allocated (by AllocatePhoton())
    The information passed in (as well as renderer->sceneData->photonSettings.photonDepth)
      is stored in the photon data structure.

******************************************************************************/

void PhotonMediaFunction::addMediaPhoton(const Vector3d& Point, const Vector3d& Origin, const MathColour& LightCol, DBL depthDiff, PreparedSetId preparedSetId)
{
    // TODO FIXME - this seems to have a lot in common with addSurfacePhoton()
    Photon *photon;
    MathColour LightCol2;
    DBL Attenuation;
    Vector3d d;
    DBL d_len, phi, theta;

    // first, compensate for POV's weird light attenuation
    // TODO CLARIFY - what *exactly* does this compensate for (and how)??
    LightSource *photonLight = threadData->photonSourceLight;
    if ((photonLight->Fade_Power > 0.0) && (fabs(photonLight->Fade_Distance) > EPSILON))
        Attenuation = 2.0 / (1.0 + pow((threadData->photonDepth+depthDiff) / photonLight->Fade_Distance, photonLight->Fade_Power));
    else
        Attenuation = 1;

#if 0
    LightCol2 = LightCol * (sceneData->photonSettings.photonSpread*sceneData->photonSettings.photonSpread);
    if(!photonLight->Parallel)
        LightCol2 *= ( (sceneData->photonSettings.photonDepth+depthDiff)*(sceneData->photonSettings.photonDepth+depthDiff) * Attenuation );
#else
    LightCol2 = LightCol * (Attenuation * threadData->photonSpread*threadData->photonSpread);
    if(!photonLight->Parallel)
        LightCol2 *= ( (threadData->photonDepth+depthDiff) * (threadData->photonDepth+depthDiff) );
#endif

    // if too dark, maybe we should stop here


    // allocate the photon
    if (threadData->photonTargetObject == nullptr)
        return;

    threadData->Stats()[Number_Of_Media_Photons_Stored]++;

    photon = threadData->MediaPhotonMap(preparedSetId).AllocatePhoton();

    // convert photon from three floats to 4 bytes
    photon->colour = PhotonColour(ToRGBColour(LightCol2));

    // store the location
    photon->Loc = PhotonVector3d(Point);

    // now determine rotation angles
    d = (Origin - Point).normalized();
    d_len = sqrt(d[X]*d[X]+d[Z]*d[Z]);

    phi = acos(d[X]/d_len);
    if (d[Z]<0) phi = -phi;

    theta = acos(d_len);
    if (d[Y]<0) theta = -theta;

    // cram these rotation angles into two signed bytes
    photon->theta=(signed char)(theta*127.0/M_PI);
    photon->phi=(signed char)(phi*127.0/M_PI);

}

void PhotonMediaFunction::ComputeMediaAndDepositPhotons(MediaVector& medias, const MediaModifierVector *mods, const Ray& ray,
                                                        const Intersection& isect, MathColour& colour)
{
    ModifierScope scope(*this, mods);
    LightSourceEntryVector lights;
    LitIntervalVector litintervals;
    MediaIntervalVector mediaintervals;
    Media *IMedia;
    bool all_constant_and_light_ray = ray.IsShadowTestRay();  // is all the media constant?
    bool ignore_photons = true;
    bool use_extinction = false;
    bool use_scattering = false;
    int minSamples;
    DBL aa_threshold = HUGE_VAL;

    // Find media with the largest number of intervals.
    IMedia = medias.front();

    for(MediaVector::iterator i(medias.begin()); i != medias.end(); i++)
    {
        // find media with the most intervals
        if((*i)->Intervals > IMedia->Intervals)
            IMedia = (*i);

        // find smallest AA_Threshold
        if((*i)->AA_Threshold < aa_threshold)
            aa_threshold = (*i)->AA_Threshold;

        // do not ignore photons if at least one media wants photons
        ignore_photons = ignore_photons && (*i)->ignore_photons;

        // use extinction if at least one media wants extinction
        use_extinction = use_extinction || (*i)->use_extinction;

        // use scattering if at least one media wants scattering
        use_scattering = use_scattering || (*i)->use_scattering;

        // NK fast light_ray media calculation for constant media
        for (vector<PIGMENT*>::iterator ii = (*i)->Density.begin(); ii != (*i)->Density.end(); ++ ii)
            all_constant_and_light_ray = all_constant_and_light_ray && ((*ii)->Type == PLAIN_PATTERN);
    }

    // If this is a light ray and no extinction is used we can return.
    if((!use_extinction)) // TODO FIXME - this condition implies that when no extinction is used, no photons are deposited, which Nathan thinks is a bug [trf] September 5th, 2005
        return;

    // Prepare the Monte Carlo integration along the ray from P0 to P1.
    // for photon trace, this is always a light ray, so always do this
    ComputeMediaLightInterval(lights, litintervals, ray, isect, medias);

    if(litintervals.empty())
        litintervals.push_back(LitInterval(false, 0.0, isect.Depth, 0, 0));

    // Set up sampling intervals (makes sure we will always have enough intervals)
    ComputeMediaSampleInterval(litintervals, mediaintervals, IMedia);

    if(mediaintervals.front().s0 > 0.0)
        mediaintervals.insert(mediaintervals.begin(),
                              MediaInterval(false, 0,
                                            0.0,
                                            mediaintervals.front().s0,
                                            mediaintervals.front().s0,
                                            0, 0));
    if(mediaintervals.back().s1 < isect.Depth)
        mediaintervals.push_back(MediaInterval(false, 0,
                                               mediaintervals.back().s1,
                                               isect.Depth,
                                               isect.Depth - mediaintervals.back().s1,
                                               0, 0));

    minSamples = IMedia->Min_Samples;

    // Sample all intervals.
    // NOTE: We probably should change this to use only one interval
    //if((IMedia->Sample_Method == 3) && !all_constant_and_light_ray) //  adaptive sampling
    //  ComputeMediaAdaptiveSampling(medias, lights, mediaintervals, ray, IMedia, aa_threshold, minSamples, ignore_photons, use_scattering, false);
    //else
    DepositMediaPhotons(colour, medias, lights, mediaintervals, ray, minSamples, ignore_photons, use_scattering, all_constant_and_light_ray);
}

void PhotonMediaFunction::DepositMediaPhotons(MathColour& colour, MediaVector& medias, LightSourceEntryVector& lights, MediaIntervalVector& mediaintervals,
                                              const Ray& ray, int minsamples, bool ignore_photons, bool use_scattering, bool all_constant_and_light_ray)
{
    if (mediaintervals.empty())
        return;
    const bool prepared = PreparedRequired(medias, ray);
    const bool constant = prepared && ConstantMediaCoefficients(medias, ray);
    double resolution = 0.0, coarsening = 1.0;
    if (prepared)
    {
        PrepareFields(medias, ray);
        for (const MediaInterval& interval : mediaintervals)
            if (!IsFiniteNumber(interval.s0) || !IsFiniteNumber(interval.s1) || !IsFiniteNumber(interval.ds))
                throw POV_EXCEPTION_STRING("Prepared photon deposition requires finite media intervals.");
        resolution = PreparedResolution(medias, ray, mediaintervals.back().s1);
        if (!constant)
        {
            CoarsenPreparedResolution(medias, ray, mediaintervals.front().s0, mediaintervals.back().s1, resolution, coarsening);
            SplitPreparedIntervals(medias, ray, mediaintervals);
        }
    }
    auto preparedCount = [&](const MediaInterval& interval, int count) {
        if (!prepared || constant)
            return count;
        const double width = PreparedStep(medias, ray, interval, resolution * coarsening, coarsening);
        const double steps = std::ceil(interval.ds / width);
        if (!(width > 0.0) || !IsFiniteNumber(steps) || steps > std::numeric_limits<int>::max())
            throw POV_EXCEPTION_STRING("The prepared photon march has no finite step count.");
        return std::max(count, int(steps));
    };
    if (sceneData->photonSettings.Progressive())
    {
        const auto domain = VolumeDomain(medias);
        const size_t firstBeam = threadData->progressiveMedia.size();
        double lastEnd = -1.0;
        for (auto& interval : mediaintervals)
        {
            if (interval.ds <= 0.0)
                continue;
            const int count = preparedCount(interval, std::max(1, std::max(minsamples, int(std::min(double(sceneData->photonSettings.maxMediaSteps),
                                                               std::ceil(interval.ds / (threadData->photonSpread * sceneData->photonSettings.mediaSpacingFactor)))))));
            const double step = interval.ds / count;
            const MathColour intervalColour = colour;
            MathColour constantEmission, constantExtinction, constantScattering;
            if (constant)
                ComputeMediaCoefficients(medias, ray, ray.Evaluate(interval.s0), true,
                                         constantEmission, constantExtinction, constantScattering);
            for (int sample = 0; sample < count; ++sample)
            {
                const double start = interval.s0 + sample * step;
                MediaInterval cell(false, 0, start, start + step, step, 0, 0);
                MathColour emission, opticalDepth;
                if (constant)
                {
                    opticalDepth = constantExtinction * step;
                    colour = intervalColour * Exp(-constantExtinction * (start - interval.s0));
                }
                else
                    ComputeOneMediaSample(medias, lights, cell, ray, 0.5, emission, opticalDepth, 3,
                                          ignore_photons, use_scattering, true, prepared);
                if (use_scattering && !ignore_photons)
                {
                    ProgressiveVolumePhoton photon;
                    photon.point = ray.Evaluate(start + 0.5 * step);
                    photon.direction = -ray.Direction;
                    photon.flux = colour;
                    photon.depth = threadData->photonDepth + start;
                    photon.extinction = opticalDepth / step;
                    photon.length = step;
                    photon.domain = domain;
                    photon.light = threadData->photonSourceLight;
                    photon.selfShare = threadData->photonSelfShare;
                    photon.grouped = photon.light != nullptr && photon.light->lightGroupLight;
                    photon.set = std::uint32_t(ray.GetPreparedSetId());
                    bool merged = false;
#ifndef POV_PROGRESSIVE_VOLUME_POINTS
                    if (threadData->progressiveMedia.size() > firstBeam && (sample > 0 || lastEnd == start))
                    {
                        auto& previous = threadData->progressiveMedia.back();
                        bool same = true;
                        for (int channel = 0; channel < MathColour::channels; ++channel)
                            same = same && previous.extinction[channel] == photon.extinction[channel];
                        if (same)
                        {
                            previous.length += step;
                            previous.point = ray.Evaluate(start + step - previous.length * 0.5);
                            merged = true;
                        }
                    }
#endif
                    if (!merged)
                    {
                        threadData->progressiveMedia.push_back(photon);
                        threadData->Stats()[Number_Of_Media_Photons_Stored]++;
                    }
                    lastEnd = start + step;
                }
                if (!constant)
                    colour *= Exp(-opticalDepth);
            }
            if (constant)
                colour = intervalColour * Exp(-constantExtinction * interval.ds);
        }
        return;
    }
    int j;
    MathColour Od;
    DBL d0;
    MathColour C0;
    MathColour od0;
    MathColour PhotonColour;

    Od = colour;
    const std::uint64_t key = ray.NextChildKey(kDrawMedia);

    auto nativeCount = [&](double value) {
        return prepared ? std::max(1, int(std::min(double(sceneData->photonSettings.maxMediaSteps), value))) : int(value);
    };
    for(MediaIntervalVector::iterator i(mediaintervals.begin()); i != mediaintervals.end(); i++)
    {
        DBL mediaSpacingFactor;
        const double beamScale = threadData->photonSpread * (threadData->photonSourceLight->Parallel ? 1.0 : threadData->photonDepth);
        if (prepared && (!(beamScale > 0.0) || !IsFiniteNumber(beamScale)))
            throw POV_EXCEPTION_STRING("Prepared native photon deposition requires a positive finite beam depth and spread.");
        if (prepared && !(i->ds > 0.0))
            continue;
        const std::uint64_t intervalKey = DeriveKey(key, kDrawMedia, i - mediaintervals.begin());

        if(!threadData->photonSourceLight->Parallel)
        {
            minsamples=nativeCount
                ((*i).ds /
                (threadData->photonSpread *
                threadData->photonDepth *
                sceneData->photonSettings.mediaSpacingFactor));
        }
        else
        {
            minsamples=nativeCount
                ((*i).ds /
                (threadData->photonSpread *
                sceneData->photonSettings.mediaSpacingFactor));
        }
        if (minsamples<=sceneData->photonSettings.maxMediaSteps)
        {
            // all's well
            mediaSpacingFactor = sceneData->photonSettings.mediaSpacingFactor;
        }
        else
        {
            // too many steps - use fewer steps and a bigger spacing factor
            minsamples = sceneData->photonSettings.maxMediaSteps;
            if(!threadData->photonSourceLight->Parallel)
            {
                mediaSpacingFactor =
                ((*i).ds /
                (threadData->photonSpread *
                threadData->photonDepth *
                minsamples));
            }
            else
            {
                mediaSpacingFactor =
                ((*i).ds /
                (threadData->photonSpread *
                minsamples));
            }
        }
        if (prepared)
        {
            minsamples = preparedCount(*i, std::max(1, minsamples));
            mediaSpacingFactor = i->ds / (beamScale * minsamples);
            if (constant)
                ComputeOneMediaSample(medias, lights, *i, ray, 0.5, C0, od0, 2, ignore_photons, use_scattering, true, true);
        }
        // Sample current interval.

        threadData->Stats()[Media_Intervals]++;

        for(j = 0; j < minsamples; j++)
        {
            d0 = (j + 0.5 + Draw(intervalKey, kDrawMediaSample, j)*sceneData->photonSettings.jitter - 0.5*sceneData->photonSettings.jitter) / minsamples;
            if (!constant)
                ComputeOneMediaSample(medias, lights, *i, ray, d0, C0, od0, 2, ignore_photons, use_scattering, true, prepared);

            if (use_scattering && !ignore_photons && MediaLitBy(medias, *threadData->photonSourceLight))
            {
                if(!threadData->photonSourceLight->Parallel)
                {
                    PhotonColour = Od * ( mediaSpacingFactor *
                                          threadData->photonSpread *
                                          (threadData->photonDepth+d0*(*i).ds+(*i).s0) );
                }
                else
                {
                    PhotonColour = Od * ( mediaSpacingFactor *
                                          threadData->photonSpread );
                }

                Vector3d TempPoint;
                TempPoint = ray.Evaluate(d0*(*i).ds+(*i).s0);

                addMediaPhoton(TempPoint, ray.Origin, PhotonColour, d0*(*i).ds+(*i).s0, ray.GetPreparedSetId());
            }
        }
    }

    // Sum the influences of all intervals.
    Od.Clear();

    for(MediaIntervalVector::iterator i(mediaintervals.begin()); i != mediaintervals.end(); i++)
    {
        // Add optical depth of current interval.

        if ((*i).samples > 0)
            Od += (*i).od / (DBL)(*i).samples;
        else
            POV_ASSERT((*i).od.IsZero());
    }

    // Add contribution estimated for the participating media.
    colour *= Exp(-Od);
}

/*****************************************************************************

 FUNCTION

   InitBacktraceEverything()

   Allocates memory.
   Initializes all photon mapping stuff.
   Does not create the photon map.

   Preconditions: InitBacktraceEverything() not yet called
                    or
                  both InitBacktraceEverything() and FreeBacktraceEverything() called

   Postconditions:
      If photonSettings.photonsEnabled is true, then
        memory for photon mapping is allocated.
      else
        nothing is done

******************************************************************************/
PhotonMap::PhotonMap()
{
    minGatherRad = 0.0;

    // defaults
    minGatherRadMult=1.0;
    gatherRadStep=0.5;
    gatherNumSteps=2;

    numPhotons = 0;
}

SinCosOptimizations::SinCosOptimizations()
{
    int i;
    double theta;

    // create the sin/cos arrays for speed
    // range is -127..+127  =>  0..254
    sinTheta = new DBL [255];
    cosTheta = new DBL [255];
    for(i=0; i<255; i++)
    {
        theta = (double)(i-127)*M_PI/127.0;
        sinTheta[i] = sin(theta);
        cosTheta[i] = cos(theta);
    }
}

SinCosOptimizations::~SinCosOptimizations()
{
    if (sinTheta)
        delete[] sinTheta;

    if (cosTheta)
        delete[] cosTheta;
}


/*****************************************************************************

 FUNCTION

  AllocatePhoton(PhotonMap *map)
    allocates a photon

    Photons are allocated in blocks.  map->mBlockList is a
    dynamically-created array of these blocks.  The blocks themselves
    are allocated as they are needed.

  Preconditions:
    InitBacktraceEverything was called

  Postconditions:
    Marks another photon as allocated (and allocates another block of
    photons if necessary).
    Returns a pointer to the new photon.
    This will be the next available photon in array.

******************************************************************************/

Photon* PhotonMap::AllocatePhoton()
{
    // a mutex would be needed if we were allocating photons into the same map
    // from different threads...
    // but we have a different map for each thread, so there's no danger there...

    int i,j;
    hasBounds = false;

    // array mapping function

    i = GetIndexInBlock(numPhotons);
    j = GetBlockId(numPhotons);

    // new photon
    numPhotons++;

    if (j >= mBlockList.size())
        // allocate a new block of photons
        mBlockList.push_back(new PhotonBlock);

    return &GetPhoton(j, i);
}

void PhotonMap::truncate(int count)
{
    POV_ASSERT(count >= 0 && count <= numPhotons);
    const std::size_t blocks = (std::size_t(count) + PHOTON_BLOCK_SIZE - 1) / PHOTON_BLOCK_SIZE;
    while (mBlockList.size() > blocks)
    {
        delete mBlockList.back();
        mBlockList.pop_back();
    }
    numPhotons = count;
}

void PhotonMap::eraseRanges(std::vector<std::pair<int, int>> ranges)
{
    std::sort(ranges.begin(), ranges.end());
    int source = 0;
    int destination = 0;
    for (const auto& range : ranges)
    {
        POV_ASSERT(source <= range.first && range.first <= range.second && range.second <= numPhotons);
        while (source < range.first)
            GetPhoton(destination++) = GetPhoton(source++);
        source = range.second;
    }
    while (source < numPhotons)
        GetPhoton(destination++) = GetPhoton(source++);
    truncate(destination);
}

/*
Merge the parameter photon map into this photon map.
"Delete" the contents of the parameter photon map after
the merge is complete.
*/
void PhotonMap::mergeMap(PhotonMap* map)
{
    hasBounds = false;
    int thisi = GetIndexInBlock(numPhotons);
    int thisj = GetBlockId(numPhotons);

    int mapi = GetIndexInBlock(map->numPhotons);
    int mapj = GetBlockId(map->numPhotons);

    // Set aside any partially filled blocks from both lists;
    // we'll deal with them later.
    PhotonBlock* thisPartialBlock = nullptr;
    if (thisi > 0)
    {
        thisPartialBlock = mBlockList.back();
        mBlockList.pop_back();
    }
    PhotonBlock* mapPartialBlock = nullptr;
    if (mapi > 0)
    {
        mapPartialBlock = map->mBlockList.back();
        map->mBlockList.pop_back();
    }

    // Transplant all the (pointers to the) completely filled blocks from the other map.
    mBlockList.insert(mBlockList.end(), map->mBlockList.begin(), map->mBlockList.end());
    map->mBlockList.clear();

    // If both maps had partially filled blocks, merge them.
    if ((thisPartialBlock != nullptr) && (mapPartialBlock != nullptr))
    {
        // Retain the old map's block, and fill it up with data from the new map's block.
        int i;
        for (i = 0; (thisi < PHOTON_BLOCK_SIZE) && (i < mapi); i++, thisi++)
            (*thisPartialBlock)[thisi] = (*mapPartialBlock)[i];
        // Now move any remaining data in the new map's block to its start.
        if (i < mapi)
        {
            for (thisi = 0; i < mapi; i++, thisi++)
                (*mapPartialBlock)[thisi] = (*mapPartialBlock)[i];
        }
        else
        {
            // Everything fit into the old map's block; ditch the new map's block.
            delete mapPartialBlock;
            mapPartialBlock = nullptr;
        }
    }

    // Re-append the contents of the partially filled blocks.
    if (thisPartialBlock != nullptr)
        mBlockList.push_back(thisPartialBlock);
    if (mapPartialBlock != nullptr)
        mBlockList.push_back(mapPartialBlock);

    numPhotons += map->numPhotons;
}



/*****************************************************************************

 FUNCTION

    FreePhotonMemory()

    Frees all allocated blocks and the base array.
    Must be called only by FreeBacktraceEverything()

******************************************************************************/

PhotonMap::~PhotonMap()
{
    // free all non-nullptr blocks
    for (auto&& block : mBlockList)
    {
        if (block != nullptr)
            delete block;
    }
}






void ShootingDirection::recomputeForAreaLight(Ray& ray, int area_x, int area_y)
{
    // we need to make new up, left, and toctr vectors so we can
    // do proper rotations of theta and phi about toctr.  The
    // ray's initial point and ending points are both jittered to
    // produce the area-light effect.
    DBL Jitter_u, Jitter_v, ScaleFactor;
    Vector3d NewAxis1, NewAxis2;

    /*
    Jitter_u = (int)(FRAND()*Light->Area_Size1);
    Jitter_v = (int)(FRAND()*Light->Area_Size2);
    */
    Jitter_u = area_x; //+(0.5*FRAND() - 0.25);
    Jitter_v = area_y; //+(0.5*FRAND() - 0.25);

    if (light->Area_Size1 > 1)
    {
        ScaleFactor = Jitter_u/(DBL)(light->Area_Size1 - 1) - 0.5;
        NewAxis1 = light->Axis1 * ScaleFactor;
    }
    else
    {
        NewAxis1 = Vector3d(0.0, 0.0, 0.0);
    }

    if (light->Area_Size2 > 1)
    {
        ScaleFactor = Jitter_v/(DBL)(light->Area_Size2 - 1) - 0.5;
        NewAxis2 = light->Axis2 * ScaleFactor;
    }
    else
    {
        NewAxis2 = Vector3d(0.0, 0.0, 0.0);
    }

    // need a new toctr & left
    ray.Origin += NewAxis1;
    ray.Origin += NewAxis2;

    toctr = ctr - ray.Origin;
    dist = toctr.length();

    toctr.normalize(); // TODO - toctr /= dist  should do the job
    if ( fabs(fabs(toctr[Z])- 1.) < .1 )
    {
        // too close to vertical for comfort, so use cross product with horizon
        up = Vector3d(0.0, 1.0, 0.0);
    }
    else
    {
        up = Vector3d(0.0, 0.0, 1.0);
    }
    left = cross(toctr, up).normalized();

    if (fabs(dist)<EPSILON)
    {
        up    = Vector3d(1.0, 0.0, 0.0);
        left  = Vector3d(0.0, 1.0, 0.0);
        toctr = Vector3d(0.0, 0.0, 1.0);
    }
}

void ShootingDirection::compute(DBL spacing)
{
    // find bounding sphere based on where the surface can be at the photon spacing
    Vector3d low, high;
    if (!(spacing > 0.0) || !target->Surface_Extent(spacing, low, high))
        Make_min_max_from_BBox(low, high, target->BBox);
    Vector3d v = (high - low) / 2.0;
    ctr = low + v;
    rad = v.length();

    // find direction from object to bounding sphere
    toctr = ctr - light->Center;
    dist = toctr.length();

    toctr.normalize(); // TODO - toctr /= dist  should do the job
    if ( fabs(fabs(toctr[Z])- 1.) < .1 )
    {
        // too close to vertical for comfort, so use cross product with horizon
        up = Vector3d(0.0, 1.0, 0.0);
    }
    else
    {
        up = Vector3d(0.0, 0.0, 1.0);
    }

    // find "left", which is vector perpendicular to toctr
    if(light->Parallel)
    {
        // for parallel lights, left is actually perpendicular to the direction of the
        // light source
        left = cross(light->Direction, up).normalized();
    }
    else
    {
        left = cross(toctr, up).normalized();
    }


    /*
    light   dist    ctr
    * ------------- +
        --__       /
            --__  /  rad
                --
    */
}


/* ====================================================================== */
/* ====================================================================== */
/*                              KD - TREE                                 */
/* ====================================================================== */
/* ====================================================================== */

/*****************************************************************************

  FUNCTION

  buildTree

  Builds the kd-tree by calling KdBuild().

  Preconditions:
    photon memory initialized
    'map' is a pointer to a photon map containing an array of unsorted
         photons

  Postconditions:
    photons are in a valid kd-tree format
******************************************************************************/
// Value order over all bit patterns; raw bits reverse the negatives, which made the median search quadratic.
static std::uint32_t OrderedBits(PhotonScalar value)
{
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return (bits & 0x80000000u) ? ~bits : (bits | 0x80000000u);
}

// A total order on photons, so the tree does not depend on which thread shot which photon first.
static bool PhotonPrecedes(const Photon& a, const Photon& b)
{
    for (int k = X; k <= Z; k++)
    {
        const std::uint32_t ba = OrderedBits(a.Loc[k]), bb = OrderedBits(b.Loc[k]);
        if (ba != bb)
            return ba < bb;
    }
    if (a.theta != b.theta)
        return a.theta < b.theta;
    if (a.phi != b.phi)
        return a.phi < b.phi;
    return std::lexicographical_compare(*a.colour, *a.colour + 4, *b.colour, *b.colour + 4);
}

static void KdBuild(std::vector<Photon>& photons, int start, int end)
{
    if (end < start)
        return;
    if (end == start)
    {
        photons[start].info = 0;
        return;
    }
    PhotonVector3d lo(std::numeric_limits<PhotonScalar>::max()), hi(-std::numeric_limits<PhotonScalar>::max());
    for (int i = start; i <= end; i++)
        for (int axis = X; axis <= Z; axis++)
        {
            lo[axis] = std::min(lo[axis], photons[i].Loc[axis]);
            hi[axis] = std::max(hi[axis], photons[i].Loc[axis]);
        }
    int dim = X;
    if (hi[Y] - lo[Y] > hi[dim] - lo[dim])
        dim = Y;
    if (hi[Z] - lo[Z] > hi[dim] - lo[dim])
        dim = Z;
    const int mid = (start + end) >> 1;
    std::nth_element(photons.begin() + start, photons.begin() + mid, photons.begin() + end + 1,
        [dim](const Photon& a, const Photon& b) { return a.Loc[dim] < b.Loc[dim]; });
    photons[mid].info = dim;
    KdBuild(photons, start, mid - 1);
    KdBuild(photons, mid + 1, end);
}

void PhotonMap::buildTree()
{
    std::vector<Photon> photons(numPhotons);
    for (int i = 0; i < numPhotons; i++)
        photons[i] = GetPhoton(i);
    hasBounds = numPhotons > 0;
    if (hasBounds)
    {
        boundsMin = boundsMax = Vector3d(photons[0].Loc);
        for (const Photon& photon : photons)
            for (int axis = X; axis <= Z; ++axis)
            {
                const double coordinate = photon.Loc[axis];
                if (!IsFiniteNumber(coordinate))
                    hasBounds = false;
                boundsMin[axis] = std::min(boundsMin[axis], coordinate);
                boundsMax[axis] = std::max(boundsMax[axis], coordinate);
            }
    }
    std::sort(photons.begin(), photons.end(), PhotonPrecedes);
    KdBuild(photons, 0, numPhotons - 1);
    for (int i = 0; i < numPhotons; i++)
        GetPhoton(i) = photons[i];
}

/*****************************************************************************

  FUNCTION

  setGatherOptions

  determines gather options

  Preconditions:
    photon memory initialized
    'map' points to an already-built (and sorted) photon map
    'mediaMap' is true if 'map' contains media photons, and false if
         'map' contains surface photons

  Postconditions:
    gather gather options are set for this map
******************************************************************************/
void PhotonMap::setGatherOptions(ScenePhotonSettings &photonSettings, bool mediaMap)
{
    DBL r;
    DBL density;
    Vector3d Point;
    int numToSample;
    int n,i,j;
    DBL mind,maxd,avgd;
    DBL sum,sum2;
    DBL saveDensity;
    //int greaterThan;
    int lessThan;

    // if user did not set minimum gather radius,
    // then we should calculate it
    if (minGatherRad <= 0.0)
    {
        // TODO FIXME - lots of magic numbers here!

        mind=10000000.0;
        maxd=avgd=sum=sum2=0.0;

        // use 5% of photons, min 100, max 10000
        numToSample = numPhotons/20;
        if (numToSample>1000) numToSample = 1000;
        if (numToSample<100) numToSample = 100;

        for(i=0; i<numToSample; i++)
        {
            j = int(DeriveKey(mediaMap, kDrawPhotonMap, i) % numPhotons);

            Point = Vector3d(GetPhoton(j).Loc);

            // TODO FIXME (this allocates then frees memory each time around the loop)
            PhotonGatherer gatherer(this, photonSettings);
            n = gatherer.gatherPhotons(&Point, 10000000.0, &r, nullptr, false);

            // sometimes, if we gather all (100) photons at a single point, the radius will
            // be zero, which will lead to an infinite density, which will mess up all the
            // calculations.  For now (until a better fix is found), just IGNORE any sample
            // points that have a zero radius.  This does throw off the averaging calculation
            // a little bit, because this density counts as zero... but that's OK... we can
            // live with that.... actually, we can use the current average
            if(r>0.0)
            {
                if(mediaMap)
                    density = 3.0 * n / (4.0*M_PI*r*r*r); // should that be 4/3?
                else
                    density = n / (M_PI*r*r);
            }
            else
            {
                //povwin::WIN32_DEBUG_FILE_OUTPUT("FOUND ZERO RADIUS AT: %lf, %lf, %lf\n",Point[0],Point[1],Point[2]);
                // somehow we ended up with infinite density at this point... that CAN'T be
                // right, so we'll use the current average as the density for this point.
                // that should be SAFE.
                density = sum / i;
            }

            //povwin::WIN32_DEBUG_FILE_OUTPUT("num, rad, density: %d, %lf, %lf\n",n,r,density);

            if (density>maxd) maxd=density;
            if (density<mind) mind=density;
            sum+=density;
            //povwin::WIN32_DEBUG_FILE_OUTPUT("sum %lf\n",sum);
            sum2+=density*density;
        }
        //povwin::WIN32_DEBUG_FILE_OUTPUT("sum %lf\n",sum);
        //povwin::WIN32_DEBUG_FILE_OUTPUT("numToSample %d\n",numToSample);
        avgd = sum/numToSample;
        //povwin::WIN32_DEBUG_FILE_OUTPUT("avgd %lf\n",avgd);

        // try using some standard deviation stuff instead of this
        saveDensity = avgd;
/*
        greaterThan = 0;
        for(i=0; i<numToSample; i++)
        {
            j = std::rand() % numPhotons;

            Point = Vector3d(GetPhoton(j).Loc);

            n = gatherPhotons(&Point, 10000000.0, &r, nullptr, false, map);

            if(mediaMap)
                density = 3.0 * n / (4.0*M_PI*r*r*r); // should that be 4/3?
            else
                density = n / (M_PI*r*r);

            if (density>saveDensity)
                greaterThan++;
        }

        density = saveDensity * (DBL)greaterThan / numToSample;
*/
        density = saveDensity;

        if(mediaMap)
            // TODO FIXME - what's that 0.3333 back there? Is that supposed to be 1/3?
            minGatherRad = pow(3.0 * photonSettings.maxGatherCount / (density*M_PI*4.0), 0.3333);
        else
            minGatherRad = sqrt(photonSettings.maxGatherCount / (density*M_PI));

        //povwin::WIN32_DEBUG_FILE_OUTPUT("photonSettings.maxGatherCount %d\n",photonSettings.maxGatherCount);
        //povwin::WIN32_DEBUG_FILE_OUTPUT("minGatherRad %lf\n",minGatherRad);

        lessThan = 0;
        for(i=0; i<numToSample; i++)
        {
            j = int(DeriveKey(mediaMap, kDrawPhotonMap, numToSample + i) % numPhotons);

            Point = Vector3d(GetPhoton(j).Loc);

            PhotonGatherer gatherer(this, photonSettings);
            n = gatherer.gatherPhotons(&Point, minGatherRad, &r, nullptr, false);

            if(r>0)
            {
                if(mediaMap)
                    density = 3.0 * n / (4.0*M_PI*r*r*r); // should that be 4/3?
                else
                    density = n / (M_PI*r*r);

                // count as "lessThan" if the density is below 70% of the average,
                // and if it is at least above 5% of the average.
                if (density<(saveDensity*0.7) && density>(saveDensity*0.05))
                    lessThan++;
            }
            else
            {
                //povwin::WIN32_DEBUG_FILE_OUTPUT("FOUND ZERO RADIUS AT: %lf, %lf, %lf\n",Point[0],Point[1],Point[2]);
            }
        }

        //povwin::WIN32_DEBUG_FILE_OUTPUT("lessThan %d\n",lessThan);
        //povwin::WIN32_DEBUG_FILE_OUTPUT("numToSample %d\n",numToSample);

        //povwin::WIN32_DEBUG_FILE_OUTPUT("minGatherRad %lf\n",minGatherRad);
        // the 30.0 is a bit of a fudge-factor.
        minGatherRad *= (1.0 + 20.0 * ((DBL)lessThan / (DBL)numToSample));
        //povwin::WIN32_DEBUG_FILE_OUTPUT("minGatherRad %lf\n",minGatherRad);

    }

    // Now apply the user-defined multiplier, so that the user can tell
    // POV to take shortcuts which will improve speed at the expensive of
    // quality.  Alternatively, the user could tell POV to use a bigger
    // radius to improve quality.
    minGatherRad *= minGatherRadMult;
    //povwin::WIN32_DEBUG_FILE_OUTPUT("minGatherRad %lf\n",minGatherRad);

    if(mediaMap)
    {
        // double the radius if it is a media map
        // TODO CLARIFY - why?
        minGatherRad *= 2;
    }

    // always do this! - use 6 times the area
    gatherRadStep = minGatherRad * 2;

    // somehow we could automatically determine the number of steps
}


//******************************************************************************

Photon& PhotonMap::GetPhoton(unsigned int photonId)
{
    return (*mBlockList[GetBlockId(photonId)])[GetIndexInBlock(photonId)];
}

const Photon& PhotonMap::GetPhoton(unsigned int photonId) const
{
    return GetPhoton(GetBlockId(photonId), GetIndexInBlock(photonId));
}

unsigned int PhotonMap::GetBlockId(unsigned int photonId)
{
    return photonId >> PHOTON_BLOCK_POWER;
}

unsigned int PhotonMap::GetIndexInBlock(unsigned int photonId)
{
    return photonId & PHOTON_BLOCK_MASK;
}

Photon& PhotonMap::GetPhoton(unsigned int blockId, unsigned int indexInBlock)
{
    return (*mBlockList[blockId])[indexInBlock];
}

const Photon& PhotonMap::GetPhoton(unsigned int blockId, unsigned int indexInBlock) const
{
    return (*mBlockList[blockId])[indexInBlock];
}

unsigned int PhotonMap::GetBlockSize()
{
    return PHOTON_BLOCK_SIZE;
}

const Photon* PhotonMap::GetBlockStart(unsigned int blockId) const
{
    return &GetPhoton(blockId, 0);
}


/**************************************************************

  =========== PRIORITY QUEUES ===============
  Each priority stores its data in the static variables below (such as
  numfound_s) and in the global variables

  Preconditions:

  DBL size_sq_s;   - maximum radius given squared
  DBL Size_s;      - radius
  DBL dmax_s;      - square of radius used so far
  int TargetNum_s; - target number
  Vector3d *pt_s;  - center point

  these must be allocated:
    renderer->sceneData->photonSettings.photonGatherList - array of photons in priority queue
    renderer->sceneData->photonSettings.photonDistances  - corresponding priorities(distances)

  *Each priority queue has the following functions:

  function PQInsert(Photon *photon, DBL d)

    Inserts 'photon' into the priority queue with priority (distance
    from target point) 'd'.

  void PQDelMax()

    Removes the photon with the greatest distance (highest priority)
    from the queue.

********************************************************************/

// try different priority queues

#define ORDERED   0
#define UNORDERED 1
#define HEAP      2

#define PRI_QUE HEAP

// -------------- ordered list implementation -----------------
#if (PRI_QUE == ORDERED)
static void PQInsert(Photon *photon, DBL d)
{
    int i,j;

    GetViewDataPtr()->Stats()[Priority_Queue_Add]++;
    // save this in order, remove maximum, save new dmax_s

    // store in array and shift - assumption is that we don't have
    // to shift often
    for (i=0; GetSceneData()->photonSettings.photonDistances[i]<d && i<(gatheredPhotons.numFound); i++);
    for (j=gatheredPhotons.numFound; j>i; j--)
    {
        GetSceneData()->photonSettings.photonGatherList[j] = GetSceneData()->photonSettings.photonGatherList[j-1];
        GetSceneData()->photonSettings.photonDistances[j] = GetSceneData()->photonSettings.photonDistances[j-1];
    }

    gatheredPhotons.numFound++;
    GetSceneData()->photonSettings.photonGatherList[i] = photon;
    GetSceneData()->photonSettings.photonDistances[i] = d;
    if (gatheredPhotons.numFound==TargetNum_s)
        dmax_s=GetSceneData()->photonSettings.photonDistances[gatheredPhotons.numFound-1];

}

static void PQDelMax()
{
    GetViewDataPtr()->Stats()[Priority_Queue_Remove]++;
    gatheredPhotons.numFound--;
}
#endif

// -------------- unordered list implementation -----------------
#if (PRI_QUE == UNORDERED)
static void PQInsert(Photon *photon, DBL d)
{
    GetViewDataPtr()->Stats()[Priority_Queue_Add]++;

    GetSceneData()->photonSettings.photonGatherList[gatheredPhotons.numFound] = photon;
    GetSceneData()->photonSettings.photonDistances[gatheredPhotons.numFound] = d;

    if (d>dmax_s)
        dmax_s=d;

    gatheredPhotons.numFound++;
}

static void PQDelMax()
{
    int i,max;

    GetViewDataPtr()->Stats()[Priority_Queue_Remove]++;

    max=0;
    // find max
    for(i=1; i<gatheredPhotons.numFound; i++)
        if (GetSceneData()->photonSettings.photonDistances[i]>GetSceneData()->photonSettings.photonDistances[max]) max = i;

    // remove it, shifting the photons
    for(i=max+1; i<gatheredPhotons.numFound; i++)
    {
        GetSceneData()->photonSettings.photonGatherList[i-1] = GetSceneData()->photonSettings.photonGatherList[i];
        GetSceneData()->photonSettings.photonDistances[i-1] = GetSceneData()->photonSettings.photonDistances[i];
    }

    gatheredPhotons.numFound--;

    // find a new dmax_s
    dmax_s=GetSceneData()->photonSettings.photonDistances[0];
    for(i=1; i<gatheredPhotons.numFound; i++)
        if (GetSceneData()->photonSettings.photonDistances[i]>dmax_s) dmax_s = GetSceneData()->photonSettings.photonDistances[i];
}
#endif

// -------------- heap implementation -----------------
// this is from Sedgewick
#if (PRI_QUE == HEAP)

void PhotonGatherer::PQInsert(Photon *photon, DBL d)
{
    // TODO FIXME STATS threadData->Stats()[Priority_Queue_Add]++;
    DBL* Distances = gatheredPhotons.photonDistances;
    Photon** Photons = gatheredPhotons.photonGatherList;

    unsigned int k = ++gatheredPhotons.numFound;

    while (k > 1)
    {
        unsigned int half_k = k / 2;
        DBL d_half_k_m1 = Distances[half_k - 1];

        if (d < d_half_k_m1)
            break;

        Distances [k - 1] = d_half_k_m1;
        Photons[k - 1] = Photons[half_k - 1];

        k = half_k;
    }

    Distances [k - 1] = d;
    Photons[k - 1] = photon;
}

void PhotonGatherer::FullPQInsert(Photon *photon, DBL d)
{
    // TODO FIXME STATS threadData->Stats()[Priority_Queue_Remove]++;
    DBL* Distances = gatheredPhotons.photonDistances;
    Photon** Photons = gatheredPhotons.photonGatherList;

    int k = 1, k2 = 2;
    for (; k2 < gatheredPhotons.numFound; k = k2, k2 += k)
    {
        DBL d_k2_m1 = Distances[k2 - 1],
            d_k2 = Distances[k2];

        if (d_k2 > d_k2_m1)
        {
            d_k2_m1 = d_k2;
            ++k2;
        }

        if (!(d_k2_m1 > d))
            break;

        Distances [k - 1] = d_k2_m1;
        Photons[k - 1] = Photons[k2 - 1];
    }

    if (k2 == gatheredPhotons.numFound) {
        DBL d_k2_m1 = Distances[k2 - 1];
        if (d_k2_m1 > d) {
            Distances [k - 1] = d_k2_m1;
            Photons[k - 1] = Photons[k2 - 1];
            k = k2;
        }
    }

    Distances [k - 1] = d;
    Photons[k - 1] = photon;

    // find a new dmax_s
    dmax_s = Distances[0];
}

#endif

DBL PhotonGatherer::currentRadius()
{
    if (radiusDirty)
    {
        sqrt_dmax_s = sqrt(dmax_s);
        radiusDirty = false;
    }
    return sqrt_dmax_s;
}

/*****************************************************************************

  FUNCTION

  gatherPhotonsRec()

  Recursive part of gatherPhotons
  Searches the kd-tree with range start..end (midpoint is pivot)

  Preconditions:
    same preconditions as priority queue functions
    static variable map_s points to the map to use
    'start' is the first photon in this range
    'end' is the last photon in this range

    the range 'start..end' must have been used in building photon map!!!

  Postconditions:
    photons within the range of start..end are added to the priority
    queue (photons may be deleted from the queue to make room for photons
    of lower priority)

******************************************************************************/

void PhotonGatherer::gatherPhotonsRec(int start, int end)
{
    DBL delta;
    int DimToUse;
    DBL dSqr;
    int mid;
    Photon *photon;
    Vector3d ptToPhoton;
    DBL discFix;   // use disc(ellipsoid) for gathering instead of sphere

    // find midpoint
    mid = (end+start)>>1;
    photon = &map->GetPhoton(mid);

    DimToUse = photon->info;// & PH_MASK_XYZ;

    // check this photon

    // find distance in DimToUse (largest of the photon's dimensions) from pt
    delta=(*pt_s)[DimToUse]-photon->Loc[DimToUse];
    dSqr = Sqr(delta);

    if (dSqr<dmax_s)
    {
        // it fits DimToUse distance - maybe we can use this photon

        ptToPhoton = Vector3d(photon->Loc) - *pt_s;

        // find euclidean distance (squared)
        dSqr = ptToPhoton.lengthSqr();

        // now fix this distance so that we gather using an ellipsoid
        // aligned with the surface normal instead of a sphere.  This
        // minimizes false bleeding of photons at sharp corners

        // dmax_s is square of radius of major axis
        // dmax_s/16 is  "   "   "     " minor  "    (1/6 of major axis)
        /*
        discFix = dot(*norm_s,ptToPhoton);
        discFix*=discFix*(dmax_s/1000.0-dmax_s); // TODO FIXME - magic number
        */

        if (flattenFactor!=0.0)
        {
            discFix = dot(*norm_s,ptToPhoton);
            discFix = fabs(discFix);
            dSqr += flattenFactor*(discFix)*dSqr*16;
        }
        // this [the above? - CLi] will add zero if on the plane, and will double distance from
        // point to photon if ptToPhoton is perpendicular to the surface

        if(dSqr < dmax_s)
        {
            if (gatheredPhotons.numFound+1>TargetNum_s)
            {
                FullPQInsert(photon, dSqr);
                radiusDirty = true;
            }
            else
                PQInsert(photon, dSqr);
        }
    }

    // now go left & right if appropriate - if going left or right goes out
    // the current range, then don't go that way.
    /*
    if(delta<0)
    {
        if (end>=mid+1) gatherPhotonsRec(start, mid - 1);
        if (delta*delta < dmax_s )
            if (mid-1>=start) gatherPhotonsRec(mid + 1, end);
    }
    else
    {
        if (mid-1>=start) gatherPhotonsRec(mid+1,end);
        if (delta*delta < dmax_s )
            if (end>=mid+1) gatherPhotonsRec(start, mid - 1);
    }
    */
    if(delta<0)
    {
        // on left - go left first
        if (mid-1>=start && (*pt_s)[DimToUse]-currentRadius() < photon->Loc[DimToUse])
            gatherPhotonsRec(start, mid - 1);
        if (end>=mid+1 && (*pt_s)[DimToUse]+currentRadius() > photon->Loc[DimToUse])
            gatherPhotonsRec(mid + 1, end);
    }
    else
    {
        // on right - go right first
        if (end>=mid+1 && (*pt_s)[DimToUse]+currentRadius() > photon->Loc[DimToUse])
            gatherPhotonsRec(mid + 1, end);
        if (mid-1>=start && (*pt_s)[DimToUse]-currentRadius() < photon->Loc[DimToUse])
            gatherPhotonsRec(start, mid - 1);
    }
}

/*****************************************************************************

  FUNCTION

  gatherPhotons()

  gathers photons from the global photon map

  Preconditions:

    renderer->sceneData->photonSettings.photonGatherList and renderer->sceneData->photonSettings.photonDistances
      are allocated and are each maxGatherCount in length

    'Size' - maximum search radius
    'r' points to a double

    BuildPhotonMaps() has been called for this scene.

  Postconditions:

    *r is radius actually used for gathering (maximum value is 'Size')
    renderer->sceneData->photonSettings.photonGatherList and renderer->sceneData->photonSettings.photonDistances
      contain the gathered photons
    returns number of photons gathered

******************************************************************************/

int PhotonGatherer::gatherPhotons(const Vector3d* pt, DBL Size, DBL *r, const Vector3d* norm, bool flatten)
{
    if (map->numPhotons<=0) return 0; // no crashes, please...

    // set the static variables
    gatheredPhotons.numFound=0;
    size_sq_s = Size*Size;
    dmax_s = size_sq_s;
    sqrt_dmax_s = Size;
    radiusDirty = false;
    norm_s = norm;

    if(flatten)
    {
        flattenFactor = 1.0;
    }
    else
    {
        flattenFactor = 0.0;
    }

    Size_s = Size;
    TargetNum_s = photonSettings.maxGatherCount;
    pt_s = pt;

    // now search the kd-tree recursively
    gatherPhotonsRec(0, map->numPhotons-1);

    // set the radius variable
    *r = currentRadius();

    if(gatheredPhotons.numFound>0)
    {
        gatheredPhotons.numFound++;
        gatheredPhotons.numFound--;
    }

    // return the number of photons found
    return(gatheredPhotons.numFound);
}

PhotonGatherer::PhotonGatherer(PhotonMap *map, ScenePhotonSettings& photonSettings): map(map),photonSettings(photonSettings),gatheredPhotons(photonSettings.maxGatherCount)
{
    gathered = false;
}

DBL PhotonGatherer::gatherPhotonsAdaptive(const Vector3d* pt, const Vector3d* norm, bool flatten)
{
    // set up initial radius
    int num;
    DBL radius;
    DBL Size = map->minGatherRad;
    DBL prevDensity, thisDensity;
    bool expanded = false;

    if (map->hasBounds && map->minGatherRad > 0.0)
    {
        const DBL maxRadius = std::max(map->minGatherRad,
            map->minGatherRad + std::max(0, map->gatherNumSteps - 1) * map->gatherRadStep);
        bool outside = false;
        for (int axis = X; axis <= Z; ++axis)
            outside |= ((*pt)[axis] + maxRadius < map->boundsMin[axis] ||
                        (*pt)[axis] - maxRadius > map->boundsMax[axis]);
        if (outside)
        {
            adaptiveSearches = 0;
            gatheredPhotons.numFound = 0;
            gathered = true;
            alreadyGatheredRadius = map->minGatherRad;
            return alreadyGatheredRadius;
        }
    }

    adaptiveSearches = 1;
    // first try at gathering
    num=gatherPhotons(pt, Size, &radius, norm, flatten);
    prevDensity = thisDensity = num / (radius*radius);
    if (prevDensity==0)
        // TODO FIXME - Magic Value
        prevDensity = 0.0000000000000001;  // avoid div-by-zero error

    // start looping if necessary
    int step=1;
    while(num<photonSettings.minGatherCount && step<map->gatherNumSteps)
    {
        step++;
        DBL tempr = 0;
        int tempn;

        // save out the current set in case we want to revert
        if (!savedGatheredPhotons)
            savedGatheredPhotons.reset(new GatheredPhotons(photonSettings.maxGatherCount));
        savedGatheredPhotons->swapWith(gatheredPhotons);

        // increase the size
        Size+=map->gatherRadStep;

        ++adaptiveSearches;
        // gather again, with the new size
        tempn=gatherPhotons(pt, Size, &tempr, norm, flatten);

        // compute the density of this search
        thisDensity = tempn / (tempr*tempr);

        /*
        this next line handles the adaptive search
        if
        the density change ((thisDensity-prevDensity)/prevDensity) is small enough
            or
        this is the first time through (step==0)
            or
        the number gathered is less than photonSettings.minExpandCount and greater than zero

        then
        use the color from this new gathering step and discard any previous
        color

        This adaptive search is explained my paper "Simulating Reflective and Refractive
        Caustics in POV-Ray Using a Photon Map" - May, 1999
        */
        if(((thisDensity-prevDensity)/prevDensity < photonSettings.expandTolerance)
            || (step==0)
            || (tempn<photonSettings.minExpandCount && tempn>0))
        {
            // it passes the tests, so use the new color
            expanded = true;

            // save variables in case we loop again
            prevDensity = thisDensity;
            if (prevDensity==0)
                // TODO FIXME - Magic Value
                prevDensity = 0.0000000000000001;  // avoid div-by-zero error

            // keep
            radius = tempr;
            num = tempn;
        }
        else
        {
            // put the old gathered photons back
            savedGatheredPhotons->swapWith(gatheredPhotons);
            // we're done - break out of the loop
            break;
        }
    }
    // TODO FIXME STATS
    //if (expanded)
        //threadData->Stats()[Gather_Expanded_Count]++;

    gathered = true;
    alreadyGatheredRadius = radius;
    return radius;
}

/******************************************************************
stuff grabbed from radiosit.h & radiosit.c
******************************************************************/

extern BYTE_XYZ kaRandCosWeighted[];

/******************************************************************
******************************************************************/
void ChooseRay(BasicRay &NewRay, const Vector3d& Normal, const Vector3d& Raw_Normal, int WhichRay)
{
    Vector3d random_vec;
    Vector3d up, n2, n3;
    int i;
    DBL NRay_Direction;

#define REFLECT_FOR_RADIANCE 0
#if (REFLECT_FOR_RADIANCE)
    // Get direction of reflected ray.
    DBL n = -2.0 * dot(ray.Direction, Normal);

    NewRay.Direction = n * Normal + ray.Direction;

    NRay_Direction = dot(NewRay.Direction, Raw_Normal);
    if (NRay_Direction < 0.0)
    {
        // subtract 2*(projection of NRay.Direction onto Raw_Normal)
        // from NRay.Direction
        DBL Proj;
        Proj = NRay_Direction * -2;
        NewRay.Direction += Proj * Raw_Normal;
    }
    return;
#else
    NewRay.Direction = Normal;
#endif

    if ( fabs(fabs(NewRay.Direction[Z])- 1.) < .1 )
    {
        // too close to vertical for comfort, so use cross product with horizon
        up = Vector3d(0., 1., 0.);
    }
    else
    {
        up = Vector3d(0., 0., 1.);
    }

    n2 = cross(NewRay.Direction, up).normalized();
    n3 = cross(NewRay.Direction, n2).normalized();

    //i = (int)(FRAND()*kRandCosWeightedCount);
    i = WhichRay;
    WhichRay = (WhichRay + 1) % kRandCosWeightedCount;

    VUnpack(random_vec, &kaRandCosWeighted[i]);

    if ( fabs(NewRay.Direction[Y] - 1.) < .001 )         // pretty well straight Y, folks
    {
        // we are within 1/20 degree of pointing in the Y axis.
        // use all vectors as is--they're precomputed this way
        NewRay.Direction = random_vec;
    }
    else
    {
        NewRay.Direction = n2*random_vec[X] + NewRay.Direction*random_vec[Y] + n3*random_vec[Z];
    }

    // if our new ray goes through, flip it back across raw_normal

    NRay_Direction = dot(NewRay.Direction, Raw_Normal);
    if (NRay_Direction < 0.0)
    {
        // subtract 2*(projection of NRay.Direction onto Raw_Normal)
        // from NRay.Direction
        DBL Proj;
        Proj = NRay_Direction * -2;
        NewRay.Direction += Proj * Raw_Normal;
    }

    NewRay.Direction.normalize();
}

void GatheredPhotons::swapWith(GatheredPhotons& toCopy)
{
    Photon** tmpPhotonGatherList = photonGatherList;
    DBL* tmpPhotonDistances = photonDistances;
    int tmpNumFound = numFound;

    photonGatherList = toCopy.photonGatherList;
    photonDistances = toCopy.photonDistances;
    numFound = toCopy.numFound;

    toCopy.photonGatherList = tmpPhotonGatherList;
    toCopy.photonDistances = tmpPhotonDistances;
    toCopy.numFound = tmpNumFound;
}

GatheredPhotons::GatheredPhotons(int maxGatherCount)
{
    numFound = 0;
    photonGatherList = new Photon*[maxGatherCount];
    photonDistances = new DBL[maxGatherCount];
}

GatheredPhotons::~GatheredPhotons()
{
    if (photonGatherList != nullptr)
        delete[] photonGatherList;

    if (photonDistances != nullptr)
        delete[] photonDistances;
}



int LightTargetCombo::computeMergedFlags()
{
    if (target != nullptr)
    {
        return light->Flags | target->Flags;
    }
    else
    {
        light->Flags = PH_RFR_ON_FLAG | PH_RFL_ON_FLAG;
        return light->Flags;
    }
}


void LightTargetCombo::computeAnglesAndDeltas(std::shared_ptr<SceneData> sceneData)
{
    shootingDirection.compute(target->Ph_Density*sceneData->photonSettings.surfaceSeparation);

    // calculate the spacial separation (spread)
    photonSpread = target->Ph_Density*sceneData->photonSettings.surfaceSeparation;

    // if rays aren't parallel, divide by dist so we get separation at a distance of 1 unit
    if (!light->Parallel)
    {
        photonSpread /= shootingDirection.dist;
    }

    // adjust spread if we are using an area light
    if(light->Area_Light && light->Photon_Area_Light)
    {
        photonSpread *= sqrt((DBL)(light->Area_Size1*light->Area_Size2));
    }

    // set the photon density - calculate angular density from spacial
    if(light->Parallel)
    {
        // OK, here we fake things a bit for parallel lights.  Theta is not really theta.
        // It really represents the radius... but why re-code an entire loop.  For POV-Ray v4.0
        // this should be re-written as an abstract class with polymorphism.
        dtheta = photonSpread;
    }
    else
    {
        // calculate delta theta
        dtheta = atan(photonSpread);
    }

    // if photonSpread <= 0.0, we must return or we'll get stuck in an infinite loop!
    if (photonSpread <= 0.0)
        return;

    mintheta = 0;
    if (light->Parallel)
    {
        maxtheta = shootingDirection.rad;
    }
    else if (shootingDirection.dist>=shootingDirection.rad)
    {
        maxtheta = asin(shootingDirection.rad/shootingDirection.dist);
    }
    else
    {
        maxtheta = M_PI;
        if (fabs(shootingDirection.dist)<EPSILON)
        {
            shootingDirection.up    = Vector3d(1.0, 0.0, 0.0);
            shootingDirection.left  = Vector3d(0.0, 1.0, 0.0);
            shootingDirection.toctr = Vector3d(0.0, 0.0, 1.0);
        }
        shootingDirection.dist = shootingDirection.rad;
    }
}

}
// end of namespace pov
