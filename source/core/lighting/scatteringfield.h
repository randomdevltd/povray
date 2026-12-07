//******************************************************************************
///
/// @file core/lighting/scatteringfield.h
///
/// Settings of a scattering field: one body of light transport over the members inside a domain shape.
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

#ifndef POVRAY_CORE_SCATTERINGFIELD_H
#define POVRAY_CORE_SCATTERINGFIELD_H

#include "core/configcore.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/coretypes.h"
#include "core/core_fwd.h"
#include "core/math/vector.h"
#include "core/scene/tagfilter.h"

namespace pov
{

enum class ScatteringModel { Auto, Diffusion, Ordinates };

/// What a voxel of a field's grid is: outside the domain (or inside a nested field's), the averaged medium, or an
/// occluder that light in the medium meets as a reflecting face.
enum class ScatteringVoxel : std::uint8_t { Outside = 0, Medium = 1, Opaque = 2 };

/// A field's built voxel grid: per voxel and colour channel, the averaged medium's diffusion coefficient (mm) and
/// absorption (1/mm); where a voxel is opaque, D is 0 and sigmaA holds the occluder's albedo instead. Arrays run x
/// fastest, then y, then z.
struct ScatteringFieldGrid final
{
    static constexpr int kChannels = 3;
    double lower[3] = { 0.0, 0.0, 0.0 }; ///< the grid's low corner, scene units
    double step = 0.0;                   ///< voxel edge, scene units
    double stepMM = 0.0;                 ///< voxel edge, mm
    int size[3] = { 0, 0, 0 };
    std::vector<ScatteringVoxel> kind;
    std::vector<float> D[kChannels], sigmaA[kChannels];
    std::vector<float> phi[kChannels]; ///< the solved fluence; empty where no light enters the field
    std::unordered_set<ConstObjectPtr> parts; ///< every part of every member, as a hit names it

    std::size_t Count() const { return std::size_t(size[0]) * size[1] * size[2]; }
    std::size_t Index(int i, int j, int k) const { return (std::size_t(k) * size[1] + j) * size[0] + i; }
    std::size_t Bytes() const;
    bool Lit() const { return !phi[0].empty(); }
    /// The light the field gives off at `point` (scene units) through a plane facing `normal`: the diffusion's outgoing
    /// flux phi/4 + J.n/2, trilinear between voxel centres, with faces against occluders and open air exact. False outside.
    bool Exitance(const Vector3d& point, const Vector3d& normal, double light[kChannels]) const;

    // what the build found, for statistics and messages
    std::size_t members = 0, occluders = 0, sources = 0, materials = 0;
    std::size_t mediumVoxels = 0, opaqueVoxels = 0;
    double buildPeakBytes = 0.0;
    double entering[kChannels] = { 0.0, 0.0, 0.0 }; ///< light entering members' faces in the domain, power
    double carried[kChannels] = { 0.0, 0.0, 0.0 };  ///< of it, what crosses their walls into the field
};

/// One `scattering_field` block. Membership is spatial: every object inside the domain takes part through its own
/// material unless the members filter or the object's own `scattering_field { member off }` leaves it out.
struct ScatteringFieldSettings final
{
    static constexpr double kDefaultCells = 1000000.0;
    static constexpr int kDefaultSamples = 16;
    static constexpr int kDefaultOrders = 4;
    static constexpr int kDefaultDirections = 26;

    std::string name;               ///< for statistics and messages only
    std::string where;              ///< the block's source line, for messages
    ObjectPtr domain = nullptr;     ///< used only as a shape, never placed; owned
    TagFilter members;              ///< narrowing of the members; unspecified admits every object in the domain
    ScatteringModel model = ScatteringModel::Auto;
    double resolution = 0.0;        ///< voxel edge in mm (through mm_per_unit); 0 takes the cell budget
    double cells = 0.0;             ///< voxel budget; 0 with no resolution means kDefaultCells
    int samples = kDefaultSamples;  ///< splat rays per voxel
    double reachScale = 1.0;        ///< 1 is physical transport length; above 1 an explicit exaggeration
    int orders = kDefaultOrders;    ///< ordinates: scattering orders 2..orders carried by the field
    int directions = kDefaultDirections;
    std::vector<std::string> tags;  ///< sorted and unique, as an object's
    /// per prepared set the field is in, built by the field preparation after the bounds; sets with the same members
    /// and lights share one
    std::vector<std::shared_ptr<ScatteringFieldGrid>> grids;
    const ScatteringFieldGrid* Grid(PreparedSetId set) const { return (set < grids.size()) ? grids[set].get() : nullptr; }

    double CellBudget() const { return (resolution > 0.0) ? 0.0 : ((cells > 0.0) ? cells : kDefaultCells); }

    ScatteringFieldSettings() = default;
    ScatteringFieldSettings(const ScatteringFieldSettings&) = delete;
    ScatteringFieldSettings& operator=(const ScatteringFieldSettings&) = delete;
    ~ScatteringFieldSettings();
};

/// Builds every field's grid in each prepared set (splat, sources, medium, solve); SceneData::scatteringFieldDump
/// (Scattering_Field_Dump) names a directory for tools/scattering-field/engine_check.py.
void PrepareScatteringFields(TraceThreadData *td, const std::function<void()>& cooperate);

/// Whether a part is a member of a field that carries light in this prepared set: its method 2 then leaves out the light
/// that crosses the part to its far side, which the field carries (it took that share of the entering light as its source).
bool ScatteringFieldMember(const SceneData& scene, ConstObjectPtr part, PreparedSetId set);

/// The light a scattering field gives off through a member's surface at `point`, facing `normal`, in a view of this
/// prepared set; false where the object is no field's member.
bool ScatteringFieldLight(const SceneData& scene, ConstObjectPtr part, PreparedSetId set, const Vector3d& point,
                          const Vector3d& normal, MathColour& light);

}

#endif // POVRAY_CORE_SCATTERINGFIELD_H
