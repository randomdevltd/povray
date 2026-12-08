//******************************************************************************
///
/// @file core/scene/object.cpp
///
/// Basic implementations related to geometric shapes.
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
#include "core/scene/object.h"

// C++ variants of C standard header files
//  (none at the moment)

// C++ standard header files
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

// POV-Ray header files (base module)
#include "base/povassert.h"

// POV-Ray header files (core module)
#include "core/material/interior.h"
#include "core/lighting/emitter.h"
#include "core/material/texture.h"
#include "core/material/pattern.h"
#include "core/math/matrix.h"
#include "core/render/ray.h"
#include "core/scene/tracethreaddata.h"
#include "core/shape/box.h"
#include "core/shape/cone.h"
#include "core/shape/csg.h"
#include "core/shape/disc.h"
#include "core/shape/mesh.h"
#include "core/shape/plane.h"
#include "core/shape/sphere.h"
#include "core/shape/bezier.h"
#include "core/shape/blob.h"
#include "core/shape/fractal.h"
#include "core/shape/heightfield.h"
#include "core/shape/isosurface.h"
#include "core/shape/lathe.h"
#include "core/shape/lemon.h"
#include "core/shape/ovus.h"
#include "core/shape/parametric.h"
#include "core/shape/polygon.h"
#include "core/shape/polynomial.h"
#include "core/shape/prism.h"
#include "core/shape/quadric.h"
#include "core/shape/skein.h"
#include "core/shape/sor.h"
#include "core/shape/spheresweep.h"
#include "core/shape/superellipsoid.h"
#include "core/shape/torus.h"
#include "core/shape/triangle.h"
#include "core/shape/truetype.h"
#include "core/support/statistics.h"

// this must be the last file included
#include "base/povdebug.h"

namespace pov
{

using std::vector;

template<int BX, int BY, int BZ>
FORCEINLINE bool Intersect_BBox_Dir(const BoundingBox& bbox, const BBoxVector3d& origin, const BBoxVector3d& invdir, BBoxScalar mind, BBoxScalar maxd);

/*****************************************************************************
 * ObjectDebugHelper class support code
 *****************************************************************************/

int ObjectDebugHelper::ObjectIndex = 0;

std::string& ObjectDebugHelper::SimpleDesc(std::string& result)
{
    char str[256];

    sprintf(str, "%u: ", Index);
    result = str;
    if(IsCopy)
        result += "Copy of ";
    if(Tag.empty())
        result += "Unnamed object";
    else
        result += Tag;

    return result;
}

/*****************************************************************************
*
* FUNCTION
*
*   Find_Intersection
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

static bool Ray_Enters_Object_BBox(ConstObjectPtr object, const Ray& ray)
{
    // a float box against a float origin can shut out a precise query starting a rounding inside one of its faces
    if (ray.PreciseRoots())
        return true;
    const Vector3d tmp(1.0 / ray.GetDirection()[X], 1.0 / ray.GetDirection()[Y], 1.0 / ray.GetDirection()[Z]);
    const BBoxVector3d invdir(tmp);
    const BBoxDirection variant = (BBoxDirection)((int(invdir[X] < 0.0) << 2) | (int(invdir[Y] < 0.0) << 1) | int(invdir[Z] < 0.0));
    return object->Intersect_BBox(variant, BBoxVector3d(ray.Origin), invdir);
}

template<typename AcceptFn>
static bool Nearest_Intersection(Intersection *isect, ObjectPtr object, const Ray& ray, const AcceptFn& accept, TraceThreadData *threadData)
{
    if ((object->Bound.empty() == false) && (Ray_In_Bound(ray, object->Bound, threadData) == false))
        return false;

    IStack depthstack(threadData->stackPool);
    POV_REFPOOL_ASSERT(depthstack->empty()); // verify that the IStack pulled from the pool is in a cleaned-up condition

    const RayRootOwnerScope rootOwner(ray, object);
    if (object->All_Intersections(ray, depthstack, threadData) == false)
        return false;

    DBL closest = HUGE_VAL;
    bool found = false;
    for (; depthstack->size() > 0; depthstack->pop())
    {
        const DBL depth = depthstack->top().Depth;
        if (depth < closest && ray.AcceptsDepth(depthstack->top().Object, depth) && accept(depth))
        {
            *isect = depthstack->top();
            closest = depth;
            found = true;
        }
    }
    return found;
}

bool Find_Intersection_BBox_Passed(Intersection *isect, ObjectPtr object, const Ray& ray, TraceThreadData *threadData)
{
    return Nearest_Intersection(isect, object, ray, [](DBL) { return true; }, threadData);
}

bool Find_Intersection_BBox_Passed(Intersection *isect, ObjectPtr object, const Ray& ray, const RayObjectCondition& postcondition, TraceThreadData *threadData)
{
    return Nearest_Intersection(isect, object, ray, [&](DBL depth) { return postcondition(ray, object, depth); }, threadData);
}

bool Find_Intersection(Intersection *isect, ObjectPtr object, const Ray& ray, TraceThreadData *threadData)
{
    return (object != nullptr) && Ray_Enters_Object_BBox(object, ray) && Find_Intersection_BBox_Passed(isect, object, ray, threadData);
}

bool Find_Intersection(Intersection *isect, ObjectPtr object, const Ray& ray, const RayObjectCondition& postcondition, TraceThreadData *threadData)
{
    return (object != nullptr) && Ray_Enters_Object_BBox(object, ray) && Find_Intersection_BBox_Passed(isect, object, ray, postcondition, threadData);
}

bool Find_Intersection(Intersection *isect, ObjectPtr object, const Ray& ray, BBoxDirection variant, const BBoxVector3d& origin, const BBoxVector3d& invdir, TraceThreadData *threadData)
{
    return (object != nullptr) && object->Intersect_BBox(variant, origin, invdir) && Find_Intersection_BBox_Passed(isect, object, ray, threadData);
}

bool Find_Intersection(Intersection *isect, ObjectPtr object, const Ray& ray, BBoxDirection variant, const BBoxVector3d& origin, const BBoxVector3d& invdir, const RayObjectCondition& postcondition, TraceThreadData *threadData)
{
    return (object != nullptr) && object->Intersect_BBox(variant, origin, invdir) && Find_Intersection_BBox_Passed(isect, object, ray, postcondition, threadData);
}



/*****************************************************************************
*
* FUNCTION
*
*   Inside_Object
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

bool Inside_Object (const Vector3d& IPoint, ObjectPtr Object, TraceThreadData *Thread)
{
    for (vector<ObjectPtr>::iterator Sib = Object->Clip.begin(); Sib != Object->Clip.end(); Sib++)
    {
        if(!Inside_Object(IPoint, *Sib, Thread))
            return false;
    }

    return (Object->Inside(IPoint, Thread));
}



/*****************************************************************************
*
* FUNCTION
*
*   Ray_In_Bound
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

bool Ray_In_Bound (const Ray& ray, const vector<ObjectPtr>& Bounding_Object, TraceThreadData *Thread)
{
    const RayRootQueryDisabled rootQuery(ray);
    Intersection Local;

    for(vector<ObjectPtr>::const_iterator Bound = Bounding_Object.begin(); Bound != Bounding_Object.end(); Bound++)
    {
        Thread->Stats()[Bounding_Region_Tests]++;

        if((!Find_Intersection (&Local, *Bound, ray, Thread)) && (!Inside_Object(ray.Origin, *Bound, Thread)))
            return false;

        Thread->Stats()[Bounding_Region_Tests_Succeeded]++;
    }

    return true;
}



/*****************************************************************************
*
* FUNCTION
*
*   Point_In_Clip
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

bool Point_In_Clip (const Vector3d& IPoint, const vector<ObjectPtr>& Clip, TraceThreadData *Thread)
{
    for(vector<ObjectPtr>::const_iterator Local_Clip = Clip.begin(); Local_Clip != Clip.end(); Local_Clip++)
    {
        Thread->Stats()[Clipping_Region_Tests]++;

        if(!Inside_Object(IPoint, *Local_Clip, Thread))
            return false;

        Thread->Stats()[Clipping_Region_Tests_Succeeded]++;
    }

    return true;
}



/*****************************************************************************
*
* FUNCTION
*
*   Translate_Object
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

void Translate_Object (ObjectPtr Object, const Vector3d& Vector, const TRANSFORM *Trans)
{
    if (Object == nullptr)
        return;

    for(vector<ObjectPtr>::iterator Sib = Object->Bound.begin(); Sib != Object->Bound.end(); Sib++)
    {
        Translate_Object(*Sib, Vector, Trans);
    }

    if(Object->Clip != Object->Bound)
    {
        for(vector<ObjectPtr>::iterator Sib = Object->Clip.begin(); Sib != Object->Clip.end(); Sib++)
            Translate_Object(*Sib, Vector, Trans);
    }

    /* NK 1998 added if */
    if(!Test_Flag(Object, UV_FLAG))
    {
        Transform_Textures(Object->Texture, Trans);
        Transform_Textures(Object->Interior_Texture, Trans);
    }

    if (Object->interior != nullptr)
        Object->interior->Transform(Trans);
    if (Object->surfaceLight && Object->surfaceLight->pigment)
        Transform_Tpattern(Object->surfaceLight->pigment, Trans);

    Compose_Transforms(&Object->surfaceCopy.since, Trans);
    Object->Translate(Vector, Trans);
}



/*****************************************************************************
*
* FUNCTION
*
*   Rotate_Object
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

void Rotate_Object (ObjectPtr Object, const Vector3d& Vector, const TRANSFORM *Trans)
{
    if (Object == nullptr)
        return;

    for(vector<ObjectPtr>::iterator Sib = Object->Bound.begin(); Sib != Object->Bound.end(); Sib++)
    {
        Rotate_Object(*Sib, Vector, Trans);
    }

    if (Object->Clip != Object->Bound)
    {
        for(vector<ObjectPtr>::iterator Sib = Object->Clip.begin(); Sib != Object->Clip.end(); Sib++)
        {
            Rotate_Object(*Sib, Vector, Trans);
        }
    }

    /* NK 1998 added if */
    if (!Test_Flag(Object, UV_FLAG))
    {
        Transform_Textures(Object->Texture, Trans);
        Transform_Textures(Object->Interior_Texture, Trans);
    }

    if (Object->interior != nullptr)
        Object->interior->Transform(Trans);
    if (Object->surfaceLight && Object->surfaceLight->pigment)
        Transform_Tpattern(Object->surfaceLight->pigment, Trans);

    Compose_Transforms(&Object->surfaceCopy.since, Trans);
    Object->Rotate(Vector, Trans);
}



/*****************************************************************************
*
* FUNCTION
*
*   Scale_Object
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

void Scale_Object (ObjectPtr Object, const Vector3d& Vector, const TRANSFORM *Trans)
{
    if (Object == nullptr)
        return;

    for(vector<ObjectPtr>::iterator Sib = Object->Bound.begin(); Sib != Object->Bound.end(); Sib++)
    {
        Scale_Object(*Sib, Vector, Trans);
    }

    if (Object->Clip != Object->Bound)
    {
        for(vector<ObjectPtr>::iterator Sib = Object->Clip.begin(); Sib != Object->Clip.end(); Sib++)
            Scale_Object(*Sib, Vector, Trans);
    }

    /* NK 1998 added if */
    if (!Test_Flag(Object, UV_FLAG))
    {
        Transform_Textures(Object->Texture, Trans);
        Transform_Textures(Object->Interior_Texture, Trans);
    }

    if (Object->interior != nullptr)
        Object->interior->Transform(Trans);
    if (Object->surfaceLight && Object->surfaceLight->pigment)
        Transform_Tpattern(Object->surfaceLight->pigment, Trans);

    Compose_Transforms(&Object->surfaceCopy.since, Trans);
    Object->Scale(Vector, Trans);
}



/*****************************************************************************
*
* FUNCTION
*
*   Transform_Object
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

void Transform_Object (ObjectPtr Object, const TRANSFORM *Trans)
{
    if (Object == nullptr)
        return;

    for(vector<ObjectPtr>::iterator Sib = Object->Bound.begin(); Sib != Object->Bound.end(); Sib++)
    {
        Transform_Object(*Sib, Trans);
    }

    if (Object->Clip != Object->Bound)
    {
        for(vector<ObjectPtr>::iterator Sib = Object->Clip.begin(); Sib != Object->Clip.end(); Sib++)
        {
            Transform_Object(*Sib, Trans);
        }
    }

    /* NK 1998 added if */
    if (!Test_Flag(Object, UV_FLAG))
    {
        Transform_Textures(Object->Texture, Trans);
        Transform_Textures(Object->Interior_Texture, Trans);
    }

    if (Object->interior != nullptr)
        Object->interior->Transform(Trans);
    if (Object->surfaceLight && Object->surfaceLight->pigment)
        Transform_Tpattern(Object->surfaceLight->pigment, Trans);

    Compose_Transforms(&Object->surfaceCopy.since, Trans);
    Object->Transform(Trans);
}



/*****************************************************************************
*
* FUNCTION
*
*   Copy_Object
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

// Lineages change while copies are made on several threads at once.
static std::mutex& Lineage_Mutex()
{
    static std::mutex mutex;
    return mutex;
}

ObjectPtr Copy_Object (ObjectPtr Old)
{
    ObjectPtr New;

    if (Old == nullptr)
        return nullptr;

    New = Old->Copy();
    // a copy is the same geometry as its original: both join (or are already in) one lineage
    {
        std::lock_guard<std::mutex> lock(Lineage_Mutex());
        if (Old->surfaceCopy.lineage == nullptr)
        {
            const auto lineage = std::make_shared<SurfaceLineage>();
            MIdentity(Old->surfaceCopy.since.matrix);
            MIdentity(Old->surfaceCopy.since.inverse);
            Old->surfaceCopy.ordinal = lineage->made++;
            lineage->live[Old->surfaceCopy.ordinal] = Old;
            // published last, for a map reading it without the lock
            std::atomic_store(&Old->surfaceCopy.lineage, lineage);
        }
        New->surfaceCopy = Old->surfaceCopy;
        New->surfaceCopy.ordinal = New->surfaceCopy.lineage->made++;
        New->surfaceCopy.lineage->live[New->surfaceCopy.ordinal] = New;
    }

    /*
     * The following copying of OBJECT_FIELDS is redundant if Copy
     * did *New = *Old but we cannot assume it did. It is safe for
     * Copy to do *New = *Old but it should not otherwise
     * touch OBJECT_FIELDS.
     */

    New->Type    = Old->Type;
    New->Bound   = Old->Bound;
    New->Clip    = Old->Clip;
    New->BBox    = Old->BBox;
    New->Flags   = Old->Flags & ~FRAME_TARGET_FLAG;
    New->tags = Old->tags;
    New->inheritTags = Old->inheritTags;
    New->litByTags = Old->litByTags;
    New->subsurfaceDomainCells = Old->subsurfaceDomainCells;
    New->scatteringFieldMember = Old->scatteringFieldMember;
    New->subsurfaceBridgeGaps = Old->subsurfaceBridgeGaps;
    New->photonTargetGroup = Old->photonTargetGroup;
    New->surfaceLight = Old->surfaceLight ? std::make_shared<MediaLight>(*Old->surfaceLight) : nullptr;

    New->Ph_Density             = Old->Ph_Density;
    New->RadiosityImportance    = Old->RadiosityImportance;
    New->RadiosityImportanceSet = Old->RadiosityImportanceSet;

    // TODO FIXME - An explanation WHY this is important would be nice [CLi]
    New->LLights.clear(); // important
    New->PhotonLights.clear();
    New->photonGroupEnabled = Old->photonGroupEnabled;

    New->Texture = Copy_Textures (Old->Texture);
    New->Interior_Texture = Copy_Textures (Old->Interior_Texture);
    if (Old->interior != nullptr)
        New->interior = InteriorPtr(new Interior(*(Old->interior)));
    else
        New->interior.reset();

    // TODO: we really ought to decide whether or not it's useful to maintain
    //       the overhead of having multiple clip and bound objects ... it is
    //       after all possible for the user to use CSG and give us one object
    //       meaning we could use a plain pointer here.
    if (Old->Bound.empty() == false)
        New->Bound = Copy_Objects(Old->Bound);
    if (Old->Clip.empty() == false)
    {
        // note that in this case the objects are shared and should only be
        // destroyed the once !!! ... to be frank POV really needs a reference-
        // counted system for sharing objects with copy-on-write semantics.
        if(Old->Bound != Old->Clip)
            New->Clip = Copy_Objects(Old->Clip);
        else
            New->Clip = New->Bound;
    }

    return New;
}

vector<ObjectPtr> Copy_Objects (vector<ObjectPtr>& Src)
{
    vector<ObjectPtr> Dst;

    for(vector<ObjectPtr>::iterator it = Src.begin(); it != Src.end(); it++)
        Dst.push_back(Copy_Object(*it));
    return (Dst);
}

/*****************************************************************************
*
* FUNCTION
*
*   Destroy_Object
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
*   -
*
* CHANGES
*
*   -
*
******************************************************************************/

void Destroy_Single_Object (ObjectPtr *objectPtr)
{
    ObjectPtr object = *objectPtr;

    Destroy_Textures(object->Texture);

    Destroy_Object(object->Bound);

    Destroy_Object(object->Bound);

    if(object->Bound != object->Clip)
        Destroy_Object(object->Clip);

    delete object;
}

void Destroy_Object(vector<ObjectPtr>& Objects)
{
    for(vector<ObjectPtr>::iterator Sib = Objects.begin(); Sib != Objects.end(); Sib++)
        Destroy_Object (*Sib);
    Objects.clear();
}

void Update_Infinite_Flag(ObjectPtr Object)
{
    DBL volume;
    BOUNDS_VOLUME(volume, Object->BBox);
    if (volume > BOUND_HUGE)
        Object->Flags |= INFINITE_FLAG;
    else
        Object->Flags &= ~INFINITE_FLAG;
}

void Destroy_Object(ObjectPtr Object)
{
    if ((Object != nullptr) && Test_Flag(Object, FRAME_TARGET_FLAG))
        Object->Flags &= ~FRAME_TARGET_FLAG;
    else if (Object != nullptr)
    {
        bool DestroyClip = true;
        if (!Object->Bound.empty() && !Object->Clip.empty())
            if (*Object->Bound.begin() == *Object->Clip.begin())
                DestroyClip = false;
        Destroy_Textures(Object->Texture);
        Destroy_Textures(Object->Interior_Texture);
        Destroy_Object(Object->Bound);

        if (DestroyClip)
            Destroy_Object(Object->Clip);

        // an intersection whose copies classify with its children hands them over first
        if (CSGIntersection *intersection = dynamic_cast<CSGIntersection *>(Object))
            intersection->Release_Cells();
        if (dynamic_cast<CompoundObject *>(Object) != nullptr)
            Destroy_Object ((dynamic_cast<CompoundObject *> (Object))->children);

        delete Object;
    }
}

static void Leave_Lineage(ObjectPtr object, bool inside)
{
    SurfaceCopy& copy = object->surfaceCopy;
    {
        std::lock_guard<std::mutex> lock(Lineage_Mutex());
        if (copy.lineage != nullptr)
        {
            auto at = copy.lineage->live.find(copy.ordinal);
            if ((at != copy.lineage->live.end()) && (at->second == object))
                copy.lineage->live.erase(at);
        }
        std::atomic_store(&copy.lineage, std::shared_ptr<SurfaceLineage>());
    }
    if (CompoundObject *compound = inside ? dynamic_cast<CompoundObject *>(object) : nullptr)
        for (ObjectPtr child : compound->children)
            Leave_Lineage(child, true);
}

ObjectBase::~ObjectBase()
{
    Destroy_Transform(Trans);
    Leave_Lineage(this, false);
}

void Leave_Lineage(ObjectPtr object)
{
    Leave_Lineage(object, true);
}

ObjectPtr First_Surface_Copy(const SurfaceLineage& lineage)
{
    std::lock_guard<std::mutex> lock(Lineage_Mutex());
    return static_cast<ObjectPtr>(const_cast<void*>(lineage.live.begin()->second));
}


double ObjectBase::GetPotential (const Vector3d& p, bool subtractThreshold, TraceThreadData *threaddata) const
{
    POV_SHAPE_ASSERT (false);
    return 0.0;
}

/*****************************************************************************
*
* FUNCTION
*
*   UVCoord
*
* INPUT
*
*   Object  - Pointer to blob structure
*   Inter   - Pointer to intersection
*
* OUTPUT
*
*
* RETURNS
*
* AUTHOR
*
*   Nathan Kopp
*
* DESCRIPTION
*   This is used as a default UVCoord function for objects where UVCoordinates
*   are not defined.  It instead returns the XY coordinates of the intersection.
*
* CHANGES
*
*
******************************************************************************/

void ObjectBase::UVCoord(Vector2d& Result, const Intersection *Inter) const
{
    Result[U] = Inter->IPoint[X];
    Result[V] = Inter->IPoint[Y];
}

void ObjectBase::Determine_Textures(Intersection *isect, bool hitinside, WeightedTextureVector& textures, TraceThreadData *threaddata)
{
    if ((Interior_Texture != nullptr) && (hitinside == true))
        textures.push_back(WeightedTexture(1.0, Interior_Texture));
    else if (Texture != nullptr)
        textures.push_back(WeightedTexture(1.0, Texture));
    else if (isect->Csg != nullptr)
        isect->Csg->Determine_Textures(isect, hitinside, textures, threaddata);
}

ObjectPtr ObjectBase::Invert()
{
    Invert_Flag(this, INVERTED_FLAG);
    return this;
}

ObjectPtr NonsolidObject::Invert()
{
    return this;
}

ObjectPtr CompoundObject::Invert()
{
    for(vector<ObjectPtr>::iterator Current_Sib = children.begin(); Current_Sib != children.end(); Current_Sib++)
        *Current_Sib = (*Current_Sib)->Invert();
    Invert_Flag(this, INVERTED_FLAG);
    return this;
}

bool CompoundObject::ReturnsAllRoots() const
{
    return std::all_of(children.begin(), children.end(), [](ConstObjectPtr child) { return child->ReturnsAllRoots(); });
}

BoxClass ObjectBase::Classify_Box(const Vector3d& lo, const Vector3d& hi, const TRANSFORM *toWorld) const
{
    return Classify_By_Certified_Box(this, lo, hi, toWorld);
}

BoxClass Classify_Object(ConstObjectPtr object, const Vector3d& lo, const Vector3d& hi, const TRANSFORM *toWorld)
{
    // a clip keeps only the hits and inside points inside it
    BoxClass result = object->Classify_Box(lo, hi, toWorld);
    for (ConstObjectPtr clip : object->Clip)
    {
        if (result == BoxClass::Outside)
            break;
        const BoxClass c = Classify_Object(clip, lo, hi, toWorld);
        if (c == BoxClass::Outside)
            return BoxClass::Outside;
        if (c != BoxClass::Inside)
            result = BoxClass::Unknown;
    }
    return result;
}

bool Has_Box_Test(ConstObjectPtr object)
{
    return object->Has_Box_Test() || std::any_of(object->Clip.begin(), object->Clip.end(), [](ConstObjectPtr c) { return Has_Box_Test(c); });
}

bool SurfaceQuery::Bounded() const
{
    for (int a = X; a <= Z; ++a)
        if (!std::isfinite(low[a]) || !std::isfinite(high[a]))
            return false;
    return true;
}

double SurfaceQuery::Fineness() const
{
    if (fineness > 0.0)
        return fineness;
    return Bounded() ? std::max(high[X] - low[X], std::max(high[Y] - low[Y], high[Z] - low[Z])) : HUGE_VAL;
}

bool ObjectBase::Surface_Extent(double, Vector3d& low, Vector3d& high) const
{
    Make_min_max_from_BBox(low, high, BBox);
    return true;
}

void ObjectBase::Visit_Surface_Boxes(SurfaceBoxVisitor& visitor, std::uint32_t firstPiece, const SurfaceQuery&) const
{
    SurfaceBox box;
    box.box = BBox;
    box.piece = firstPiece;
    visitor.Visit(box);
}

std::uint32_t CompoundObject::Surface_Leaves() const
{
    std::uint32_t count = 0;
    for (ConstObjectPtr child : children)
        count += child->Surface_Leaves();
    return count;
}

bool CompoundObject::Find_Surface_Leaf(ConstObjectPtr leafObject, const Vector3d& point, bool, std::uint32_t& piece,
                                       std::uint32_t& leaf) const
{
    // the children are parts of this object's piece
    for (ConstObjectPtr child : children)
    {
        std::uint32_t childPiece = piece, childLeaf = leaf;
        if (child->Find_Surface_Leaf(leafObject, point, false, childPiece, childLeaf))
        {
            leaf = childLeaf;
            return true;
        }
        leaf += child->Surface_Leaves();
    }
    return false;
}

ObjectPtr CompoundObject::Surface_Leaf(std::uint32_t leaf)
{
    for (ObjectPtr child : children)
    {
        const std::uint32_t count = child->Surface_Leaves();
        if (leaf < count)
            return child->Surface_Leaf(leaf);
        leaf -= count;
    }
    return nullptr;
}

bool Surface_Part(ConstObjectPtr object, const Intersection& hit, std::uint32_t& piece, std::uint32_t& leaf)
{
    // a portal stamps itself on the hits of its window
    if ((hit.Csg != nullptr) && Test_Flag(hit.Csg, PORTAL_FLAG))
        return false;
    piece = leaf = 0;
    if (object->Find_Surface_Leaf(hit.Object, hit.IPoint, true, piece, leaf))
        return true;
    // a hit past its child's padded box: a point that is not finite asks every child
    piece = leaf = 0;
    return object->Find_Surface_Leaf(hit.Object, Vector3d(std::numeric_limits<double>::quiet_NaN()), true, piece, leaf);
}

void Surface_Boxes(ConstObjectPtr object, const Vector3d& low, const Vector3d& high, std::vector<SurfaceBox>& out, double fineness)
{
    class Within final : public SurfaceBoxVisitor
    {
        public:
            Within(ConstObjectPtr ob, const Vector3d& l, const Vector3d& h, std::vector<SurfaceBox>& o) : object(ob), low(l), high(h), out(o) {}
            bool Enter(const Vector3d& a, const Vector3d& b) override
            {
                // a NaN corner fails every comparison and would drop the box, or a member's whole subtree, unseen: a shape
                // bug, so stop on it
                for (int k = X; k <= Z; ++k)
                    if (std::isnan(a[k]) || std::isnan(b[k]))
                        throw std::runtime_error(std::string("The ") + ShapeName(object) +
                                                 (object->source ? " at " + *object->source : std::string()) +
                                                 " reports a surface box with a NaN corner.");
                return (a.x() <= high.x()) && (a.y() <= high.y()) && (a.z() <= high.z()) &&
                       (b.x() >= low.x()) && (b.y() >= low.y()) && (b.z() >= low.z());
            }
            void Visit(const SurfaceBox& box) override
            {
                Vector3d a, b;
                Make_min_max_from_BBox(a, b, box.box);
                if (Enter(a, b))
                    out.push_back(box);
            }
        private:
            ConstObjectPtr object;
            const Vector3d low, high;
            std::vector<SurfaceBox>& out;
    } within(object, low, high, out);
    SurfaceQuery query;
    query.low = low;
    query.high = high;
    query.fineness = fineness;
    object->Visit_Surface_Boxes(within, 0, query);
}

bool ObjectBase::Intersect_BBox(BBoxDirection variant, const BBoxVector3d& origin, const BBoxVector3d& invdir, BBoxScalar maxd) const
{
    // TODO FIXME - This was SMALL_TOLERANCE, but that's too rough for some scenes [cjc] need to check what it was in the old code [trf]
    switch(variant)
    {
        case BBOX_DIR_X0Y0Z0: // 000
            return Intersect_BBox_Dir<0, 0, 0>(BBox, origin, invdir, MIN_ISECT_DEPTH, maxd);
        case BBOX_DIR_X0Y0Z1: // 001
            return Intersect_BBox_Dir<0, 0, 1>(BBox, origin, invdir, MIN_ISECT_DEPTH, maxd);
        case BBOX_DIR_X0Y1Z0: // 010
            return Intersect_BBox_Dir<0, 1, 0>(BBox, origin, invdir, MIN_ISECT_DEPTH, maxd);
        case BBOX_DIR_X0Y1Z1: // 011
            return Intersect_BBox_Dir<0, 1, 1>(BBox, origin, invdir, MIN_ISECT_DEPTH, maxd);
        case BBOX_DIR_X1Y0Z0: // 100
            return Intersect_BBox_Dir<1, 0, 0>(BBox, origin, invdir, MIN_ISECT_DEPTH, maxd);
        case BBOX_DIR_X1Y0Z1: // 101
            return Intersect_BBox_Dir<1, 0, 1>(BBox, origin, invdir, MIN_ISECT_DEPTH, maxd);
        case BBOX_DIR_X1Y1Z0: // 110
            return Intersect_BBox_Dir<1, 1, 0>(BBox, origin, invdir, MIN_ISECT_DEPTH, maxd);
        case BBOX_DIR_X1Y1Z1: // 111
            return Intersect_BBox_Dir<1, 1, 1>(BBox, origin, invdir, MIN_ISECT_DEPTH, maxd);
    }

    return false; // unreachable
}

bool ObjectBase::IsOpaque() const
{
    return Test_Opacity(Texture) &&
           ((Interior_Texture == nullptr) || Test_Opacity(Interior_Texture));
}

void ContainedByBox::ComputeBBox(BoundingBox& rBbox) const
{
    Make_BBox_from_min_max(rBbox, corner1, corner2);
}

void ContainedBySphere::ComputeBBox(BoundingBox& rBbox) const
{
    Make_BBox(rBbox, center.x() - radius,
                     center.y() - radius,
                     center.z() - radius,
                     radius * 2,
                     radius * 2,
                     radius * 2);
}

bool ContainedByBox::Intersect(const Ray& ray, const TRANSFORM* pTrans, DBL& rDepth1, DBL& rDepth2, int& rSide1, int& rSide2) const
{
    return Box::Intersect(ray, pTrans, corner1, corner2, &rDepth1, &rDepth2, &rSide1, &rSide2);
}

bool ContainedBySphere::Intersect(const Ray& ray, const TRANSFORM* pTrans, DBL& rDepth1, DBL& rDepth2, int& rSide1, int& rSide2) const
{
    bool intersects = false;
    DBL len;
    BasicRay newRay;

    if (pTrans != nullptr)
    {
        MInvTransRay(newRay, ray, pTrans);
        len = newRay.Direction.length();
        newRay.Direction /= len;
        intersects = Sphere::Intersect(newRay, center, radius * radius, &rDepth1, &rDepth2);
        rDepth1 /= len;
        rDepth2 /= len;
    }
    else
    {
        intersects = Sphere::Intersect(ray, center, radius * radius, &rDepth1, &rDepth2);
    }

    return intersects;
}

bool ContainedByBox::Inside(const Vector3d& point) const
{
    return ((point.x() >= corner1.x()) && (point.x() <= corner2.x()) &&
            (point.y() >= corner1.y()) && (point.y() <= corner2.y()) &&
            (point.z() >= corner1.z()) && (point.z() <= corner2.z()));
}

bool ContainedBySphere::Inside(const Vector3d& point) const
{
    Vector3d originToCenter = center - point;
    DBL ocSquared = originToCenter.lengthSqr();
    return (ocSquared <= Sqr(radius));
}

void ContainedByBox::Normal(const Vector3d& point, const TRANSFORM* pTrans, int side, Vector3d& rNormal) const
{
    switch (side)
    {
        case Box::kSideHit_X0:
            rNormal = Vector3d(-1.0, 0.0, 0.0);
            break;
        case Box::kSideHit_X1:
            rNormal = Vector3d( 1.0, 0.0, 0.0);
            break;
        case Box::kSideHit_Y0:
            rNormal = Vector3d( 0.0,-1.0, 0.0);
            break;
        case Box::kSideHit_Y1:
            rNormal = Vector3d( 0.0, 1.0, 0.0);
            break;
        case Box::kSideHit_Z0:
            rNormal = Vector3d( 0.0, 0.0,-1.0);
            break;
        case Box::kSideHit_Z1:
            rNormal = Vector3d( 0.0, 0.0, 1.0);
            break;
        default:
            POV_SHAPE_ASSERT(false);
    }

    /* Transform the normal into the world space. */
    if (pTrans != nullptr)
    {
        MTransNormal(rNormal, rNormal, pTrans);

        rNormal.normalize();
    }
}

void ContainedBySphere::Normal(const Vector3d& point, const TRANSFORM* pTrans, int side, Vector3d& rNormal) const
{
    Vector3d newPoint;

    /* Transform the point into the isosurface space */
    if (pTrans != nullptr)
        MInvTransPoint(newPoint, point, pTrans);
    else
        newPoint = point;

    rNormal = (newPoint - center) / radius;

    /* Transform the normal into the world space. */
    if (pTrans != nullptr)
    {
        MTransNormal(rNormal, rNormal, pTrans);

        rNormal.normalize();
    }
}

ContainedByShape* ContainedByBox::Copy() const
{
    return new ContainedByBox(*this);
}

ContainedByShape* ContainedBySphere::Copy() const
{
    return new ContainedBySphere(*this);
}


template<int BX, int BY, int BZ>
FORCEINLINE bool Intersect_BBox_Dir(const BoundingBox& bbox, const BBoxVector3d& origin, const BBoxVector3d& invdir, BBoxScalar mind, BBoxScalar maxd)
{
    BBoxScalar tmin, tmax, tymin, tymax, tzmin, tzmax;
    BBoxVector3d bounds[2];

    Make_min_max_from_BBox(bounds[0], bounds[1], bbox);

    tmin = (bounds[BX][X] - origin[X]) * invdir[X];
    tmax = (bounds[1 - BX][X] - origin[X]) * invdir[X];
    tymin = (bounds[BY][Y] - origin[Y]) * invdir[Y];
    tymax = (bounds[1 - BY][Y] - origin[Y]) * invdir[Y];

    if((tmin > tymax) || (tymin > tmax))
        return false;

    if(tymin > tmin)
        tmin = tymin;

    if(tymax < tmax)
        tmax = tymax;

    tzmin = (bounds[BZ][Z] - origin[Z]) * invdir[Z];
    tzmax = (bounds[1 - BZ][Z] - origin[Z]) * invdir[Z];

    if((tmin > tzmax) || (tzmin > tmax))
        return false;

    if(tzmin > tmin)
        tmin = tzmin;

    if(tzmax < tmax)
        tmax = tzmax;

    return ((tmin < maxd) && (tmax > mind));
}


const char *ShapeName(ConstObjectPtr object)
{
    if (dynamic_cast<const Plane *>(object) != nullptr)        return "plane";
    if (dynamic_cast<const Box *>(object) != nullptr)          return "box";
    if (dynamic_cast<const Sphere *>(object) != nullptr)       return "sphere";
    if (dynamic_cast<const Cone *>(object) != nullptr)         return "cone or cylinder";
    if (dynamic_cast<const Mesh *>(object) != nullptr)         return "mesh";
    if (dynamic_cast<const Disc *>(object) != nullptr)         return "disc";
    if (dynamic_cast<const CSGMerge *>(object) != nullptr)     return "merge";
    if (dynamic_cast<const CSGUnion *>(object) != nullptr)     return "union";
    if (dynamic_cast<const CSGIntersection *>(object) != nullptr) return "intersection or difference";
    if (dynamic_cast<const Blob *>(object) != nullptr)                   return "blob";
    if (dynamic_cast<const IsoSurface *>(object) != nullptr)             return "isosurface";
    if (dynamic_cast<const Superellipsoid *>(object) != nullptr)         return "superellipsoid";
    if (dynamic_cast<const SphereSweep *>(object) != nullptr)            return "sphere_sweep";
    if (dynamic_cast<const TrueType *>(object) != nullptr)               return "text";
    if (dynamic_cast<const Torus *>(object) != nullptr)                  return "torus";
    if (dynamic_cast<const Lathe *>(object) != nullptr)                  return "lathe";
    if (dynamic_cast<const Sor *>(object) != nullptr)                    return "sor";
    if (dynamic_cast<const Prism *>(object) != nullptr)                  return "prism";
    if (dynamic_cast<const HField *>(object) != nullptr)                 return "height_field";
    if (dynamic_cast<const Fractal *>(object) != nullptr)                return "julia_fractal";
    if (dynamic_cast<const Lemon *>(object) != nullptr)                  return "lemon";
    if (dynamic_cast<const Ovus *>(object) != nullptr)                   return "ovus";
    if (dynamic_cast<const Quadric *>(object) != nullptr)                return "quadric";
    if (dynamic_cast<const Poly *>(object) != nullptr)                   return "polynomial";
    if (dynamic_cast<const Skein *>(object) != nullptr)                  return "skein";
    if (dynamic_cast<const Parametric *>(object) != nullptr)             return "parametric";
    if (dynamic_cast<const BicubicPatch *>(object) != nullptr)           return "bicubic_patch";
    if (dynamic_cast<const Polygon *>(object) != nullptr)                return "polygon";
    if (dynamic_cast<const SmoothTriangle *>(object) != nullptr)         return "smooth_triangle";
    if (dynamic_cast<const Triangle *>(object) != nullptr)               return "triangle";
    return "object";
}

}
// end of namespace pov
