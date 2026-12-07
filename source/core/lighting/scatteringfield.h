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

#include <string>
#include <vector>

#include "core/core_fwd.h"
#include "core/scene/tagfilter.h"

namespace pov
{

enum class ScatteringModel { Auto, Diffusion, Ordinates };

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

    double CellBudget() const { return (resolution > 0.0) ? 0.0 : ((cells > 0.0) ? cells : kDefaultCells); }

    ScatteringFieldSettings() = default;
    ScatteringFieldSettings(const ScatteringFieldSettings&) = delete;
    ScatteringFieldSettings& operator=(const ScatteringFieldSettings&) = delete;
    ~ScatteringFieldSettings();
};

}

#endif // POVRAY_CORE_SCATTERINGFIELD_H
