//******************************************************************************
///
/// @file backend/scene/view.cpp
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
#include "backend/scene/view.h"

// C++ variants of C standard header files
//  (none at the moment)

// C++ standard header files
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

// Boost header files
#include <boost/bind.hpp>
#include <boost/math/common_factor.hpp>

// POV-Ray header files (base module)
#include "base/filesystem.h"
#include "base/path.h"
#include "base/povassert.h"
#include "base/stringutilities.h"
#include "base/timer.h"
#include "base/image/colourspace.h"

// POV-Ray header files (core module)
#include "core/lighting/photons.h"
#include "core/lighting/radiosity.h"
#include "core/lighting/subsurface.h"
#include "core/lighting/surfacemapstats.h"
#include "core/math/matrix.h"
#include "core/shape/box.h"
#include "core/shape/cone.h"
#include "core/shape/csg.h"
#include "core/shape/mesh.h"
#include "core/shape/plane.h"
#include "core/shape/portal.h"
#include "core/shape/sphere.h"
#include "core/support/cachebudget.h"
#include "core/support/octree.h"

// POV-Ray header files (POVMS module)
#include "povms/povmscpp.h"
#include "povms/povmsid.h"

// POV-Ray header files (backend module)
#include "backend/control/messagefactory.h"
#include "backend/control/renderbackend.h"
#include "backend/lighting/photonestimationtask.h"
#include "backend/lighting/photonshootingstrategy.h"
#include "backend/lighting/photonshootingtask.h"
#include "backend/lighting/photonsortingtask.h"
#include "backend/lighting/photonstrategytask.h"
#include "backend/render/radiositytask.h"
#include "backend/render/tracetask.h"
#include "backend/scene/backendscenedata.h"
#include "backend/scene/regionschedule.h"
#include "backend/scene/viewthreaddata.h"

// this must be the last file included
#include "base/povdebug.h"

#define DEFAULT_BLOCK_SIZE 32

namespace pov
{

using std::min;
using std::max;
using std::shared_ptr;
using std::vector;

/// Round up to a power of two.
inline unsigned int MakePowerOfTwo(unsigned int i)
{
    unsigned int ii = 0;

    for(i >>= 1; i != 0; i >>= 1, ii++) { }

    return 1 << ii;
}

ViewData::ViewData(shared_ptr<BackendSceneData> sd) :
    nextBlock(0),
    completedFirstPass(false),
    highestTraceLevel(0),
    width(160),
    height(120),
    blockWidth(10),
    blockHeight(8),
    blockSize(DEFAULT_BLOCK_SIZE),
    realTimeRaytracing(false),
    rtrData(nullptr),
    latticeWidth(0),
    latticeSamplesActive(false),
    renderArea(0, 0, 159, 119),
    sceneData(sd),
    qualityFlags(9)
{
    for (size_t id = 0; id < sd->preparedSets.size(); ++id)
    {
        radiosityCaches.push_back(std::make_shared<RadiosityCache>(sd->radiositySettings));
        if (sd->cacheBudget != nullptr)
            radiosityCaches.back()->SetBudget(sd->cacheBudget.get(), &sd->cacheBudget->Account("radiosity tree", true));
    }
}

namespace
{
// the bytes of a bounding tree's nodes, each with its child pointers
std::size_t BoundingTreeBytes(const BBOX_TREE *node)
{
    if (node == nullptr)
        return 0;
    std::size_t bytes = sizeof(BBOX_TREE);
    if (node->Entries > 0)
    {
        bytes += std::size_t(node->Entries) * sizeof(BBOX_TREE *);
        for (short i = 0; i < node->Entries; ++i)
            bytes += BoundingTreeBytes(node->Node[i]);
    }
    return bytes;
}

std::size_t FlatTreeBytes(const FlatBBoxTree *tree)
{
    return (tree == nullptr) ? 0 : tree->blocks.capacity() * sizeof(tree->blocks[0]) + tree->leaves.capacity() * sizeof(tree->leaves[0]);
}

// sets an account to what a cache holds now, rather than adding to it
void Hold(CacheBudget& budget, const char *name, std::size_t bytes)
{
    CacheAccount& account = budget.Account(name, true);
    budget.Charge(account, std::int64_t(bytes) - account.resident.load(std::memory_order_relaxed));
}
}

void ViewData::CheckCacheBudget()
{
    CacheBudget *budget = sceneData->cacheBudget.get();
    if (budget == nullptr)
        return;
    // every render task waits here, so a render whose pinned caches pass the budget traces no pixel
    std::call_once(cacheBudgetChecked, [this, budget]()
    {
        const BackendSceneData& scene = *sceneData;
        std::size_t tree = BoundingTreeBytes(scene.boundingSlabs) + FlatTreeBytes(scene.flatSlabs), photons = 0;
        constexpr std::size_t segmentBytes = sizeof(ProgressiveVolumePhoton) + sizeof(ProgressiveVolumePhotonMap::Bounds);
        for (const auto& set : scene.preparedSets)
        {
            if (set->boundingSlabs != scene.boundingSlabs)
                tree += BoundingTreeBytes(set->boundingSlabs) + FlatTreeBytes(set->flatSlabs);
            photons += std::size_t(std::max(set->surfacePhotonMap.numPhotons, 0) + std::max(set->mediaPhotonMap.numPhotons, 0)) * sizeof(Photon) +
                       set->progressiveSurface.photons.size() * sizeof(MappedPhoton) + set->progressiveMedia.photons.size() * segmentBytes;
        }
        Hold(*budget, "scene bounding tree", tree);
        Hold(*budget, "photon maps", photons);
        budget->CheckPinned();
    });
}

ViewData::~ViewData()
{
    if (rtrData != nullptr)
        delete rtrData;
}

void ViewData::getBlockXY(const unsigned int nb, unsigned int &x, unsigned int &y)
{
    unsigned long neo_nb = nb; /* must be larger, if possible */
    unsigned long sz = blockWidth*blockHeight;

    if (renderBlockStep>1)
    {
        /* clock arithmetic: if renderBlockStep & sz are prime (gcd == 1), then
        **  q := (n * renderBlockStep)% sz , for n in [0,sz[,
        ** q is also in [0,sz[
        ** and it's a bijection (every n provides a different q)
        **
        ** if they are not pseudo prime, you're stuck!
        */
        neo_nb *= renderBlockStep;
        neo_nb %= sz;
    }
    switch(renderPattern)
    {
         case 1:
             x = neo_nb / blockHeight;
             y = neo_nb % blockHeight;
             break;
         case 2:
             x = neo_nb % blockWidth;
             y = neo_nb / blockWidth;
             if (x & 1)
             {
                 x = blockWidth-1-x/2;
             }
             else
             {
                 x /= 2;
             }
             if (y & 1)
             {
                 y = blockHeight-1-y/2;
             }
             else
             {
                 y /= 2;
             }
             break;
         case 3:
             x = (sz-1-neo_nb) % blockWidth;
             y = (sz-1-neo_nb) / blockWidth;
             if (x & 1)
             {
                 x = blockWidth-1-x/2;
             }
             else
             {
                 x /= 2;
             }
             if (y & 1)
             {
                 y = blockHeight-1-y/2;
             }
             else
             {
                 y /= 2;
             }
             break;
         case 4:
             x = neo_nb / blockHeight;
             y = neo_nb % blockHeight;
             if (x & 1)
             {
                 x = blockWidth-1-x/2;
             }
             else
             {
                 x /= 2;
             }
             if (y & 1)
             {
                 y = blockHeight-1-y/2;
             }
             else
             {
                 y /= 2;
             }
             break;
         case 5:
             x = (sz-1-neo_nb) / blockHeight;
             y = (sz-1-neo_nb) % blockHeight;
             if (x & 1)
             {
                 x = blockWidth-1-x/2;
             }
             else
             {
                 x /= 2;
             }
             if (y & 1)
             {
                 y = blockHeight-1-y/2;
             }
             else
             {
                 y /= 2;
             }
             break;
         default:
             x = neo_nb % blockWidth;
             y = neo_nb / blockWidth;
             break;
     }/* all values are covered */
}

bool ViewData::GetNextRectangle(POVRect& rect, unsigned int& serial)
{
    std::lock_guard<std::mutex> lock(nextBlockMutex);

    if (region.arm == RegionState::kEmpty)
        return false;
    if (region.arm == RegionState::kOrder)
    {
        // after the scheduled levels, passes follow the schedule's tile order
        while ((nextBlock < region.order.size()) && (blockSkipList.find(region.order[nextBlock]) != blockSkipList.end()))
            nextBlock++;
        if (nextBlock >= region.order.size())
            return false;
        serial = region.order[nextBlock++];
        unsigned int blockX, blockY;
        getBlockXY(serial, blockX, blockY);
        rect.left = renderArea.left + (blockX * blockSize);
        rect.right = min(renderArea.left + ((blockX + 1) * blockSize) - 1, renderArea.right);
        rect.top = renderArea.top + (blockY * blockSize);
        rect.bottom = min(renderArea.top + ((blockY + 1) * blockSize) - 1, renderArea.bottom);
        pixelsPending += rect.GetArea();
        blockBusyList.insert(serial);
        return true;
    }

    while(true)
    {
        if(nextBlock >= (blockWidth * blockHeight))
            return false;

        unsigned int tempNextBlock = nextBlock; // TODO FIXME - works around nasty gcc (found using 4.0.1) bug failing to honor casting away of volatile on pass by value on template argument lookup [trf]

        if((blockSkipList.empty() == true) || (blockSkipList.find((unsigned int)tempNextBlock) == blockSkipList.end()))
            break;

        blockSkipList.erase((unsigned int)tempNextBlock);
        nextBlock++;
    }

    unsigned int blockX;
    unsigned int blockY;
    getBlockXY(nextBlock,blockX,blockY);

    rect.left = renderArea.left + (blockX * blockSize);
    rect.right = min(renderArea.left + ((blockX + 1) * blockSize) - 1, renderArea.right);
    rect.top = renderArea.top + (blockY * blockSize);
    rect.bottom = min(renderArea.top + ((blockY + 1) * blockSize) - 1, renderArea.bottom);

    pixelsPending += rect.GetArea();

    serial = nextBlock;
    nextBlock++;

    blockBusyList.insert(serial);

    return true;
}

bool ViewData::GetNextPassRectangle(POVRect& rect, unsigned int& serial, int& level, unsigned int& step, bool& wait)
{
    level = -1;
    step = 0;
    wait = false;
    {
        std::lock_guard<std::mutex> lock(nextBlockMutex);
        if (region.arm == RegionState::kUnits)
        {
            while ((region.nextUnit < region.units.size()) && region.taken[region.nextUnit])
                region.nextUnit++;
            if (region.nextUnit >= region.units.size())
                return false;
            // the first unit whose tile has finished the level before, within the cluster running now: the next cluster
            // starts only once every unit of this one is taken, so its cells are not loaded early
            const std::uint32_t cluster = region.units[region.nextUnit].cluster;
            for (size_t i = region.nextUnit; (i < region.units.size()) && (region.units[i].cluster == cluster); i++)
            {
                const RegionState::Unit& unit = region.units[i];
                if (region.taken[i] || (region.done[unit.serial] < unit.level - 1))
                    continue;
                region.taken[i] = 1;
                region.running.push_back(unit.serial);
                if (std::int64_t(unit.cluster) > region.advisedCluster)
                    AdviseCluster(unit.cluster);
                serial = unit.serial;
                level = unit.level;
                step = region.maxStep >> unit.level;
                unsigned int blockX, blockY;
                getBlockXY(serial, blockX, blockY);
                rect.left = renderArea.left + (blockX * blockSize);
                rect.right = min(renderArea.left + ((blockX + 1) * blockSize) - 1, renderArea.right);
                rect.top = renderArea.top + (blockY * blockSize);
                rect.bottom = min(renderArea.top + ((blockY + 1) * blockSize) - 1, renderArea.bottom);
                pixelsPending += rect.GetArea();
                blockBusyList.insert(serial);
                return true;
            }
            wait = true;
            return false;
        }
    }
    return GetNextRectangle(rect, serial);
}

void ViewData::CompletedLevel(unsigned int serial, int level)
{
    std::lock_guard<std::mutex> lock(nextBlockMutex);
    if (serial < region.done.size())
        region.done[serial] = std::max(region.done[serial], level);
    if ((region.arm != RegionState::kUnits) || (level < region.firstLevel) || (serial >= region.clusterOf.size()))
        return;
    auto at = std::find(region.running.begin(), region.running.end(), serial);
    if (at != region.running.end())
        region.running.erase(at);
    // a unit of an earlier cluster finished: the cells only its tile still needed are now the first to go
    if (std::int64_t(region.clusterOf[serial]) < region.advisedCluster)
        AdviseCluster(std::uint32_t(region.advisedCluster));
}

void ViewData::RegionState::MapClusters(unsigned int count)
{
    clusterOf.assign(count, 0);
    for (size_t k = 0; k < clusterStart.size(); k++)
    {
        const size_t end = (k + 1 < clusterStart.size()) ? clusterStart[k + 1] : order.size();
        for (size_t i = clusterStart[k]; i < end; i++)
            clusterOf[order[i]] = std::uint32_t(k);
    }
}

void ViewData::RegionState::Reset()
{
    mode = 1;
    recording = false;
    checking = false;
    {
        std::lock_guard<std::mutex> lock(footprintMutex);
        index.clear();
        cells.clear();
        bytes.clear();
        tiles.clear();
        unsent.clear();
    }
    group = 1;
    groupsWide = groupsHigh = 0;
    tileOf.clear();
    uses = misses = 0;
    active = armed = false;
    arm = kNone;
    units.clear();
    taken.clear();
    nextUnit = 0;
    done.clear();
    order.clear();
    hilbert.clear();
    clusterStart.clear();
    clusterOf.clear();
    running.clear();
    ranks.clear();
    clustersOf.clear();
    cursor.clear();
    advisedCluster = -1;
    adviceGeneration = 0;
    firstLevel = lastLevel = -1;
    latticeLevels = 0;
    maxStep = 0;
    partial = clipBlocks = false;
    persisted.clear();
    orderSent = false;
    report.clear();
    readAtPlan = 0;
}

void ViewData::EndRegions()
{
    region.recording = false;
    region.checking = false;
    if ((sceneData->cacheBudget != nullptr) && (region.adviceGeneration != 0))
        sceneData->cacheBudget->EndAdvice();
    std::lock_guard<std::mutex> lock(nextBlockMutex);
    region.arm = RegionState::kNone;
    region.adviceGeneration = 0;
    // the cells may go with the caches after the render; nothing here may point at them
    std::lock_guard<std::mutex> footprints(region.footprintMutex);
    region.index.clear();
    region.cells.clear();
    std::vector<std::vector<std::uint32_t>>().swap(region.clustersOf);
    std::vector<size_t>().swap(region.cursor);
}

void ViewData::AdviseCluster(std::uint32_t cluster)
{
    region.advisedCluster = cluster;
    if (region.adviceGeneration == 0)
        return;
    // Belady's choice for a known order: each cell ranked by the next cluster that needs it, never again ranked last
    region.ranks.assign(std::min(region.cells.size(), region.clustersOf.size()), SpillBlock::kUnneeded);
    for (size_t i = 0; i < region.ranks.size(); i++)
    {
        const std::vector<std::uint32_t>& uses = region.clustersOf[i];
        size_t& at = region.cursor[i];
        while ((at < uses.size()) && (uses[at] < cluster))
            at++;
        if (at < uses.size())
            region.ranks[i] = std::uint32_t(std::min<std::uint64_t>(std::uint64_t(uses[at] - cluster) + 1, SpillBlock::kUnneeded - 1));
    }
    // a unit of an earlier cluster still running keeps its tile's cells needed now
    for (unsigned int serial : region.running)
        if ((region.clusterOf[serial] < cluster) && (region.tileOf[serial] < region.tiles.size()))
            for (std::uint32_t cell : region.tiles[region.tileOf[serial]])
                if (cell < region.ranks.size())
                    region.ranks[cell] = 1;
    for (size_t i = 0; i < region.ranks.size(); i++)
        region.cells[i]->Advise(region.adviceGeneration, region.ranks[i]);
    sceneData->cacheBudget->Readvised();
}

void ViewData::AddFootprint(unsigned int serial, std::vector<std::pair<SpillBlock*, size_t>>& used)
{
    std::sort(used.begin(), used.end());
    // one entry per cell, with the most bytes it was pinned at
    size_t kept = 0;
    for (size_t i = 0; i < used.size(); i++)
    {
        if ((kept > 0) && (used[kept - 1].first == used[i].first))
            used[kept - 1].second = std::max(used[kept - 1].second, used[i].second);
        else
            used[kept++] = used[i];
    }
    used.resize(kept);
    std::lock_guard<std::mutex> lock(region.footprintMutex);
    if ((serial >= region.tileOf.size()) || (region.tileOf[serial] >= region.tiles.size()))
        return;
    std::vector<std::uint32_t>& tile = region.tiles[region.tileOf[serial]];
    if (region.recording.load(std::memory_order_relaxed))
    {
        std::vector<std::uint32_t> add;
        for (const auto& cell : used)
        {
            auto found = region.index.emplace(cell.first, std::uint32_t(region.cells.size()));
            if (found.second)
            {
                region.cells.push_back(cell.first);
                region.bytes.push_back(cell.second);
            }
            else
                region.bytes[found.first->second] = std::max<std::uint64_t>(region.bytes[found.first->second], cell.second);
            add.push_back(found.first->second);
        }
        std::sort(add.begin(), add.end());
        std::vector<std::uint32_t> merged;
        std::set_union(tile.begin(), tile.end(), add.begin(), add.end(), std::back_inserter(merged));
        tile.swap(merged);
    }
    else
    {
        for (const auto& cell : used)
        {
            auto found = region.index.find(cell.first);
            region.uses++;
            if ((found == region.index.end()) || !std::binary_search(tile.begin(), tile.end(), found->second))
                region.misses++;
        }
    }
}

void ViewData::SendRegionOrder()
{
    // it rides on the first sample set the scheduled levels send, so the render state file holds it before any of them
    std::vector<POVMSInt> schedule;
    schedule.push_back(1);
    schedule.push_back(POVMSInt(region.clusterStart.size()));
    for (std::uint32_t start : region.clusterStart)
        schedule.push_back(POVMSInt(start));
    for (unsigned int serial : region.order)
        schedule.push_back(POVMSInt(serial));
    std::lock_guard<std::mutex> lock(region.footprintMutex);
    region.unsent.swap(schedule);
}

bool ViewData::GetNextRectangle(POVRect& rect, unsigned int& serial, BlockInfo*& blockInfo, unsigned int stride)
{
    std::lock_guard<std::mutex> lock(nextBlockMutex);

    BlockIdSet newPostponedList;

    if (stride != 0)
    {
        unsigned int oldNextBlock = nextBlock;

        bool usePostponed = false;
        for(BlockIdSet::iterator i = blockPostponedList.begin(); i != blockPostponedList.end(); i ++)
        {
            usePostponed = true;
            for(BlockIdSet::iterator busy = blockBusyList.begin(); busy != blockBusyList.end(); busy ++)
            {
                if((*i >= *busy) && ((*i - *busy) % stride == 0))
                {
                    usePostponed = false;
                    break;
                }
            }
            if (usePostponed)
            {
                serial = *i;
                blockPostponedList.erase(i);
                break;
            }
        }

        if(!usePostponed)
        {
            while(true)
            {
                if(nextBlock >= (blockWidth * blockHeight))
                {
                    nextBlock = oldNextBlock;
                    return false;
                }

                unsigned int tempNextBlock = nextBlock; // TODO FIXME - works around nasty gcc (found using 4.0.1) bug failing to honor casting away of volatile on pass by value on template argument lookup [trf]

                if((blockSkipList.empty() == true) || (blockSkipList.find((unsigned int)tempNextBlock) == blockSkipList.end()))
                {
                    bool avoid = false;
                    for(BlockIdSet::iterator busy = blockBusyList.begin(); busy != blockBusyList.end(); busy ++)
                    {
                        if((tempNextBlock >= *busy) && ((tempNextBlock - *busy) % stride == 0))
                        {
                            avoid = true;
                            break;
                        }
                    }

                    if(avoid)
                    {
                        newPostponedList.insert(tempNextBlock);
                    }
                    else
                    {
                        serial = tempNextBlock;
                        nextBlock++;
                        break;
                    }
                }
                else
                {
                    // blockSkipList.erase((unsigned int)tempNextBlock);
                }

                nextBlock++;
            }
        }
    }
    else
    {
        unsigned int oldNextBlock = nextBlock;

        while(true)
        {
            if(nextBlock >= (blockWidth * blockHeight))
            {
                nextBlock = 0;
                completedFirstPass = true;
            }

            unsigned int tempNextBlock = nextBlock; // TODO FIXME - works around nasty gcc (found using 4.0.1) bug failing to honor casting away of volatile on pass by value on template argument lookup [trf]

            if(!completedFirstPass || blockInfoList[tempNextBlock])
            {
                if((blockSkipList.empty() == true) || (blockSkipList.find((unsigned int)tempNextBlock) == blockSkipList.end()))
                {
                    if((blockBusyList.empty() == true) || (blockBusyList.find((unsigned int)tempNextBlock) == blockBusyList.end()))
                    {
                        serial = tempNextBlock;
                        nextBlock++;
                        break;
                    }
                }
                else
                {
                    // blockSkipList.erase((unsigned int)tempNextBlock);
                }
            }

            nextBlock++;

            if (oldNextBlock == nextBlock)
                return false;
        }
    }

    unsigned int blockX ;
    unsigned int blockY ;
    getBlockXY(serial,blockX,blockY);

    rect.left = renderArea.left + (blockX * blockSize);
    rect.right = min(renderArea.left + ((blockX + 1) * blockSize) - 1, renderArea.right);
    rect.top = renderArea.top + (blockY * blockSize);
    rect.bottom = min(renderArea.top + ((blockY + 1) * blockSize) - 1, renderArea.bottom);

    pixelsPending += rect.GetArea();

    blockBusyList.insert(serial);
    for(BlockIdSet::iterator i = newPostponedList.begin(); i != newPostponedList.end(); i ++)
        blockPostponedList.insert(*i);

    blockInfo = blockInfoList[serial];

    return true;
}

void ViewData::CompletedRectangle(const POVRect& rect, unsigned int serial, const vector<RGBTColour>& pixels, unsigned int size, bool relevant, bool complete, float completion, BlockInfo* blockInfo, int progressLevel, POV_LONG blockTime)
{
    if (realTimeRaytracing == true)
    {
        POV_RTR_ASSERT(pixels.size() == rect.GetArea());
        int y = rect.top - 1;
        int x = rect.right;
        int offset;
        for(vector<RGBTColour>::const_iterator i(pixels.begin()); i != pixels.end(); i++)
        {
            if (++x > rect.right)
                offset = (++y * width + (x = rect.left)) * 5;
            POV_RTR_ASSERT(rtrData->rtrPixels.size() >= offset + 5);
            rtrData->rtrPixels[offset++] = i->red();
            rtrData->rtrPixels[offset++] = i->green();
            rtrData->rtrPixels[offset++] = i->blue();
            rtrData->rtrPixels[offset++] = 0.0; // unused component
            rtrData->rtrPixels[offset++] = i->transm();
        }
    }
    else
    {
        try
        {
            POVMS_Message pixelblockmsg(kPOVObjectClass_PixelData, kPOVMsgClass_ViewImage, kPOVMsgIdent_PixelBlockSet);
            vector<POVMSFloat> pixelvector;

            pixelvector.reserve(pixels.size() * 5);

            for(vector<RGBTColour>::const_iterator i(pixels.begin()); i != pixels.end(); i++)
            {
                pixelvector.push_back(i->red());
                pixelvector.push_back(i->green());
                pixelvector.push_back(i->blue());
                pixelvector.push_back(0.0); // unused component
                pixelvector.push_back(i->transm());
            }

            POVMS_Attribute pixelattr(pixelvector);

            pixelblockmsg.Set(kPOVAttrib_PixelBlock, pixelattr);
            if (relevant)
                pixelblockmsg.SetVoid(kPOVAttrib_PixelFinal);
            if (complete)
                // only completely rendered blocks get a block id
                // (used by continue-trace to identify blocks that do not need to be rendered again)
                pixelblockmsg.SetInt(kPOVAttrib_PixelId, serial);
            pixelblockmsg.SetInt(kPOVAttrib_PixelSize, size);
            if (progressLevel >= 0)
                pixelblockmsg.SetInt(kPOVAttrib_ProgressLevel, progressLevel);
            if (blockTime > 0)
            {
                pixelblockmsg.SetLong(kPOVAttrib_BlockTime, blockTime);
                vector<POVMSInt> blockRect { POVMSInt(rect.left), POVMSInt(rect.top), POVMSInt(rect.right), POVMSInt(rect.bottom) };
                pixelblockmsg.SetIntVector(kPOVAttrib_BlockRect, blockRect);
            }
            pixelblockmsg.SetInt(kPOVAttrib_Left, rect.left);
            pixelblockmsg.SetInt(kPOVAttrib_Top, rect.top);
            pixelblockmsg.SetInt(kPOVAttrib_Right, rect.right);
            pixelblockmsg.SetInt(kPOVAttrib_Bottom, rect.bottom);

            pixelblockmsg.SetInt(kPOVAttrib_ViewId, viewId);
            pixelblockmsg.SetSourceAddress(sceneData->backendAddress);
            pixelblockmsg.SetDestinationAddress(sceneData->frontendAddress);

            POVMS_SendMessage(pixelblockmsg);
        }
        catch(pov_base::Exception&)
        {
            // TODO - work out what we should do here. until then, just re-raise the exception.
            throw;
        }
    }

    // update render progress information
    CompletedRectangle(rect, serial, completion, blockInfo);
}

void ViewData::CompletedRectangle(const POVRect& rect, unsigned int serial, const vector<Vector2d>& positions, const vector<RGBTColour>& colors, unsigned int size, bool relevant, bool complete, float completion, BlockInfo* blockInfo, int progressLevel, POV_LONG blockTime)
{
    try
    {
        if(positions.size() != colors.size())
            throw POV_EXCEPTION(kInvalidDataSizeErr, "Number of pixel colors and pixel positions does not match!");

        POVMS_Message pixelblockmsg(kPOVObjectClass_PixelData, kPOVMsgClass_ViewImage, kPOVMsgIdent_PixelSet);
        vector<POVMSInt> positionvector;
        vector<POVMSFloat> colorvector;

        positionvector.reserve(positions.size() * 2);
        colorvector.reserve(colors.size() * 5);

        for(vector<Vector2d>::const_iterator i(positions.begin()); i != positions.end(); i++)
        {
            positionvector.push_back(POVMSInt(i->x()));
            positionvector.push_back(POVMSInt(i->y()));
        }

        for(vector<RGBTColour>::const_iterator i(colors.begin()); i != colors.end(); i++)
        {
            colorvector.push_back(i->red());
            colorvector.push_back(i->green());
            colorvector.push_back(i->blue());
            colorvector.push_back(0.0); // unused component
            colorvector.push_back(i->transm());
        }

        POVMS_Attribute pixelposattr(positionvector);
        POVMS_Attribute pixelcolattr(colorvector);

        pixelblockmsg.Set(kPOVAttrib_PixelPositions, pixelposattr);
        pixelblockmsg.Set(kPOVAttrib_PixelColors, pixelcolattr);
        if (relevant)
            pixelblockmsg.SetVoid(kPOVAttrib_PixelFinal);
        if (complete)
            // only completely rendered blocks get a block id
            // (used by continue-trace to identify blocks that do not need to be rendered again)
            pixelblockmsg.SetInt(kPOVAttrib_PixelId, serial);
        pixelblockmsg.SetInt(kPOVAttrib_PixelSize, size);
        std::unique_lock<std::mutex> ordered;
        if (progressLevel >= 0)
        {
            const bool scheduled = region.active && (progressLevel >= region.firstLevel) && (progressLevel <= region.lastLevel);
            if (scheduled && relevant && !region.orderSent.load(std::memory_order_acquire))
            {
                // the schedule reaches the render state file before any level it runs out of line, which marks the file 0003
                ordered = std::unique_lock<std::mutex>(region.sendMutex);
                if (region.orderSent.load(std::memory_order_relaxed))
                    ordered.unlock();
                else
                {
                    std::vector<POVMSInt> schedule;
                    {
                        std::lock_guard<std::mutex> lock(region.footprintMutex);
                        schedule.swap(region.unsent);
                    }
                    if (!schedule.empty())
                        pixelblockmsg.SetIntVector(kPOVAttrib_RegionOrder, schedule);
                }
            }
            // cells cross block borders; when tiles stand at different levels a block's cells stay in it, or they cover finer ones
            const bool clipped = scheduled || (region.clipBlocks && (progressLevel < region.latticeLevels));
            const POVRect& clip = clipped ? rect : renderArea;
            pixelblockmsg.SetInt(kPOVAttrib_ProgressLevel, progressLevel);
            pixelblockmsg.SetInt(kPOVAttrib_Left, clip.left);
            pixelblockmsg.SetInt(kPOVAttrib_Top, clip.top);
            pixelblockmsg.SetInt(kPOVAttrib_Right, clip.right);
            pixelblockmsg.SetInt(kPOVAttrib_Bottom, clip.bottom);
        }
        if (blockTime > 0)
        {
            pixelblockmsg.SetLong(kPOVAttrib_BlockTime, blockTime);
            vector<POVMSInt> blockRect { POVMSInt(rect.left), POVMSInt(rect.top), POVMSInt(rect.right), POVMSInt(rect.bottom) };
            pixelblockmsg.SetIntVector(kPOVAttrib_BlockRect, blockRect);
        }

        pixelblockmsg.SetInt(kPOVAttrib_ViewId, viewId);
        pixelblockmsg.SetSourceAddress(sceneData->backendAddress);
        pixelblockmsg.SetDestinationAddress(sceneData->frontendAddress);

        POVMS_SendMessage(pixelblockmsg);
        if (ordered.owns_lock())
            region.orderSent.store(true, std::memory_order_release);
    }
    catch(pov_base::Exception&)
    {
        // TODO - work out what we should do here. until then, just re-raise the exception.
        throw;
    }

    // update render progress information
    CompletedRectangle(rect, serial, completion, blockInfo);
}

void ViewData::CompletedRectangle(const POVRect& rect, unsigned int serial, float completion, BlockInfo* blockInfo)
{
    {
        std::lock_guard<std::mutex> lock(nextBlockMutex);
        blockBusyList.erase(serial);
        blockInfoList[serial] = blockInfo;
    }

    if (realTimeRaytracing == true)
    {
        // nothing to do
    }
    else
    {
        try
        {
            pixelsCompleted += (int)(rect.GetArea() * completion);
            double heldMB, projectedMB, capMB;
            if (subsurfaceCache && (renderArea.GetArea() > 0) &&
                subsurfaceCache->Progress(min(1.0, double(pixelsCompleted) / double(renderArea.GetArea())), heldMB, projectedMB, capMB))
            {
                MessageFactory messages(sceneData->warningLevel, "Subsurface", sceneData->backendAddress, sceneData->frontendAddress,
                                        sceneData->sceneId, viewId);
                messages.Warning(kWarningGeneral, "Subsurface clouds hold %.4g MB after half the image; growing as they did over its second "
                                 "quarter they would reach at most about %.4g MB, past their memory cap of %.4g MB, and the render stops if "
                                 "they pass it. Raise memory or spacing in global_settings { subsurface { ... } }.", heldMB, projectedMB, capMB);
            }

            POVMS_Object obj(kPOVObjectClass_RenderProgress);
            // TODO obj.SetLong(kPOVAttrib_RealTime, ElapsedRealTime());
            obj.SetInt(kPOVAttrib_Pixels, renderArea.GetArea());
            obj.SetInt(kPOVAttrib_PixelsPending, pixelsPending - pixelsCompleted + rect.GetArea());
            obj.SetInt(kPOVAttrib_PixelsCompleted, pixelsCompleted);
            RenderBackend::SendViewOutput(viewId, sceneData->frontendAddress, kPOVMsgIdent_Progress, obj);
        }

        catch(pov_base::Exception&)
        {
            // TODO - work out what we should do here. until then, just re-raise the exception.
            throw;
        }
    }
}

void ViewData::OfferBlock(const std::shared_ptr<SharedBlock>& block)
{
    std::lock_guard<std::mutex> lock(sharedBlockMutex);
    sharedBlocks.push_back(block);
}

std::shared_ptr<ViewData::SharedBlock> ViewData::BlockToHelp()
{
    std::lock_guard<std::mutex> lock(sharedBlockMutex);
    sharedBlocks.erase(std::remove_if(sharedBlocks.begin(), sharedBlocks.end(),
                                      [](const std::shared_ptr<SharedBlock>& b) { return b->Left() == 0; }), sharedBlocks.end());
    auto most = std::max_element(sharedBlocks.begin(), sharedBlocks.end(),
                                 [](const std::shared_ptr<SharedBlock>& a, const std::shared_ptr<SharedBlock>& b) { return a->Left() < b->Left(); });
    return (most == sharedBlocks.end()) ? nullptr : *most;
}

void ViewData::SetNextRectangle(const BlockIdSet& bsl, unsigned int fs, bool keepProgress)
{
    {
        std::lock_guard<std::mutex> lock(sharedBlockMutex);
        sharedBlocks.clear();
    }
    passWorking = 0;
    blockSkipList = bsl;
    blockBusyList.clear(); // safety catch; shouldn't be necessary
    blockPostponedList.clear(); // safety catch; shouldn't be necessary
    nextBlock = fs;
    completedFirstPass = false; // TODO
    if (!keepProgress)
        pixelsCompleted = 0; // TODO
}

void ViewData::SetHighestTraceLevel(unsigned int htl)
{
    std::lock_guard<std::mutex> lock(setDataMutex);

    highestTraceLevel = max(highestTraceLevel, htl);
}

const QualityFlags& ViewData::GetQualityFeatureFlags() const
{
    return qualityFlags;
}

RadiosityCache& ViewData::GetRadiosityCache()
{
    return GetRadiosityCache(camera);
}

RadiosityCache& ViewData::GetRadiosityCache(const Camera& selectedCamera)
{
    return *radiosityCaches.at(sceneData->FindPreparedSet(
        sceneData->EffectiveFilterTags(selectedCamera.filterTags)));
}

static Path RadiosityCachePath(const SceneData& scene, const PreparedSet& set, const Path& base)
{
    const bool partitioned = scene.preparedSets.size() > 1 || scene.parseFilterTags.specified ||
        std::any_of(scene.preparedSetFilters.begin(), scene.preparedSetFilters.end(),
                    [](const std::pair<const TagFilter, PreparedSetId>& entry) { return entry.first.specified; });
    if (!partitioned)
        return base;
    std::uint64_t hash = UINT64_C(14695981039346656037);
    for (unsigned char ch : set.photonKey)
        hash = (hash ^ ch) * UINT64_C(1099511628211);
    std::ostringstream suffix;
    suffix << std::hex << hash;
    return Path(UCS2toSysString(base()) + ".set-" + suffix.str());
}

View::View(shared_ptr<BackendSceneData> sd, unsigned int width, unsigned int height, RenderBackend::ViewId vid) :
    viewData(sd),
    stopRequsted(false),
    mailbox(0),
    renderControlThread(nullptr)
{
    viewData.viewId = vid;
    viewData.width = width;
    viewData.height = height;

    POV_MEM_STATS_RENDER_BEGIN();

    if(sd->boundingMethod == 2)
        mailbox = BSPTree::Mailbox(sd->maxPreparedSetFiniteObjects);
}

View::~View()
{
    stopRequsted = true; // NOTE: Order is important here, set this before stopping the queue!
    renderTasks.Stop();

    if (renderControlThread != nullptr)
        renderControlThread->join();
    delete renderControlThread;

    for(vector<ViewThreadData *>::iterator i(viewThreadData.begin()); i != viewThreadData.end(); i++)
        delete (*i);
    viewThreadData.clear();

    // ok to call this more than once (it could be called from the stats method too)
    POV_MEM_STATS_RENDER_END();
}

namespace
{

struct MatchingPointObjectCondition final : public PointObjectCondition
{
    const View::ObjectMatch& match;
    mutable ConstObjectPtr found = nullptr;
    explicit MatchingPointObjectCondition(const View::ObjectMatch& m) : match(m) {}
    virtual bool operator()(const Vector3d&, ConstObjectPtr object) const override
    {
        if (!match(object))
            return false;
        found = object;
        return true;
    }
};

bool IsSolid(ConstObjectPtr object)
{
    return !object->interior->hollow;
}

}

ConstObjectPtr View::FindCameraObject(const Vector3d& point, const BBOX_TREE *node, const ObjectMatch& match)
{
    if((node->Infinite == false) && (Inside_BBox(point, node->BBox) == false))
        return nullptr;

    if(node->Entries)
    {
        for(int i = 0; i < node->Entries; i++)
            if(ConstObjectPtr found = FindCameraObject(point, node->Node[i], match))
                return found;
        return nullptr;
    }

    TraceThreadData threadData(viewData.GetSceneData(), 0);
    ObjectPtr object = reinterpret_cast<ObjectPtr>(node->Node);
    if ((object->interior != nullptr) && match(object) && object->Inside(point, &threadData))
        return object;
    return nullptr;
}

ConstObjectPtr View::FindCameraObject(const Vector3d& point, const ObjectMatch& match)
{
    shared_ptr<BackendSceneData>& sd = viewData.GetSceneData();
    TraceThreadData threadData(sd, 0);
    auto solid = [&](ConstObjectPtr object) {
        return (object->interior != nullptr) && match(object) &&
               Inside_BBox(point, object->BBox) && object->Inside(point, &threadData);
    };
    PreparedSet& groupView = sd->GetPreparedSet(sd->FindPreparedSet(sd->EffectiveFilterTags(viewData.GetCamera().filterTags)));

    if(groupView.boundingMethod == 2)
    {
        HasInteriorPointObjectCondition precond;
        MatchingPointObjectCondition postcond(match);
        BSPInsideCondFunctor ifn(point, groupView.objects, &threadData, precond, postcond);

        mailbox.clear();
        if ((*groupView.tree)(point, ifn, mailbox, true))
            return postcond.found;
        for(vector<ObjectPtr>::iterator object = groupView.objects.begin() + groupView.numberOfFiniteObjects; object != groupView.objects.end(); object++)
            if (solid(*object))
                return *object;
    }
    else if ((groupView.boundingMethod == 0) || (groupView.boundingSlabs == nullptr))
    {
        for(vector<ObjectPtr>::const_iterator object = groupView.objects.begin(); object != groupView.objects.end(); object++)
            if (solid(*object))
                return *object;
    }
    else
        return FindCameraObject(point, groupView.boundingSlabs, match);

    return nullptr;
}

// One pretrace per distinct screen camera besides the render's, at the render's pixel spacing over the camera's radiosity_size frame,
// so a smaller frame takes fewer, wider-spaced samples.
static vector<shared_ptr<ScreenPretrace>> ScreenPretraces(ViewData& viewData, unsigned int blockSize)
{
    const SceneRadiositySettings& settings = viewData.GetSceneData()->radiositySettings;
    vector<shared_ptr<const Camera>> cameras;
    vector<std::pair<unsigned int, unsigned int>> sizes;
    const auto& scene = viewData.GetSceneData();
    const auto setFor = [&](const Camera& camera) {
        return scene->FindPreparedSet(scene->EffectiveFilterTags(camera.filterTags));
    };
    for (const shared_ptr<const Camera>& camera : viewData.GetSceneData()->screenCameras)
    {
        if (camera->No_Radiosity || (camera->SameView(viewData.GetCamera(), false) && setFor(*camera) == setFor(viewData.GetCamera())))
            continue;
        const unsigned int width = camera->Radiosity_Width ? camera->Radiosity_Width : viewData.GetWidth();
        const unsigned int height = camera->Radiosity_Height ? camera->Radiosity_Height : viewData.GetHeight();
        size_t i = 0;
        while ((i < cameras.size()) && (!cameras[i]->SameView(*camera, false) || setFor(*cameras[i]) != setFor(*camera)))
            i++;
        if (i == cameras.size())
        {
            cameras.push_back(camera);
            sizes.emplace_back(width, height);
        }
        else
            sizes[i] = std::make_pair(max(sizes[i].first, width), max(sizes[i].second, height));
    }

    vector<shared_ptr<ScreenPretrace>> passes;
    const DBL renderSize = DBL(max(viewData.GetWidth(), viewData.GetHeight()));
    for (size_t i = 0; i < cameras.size(); i++)
    {
        const DBL frameSize = DBL(max(sizes[i].first, sizes[i].second));
        const DBL endSize = max(1.0, renderSize * settings.pretraceEnd);
        DBL startSize = renderSize * settings.pretraceStart;
        while ((startSize > frameSize) && (startSize * 0.5 >= endSize))
            startSize *= 0.5;
        int steps = (int)floor(log(startSize / endSize) / log(2.0) + (1.0 - EPSILON)) + 1;
        if (steps > int(RadiosityFunction::PRETRACE_MAX - RadiosityFunction::PRETRACE_FIRST - 1))
        {
            steps = RadiosityFunction::PRETRACE_MAX - RadiosityFunction::PRETRACE_FIRST - 1;
            startSize = endSize * pow(2.0, (double)steps);
        }
        if (steps > 0)
            passes.push_back(std::make_shared<ScreenPretrace>(*cameras[i], sizes[i].first, sizes[i].second, startSize, endSize,
                                                              steps, renderSize / frameSize, blockSize));
    }
    return passes;
}

// The collected camera a view names, or the scene's camera.
static const Camera& ViewCamera(const SceneData& scene, POVMS_Object& renderOptions)
{
    if (!renderOptions.Exist(kPOVAttrib_CameraIndex))
        return scene.parsedCamera;
    const int index = renderOptions.GetInt(kPOVAttrib_CameraIndex);
    if (!scene.multipleCameras)
        throw POV_EXCEPTION(kParamErr, "A view selects a camera, but the scene has no camera with an output block.");
    if ((index < 0) || (size_t(index) >= scene.cameras.size()))
        throw POV_EXCEPTION(kParamErr, "A view names camera " + std::to_string(index) + ", but the scene has " +
                                       std::to_string(scene.cameras.size()) + " with output blocks.");
    return scene.cameras[index];
}

// The sets a render of this camera alone registers, in its order: its own, then its screens' and portals'.
static vector<PreparedSetId> PhotonSets(const SceneData& scene, const Camera& camera)
{
    vector<PreparedSetId> sets;
    if (!scene.multipleCameras)
    {
        for (PreparedSetId id = 0; id < scene.preparedSets.size(); ++id)
            sets.push_back(id);
        return sets;
    }
    auto add = [&](const TagFilter& filter) {
        const PreparedSetId id = scene.FindPreparedSet(scene.EffectiveFilterTags(filter));
        if (std::find(sets.begin(), sets.end(), id) == sets.end())
            sets.push_back(id);
    };
    add(camera.filterTags);
    for (const shared_ptr<const Camera>& screen : scene.screenCameras)
        add(screen->filterTags);
    for (const Portal *portal : scene.portalMouths)
    {
        add(portal->frontFilterTags);
        add(portal->backFilterTags);
    }
    return sets;
}

void View::StartRender(POVMS_Object& renderOptions)
{
    unsigned int tracingmethod = 0;
    DBL jitterscale = 1.0;
    bool jitter = false;
    DBL aathreshold = 0.3;
    DBL aaconfidence = 0.9;
    unsigned int aadepth = 3;
    DBL aaBudget = 0.0;
    DBL aaGammaValue = 1.0;
    GammaCurvePtr aaGammaCurve;
    unsigned int previewstartsize = 0;
    unsigned int previewendsize = 0;
    unsigned int nextblock = 0;
    bool highReproducibility = false;
    size_t seed = 0;
    shared_ptr<ViewData::BlockIdSet> blockskiplist(new ViewData::BlockIdSet());

    if (renderControlThread == nullptr)
        renderControlThread = new std::thread(boost::bind(&View::RenderControlThread, this));
    // a failure in an early entry must not be cleared by AppendTask while later entries are still queued
    const auto queuing = renderTasks.Hold();

    // every view of the scene shares its subsurface clouds, keeping apart only what depends on the view
    if (!viewData.sceneData->subsurfaceStore)
    {
        viewData.sceneData->subsurfaceStore = std::make_shared<SubsurfaceStore>(viewData.sceneData->subsurfaceMemory);
        viewData.sceneData->subsurfaceStore->SetBudget(viewData.sceneData->cacheBudget);
    }
    viewData.subsurfaceCache = std::make_shared<SubsurfaceCache>(viewData.sceneData->subsurfaceStore);
    viewData.qualityFlags = QualityFlags(clip(renderOptions.TryGetInt(kPOVAttrib_Quality, 9), 0, 9));
    {
        // each view of the scene starts from the settings parsing left, which this one narrows below
        BackendSceneData& scene = *viewData.GetSceneData();
        if (scene.viewDefaults == nullptr)
            scene.viewDefaults.reset(new BackendSceneData::ViewDefaults{scene.photonSettings, scene.radiositySettings, scene.useSubsurface});
        scene.photonSettings = scene.viewDefaults->photons;
        scene.radiositySettings = scene.viewDefaults->radiosity;
        scene.useSubsurface = scene.viewDefaults->useSubsurface;
    }

    if(renderOptions.TryGetBool(kPOVAttrib_Antialias, false) == true)
        tracingmethod = clip(renderOptions.TryGetInt(kPOVAttrib_SamplingMethod, 1), 0, 4); // TODO FIXME - magic number in clip

    aadepth = clip((unsigned int)renderOptions.TryGetInt(kPOVAttrib_AntialiasDepth, 3), 1u, 9u);
    aathreshold = clip(renderOptions.TryGetFloat(kPOVAttrib_AntialiasThreshold, 0.3f), 0.0f, 1.0f);
    aaconfidence = clip(renderOptions.TryGetFloat(kPOVAttrib_AntialiasConfidence, 0.9f), 0.0f, 1.0f);
    aaBudget = clip(renderOptions.TryGetFloat(kPOVAttrib_AntialiasBudget, 0.0f), 0.0f, 1.0e9f);
    const bool textureFilter = renderOptions.TryGetBool(kPOVAttrib_TextureFilter, false);
    viewData.textureFilterPigments = textureFilter && renderOptions.TryGetBool(kPOVAttrib_TextureFilterPigments, true);
    viewData.textureFilterNormals = textureFilter && renderOptions.TryGetBool(kPOVAttrib_TextureFilterNormals, true);
    viewData.textureFilterScale = (viewData.textureFilterPigments || viewData.textureFilterNormals) ?
                                  clip(renderOptions.TryGetFloat(kPOVAttrib_TextureFilterScale, 1.0f), 0.0f, 64.0f) : 0.0f;
    viewData.textureFilterTaps = (renderOptions.TryGetInt(kPOVAttrib_TextureFilterTaps, 8) <= 3) ? 3 : 8;
    if(renderOptions.TryGetBool(kPOVAttrib_Jitter, true) == true)
        jitterscale = clip(renderOptions.TryGetFloat(kPOVAttrib_JitterAmount, 1.0f), 0.0f, 1.0f);
    else
        jitterscale = 0.0f;
    aaGammaValue = renderOptions.TryGetFloat(kPOVAttrib_AntialiasGamma, 2.5f);
    if (aaGammaValue > 0)
        aaGammaCurve = PowerLawGammaCurve::GetByDecodingGamma(aaGammaValue);
    if (viewData.GetSceneData()->workingGamma)
        aaGammaCurve = TranscodingGammaCurve::Get(viewData.GetSceneData()->workingGamma, aaGammaCurve);

    previewstartsize = MakePowerOfTwo(clip((unsigned int)renderOptions.TryGetInt(kPOVAttrib_PreviewStartSize, 1), 1u, 64u));
    previewendsize = MakePowerOfTwo(clip((unsigned int)renderOptions.TryGetInt(kPOVAttrib_PreviewEndSize, 1), 1u, previewstartsize));
    if((previewendsize == 2) && (tracingmethod == 0)) // optimisation to render all pixels only once
        previewendsize = 1;

    highReproducibility = renderOptions.TryGetBool(kPOVAttrib_HighReproducibility, true);

    bool progressive = renderOptions.TryGetBool(kPOVAttrib_ProgressiveRender, false) &&
                       !renderOptions.TryGetBool(kPOVAttrib_RealTimeRaytracing, false);
    if (progressive && (tracingmethod == 3))
        throw POV_EXCEPTION(kParamErr, "Progressive rendering supports anti-aliasing methods 1, 2 and 4 only.");
    if (!progressive && (tracingmethod == 4))
        throw POV_EXCEPTION(kParamErr, "Anti-aliasing method 4 needs progressive rendering (+PR).");
    bool resumed = progressive && renderOptions.Exist(kPOVAttrib_ProgressLevel);

    seed = renderOptions.TryGetInt(kPOVAttrib_StochasticSeed, 0);

    // TODO FIXME - [CLi] if high reproducibility is a demand, timing of writing samples to disk is an issue regarding abort & continue
    bool loadRadiosityCache = renderOptions.TryGetBool(kPOVAttrib_RadiosityFromFile, false);
    bool saveRadiosityCache = renderOptions.TryGetBool(kPOVAttrib_RadiosityToFile, false);
    bool radiosityOn = viewData.GetSceneData()->radiositySettings.radiosityEnabled && viewData.qualityFlags.radiosity;
    // TODO FIXME - [CLi] I guess the radiosity file name needs more attention than this; probably a frontend job
    Path radiosityFile = Path(renderOptions.TryGetUCS2String(kPOVAttrib_RadiosityFileName, "object.rca"));
    // a progressive render keeps its cache beside the render state, or in the +RFO file, so continuing skips the pretrace
    Path radiosityStateFile;
    if (progressive && radiosityOn && !saveRadiosityCache)
        radiosityStateFile = Path(renderOptions.TryGetUCS2String(kPOVAttrib_RadiosityStateFile, ""));
    bool resumeRadiosity = resumed && radiosityOn && (saveRadiosityCache || !radiosityStateFile.Empty());
    bool skipPretrace = false;
    if (loadRadiosityCache || saveRadiosityCache || !radiosityStateFile.Empty())
    {
        MessageFactory messageFactory(viewData.GetSceneData()->warningLevel, "Radiosity",
                                      viewData.sceneData->backendAddress, viewData.sceneData->frontendAddress,
                                      viewData.sceneData->sceneId, viewData.viewId);
        const auto& scene = viewData.GetSceneData();
        skipPretrace = resumeRadiosity;
        for (size_t id = 0; id < scene->preparedSets.size(); ++id)
        {
            const auto& set = scene->preparedSets[id];
            const auto cachePath = [&](const Path& base) {
                return RadiosityCachePath(*scene, *set, base);
            };
            RadiosityCache& cache = *viewData.radiosityCaches[id];
            const Path file = cachePath(radiosityFile);
            long loaded = -1;
            if (loadRadiosityCache)
            {
                loaded = cache.Load(file);
                if (loaded > 0)
                    messageFactory.Info("Loaded %ld radiosity samples from '%s'.", loaded, UCS2toSysString(file()).c_str());
                else
                    messageFactory.Warning(kWarningGeneral, "No radiosity samples loaded: '%s' %s.", UCS2toSysString(file()).c_str(),
                                           (loaded < 0 ? "cannot be read" : "holds none"));
            }
            if (resumeRadiosity)
            {
                const Path resumeFile = saveRadiosityCache ? file : cachePath(radiosityStateFile);
                if (!(loadRadiosityCache && saveRadiosityCache))
                    loaded = cache.Load(resumeFile);
                skipPretrace = skipPretrace && loaded > 0;
                if (loaded <= 0)
                    messageFactory.Warning(kWarningGeneral, "No radiosity samples of the interrupted render in '%s'; pretracing again.",
                                           UCS2toSysString(resumeFile()).c_str());
            }
            if (saveRadiosityCache)
                cache.InitAutosave(file, loaded > 0);
            else if (!radiosityStateFile.Empty())
                cache.InitAutosave(cachePath(radiosityStateFile), loaded > 0);
        }
    }

    viewData.GetSceneData()->radiositySettings.vainPretrace = renderOptions.TryGetBool(kPOVAttrib_RadiosityVainPretrace, true);


     // TODO FIXME - all below is not implemented properly and not threadsafe [trf]


    viewData.GetSceneData()->radiositySettings.radiosityEnabled = viewData.GetSceneData()->radiositySettings.radiosityEnabled && viewData.qualityFlags.radiosity;
    viewData.GetSceneData()->photonSettings.photonsEnabled = viewData.GetSceneData()->photonSettings.photonsEnabled && (viewData.qualityFlags.photons);
    viewData.GetSceneData()->useSubsurface = viewData.GetSceneData()->useSubsurface && (viewData.qualityFlags.subsurface);

    if(viewData.GetSceneData()->photonSettings.Max_Trace_Level < 0)
        viewData.GetSceneData()->photonSettings.Max_Trace_Level = viewData.GetSceneData()->parsedMaxTraceLevel;

    if(viewData.GetSceneData()->photonSettings.adcBailout < 0)
        viewData.GetSceneData()->photonSettings.adcBailout = viewData.GetSceneData()->parsedAdcBailout;


    // TODO FIXME - end of todo fixme stuff above


    DBL raleft = renderOptions.TryGetFloat(kPOVAttrib_Left, 1.0f);
    DBL ratop = renderOptions.TryGetFloat(kPOVAttrib_Top, 1.0f);
    DBL raright = renderOptions.TryGetFloat(kPOVAttrib_Right, POVMSFloat(viewData.width));
    DBL rabottom = renderOptions.TryGetFloat(kPOVAttrib_Bottom, POVMSFloat(viewData.height));

    if((raleft >= 0.0) && (raleft < 1.0))
        viewData.renderArea.left = int(DBL(viewData.GetWidth()) * raleft);
    else
        viewData.renderArea.left = int(raleft) - 1;

    if((ratop >= 0.0) && (ratop < 1.0))
        viewData.renderArea.top = int(DBL(viewData.GetHeight()) * ratop);
    else
        viewData.renderArea.top = int(ratop - 1);

    if((raright >= 0.0) && (raright <= 1.0))
        viewData.renderArea.right = int(DBL(viewData.GetWidth()) * raright) - 1;
    else
        viewData.renderArea.right = int(raright - 1);

    if((rabottom >= 0.0) && (rabottom <= 1.0))
        viewData.renderArea.bottom = int(DBL(viewData.GetHeight()) * rabottom) - 1;
    else
        viewData.renderArea.bottom = int(rabottom - 1);

    // TODO FIXME - need to check this in front end, then change this code to set the values to default
    if ((viewData.renderArea.left >= viewData.GetWidth()) || (viewData.renderArea.top >= viewData.GetHeight()))
        throw POV_EXCEPTION(kParamErr, "Invalid start column or row");
    if ((viewData.renderArea.right >= viewData.GetWidth()) || (viewData.renderArea.bottom >= viewData.GetHeight()) ||
        (viewData.renderArea.right < viewData.renderArea.left) || (viewData.renderArea.bottom < viewData.renderArea.top))
        throw POV_EXCEPTION(kParamErr, "Invalid end column or row");

    viewData.blockSize = renderOptions.TryGetInt(kPOVAttrib_RenderBlockSize, 32);
    if(viewData.blockSize < 4)
        viewData.blockSize = 4;
    if(viewData.blockSize > max(viewData.renderArea.GetWidth(), viewData.renderArea.GetHeight()))
        viewData.blockSize = max(viewData.renderArea.GetWidth(), viewData.renderArea.GetHeight());
    viewData.blockWidth = ((viewData.renderArea.GetWidth() + viewData.blockSize - 1) / viewData.blockSize);
    viewData.blockHeight = ((viewData.renderArea.GetHeight() + viewData.blockSize - 1) / viewData.blockSize);

    viewData.renderPattern = (unsigned int)renderOptions.TryGetInt(kPOVAttrib_RenderPattern,0);
    viewData.renderBlockStep = (unsigned int)renderOptions.TryGetInt(kPOVAttrib_RenderBlockStep,0);
    if (viewData.renderBlockStep > 0)
    {
        // check that the value is prime with blockWidth * blockHeight,
        // if not reduces it until it does (1 is ok... but boring)
        // when renderBlockStep is positive, the factor (renderBlockStep)
        // must be prime with the modulus (blockWidth * blockHeight),
        // (otherwise, the full range [0.. W*H-1] won't be covered)
        //
        // reduce renderBlockStep to [0;blockWidth * blockHeight-1] range
        // (it's not worth keeping a bigger value)
        //
        viewData.renderBlockStep %= (viewData.blockWidth*viewData.blockHeight);
        if (!viewData.renderBlockStep)
            viewData.renderBlockStep = (viewData.blockWidth*viewData.blockHeight);
        while(boost::math::gcd((long)viewData.renderBlockStep,(long)(viewData.blockWidth*viewData.blockHeight))>1)
            viewData.renderBlockStep--;
    }

    viewData.blockInfoList.resize(viewData.blockWidth * viewData.blockHeight);

    viewData.pixelsPending = 0;
    viewData.pixelsCompleted = 0;

    // continue trace
    nextblock = renderOptions.TryGetInt(kPOVAttrib_PixelId, 0);

    if(renderOptions.Exist(kPOVAttrib_PixelSkipList) == true)
    {
        vector<POVMSInt> psl(renderOptions.GetIntVector(kPOVAttrib_PixelSkipList));

        for(vector<POVMSInt>::iterator i(psl.begin()); i != psl.end(); i++)
            blockskiplist->insert(*i);
    }

    // a continued progressive render skips blocks of the level it resumes at only, not of the pretrace
    shared_ptr<ViewData::BlockIdSet> progressSkipList(new ViewData::BlockIdSet());
    if (progressive)
    {
        progressSkipList.swap(blockskiplist);
        nextblock = 0;
    }

    viewData.SetNextRectangle(*blockskiplist, nextblock);

    // render thread count
    int maxRenderThreads = renderOptions.TryGetInt(kPOVAttrib_MaxRenderThreads, 1);

    viewData.realTimeRaytracing = renderOptions.TryGetBool(kPOVAttrib_RealTimeRaytracing, false); // TODO - experimental code
    if (viewData.realTimeRaytracing)
        viewData.rtrData = new RTRData(viewData, maxRenderThreads);

    // camera changes without parsing
    const Camera& viewCamera = ViewCamera(*viewData.GetSceneData(), renderOptions);
    if(renderOptions.Exist(kPOVAttrib_SceneCamera) == false)
        viewData.camera = viewCamera;
    else // INCOMPLETE EXPERIMENTAL [trf]
    {
        POVMS_Object camera;

        renderOptions.Get(kPOVAttrib_SceneCamera, camera);

        // TODO FIXME - clear by setting scene's camera, but not sure if this is the way to go in the long run [trf]
        viewData.camera = viewCamera;

        bool had_location = false;
        bool had_direction = false;
        bool had_up = false;
        bool had_right = false;
        bool had_sky = false;
        bool had_look_at = false;

        if(camera.Exist('cloc') == true)
        {
            std::vector<POVMSFloat> pv = camera.GetFloatVector('cloc');
            viewData.camera.Location = Vector3d(pv[X], pv[Y], pv[Z]);
            had_location = true;
        }

        if(camera.Exist('cdir') == true)
        {
            std::vector<POVMSFloat> pv = camera.GetFloatVector('cdir');
            viewData.camera.Direction = Vector3d(pv[X], pv[Y], pv[Z]);
            had_direction = true;
        }

        if(camera.Exist('cup ') == true)
        {
            std::vector<POVMSFloat> pv = camera.GetFloatVector('cup ');
            viewData.camera.Up = Vector3d(pv[X], pv[Y], pv[Z]);
            had_up = true;
        }

        if(camera.Exist('crig') == true)
        {
            std::vector<POVMSFloat> pv = camera.GetFloatVector('crig');
            viewData.camera.Right = Vector3d(pv[X], pv[Y], pv[Z]);
            had_right = true;
        }

        if(camera.Exist('csky') == true)
        {
            std::vector<POVMSFloat> pv = camera.GetFloatVector('csky');
            viewData.camera.Sky = Vector3d(pv[X], pv[Y], pv[Z]);
            had_sky = true;
        }

        if(camera.Exist('clat') == true)
        {
            std::vector<POVMSFloat> pv = camera.GetFloatVector('clat');
            viewData.camera.Look_At = Vector3d(pv[X], pv[Y], pv[Z]);
            had_look_at = true;
        }

        // apply "look_at"
        if(had_look_at == true)
        {
            DBL Direction_Length = 1.0, Up_Length, Right_Length, Handedness;
            Vector3d tempv;

            Direction_Length = viewData.camera.Direction.length();
            Up_Length        = viewData.camera.Up.length();
            Right_Length     = viewData.camera.Right.length();
            tempv            = cross(viewData.camera.Up, viewData.camera.Direction);
            Handedness       = dot(tempv, viewData.camera.Right);

            viewData.camera.Direction = viewData.camera.Look_At - viewData.camera.Location;

            // Check for zero length direction vector.
            if(viewData.camera.Direction.lengthSqr() < EPSILON)
                ; // Error("Camera location and look_at point must be different.");

            viewData.camera.Direction.normalize();

            // Save Right vector
            tempv = viewData.camera.Right;

            viewData.camera.Right = cross(viewData.camera.Sky, viewData.camera.Direction);

            // Avoid DOMAIN error (from Terry Kanakis)
            if((fabs(viewData.camera.Right[X]) < EPSILON) &&
               (fabs(viewData.camera.Right[Y]) < EPSILON) &&
               (fabs(viewData.camera.Right[Z]) < EPSILON))
            {
                // Warning("Camera location to look_at direction and sky direction should be different.\n"
                //         "Using default/supplied right vector instead.");

                // Restore Right vector
                viewData.camera.Right = tempv;
            }

            viewData.camera.Right.normalize();
            viewData.camera.Up = cross(viewData.camera.Direction, viewData.camera.Right);
            viewData.camera.Direction *= Direction_Length;

            if (Handedness > 0.0)
            {
                viewData.camera.Right *= Right_Length;
            }
            else
            {
                viewData.camera.Right *= -Right_Length;
            }

            viewData.camera.Up *= Up_Length;
        }
    }

    viewData.photonSets = PhotonSets(*viewData.GetSceneData(), viewData.camera);
    if (viewData.GetSceneData()->multipleCameras && viewData.GetSceneData()->photonSettings.photonsEnabled &&
        !viewData.GetSceneData()->photonSettings.fileName.empty())
        throw POV_EXCEPTION(kParamErr, "A photons save_file or load_file cannot be used with camera output blocks: each camera "
                                       "shoots its own maps.");

    const SceneData& scene = *viewData.GetSceneData();
    const bool hidesInteriorMedia = scene.interiorMedia && scene.solidBlocksInteriorMedia;
    if (!scene.atmosphere.empty() || (scene.fog != nullptr) || hidesInteriorMedia)
    {
        if (ConstObjectPtr solid = FindCameraObject(viewData.camera.Location, IsSolid))
        {
            MessageFactory messages(scene.warningLevel, "Media", viewData.sceneData->backendAddress,
                                    viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
            const char *hidden = hidesInteriorMedia ? "fog, atmospheric media and the interior media of every object it encloses"
                                                    : "fog and atmospheric media";
            const Plane *plane = dynamic_cast<const Plane *>(solid);
            if (plane != nullptr)
                messages.Warning(kWarningGeneral, "The camera is inside non-hollow plane { <%g, %g, %g>, %g }, so %s do not render. "
                                 "Add 'hollow' to the plane, or flip its normal so the camera is on its open side.",
                                 plane->Normal_Vector[X], plane->Normal_Vector[Y], plane->Normal_Vector[Z], -plane->Distance, hidden);
            else
            {
                Vector3d low, high;
                Make_min_max_from_BBox(low, high, solid->BBox);
                messages.Warning(kWarningGeneral, "The camera is inside a non-hollow %s (bounds <%g, %g, %g> to <%g, %g, %g>), so %s do not render. "
                                 "Add 'hollow' to it.", ShapeName(solid), low[X], low[Y], low[Z], high[X], high[Y], high[Z], hidden);
            }
        }
    }
    if (scene.interiorMedia && !scene.solidBlocksInteriorMedia)
    {
        const unsigned int firstMedia = scene.firstMediaPrecedence;
        auto clearing = [firstMedia](ConstObjectPtr object) {
            return object->interior->clears && (object->interior->precedence > firstMedia);
        };
        if (ConstObjectPtr clear = FindCameraObject(viewData.camera.Location, clearing))
        {
            MessageFactory messages(scene.warningLevel, "Media", viewData.sceneData->backendAddress,
                                    viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
            messages.Warning(kWarningGeneral, "The camera is inside a %s without media placed after interior media, so by default "
                             "(mix replace) it clears those media wherever it holds them. Place it before them, or give it "
                             "interior { media { mix add } }.", ShapeName(clear));
        }
    }

    // check for preview end size
    if((previewendsize > 1) && (tracingmethod == 0))
    {
        // TODO FIXME
        // Warning("In POV-Ray v3.7 and later it is recommended to set the mosaic preview end size to one for\n"
        //         "maximum performance when rendering without anti-aliasing.");
    }

    // do photons
    /*
    if(viewData.GetSceneData()->photonSettings.photonsEnabled)
    {
        viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new PhotonTask(&viewData))));

        // wait for photons to finish
        renderTasks.AppendSync();
    }
    */
    BackendSceneData& photonScene = *viewData.GetSceneData();
    const bool shootPhotons = photonScene.photonSettings.photonsEnabled &&
        ((photonScene.photonSettings.method == 1) || photonScene.photonSettings.Progressive()) &&
        !(photonScene.photonSettings.loadFile && !photonScene.photonSettings.fileName.empty());
    const BackendSceneData::ShotPhotons* shot = photonScene.shotPhotons.get();
    const bool reusePhotons = shootPhotons && (shot != nullptr) && (shot->sets == viewData.photonSets) && (shot->seed == seed) &&
                              (shot->threads == maxRenderThreads);
    // subsurface cells that gather photons are kept apart for each shooting of the maps
    viewData.subsurfaceCache->PhotonsShot(!reusePhotons);
    if (reusePhotons)
    {
        photonScene.photonSettings = shot->settings;
        photonScene.shotPhotons->views++;
        MessageFactory(photonScene.warningLevel, "Photons", photonScene.backendAddress, photonScene.frontendAddress,
                       photonScene.sceneId, viewData.viewId)
            .Info("Photon maps shot once for this scene's sets are reused by this camera (view %u of those sharing them).",
                  photonScene.shotPhotons->views);
    }
    else if(viewData.GetSceneData()->photonSettings.photonsEnabled && viewData.GetSceneData()->photonSettings.method == 1)
    {
        if (!viewData.GetSceneData()->photonSettings.fileName.empty() && viewData.GetSceneData()->photonSettings.loadFile)
        {
            vector<ViewThreadData*> photonWorkers;

            // when we pass a null parameter for the "strategy" (last parameter),
            // then this will LOAD the photon map
            viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new PhotonSortingTask(
                &viewData, photonWorkers, nullptr, seed
                ))));
            // wait for photons to finish
            renderTasks.AppendSync();
        }
        else
        {
            PhotonShootingStrategy* strategy = new PhotonShootingStrategy(maxRenderThreads,
                viewData.GetSceneData()->photonSettings.autoStopPercent);
            renderTasks.AppendFunction([this](TaskQueue&) {
                MessageFactory messages(viewData.sceneData->warningLevel, "Photon", viewData.sceneData->backendAddress,
                                        viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
                viewData.photonPreparationStart = std::chrono::steady_clock::now();
                viewData.photonPreparationLine.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                    viewData.photonPreparationStart.time_since_epoch()).count(), std::memory_order_relaxed);
                messages.Info("Preparation plan: photons");
                messages.Info("Preparation: photons 0/? 0.0s");
            });

            viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new PhotonEstimationTask(
                &viewData, seed
                ))));
            // wait for photons to finish
            renderTasks.AppendSync();

            viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new PhotonStrategyTask(
                &viewData, strategy, seed
                ))));
            // wait for photons to finish
            renderTasks.AppendSync();

            vector<ViewThreadData*> photonWorkers;

            for(int i = 0; i < maxRenderThreads; i++)
            {
                viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new PhotonShootingTask(&viewData, strategy, seed))));
                photonWorkers.push_back(viewThreadData.back());
            }
            // wait for photons to finish
            renderTasks.AppendSync();

            // this merges the maps, sorts, computes gather options, and then cleans up memory
            viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new PhotonSortingTask(
                &viewData, photonWorkers, strategy, seed
                ))));
            // wait for photons to finish
            renderTasks.AppendSync();
            renderTasks.AppendFunction([this](TaskQueue&) {
                MessageFactory messages(viewData.sceneData->warningLevel, "Photon", viewData.sceneData->backendAddress,
                                        viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
                messages.Info("Preparation: photons finished %.1fs", std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - viewData.photonPreparationStart).count());
            });

        }
    }
    else if (viewData.GetSceneData()->photonSettings.photonsEnabled && viewData.GetSceneData()->photonSettings.Progressive())
        QueueProgressivePhotons(seed, maxRenderThreads);
    if (shootPhotons && !reusePhotons)
        renderTasks.AppendFunction([this, seed, maxRenderThreads](TaskQueue&) {
            BackendSceneData& scene = *viewData.GetSceneData();
            scene.shotPhotons.reset(new BackendSceneData::ShotPhotons{viewData.photonSets, seed, maxRenderThreads, scene.photonSettings, 1});
        });

    // do radiosity pretrace
    if(viewData.GetSceneData()->radiositySettings.radiosityEnabled && !skipPretrace)
    {
        // TODO load radiosity data (if applicable)?

        DBL maxWidthHeight  = DBL(max(viewData.GetWidth(), viewData.GetHeight()));
        DBL startSize       = maxWidthHeight * viewData.GetSceneData()->radiositySettings.pretraceStart;
        DBL endSize         = maxWidthHeight * viewData.GetSceneData()->radiositySettings.pretraceEnd;
        if (endSize < 1.0)
        {
            endSize = 1.0;
            // Warning("Radiosity pretrace end too low for selected resolution. Pretrace will be\n"
            //         "stopped early, corresponding to a value of %lf.\n"
            //         "To avoid this warning, increase pretrace_end.", endSize / maxWidthHeight);
        }
        int steps = (int)floor(log(startSize/endSize)/log(2.0) + (1.0 - EPSILON)) + 1;
        if (steps > RadiosityFunction::PRETRACE_MAX - RadiosityFunction::PRETRACE_FIRST - 1)
        {
            steps = RadiosityFunction::PRETRACE_MAX - RadiosityFunction::PRETRACE_FIRST - 1;
            startSize = endSize * pow(2.0, (double)steps);
            // Warning("Too many radiosity pretrace steps. Pretrace will be started late,\n"
            //         "corresponding to a value of %lf", startSize);
            //         "To avoid this warning, decrease pretrace_start or increase pretrace_end.", endSize / maxWidthHeight);
        }

        if (highReproducibility)
        {
            int nominalThreads = 1;
            int actualThreads;
            DBL stepSize = startSize;
            DBL actualSize;
            for(int step = RadiosityFunction::PRETRACE_FIRST; step < RadiosityFunction::PRETRACE_FIRST + steps; step ++)
            {
                actualThreads = min(nominalThreads, maxRenderThreads);
                actualSize = max(stepSize, endSize);

                // do render one pretrace step with current pretrace size
                for(int i = 0; i < actualThreads; i++)
                    viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new RadiosityTask(
                        &viewData, actualSize, actualSize, step, 1, nominalThreads, seed
                        ))));

                // wait for previous pretrace step to finish
                renderTasks.AppendSync();

                // reset block size counter and block skip list for next pretrace step
                renderTasks.AppendFunction(boost::bind(&View::SetNextRectangle, this, _1, blockskiplist, nextblock));

                // wait for block size counter and block skip list reset to finish
                renderTasks.AppendSync();

                stepSize *= 0.5;
                nominalThreads *= 2;
            }
        }
        else if (steps > 0)
        {
            // do render all pretrace steps
            for(int i = 0; i < maxRenderThreads; i++)
                viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new RadiosityTask(
                    &viewData, startSize, endSize, RadiosityFunction::PRETRACE_FIRST, steps, 0, seed
                    ))));

            // wait for pretrace to finish
            renderTasks.AppendSync();

            // reset block size counter and block skip list for main render
            renderTasks.AppendFunction(boost::bind(&View::SetNextRectangle, this, _1, blockskiplist, nextblock));

            // wait for block size counter and block skip list reset to finish
            renderTasks.AppendSync();
        }

        for (const shared_ptr<ScreenPretrace>& pass : ScreenPretraces(viewData, viewData.blockSize))
        {
            for (int i = 0; i < (highReproducibility ? 1 : maxRenderThreads); i++)
                viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new RadiosityTask(&viewData, pass, seed))));
            renderTasks.AppendSync();
        }

        // TODO store radiosity data (if applicable)?
    }

    if (progressive)
        QueueProgressiveRender(renderOptions, tracingmethod, jitterscale, aathreshold, aaconfidence, aadepth, aaGammaCurve,
                               highReproducibility, seed, maxRenderThreads, renderOptions.TryGetInt(kPOVAttrib_ProgressLevel, 0),
                               progressSkipList, aaBudget);
    // do render with mosaic preview
    else if(previewstartsize > 1)
    {
        // If the mosaic preview goes all the way down to single-pixel size and no anti-aliasing is required,
        // we don't need a dedicated final render pass.
        bool previewIsFinalPass = (previewendsize == 1) && (tracingmethod == 0);

        // do render with mosaic preview start size
        for(int i = 0; i < maxRenderThreads; i++)
            viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new TraceTask(
                &viewData, 0, jitterscale, aathreshold, aaconfidence, aadepth, aaGammaCurve,
                previewstartsize, false, previewIsFinalPass, highReproducibility, seed
                ))));

        for(unsigned int step = (previewstartsize >> 1); step >= previewendsize; step >>= 1)
        {
            // wait for previous mosaic preview step to finish
            renderTasks.AppendSync();

            // reset block size counter and block skip list
            renderTasks.AppendFunction(boost::bind(&View::SetNextRectangle, this, _1, blockskiplist, nextblock));

            // wait for block size counter and block skip list reset to finish
            renderTasks.AppendSync();

            // do render with current mosaic preview size
            for(int i = 0; i < maxRenderThreads; i++)
                viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new TraceTask(
                    &viewData, 0, jitterscale, aathreshold, aaconfidence, aadepth, aaGammaCurve,
                    step, true, previewIsFinalPass, highReproducibility, seed
                    ))));
        }

        if (!previewIsFinalPass)
        {
            // wait for previous mosaic preview step to finish
            renderTasks.AppendSync();

            // reset block size counter and block skip list
            renderTasks.AppendFunction(boost::bind(&View::SetNextRectangle, this, _1, blockskiplist, nextblock));

            // wait for block size counter and block skip list reset to finish
            renderTasks.AppendSync();

            for(int i = 0; i < maxRenderThreads; i++)
                viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new TraceTask(
                    &viewData, tracingmethod, jitterscale, aathreshold, aaconfidence, aadepth, aaGammaCurve,
                    0, false, true, highReproducibility, seed
                    ))));
        }
    }
    // do render without mosaic preview
    else
    {
        for(int i = 0; i < maxRenderThreads; i++)
            viewThreadData.push_back(dynamic_cast<ViewThreadData *>(renderTasks.AppendTask(new TraceTask(
                &viewData, tracingmethod, jitterscale, aathreshold, aaconfidence, aadepth, aaGammaCurve,
                0, false, true, highReproducibility, seed
                ))));
    }

    // wait for render to finish
    renderTasks.AppendSync();

    if (!radiosityStateFile.Empty())
        renderTasks.AppendFunction(boost::bind(&View::EndRadiosityStateFile, this, _1, radiosityStateFile));

    // send shutdown messages
    renderTasks.AppendFunction(boost::bind(&View::DispatchShutdownMessages, this, _1));

    // wait for shutdown messages to be sent
    renderTasks.AppendSync();

    // send statistics
    renderTasks.AppendFunction(boost::bind(&View::SendStatistics, this, _1));

    // send done message
    POVMS_Message doneMessage(kPOVObjectClass_ResultData, kPOVMsgClass_ViewOutput, kPOVMsgIdent_Done);
    doneMessage.SetInt(kPOVAttrib_ViewId, viewData.viewId);
    doneMessage.SetSourceAddress(viewData.sceneData->backendAddress);
    doneMessage.SetDestinationAddress(viewData.sceneData->frontendAddress);
    renderTasks.AppendMessage(doneMessage);
}

void View::StopRender()
{
    renderTasks.Stop();

    RenderBackend::SendViewFailedResult(viewData.viewId, kUserAbortErr, viewData.sceneData->frontendAddress);
}


void View::GetStatistics(POVMS_Object& renderStats)
{
    RenderStatistics    stats;

    for(vector<ViewThreadData *>::iterator i(viewThreadData.begin()); i != viewThreadData.end(); i++)
        stats += (*i)->Stats();

    if (viewData.GetSceneData()->photonSettings.Progressive() && viewData.GetSceneData()->photonSettings.photonsEnabled)
    {
        std::uint64_t contributing = 0, stored = 0;
        for (auto* worker : viewThreadData)
            contributing += worker->progressiveContributions;
        for (const auto& set : viewData.GetSceneData()->preparedSets)
            stored += set->progressiveSurface.photons.size() + set->progressiveMedia.photons.size();
        MessageFactory messages(viewData.sceneData->warningLevel, "Progressive photons", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        const ProgressivePhotonBudget budget(viewData.GetSceneData()->photonSettings.quality);
        messages.Info("Progressive photons: %u shooting batches (%llu samples/set), %llu deposits, k %u, cap %.3g x base radius, %llu contributions; preparation CPU %.3f s (maps %.3f s); photon map peak %zu bytes.",
                      budget.batches, static_cast<unsigned long long>(budget.EmittedSamples()),
                      static_cast<unsigned long long>(stored), budget.neighbours, ProgressivePhotonBudget::capScale,
                      static_cast<unsigned long long>(contributing), viewData.photonPrepareCPU / 1000.0,
                      viewData.photonMapCPU / 1000.0, viewData.photonPeakBytes);
        for (const auto& set : viewData.GetSceneData()->preparedSets)
        {
            std::ostringstream line;
            const LightSource* light = nullptr;
            for (const auto& target : set->progressiveFeedback)
            {
                if (target.light != light)
                    line << (light ? "; " : "") << (target.light->lightGroupLight ? "group light " : "light ") << target.light->index + 1 << ':';
                light = target.light;
                line << " target " << target.ordinal << " weight " << target.weight << " aimed " << target.aimed
                     << " deposits " << target.deposits;
            }
            if (light)
                messages.Info("Photon targets (set %u): %s.", unsigned(&set - &viewData.GetSceneData()->preparedSets[0]), line.str().c_str());
        }
    }

    double photonGathers = double(stats[Subsurface_Photon_Cloud_Gathers]) + double(stats[Subsurface_Photon_Sample_Gathers]);
    if (photonGathers > 0.0)
    {
        MessageFactory messages(viewData.sceneData->warningLevel, "Subsurface photons", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        double mean = double(stats[Subsurface_Photon_Radius_Sum]) / photonGathers;
        double variance = max(0.0, double(stats[Subsurface_Photon_Radius_Squared_Sum]) / photonGathers - Sqr(mean));
        messages.Info("Entry gathers: cloud %.0f, sampled %.0f; searches %.0f; deposits %.0f/%.0f accepted; boundaries %.0f computed, %.0f reused; "
                      "radius %.6g +/- %.6g.",
                      double(stats[Subsurface_Photon_Cloud_Gathers]), double(stats[Subsurface_Photon_Sample_Gathers]),
                      double(stats[Subsurface_Photon_Searches]),
                      double(stats[Subsurface_Photon_Accepted]), double(stats[Subsurface_Photon_Candidates]),
                      double(stats[Subsurface_Photon_Boundaries_Computed]), double(stats[Subsurface_Photon_Boundaries_Reused]), mean, sqrt(variance));
    }

    if (stats[Emitter_Own_Draws] > 0)
    {
        MessageFactory messages(viewData.sceneData->warningLevel, "Lighting", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        messages.Info("Volume light samples drawn by surfaces of the object holding the light: %.0f of %.0f emitter connections; "
                      "%.0f dropped behind a one-sided receiver, %.0f shadow rays (of %.0f emitter shadow calls), %.0f of them fully "
                      "blocked; %.3f thread-seconds.", double(stats[Emitter_Own_Draws]), double(stats[Emitter_Connections]),
                      double(stats[Emitter_Own_Behind]), double(stats[Emitter_Own_Shadow_Rays]), double(stats[Emitter_Shadow_Calls]),
                      double(stats[Emitter_Own_Shadow_Blocked]), double(stats[Emitter_Own_Nanoseconds]) * 1e-9);
    }

    if (viewData.sceneData->cacheBudget != nullptr)
    {
        MessageFactory messages(viewData.sceneData->warningLevel, "Caches", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        for (const std::string& line : viewData.sceneData->cacheBudget->Report())
            messages.Info("%s", line.c_str());
        if (!viewData.region.report.empty())
            messages.Info("%s", viewData.region.report.c_str());
        if (viewData.region.active && (viewData.region.uses > 0))
            messages.Info("Region schedule: footprint misses %llu of %llu cells used per tile in the scheduled levels (%.2f%%); "
                          "cells read back %.1f MiB before the schedule, %.1f MiB in the scheduled levels and after.",
                          (unsigned long long)viewData.region.misses, (unsigned long long)viewData.region.uses,
                          100.0 * double(viewData.region.misses) / double(viewData.region.uses), double(viewData.region.readAtPlan) / 1048576.0,
                          double(viewData.sceneData->cacheBudget->Account("subsurface clouds", false).spillReadBytes.load() - viewData.region.readAtPlan) / 1048576.0);
    }
    else if (!viewData.region.report.empty())
    {
        MessageFactory messages(viewData.sceneData->warningLevel, "Caches", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        messages.Info("%s", viewData.region.report.c_str());
    }

    if ((stats[Subsurface_Cloud_Attempts] > 0) || (stats[Subsurface_Cloud_Estimated] > 0))
    {
        MessageFactory messages(viewData.sceneData->warningLevel, "Subsurface", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        messages.Info("Method 2 irradiance: %.0f emitter draws.", double(stats[Subsurface_Cloud_Emitter_Draws]));
        double attempts = double(stats[Subsurface_Cloud_Attempts]), served = double(stats[Subsurface_Cloud_Served]);
        messages.Info("Method 2 point cloud: %.0f shading points tried, %.0f served (%.0f in the radiosity pretrace), %.0f left without "
                      "subsurface light; discs bending %.0f, with points unfolded across creases %.0f; near field drawn at %.0f, with %.0f "
                      "shadow rays; lit as the exit point with no points near %.0f, with none facing in the disc %.0f; gathers with larger "
                      "cells %.0f; crossings dropped as inside on both sides %.0f, outside on both %.0f, closer than the probes %.0f, "
                      "on open sheets %.0f; %.0f shading points below their minimum_influence lit as their exit point, without the cloud.",
                      attempts, served, double(stats[Subsurface_Cloud_Pretrace]), double(stats[Subsurface_Cloud_Unserved]),
                      double(stats[Subsurface_Cloud_Bent]), double(stats[Subsurface_Cloud_Hidden]), double(stats[Subsurface_Cloud_Near_Field]),
                      double(stats[Subsurface_Cloud_Near_Rays]), double(stats[Subsurface_Cloud_Alone]), double(stats[Subsurface_Cloud_Empty_Disc]),
                      double(stats[Subsurface_Cloud_Lifted]), double(stats[Subsurface_Cloud_Dropped_Inside]),
                      double(stats[Subsurface_Cloud_Dropped_Outside]), double(stats[Subsurface_Cloud_Dropped_Thin]),
                      double(stats[Subsurface_Cloud_Dropped_Sheet]), double(stats[Subsurface_Cloud_Estimated]));
        if (stats[Subsurface_Cloud_Internal_Read] + stats[Subsurface_Cloud_Internal_Estimate_Read] + stats[Subsurface_Cloud_Internal_Nearest] +
            stats[Subsurface_Cloud_Internal_Unserved] + stats[Subsurface_Cloud_Internal_Walked] > 0)
            messages.Info("Method 2 buried lights: %.0f shading points read their light from the cloud's points about them, %.0f of "
                          "them below their minimum_influence; %.0f took the nearest point of their class, none lying within the "
                          "gather; %.0f were left unserved; %.0f walked their own paths at render time.",
                          double(stats[Subsurface_Cloud_Internal_Read] + stats[Subsurface_Cloud_Internal_Estimate_Read]),
                          double(stats[Subsurface_Cloud_Internal_Estimate_Read]), double(stats[Subsurface_Cloud_Internal_Nearest]),
                          double(stats[Subsurface_Cloud_Internal_Unserved]), double(stats[Subsurface_Cloud_Internal_Walked]));
        if (stats[Subsurface_Discard_Single_Calls] + stats[Subsurface_Discard_Exit_Calls] + stats[Subsurface_Discard_Estimate_Calls] > 0)
            messages.Info("Method 2 light draws tested for lying inside the material at render time: single scattering %.0f (%.0f "
                          "discarded), exit irradiance %.0f (%.0f), minimum_influence estimate %.0f (%.0f); %.3f thread-seconds.",
                          double(stats[Subsurface_Discard_Single_Calls]), double(stats[Subsurface_Discard_Single]),
                          double(stats[Subsurface_Discard_Exit_Calls]), double(stats[Subsurface_Discard_Exit]),
                          double(stats[Subsurface_Discard_Estimate_Calls]), double(stats[Subsurface_Discard_Estimate]),
                          double(stats[Subsurface_Discard_Nanoseconds]) * 1e-9);
        if (stats[Subsurface_Cloud_Light_Nanoseconds] > 0)
            messages.Info("Method 2 cloud lighting: %.3f thread-seconds lighting cloud points; %.3f of them on %.0f points' buried "
                          "lights, %.0f paths (one per sample and colour channel) connecting at %.0f collisions.",
                          double(stats[Subsurface_Cloud_Light_Nanoseconds]) * 1e-9, double(stats[Subsurface_Cloud_Internal_Nanoseconds]) * 1e-9,
                          double(stats[Subsurface_Cloud_Internal_Points]), double(stats[Subsurface_Cloud_Internal_Paths]),
                          double(stats[Subsurface_Cloud_Internal_Collisions]));
        if (stats[Subsurface_Cloud_Serial_Nanoseconds] + stats[Subsurface_Cloud_Wait_Nanoseconds] > 0)
            messages.Info("Method 2 cloud cells: %.3f thread-seconds building cells outside their shared jobs (taking points, the "
                          "hierarchy), %.3f waiting on cells being built with none of their jobs left to take.",
                          double(stats[Subsurface_Cloud_Serial_Nanoseconds]) * 1e-9, double(stats[Subsurface_Cloud_Wait_Nanoseconds]) * 1e-9);
        if (viewData.subsurfaceCache)
        {
            SubsurfaceCloudStatistics cloud = viewData.subsurfaceCache->Statistics();
            const char *held = (viewData.sceneData->subsurfaceMemory >= 1.0) ? "against the cap" : "held";
            messages.Info("Method 2 point cloud: %.1f MB %s (%.1f MB of it surface maps), peak %.1f MB with rows being cast; %.0f cells, %.0f "
                          "points built, %.0f read; cells and points whose step the pixel set %.0f, %.0f, the diffusion %.0f, %.0f, the "
                          "object's size %.0f, %.0f, the finest floor %.0f, %.0f, the object's domain_cells on the surface map %.0f, %.0f; digest %016llx.",
                          cloud.chargedBytes / 1048576.0, held, cloud.mapBytes / 1048576.0, cloud.peakBytes / 1048576.0, cloud.cells, cloud.points, cloud.read,
                          cloud.termCells[kStepPixel], cloud.termPoints[kStepPixel], cloud.termCells[kStepDiffusion],
                          cloud.termPoints[kStepDiffusion], cloud.termCells[kStepObject], cloud.termPoints[kStepObject],
                          cloud.termCells[kStepFinest], cloud.termPoints[kStepFinest], cloud.termCells[kStepMap], cloud.termPoints[kStepMap],
                          (unsigned long long)cloud.digest);
            if (viewData.subsurfaceCache->View() > 1)
                messages.Info("Method 2 point cloud shared by this scene's views: %.0f of the %.0f cells this view used were built for an "
                              "earlier one; the memory above is theirs together.", cloud.reused, cloud.cells);
            if (viewData.sceneData->surfaceMaps)
            {
                std::size_t mapCells, traced, found, maps;
                std::uint64_t digest;
                surface_map::Levels levels;
                surface_map::Totals(*viewData.sceneData->surfaceMaps, mapCells, traced, found, digest, &levels, &maps);
                messages.Info("Surface maps: %zu maps, %zu chunks built, %zu lines traced, %zu points found; digest %016llx; chunks/lines "
                              "by level%s.", maps, mapCells, traced, found, (unsigned long long)digest, surface_map::LevelsText(levels).c_str());
                auto per = [](double bytes, double count) { return (count > 0.0) ? bytes / count : 0.0; };
                messages.Info("Method 2 bytes a point: %.4g MB held over %.0f cloud points built is %.0f B a point (%.0f B without the "
                              "surface maps); %.4g MB of surface maps over %zu map points found is %.0f B a point.",
                              cloud.chargedBytes / 1048576.0, cloud.points, per(cloud.chargedBytes, cloud.points),
                              per(cloud.chargedBytes - cloud.mapBytes, cloud.points), cloud.mapBytes / 1048576.0, found,
                              per(cloud.mapBytes, double(found)));
            }
            messages.Info("Method 2 tables: %.0f boundaries and %.0f layer tables built, %.0f dropped for the %g MB cap, peak %.2f MB alive.",
                          cloud.boundaries, cloud.layers, cloud.evicted, kSubsurfaceTablesMB, cloud.tablesPeakBytes / 1048576.0);
            for (const auto& object : viewData.subsurfaceCache->Budgets())
                messages.Info("Method 2 on the %s: area %.4g, domain_cells %.0f, points %.4g apart (surface map level %d).",
                              object.description.c_str(), object.area, object.budget, object.spacing, object.level);
            for (const auto& object : viewData.subsurfaceCache->Unserved())
                if (object.reason == kUnservedFarPoints)
                    messages.Warning(kWarningGeneral, "Subsurface method 2 found no surface map point beyond one point's area of %.0f "
                                     "shading points of the %s; each was lit as its exit point.", double(object.count), object.description.c_str());
                else
                    messages.Warning(kWarningGeneral, "Subsurface method 2 left %.0f shading points of the %s without diffuse subsurface light, "
                                     "as %s.", double(object.count), object.description.c_str(), SubsurfaceUnservedText(object.reason));
        }
    }

    if (stats[Subsurface_Cloud_Depth_Floor] > 0)
    {
        MessageFactory messages(viewData.sceneData->warningLevel, "Subsurface", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        messages.Warning(kWarningGeneral, "%.0f subsurface point cloud cells could not set their points three depths z_r apart, as "
                         "a cell's finest step is a 1024th of its side; where their points lie over four times the larger of z_r and a "
                         "pixel apart, shadow and surface edges are drawn near each exit point instead. A diffusion this long against its "
                         "depth may also need a larger memory cap.",
                         double(stats[Subsurface_Cloud_Depth_Floor]));
    }

    if (stats[Subsurface_Thin_Walls] > 0)
    {
        MessageFactory messages(viewData.sceneData->warningLevel, "Subsurface", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        messages.Warning(kWarningGeneral, "The subsurface volume_sampling depth is larger than the object's wall at %.0f of %.0f sampled walls; "
                         "lower the depth, or leave it out to use half the translucency.",
                         double(stats[Subsurface_Thin_Walls]), double(stats[Subsurface_Walls]));
    }

    // object intersection stats
    POVMS_List isectStats;

    for (size_t index = 0; intersection_stats[index].infotext != nullptr; index++)
    {
        POVMS_Object isectStat(kPOVObjectClass_IsectStat);

        isectStat.SetString(kPOVAttrib_ObjectName, intersection_stats[index].infotext);
        isectStat.SetInt(kPOVAttrib_ObjectID, intersection_stats[index].povms_id);
        isectStat.SetLong(kPOVAttrib_ISectsTests, stats[intersection_stats[index].stat_test_id]);
        isectStat.SetLong(kPOVAttrib_ISectsSucceeded, stats[intersection_stats[index].stat_suc_id]);

        isectStats.Append(isectStat);
    }

    renderStats.Set(kPOVAttrib_ObjectIStats, isectStats);

    // general stats
    renderStats.SetInt(kPOVAttrib_Height, viewData.GetHeight());
    renderStats.SetInt(kPOVAttrib_Width, viewData.GetWidth());

    // basic tracing stats
    renderStats.SetLong(kPOVAttrib_Pixels, stats[Number_Of_Pixels]);
    renderStats.SetLong(kPOVAttrib_PixelSamples, stats[Number_Of_Samples]);
    renderStats.SetLong(kPOVAttrib_PixelsSupersampled, stats[Number_Of_Pixels_Supersampled]);
    renderStats.SetLong(kPOVAttrib_Rays, stats[Number_Of_Rays]);
    renderStats.SetLong(kPOVAttrib_RaysSaved, stats[ADC_Saves]);

    // detailed tracing stats
    renderStats.SetLong(kPOVAttrib_ShadowTest, stats[Shadow_Ray_Tests]);
    renderStats.SetLong(kPOVAttrib_ShadowTestSuc, stats[Shadow_Rays_Succeeded]);
    renderStats.SetLong(kPOVAttrib_ShadowCacheHits, stats[Shadow_Cache_Hits]);
    renderStats.SetLong(kPOVAttrib_ShadowWalks, stats[Shadow_Walks]);
    renderStats.SetLong(kPOVAttrib_ShadowCrossings, stats[Shadow_Crossings]);
    renderStats.SetLong(kPOVAttrib_MediaSamples, stats[Media_Samples]);
    renderStats.SetLong(kPOVAttrib_MediaIntervals, stats[Media_Intervals]);
    renderStats.SetLong(kPOVAttrib_MediaScatterLegs, stats[Media_Scatter_Legs]);
    renderStats.SetLong(kPOVAttrib_MediaScatterDomains, stats[Media_Scatter_Domains]);
    renderStats.SetLong(kPOVAttrib_MediaScatterCells, stats[Media_Scatter_Cells]);
    renderStats.SetLong(kPOVAttrib_MediaScatterPairs, stats[Media_Scatter_Pairs]);
    renderStats.SetLong(kPOVAttrib_MediaScatterMaxCells, stats[Media_Scatter_Max_Cells]);
    renderStats.SetLong(kPOVAttrib_MediaScatterPeakBytes, stats[Media_Scatter_Peak_Bytes]);
    renderStats.SetLong(kPOVAttrib_EmitterConnections, stats[Emitter_Connections]);
    renderStats.SetLong(kPOVAttrib_EmitterSurfaceDraws, stats[Emitter_Surface_Draws]);
    renderStats.SetLong(kPOVAttrib_EmitterMediaFixedDraws, stats[Emitter_Media_Fixed_Draws]);
    renderStats.SetLong(kPOVAttrib_EmitterMediaClassicDraws, stats[Emitter_Media_Classic_Draws]);
    renderStats.SetLong(kPOVAttrib_EmitterShadowCalls, stats[Emitter_Shadow_Calls]);
    renderStats.SetLong(kPOVAttrib_EmitterShadowInput, stats[Emitter_Shadow_Input]);
    renderStats.SetLong(kPOVAttrib_EmitterPhotonInput, stats[Emitter_Photon_Input]);
    renderStats.SetLong(kPOVAttrib_MediaFixedCalls, stats[Media_Fixed_Calls]);
    renderStats.SetLong(kPOVAttrib_MediaClassicCalls, stats[Media_Classic_Calls]);
    renderStats.SetLong(kPOVAttrib_MediaModifierFallbackCalls, stats[Media_Modifier_Fallback_Calls]);
    renderStats.SetLong(kPOVAttrib_MediaFixedCoefficients, stats[Media_Fixed_Coefficients]);
    renderStats.SetLong(kPOVAttrib_MediaClassicCoefficients, stats[Media_Classic_Coefficients]);
    renderStats.SetLong(kPOVAttrib_MediaShadowCoefficients, stats[Media_Shadow_Coefficients]);
    renderStats.SetLong(kPOVAttrib_MediaPhotonCoefficients, stats[Media_Photon_Coefficients]);
    renderStats.SetLong(kPOVAttrib_MediaOrdinaryLightDraws, stats[Media_Ordinary_Light_Draws]);
    renderStats.SetLong(kPOVAttrib_MediaShadowLightingCalls, stats[Media_Shadow_Lighting_Calls]);
    renderStats.SetLong(kPOVAttrib_MediaZeroScatterEmitterDraws, stats[Media_Zero_Scatter_Emitter_Draws]);
    renderStats.SetLong(kPOVAttrib_SubsurfaceSingleEmitterDraws, stats[Subsurface_Single_Emitter_Draws]);
    renderStats.SetLong(kPOVAttrib_SubsurfaceSingleSideRejects, stats[Subsurface_Single_Emitter_Side_Rejects]);
    renderStats.SetLong(kPOVAttrib_MediaPrepared4Queries, stats[Media_Prepared4_Queries]);
    renderStats.SetLong(kPOVAttrib_MediaLegacy3Queries, stats[Media_Legacy3_Queries]);
    renderStats.SetLong(kPOVAttrib_MediaForbidden4Procedural, stats[Media_Forbidden4_Procedural]);
    renderStats.SetLong(kPOVAttrib_MediaForbidden4Integration, stats[Media_Forbidden4_Integration]);
    renderStats.SetLong(kPOVAttrib_MediaAnalyticInfiniteIntervals, stats[Media_Analytic_Infinite_Intervals]);
    renderStats.SetLong(kPOVAttrib_CurvedRays, stats[Curved_Rays]);
    renderStats.SetLong(kPOVAttrib_RefractionSteps, stats[Refraction_Steps]);
    renderStats.SetLong(kPOVAttrib_ReflectedRays, stats[Reflected_Rays_Traced]);
    renderStats.SetLong(kPOVAttrib_InnerReflectedRays, stats[Internal_Reflected_Rays_Traced]);
    renderStats.SetLong(kPOVAttrib_RefractedRays, stats[Refracted_Rays_Traced]);
    renderStats.SetLong(kPOVAttrib_TransmittedRays, stats[Transmitted_Rays_Traced]);

    // other tracing-related stats
    renderStats.SetLong(kPOVAttrib_IsoFindRoot, stats[Ray_IsoSurface_Find_Root]);
    renderStats.SetLong(kPOVAttrib_FunctionVMCalls, stats[Ray_Function_VM_Calls]);
    renderStats.SetLong(kPOVAttrib_FunctionVMInstrEst, stats[Ray_Function_VM_Instruction_Est]);
    renderStats.SetLong(kPOVAttrib_SkeinNewtonIterations, stats[Skein_Newton_Iterations]);
    renderStats.SetLong(kPOVAttrib_SkeinEvaluations, stats[Skein_Surface_Evaluations]);
    renderStats.SetLong(kPOVAttrib_SkeinUnresolved, stats[Skein_Unresolved_Patches]);
    renderStats.SetLong(kPOVAttrib_PolynomTest, stats[Polynomials_Tested]);
    renderStats.SetLong(kPOVAttrib_RootsEliminated, stats[Roots_Eliminated]);
    renderStats.SetLong(kPOVAttrib_CallsToNoise, stats[Calls_To_Noise]);
    renderStats.SetLong(kPOVAttrib_CallsToDNoise, stats[Calls_To_DNoise]);

    renderStats.SetLong(kPOVAttrib_CrackleCacheTest, stats[CrackleCache_Tests]);
    renderStats.SetLong(kPOVAttrib_CrackleCacheTestSuc, stats[CrackleCache_Tests_Succeeded]);

    POV_LONG current;
    POV_ULONG allocs(0), frees(0), peak(0), smallest(0), largest(0);
    POV_MEM_STATS_RENDER_END();
    if (POV_GLOBAL_MEM_STATS(allocs, frees, current, peak, smallest, largest))
    {
        if (allocs)
            renderStats.SetLong(kPOVAttrib_CallsToAlloc, allocs);
        if (frees)
            renderStats.SetLong(kPOVAttrib_CallsToFree, frees);
        if (peak)
            renderStats.SetLong(kPOVAttrib_PeakMemoryUsage, peak);
        if (smallest)
            renderStats.SetLong(kPOVAttrib_MinAlloc, smallest);
        if (largest)
            renderStats.SetLong(kPOVAttrib_MaxAlloc, largest);
    }

    renderStats.SetInt(kPOVAttrib_TraceLevel, viewData.highestTraceLevel);
    renderStats.SetInt(kPOVAttrib_MaxTraceLevel, viewData.sceneData->parsedMaxTraceLevel);

    renderStats.SetLong(kPOVAttrib_RadGatherCount, stats[Radiosity_GatherCount]);
    renderStats.SetLong(kPOVAttrib_RadUnsavedCount, stats[Radiosity_UnsavedCount]);
    renderStats.SetLong(kPOVAttrib_RadReuseCount, stats[Radiosity_ReuseCount]);
    renderStats.SetLong(kPOVAttrib_RadRayCount, stats[Radiosity_RayCount]);
    renderStats.SetLong(kPOVAttrib_RadTopLevelGatherCount, stats[Radiosity_TopLevel_GatherCount]);
    renderStats.SetLong(kPOVAttrib_RadTopLevelReuseCount, stats[Radiosity_TopLevel_ReuseCount]);
    renderStats.SetLong(kPOVAttrib_RadTopLevelRayCount, stats[Radiosity_TopLevel_RayCount]);
    renderStats.SetLong(kPOVAttrib_RadFinalGatherCount, stats[Radiosity_Final_GatherCount]);
    renderStats.SetLong(kPOVAttrib_RadFinalReuseCount, stats[Radiosity_Final_ReuseCount]);
    renderStats.SetLong(kPOVAttrib_RadFinalRayCount, stats[Radiosity_Final_RayCount]);
    renderStats.SetLong(kPOVAttrib_RadOctreeNodes, stats[Radiosity_OctreeNodes]);
    renderStats.SetLong(kPOVAttrib_RadOctreeLookups, stats[Radiosity_OctreeLookups]);
    renderStats.SetLong(kPOVAttrib_RadOctreeAccepts0, stats[Radiosity_OctreeAccepts0]);
    renderStats.SetLong(kPOVAttrib_RadOctreeAccepts1, stats[Radiosity_OctreeAccepts1]);
    renderStats.SetLong(kPOVAttrib_RadOctreeAccepts2, stats[Radiosity_OctreeAccepts2]);
    renderStats.SetLong(kPOVAttrib_RadOctreeAccepts3, stats[Radiosity_OctreeAccepts3]);
    renderStats.SetLong(kPOVAttrib_RadOctreeAccepts4, stats[Radiosity_OctreeAccepts4]);
    renderStats.SetLong(kPOVAttrib_RadOctreeAccepts5, stats[Radiosity_OctreeAccepts5]);

    for (int recursion = 0; recursion < 5; recursion ++)
    {
        long id;
        long queryCount = stats[IntStatsIndex(Radiosity_QueryCount_R0 + recursion)];
        id = kPOVAttrib_RadQueryCountR0 + recursion;
        renderStats.SetLong(id, queryCount);
        for(int pass = 1; pass <= 5; pass ++)
        {
            id = kPOVAttrib_RadSamplesP1R0 + (pass-1)*256 + recursion;
            renderStats.SetLong(id, stats[IntStatsIndex(Radiosity_SamplesTaken_PTS1_R0 + (pass-1)*5 + recursion)]);
        }
        id = kPOVAttrib_RadSamplesFR0 + recursion;
        renderStats.SetLong(id, stats[IntStatsIndex(Radiosity_SamplesTaken_Final_R0 + recursion)]);
        id = kPOVAttrib_RadWeightR0 + recursion;
        if (queryCount > 0)
            renderStats.SetFloat(id, stats[FPStatsIndex(Radiosity_Weight_R0 + recursion)] / (double)queryCount);
        else
            renderStats.SetFloat(id, 0.0);
    }

    // photon stats // TODO FIXME - move to photon pass? [trf]
    renderStats.SetLong(kPOVAttrib_PhotonsShot, stats[Number_Of_Photons_Shot]);
    renderStats.SetLong(kPOVAttrib_PhotonsStored, stats[Number_Of_Photons_Stored]);
    renderStats.SetLong(kPOVAttrib_GlobalPhotonsStored, stats[Number_Of_Global_Photons_Stored]);
    renderStats.SetLong(kPOVAttrib_MediaPhotonsStored, stats[Number_Of_Media_Photons_Stored]);
    renderStats.SetLong(kPOVAttrib_PhotonsPriQInsert, stats[Priority_Queue_Add]);
    renderStats.SetLong(kPOVAttrib_PhotonsPriQRemove, stats[Priority_Queue_Remove]);
    renderStats.SetLong(kPOVAttrib_GatherPerformedCnt, stats[Gather_Performed_Count]);
    renderStats.SetLong(kPOVAttrib_GatherExpandedCnt, stats[Gather_Expanded_Count]);

    struct TimeData final
    {
        POV_LONG cpuTime;
        POV_LONG realTime;
        size_t samples;

        TimeData() : cpuTime(0), realTime(0), samples(0) { }
    };

    TimeData timeData[TraceThreadData::kMaxTimeType];
    timeData[TraceThreadData::kPhotonTime].cpuTime = viewData.photonPrepareCPU;

    for(vector<ViewThreadData *>::iterator i(viewThreadData.begin()); i != viewThreadData.end(); i++)
    {
        timeData[(*i)->timeType].realTime = max(timeData[(*i)->timeType].realTime, (*i)->realTime);
        timeData[(*i)->timeType].cpuTime += (*i)->cpuTime;
        timeData[(*i)->timeType].samples++;
    }
    if (viewData.GetSceneData()->photonSettings.Progressive())
        timeData[TraceThreadData::kPhotonTime].samples = viewData.photonThreads;
    if (passCount > 0)
    {
        // progressive passes run one after another: their trace time is the span from the first to the last
        timeData[TraceThreadData::kRenderTime].realTime =
            std::chrono::duration_cast<std::chrono::milliseconds>(lastPassEnd - firstPassStart).count();
        timeData[TraceThreadData::kRenderTime].samples = size_t(passThreads);
    }

    for(size_t i = TraceThreadData::kUnknownTime; i < TraceThreadData::kMaxTimeType; i++)
    {
        if(timeData[i].samples > 0)
        {
            POVMS_Object elapsedTime(kPOVObjectClass_ElapsedTime);

            elapsedTime.SetLong(kPOVAttrib_RealTime, timeData[i].realTime);
            elapsedTime.SetLong(kPOVAttrib_CPUTime, timeData[i].cpuTime);
            elapsedTime.SetInt(kPOVAttrib_TimeSamples, (int) timeData[i].samples);

            switch(i)
            {
                case TraceThreadData::kPhotonTime:
                    renderStats.Set(kPOVAttrib_PhotonTime, elapsedTime);
                    break;
                case TraceThreadData::kRadiosityTime:
                    renderStats.Set(kPOVAttrib_RadiosityTime, elapsedTime);
                    break;
                case TraceThreadData::kRenderTime:
                    renderStats.Set(kPOVAttrib_TraceTime, elapsedTime);
                    break;
            }
        }
    }
}

void View::PauseRender()
{
    renderTasks.Pause();
}

void View::ResumeRender()
{
    renderTasks.Resume();
}

bool View::IsRendering()
{
    return renderTasks.IsRunning();
}

bool View::IsPaused()
{
    return renderTasks.IsPaused();
}

bool View::Failed()
{
    return renderTasks.Failed();
}

void View::DispatchShutdownMessages(TaskQueue&)
{
    MessageFactory messageFactory(viewData.GetSceneData()->warningLevel, "Shutdown",
                                  viewData.sceneData->backendAddress, viewData.sceneData->frontendAddress,
                                  viewData.sceneData->sceneId, viewData.viewId);

    for (vector<ObjectPtr>::iterator it = viewData.sceneData->objects.begin(); it != viewData.sceneData->objects.end(); it++)
        (*it)->DispatchShutdownMessages(messageFactory);
}

void View::SendStatistics(TaskQueue&)
{
    if (passCount > 0)
        MessageFactory(viewData.sceneData->warningLevel, "Render", viewData.sceneData->backendAddress, viewData.sceneData->frontendAddress,
                       viewData.sceneData->sceneId, viewData.viewId)
            .Info("Passes: %lu, %.1fs, %.1f of %d working, tails %.1fs, gaps %.1fs", (unsigned long)passCount,
                  passWall, (passWall > 0.0) ? passBusy / passWall : 0.0, passThreads, passTail, passSerial);

    POVMS_Message renderStats(kPOVObjectClass_RenderStatistics, kPOVMsgClass_ViewOutput, kPOVMsgIdent_RenderStatistics);

    GetStatistics(renderStats);

    renderStats.SetInt(kPOVAttrib_ViewId, viewData.viewId);
    renderStats.SetSourceAddress(viewData.sceneData->backendAddress);
    renderStats.SetDestinationAddress(viewData.sceneData->frontendAddress);

    POVMS_SendMessage(renderStats);

    for(vector<ViewThreadData *>::iterator i(viewThreadData.begin()); i != viewThreadData.end(); i++)
        delete (*i);
    viewThreadData.clear();
}

void View::SetNextRectangle(TaskQueue&, shared_ptr<ViewData::BlockIdSet> bsl, unsigned int fs)
{
    viewData.SetNextRectangle(*bsl, fs);
}

void View::QueueProgressivePhotons(size_t seed, int threads)
{
    const ProgressivePhotonBudget budget(viewData.GetSceneData()->photonSettings.quality);
    if (ProgressivePhotonEnvironmentCeiling() < 0.0)
        throw POV_EXCEPTION(kParamErr, "POV_PHOTON_MEMORY must be a number of gigabytes greater than zero.");
    progressivePhotonCeiling = ProgressivePhotonMemoryCeiling(*viewData.GetSceneData());
    const double sceneBytes = viewData.GetSceneData()->photonSettings.memory * 1.0e9;
    if (sceneBytes > 0.0 && std::fabs(progressivePhotonCeiling.bytes - sceneBytes) > 1.0e-6 * sceneBytes)
        MessageFactory(viewData.sceneData->warningLevel, "Progressive photons", viewData.sceneData->backendAddress,
                       viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId)
            .Info("Photon memory ceiling %g GB (%s) overrides the scene's photon_memory %g GB.",
                  progressivePhotonCeiling.bytes / 1.0e9, progressivePhotonCeiling.rule, sceneBytes / 1.0e9);
    viewData.photonPrepareCPU = 0;
    viewData.photonMapCPU = 0;
    viewData.photonPeakBytes = 0;
    viewData.photonThreads = std::min(unsigned(ProgressivePhotonBudget::shards), unsigned(std::max(1, threads)));
    progressivePhotonSeed = seed;
    for (auto& set : viewData.GetSceneData()->preparedSets)
    {
        set->progressiveSurface = ProgressivePhotonMap();
        set->progressiveMedia = ProgressiveVolumePhotonMap();
        set->progressiveFeedback.clear();
    }
    const ScenePhotonSettings& settings = viewData.GetSceneData()->photonSettings;
    if (settings.loadFile && !settings.fileName.empty())
    {
        std::uint64_t savedSeed = seed;
        const std::string error = LoadProgressivePhotons(*viewData.GetSceneData(), progressivePhotonCeiling, savedSeed);
        if (!error.empty())
            throw POV_EXCEPTION(kParamErr, error);
        MessageFactory messages(viewData.sceneData->warningLevel, "Progressive photons", viewData.sceneData->backendAddress,
                                viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
        if (savedSeed != seed)
            messages.Warning(kWarningGeneral, "The photon file '%s' was shot with seed %llu, this render uses seed %llu; "
                             "its photons are reused unchanged.", settings.fileName.c_str(),
                             static_cast<unsigned long long>(savedSeed), static_cast<unsigned long long>(seed));
        renderTasks.AppendFunction([this, budget](TaskQueue& queue) {
            Timer timer;
            if (BuildProgressivePhotonMaps(queue, budget.neighbours, 0))
                viewData.photonMapCPU = viewData.photonPrepareCPU = timer.ElapsedThreadCPUTime();
        });
        renderTasks.AppendSync();
        return;
    }
    auto* photonTotal = new ViewThreadData(&viewData, seed);
    photonTotal->timeType = TraceThreadData::kPhotonTime;
    photonTotal->cpuTime = photonTotal->realTime = 0;
    viewThreadData.push_back(photonTotal);
    auto controller = std::make_shared<Timer>();
    renderTasks.AppendFunction([controller](TaskQueue&) { controller->Reset(); });
    renderTasks.AppendFunction([this](TaskQueue&) { PrepareProgressiveAiming(*viewData.GetSceneData(), viewData.photonSets); });
    for (unsigned int pass = 0; pass < budget.batches; ++pass)
    {
        auto shooters = std::make_shared<std::vector<ViewThreadData*>>();
        auto collect = [this, shooters](ThreadData* thread) {
            auto* data = static_cast<ViewThreadData*>(thread);
            viewThreadData.push_back(data);
            shooters->push_back(data);
        };
        const unsigned int workers = viewData.photonThreads;
        for (unsigned int shard = 0; shard < workers; ++shard)
            renderTasks.AppendDeferredTask([this, seed, pass, shard, workers]() -> Task* {
                return new PhotonShootingTask(&viewData, nullptr, seed, pass, shard, workers);
            }, collect);
        renderTasks.AppendSync();
        renderTasks.AppendFunction(boost::bind(&View::PreparePhotonBatch, this, _1, shooters, pass, budget.batches, budget.neighbours));
        renderTasks.AppendFunction(boost::bind(&View::ReleaseProgressiveData, this, _1, shooters, photonTotal));
    }
    renderTasks.AppendFunction([this, controller](TaskQueue&) { viewData.photonPrepareCPU = controller->ElapsedThreadCPUTime(); });
    renderTasks.AppendSync();
}

void View::PreparePhotonBatch(TaskQueue& queue, std::shared_ptr<std::vector<ViewThreadData*>> shooters, unsigned int pass,
                                    unsigned int batches, unsigned int neighbours)
try
{
    Timer timer;
    size_t bytes = 0;
    for (auto* shooter : *shooters)
    {
        for (const auto& observation : shooter->progressiveFeedback)
        {
            auto& feedback = viewData.GetSceneData()->GetPreparedSet(observation.set).progressiveFeedback;
            auto previous = std::find_if(feedback.begin(), feedback.end(), [&](const ProgressivePhotonFeedback& entry) {
                return entry.light == observation.light && entry.target == observation.target;
            });
            if (previous == feedback.end())
                feedback.push_back(observation);
            else
            {
                previous->aimed += observation.aimed;
                previous->deposits += observation.deposits;
            }
        }
        bytes += shooter->progressiveSurface.capacity() * sizeof(ProgressivePhoton) +
                 shooter->progressiveMedia.capacity() * sizeof(ProgressiveVolumePhoton);
    }
    const double share = 1.0 / double(batches);
    for (unsigned int shard = 0; shard < ProgressivePhotonBudget::shards; ++shard)
        for (auto* shooter : *shooters)
            for (const auto& batch : shooter->progressiveBatches)
            {
                if (batch.shard != shard)
                    continue;
                for (size_t i = batch.surfaceBegin; i < batch.surfaceEnd; ++i)
                {
                    const auto& photon = shooter->progressiveSurface[i];
                    viewData.GetSceneData()->GetPreparedSet(photon.set).progressiveSurface.Add(photon, photon.object, share);
                }
                for (size_t i = batch.mediaBegin; i < batch.mediaEnd; ++i)
                {
                    const auto& photon = shooter->progressiveMedia[i];
                    auto& photons = viewData.GetSceneData()->GetPreparedSet(photon.set).progressiveMedia.photons;
                    photons.push_back(photon);
                    photons.back().flux *= share;
                }
            }
    const size_t transient = bytes;
    for (auto* shooter : *shooters)
    {
        std::vector<ProgressivePhoton>().swap(shooter->progressiveSurface);
        std::vector<ProgressiveVolumePhoton>().swap(shooter->progressiveMedia);
    }
    {
        // each batch projects the final maps from the deposits per batch so far, against the budget read at the first
        constexpr size_t segmentBytes = sizeof(ProgressiveVolumePhoton) + sizeof(ProgressiveVolumePhotonMap::Bounds);
        const double scale = ProgressivePhotonBudget::memoryMargin * batches / double(pass + 1);
        double mapBytes = 0.0;
        size_t deposits = 0, segments = 0;
        for (const auto& set : viewData.GetSceneData()->preparedSets)
        {
            deposits += set->progressiveSurface.photons.size();
            segments += set->progressiveMedia.photons.size();
            mapBytes += double(set->progressiveSurface.photons.size() * sizeof(MappedPhoton) + set->progressiveMedia.photons.size() * segmentBytes);
        }
        const double projected = ProgressivePhotonBudget::ProjectedBytes(double(transient), mapBytes, pass, batches);
        deposits /= pass + 1;
        segments /= pass + 1;
        if (pass == 0)
            progressivePhotonMemory = ProgressivePhotonMemoryBudget(progressivePhotonCeiling);
        const double budget = progressivePhotonMemory;
        if (projected > budget)
        {
            for (auto& set : viewData.GetSceneData()->preparedSets)
            {
                set->progressiveSurface = ProgressivePhotonMap();
                set->progressiveMedia = ProgressiveVolumePhotonMap();
            }
            MessageFactory messages(viewData.sceneData->warningLevel, "Progressive photons", viewData.sceneData->backendAddress,
                                    viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
            messages.PossibleError("Photon quality %g would need about %.2f GB for photons (%zu deposits and %zu media segments per batch, "
                                   "%u batches, projected after batch %u), more than the %.3g GB allowed (%s). Lower the photon quality.",
                                   viewData.GetSceneData()->photonSettings.quality, projected / 1.0e9, deposits, segments, batches,
                                   pass + 1, budget / 1.0e9, progressivePhotonCeiling.rule);
            queue.Fail(kOutOfMemoryErr);
            return;
        }
        // a projection within 10% of the capacity keeps the block, so batch-to-batch noise does not reallocate
        const auto grow = [scale](auto& photons) {
            const double target = scale * double(photons.size());
            if (target > 1.1 * double(photons.capacity()))
                photons.reserve(size_t(target));
        };
        for (auto& set : viewData.GetSceneData()->preparedSets)
            if (pass + 1 < batches)
            {
                grow(set->progressiveSurface.photons);
                grow(set->progressiveMedia.photons);
            }
    }
    if (pass + 1 < batches)
    {
        for (const auto& set : viewData.GetSceneData()->preparedSets)
            bytes += set->progressiveSurface.photons.capacity() * sizeof(MappedPhoton) +
                     set->progressiveMedia.photons.capacity() * sizeof(ProgressiveVolumePhoton);
        viewData.photonPeakBytes = std::max(viewData.photonPeakBytes, bytes);
        viewData.photonMapCPU += timer.ElapsedThreadCPUTime();
        return;
    }
    const ScenePhotonSettings& settings = viewData.GetSceneData()->photonSettings;
    if (!settings.loadFile && !settings.fileName.empty())
    {
        const std::string error = SaveProgressivePhotons(*viewData.GetSceneData(), progressivePhotonSeed);
        if (!error.empty())
        {
            MessageFactory messages(viewData.sceneData->warningLevel, "Progressive photons", viewData.sceneData->backendAddress,
                                    viewData.sceneData->frontendAddress, viewData.sceneData->sceneId, viewData.viewId);
            messages.Warning(kWarningGeneral, "Could not save the photon file '%s': %s.", settings.fileName.c_str(), error.c_str());
        }
    }
    if (BuildProgressivePhotonMaps(queue, neighbours, bytes))
        viewData.photonMapCPU += timer.ElapsedThreadCPUTime();
}
catch (std::bad_alloc&)
{
    for (auto& set : viewData.GetSceneData()->preparedSets)
    {
        set->progressiveSurface = ProgressivePhotonMap();
        set->progressiveMedia = ProgressiveVolumePhotonMap();
    }
    queue.Fail(kOutOfMemoryErr);
}

bool View::BuildProgressivePhotonMaps(TaskQueue& queue, unsigned int neighbours, size_t bytes)
try
{
    for (auto& set : viewData.GetSceneData()->preparedSets)
    {
        bytes += set->progressiveSurface.photons.capacity() * sizeof(MappedPhoton) +
                 set->progressiveMedia.photons.capacity() * sizeof(ProgressiveVolumePhoton);
        set->progressiveSurface.Build(neighbours);
        set->progressiveMedia.Build();
        bytes += set->progressiveMedia.bounds.capacity() * sizeof(ProgressiveVolumePhotonMap::Bounds);
    }
    viewData.photonPeakBytes = std::max(viewData.photonPeakBytes, bytes);
    return true;
}
catch (std::bad_alloc&)
{
    for (auto& set : viewData.GetSceneData()->preparedSets)
    {
        set->progressiveSurface = ProgressivePhotonMap();
        set->progressiveMedia = ProgressiveVolumePhotonMap();
    }
    queue.Fail(kOutOfMemoryErr);
    return false;
}

void View::ReleaseProgressiveData(TaskQueue&, std::shared_ptr<std::vector<ViewThreadData*>> workers, ViewThreadData* total)
{
    POV_LONG wall = 0;
    for (auto* worker : *workers)
    {
        total->Stats() += worker->Stats();
        total->progressiveContributions += worker->progressiveContributions;
        total->cpuTime += worker->cpuTime;
        wall = std::max(wall, worker->realTime);
        viewThreadData.erase(std::find(viewThreadData.begin(), viewThreadData.end(), worker));
        delete worker;
    }
    total->realTime += wall;
    workers->clear();
}

void View::QueueProgressiveRender(POVMS_Object& renderOptions, unsigned int tracingMethod, DBL jitterScale, DBL aaThreshold,
                                  DBL aaConfidence, unsigned int aaDepth, GammaCurvePtr& aaGamma, bool highReproducibility,
                                  size_t seed, int maxRenderThreads, int resumeLevel, shared_ptr<ViewData::BlockIdSet> resumeSkip,
                                  DBL aaBudget)
{
    const bool corners = (tracingMethod == 2);
    unsigned int maxStep = 1;
    while (maxStep < max(viewData.GetWidth(), viewData.GetHeight()))
        maxStep <<= 1;
    int levels = 1;
    for (unsigned int step = maxStep; step > 1; step >>= 1)
        levels++;

    if (tracingMethod != 0)
    {
        viewData.ActivateLatticeSamples();
        unsigned int latticeWidth = viewData.GetWidth() + (corners ? 1 : 0);
        unsigned int latticeHeight = viewData.GetHeight() + (corners ? 1 : 0);
        static_assert(sizeof(RGBTColour) == 4 * sizeof(POVMSFloat), "lattice samples are read as RGBT float quadruples");
        viewData.EnsureLatticeSamples(latticeWidth, latticeHeight);
        if (renderOptions.Exist(kPOVAttrib_ProgressSamples))
        {
            POVMS_Attribute samples;
            renderOptions.Get(kPOVAttrib_ProgressSamples, samples);
            size_t bytes = viewData.latticeSamples.size() * sizeof(RGBTColour);
            int len = int(bytes);
            if ((size_t(samples.GetVectorSize()) * sizeof(POVMSFloat) != bytes) || (size_t(len) != bytes))
                throw POV_EXCEPTION(kInvalidDataSizeErr, "Lattice samples from the render state file do not match the image size.");
            samples.Get(kPOVMSType_VectorFloat, &viewData.latticeSamples[0], &len);
        }
        if (tracingMethod == 4)
        {
            viewData.StartAaState();
            viewData.aaFraction = aaBudget;
            viewData.aaThr = aaThreshold;
            viewData.aaDepth = int(aaDepth);
        }
    }

    // one worker per thread, reused for every pass
    std::vector<std::shared_ptr<TraceTask>> workers;
    for (int i = 0; i < maxRenderThreads; i++)
    {
        workers.push_back(std::make_shared<TraceTask>(&viewData, tracingMethod, jitterScale, aaThreshold, aaConfidence, aaDepth, aaGamma,
                                                      0, false, true, highReproducibility, seed, 0, 0, false, aaBudget));
        viewThreadData.push_back(dynamic_cast<ViewThreadData *>(workers.back()->GetDataPtr()));
    }

    shared_ptr<ViewData::BlockIdSet> noSkip(new ViewData::BlockIdSet());
    const unsigned int blockCount = viewData.blockWidth * viewData.blockHeight;
    ViewData::RegionState& region = viewData.region;
    // a view rendered again starts its schedule afresh, holding nothing of the caches its last render used
    if ((viewData.sceneData->cacheBudget != nullptr) && (region.adviceGeneration != 0))
        viewData.sceneData->cacheBudget->EndAdvice();
    region.Reset();
    region.latticeLevels = levels;

    // A continued render's tiles may stand at different lattice levels, as a region schedule runs them cluster by cluster:
    // each lattice level then skips the tiles that finished it, from the first level some tile has not.
    std::vector<int> tileLevels;
    if (renderOptions.Exist(kPOVAttrib_ProgressTileLevels) && (resumeLevel < levels))
    {
        std::vector<POVMSInt> pairs(renderOptions.GetIntVector(kPOVAttrib_ProgressTileLevels));
        tileLevels.assign(blockCount, -1);
        for (size_t i = 0; i + 1 < pairs.size(); i += 2)
            if ((pairs[i] >= 0) && (unsigned(pairs[i]) < blockCount))
                tileLevels[pairs[i]] = std::max(tileLevels[pairs[i]], int(pairs[i + 1]));
        if (!tileLevels.empty())
        {
            const auto range = std::minmax_element(tileLevels.begin(), tileLevels.end());
            resumeLevel = std::min(resumeLevel, *range.first + 1);
            // a tile two levels ahead of another would take a coarser cell of its neighbour over its own finer ones
            region.clipBlocks = (*range.second - *range.first >= 2);
        }
    }
    auto skipAt = [&](int level) -> shared_ptr<ViewData::BlockIdSet>
    {
        if (tileLevels.empty() || (level >= levels))
            return (level == resumeLevel) ? resumeSkip : noSkip;
        shared_ptr<ViewData::BlockIdSet> skip(new ViewData::BlockIdSet());
        for (unsigned int serial = 0; serial < blockCount; serial++)
            if (tileLevels[serial] >= level)
                skip->insert(serial);
        return skip;
    };

    // Region scheduling: under a cache budget, the coarse levels record the cells each tile pins, and the finer lattice
    // levels may then run cluster by cluster. Each coarse level sweeps the whole image and reloads what does not fit, so
    // recording stops early, at a step of 32. A tile is the render blocks of a square at least 32 pixels wide, so each
    // holds a sample of its own.
    region.mode = renderOptions.TryGetInt(kPOVAttrib_RegionSchedule, 1);
    const unsigned int recordStep = 32;
    region.group = std::max(1u, (recordStep + viewData.blockSize - 1) / viewData.blockSize);
    region.groupsWide = (viewData.blockWidth + region.group - 1) / region.group;
    region.groupsHigh = (viewData.blockHeight + region.group - 1) / region.group;
    int recordLast = -1;
    {
        unsigned int at = maxStep;
        for (int level = 0; level < levels; level++, at >>= 1)
            if (at >= recordStep)
                recordLast = level;
    }
    const bool schedulable = (viewData.sceneData->cacheBudget != nullptr) && (region.mode != 0) && (recordLast >= 0) && (recordLast + 1 < levels) &&
                             !viewData.GetSceneData()->radiositySettings.radiosityEnabled && !viewData.realTimeRaytracing;
    if (schedulable)
    {
        region.firstLevel = recordLast + 1;
        region.lastLevel = levels - 1;
        region.maxStep = maxStep;
        region.done = tileLevels.empty() ? std::vector<int>(blockCount, -1) : tileLevels;
        region.tiles.assign(size_t(region.groupsWide) * region.groupsHigh, std::vector<std::uint32_t>());
        region.tileOf.assign(blockCount, 0);
        for (unsigned int serial = 0; serial < blockCount; serial++)
        {
            unsigned int x, y;
            viewData.getBlockXY(serial, x, y);
            region.tileOf[serial] = (y / region.group) * region.groupsWide + (x / region.group);
        }
        std::uint32_t side = 1;
        while ((side < viewData.blockWidth) || (side < viewData.blockHeight))
            side <<= 1;
        std::vector<std::pair<std::uint64_t, unsigned int>> curve;
        for (unsigned int serial = 0; serial < blockCount; serial++)
        {
            unsigned int x, y;
            viewData.getBlockXY(serial, x, y);
            curve.emplace_back(RegionHilbert(side, x, y), serial);
        }
        std::sort(curve.begin(), curve.end());
        for (const auto& c : curve)
            region.hilbert.push_back(c.second);
        if (renderOptions.Exist(kPOVAttrib_RegionOrder))
        {
            std::vector<POVMSInt> persisted(renderOptions.GetIntVector(kPOVAttrib_RegionOrder));
            region.persisted.assign(persisted.begin(), persisted.end());
        }
        // footprints are whole only when the coarse levels run from the start; a render continued inside them is not scheduled
        if ((resumeLevel == 0) && resumeSkip->empty() && tileLevels.empty())
            renderTasks.AppendFunction([this](TaskQueue&) { viewData.region.recording = true; });
        else if (resumeLevel <= recordLast)
            region.partial = true;
    }
    else if (region.mode == 2)
        region.report = "Region schedule: not used; it needs Max_Cache_Memory, progressive rendering without radiosity, and an image "
                        "of 16 pixels or more.";

    bool firstPass = true;
    bool planned = false;
    unsigned int step = maxStep;
    // method 4 has its own anti-aliasing passes after the lattice levels
    const int lastLevel = (tracingMethod == 4) ? (levels - 1) : levels;
    for (int level = 0; level <= lastLevel; level++, step >>= 1)
    {
        bool refine = (level == levels);
        if ((level < resumeLevel) || (refine && (tracingMethod == 0)))
            continue;

        if (schedulable && !planned && (level > recordLast))
        {
            renderTasks.AppendFunction(boost::bind(&View::PlanRegions, this, _1, recordLast));
            renderTasks.AppendSync();
            planned = true;
        }
        renderTasks.AppendFunction(boost::bind(&View::StartLevel, this, _1, skipAt(level), !firstPass && !refine, level));
        renderTasks.AppendSync();
        firstPass = false;

        const unsigned int levelStep = refine ? 0 : step;
        QueuePass(refine ? std::to_string(level) + " refine" : std::to_string(level) + " step " + std::to_string(step), workers,
                  [level, levelStep](TraceTask& task) { task.SetPass(level, levelStep, level == 0, 0, 0); });
    }

    if (tracingMethod == 4)
    {
        // fit edges to the samples already traced, then rounds of probes the planner picks, then noise, then the image;
        // none of it is saved, so a continued render repeats it and only the last pass skips the blocks already written
        int aaLevel = levels;
        auto addPass = [&](int pass, int round, bool plan, shared_ptr<ViewData::BlockIdSet> skip)
        {
            if (plan)
            {
                renderTasks.AppendFunction(boost::bind(&View::PlanAntialias, this, _1, pass, round));
                renderTasks.AppendSync();
            }
            renderTasks.AppendFunction(boost::bind(&View::StartLevel, this, _1, skip, false, aaLevel));
            renderTasks.AppendSync();
            static const char* const names[] = { "", "AA fit", "AA probe", "AA noise", "AA resolve" };
            const int level = aaLevel;
            QueuePass(std::to_string(aaLevel) + " " + names[pass] + ((pass == 2) || (pass == 3) ? " " + std::to_string(round) : std::string()),
                      workers, [level, pass, round](TraceTask& task) { task.SetPass(level, 0, false, pass, round); });
            aaLevel++;
        };
        renderTasks.AppendFunction(boost::bind(&View::PlanAntialias, this, _1, 0, 0));
        renderTasks.AppendSync();
        addPass(1, 0, false, noSkip);
        for (int round = 0; round < TraceTask::kM4Rounds; round++)
            addPass(2, round, true, noSkip);
        for (int round = 0; round < TraceTask::kM4NoiseRounds; round++)
            addPass(3, round, true, noSkip);
        addPass(4, 0, false, (aaLevel == resumeLevel) ? resumeSkip : noSkip);
        renderTasks.AppendFunction(boost::bind(&View::PlanAntialias, this, _1, 5, 0));
        renderTasks.AppendSync();
    }
    if (schedulable)
    {
        renderTasks.AppendSync();
        renderTasks.AppendFunction([this](TaskQueue&) { viewData.EndRegions(); });
    }
}

void ViewData::StartAaState()
{
    aaLeft = renderArea.left;
    aaTop = renderArea.top;
    aaWidth = renderArea.GetWidth();
    const size_t count = size_t(renderArea.GetWidth()) * size_t(renderArea.GetHeight());
    aaHit.assign(count, 0);
    if (((textureFilterScale > 0.0) && textureFilterPigments) || std::getenv("POV_AA4_DUMP"))
        aaPigment.assign(count * 3, 0.0f);
    else
        std::vector<float>().swap(aaPigment);
    EndAaPlan();
}

void ViewData::StartAaPlan(bool extra)
{
    const size_t count = aaHit.size();
    aaLab.assign(count * 4, 0.0f);
    aaFit.assign(count, AaFit());
    if (extra)
        aaExtra.assign(count, RGBTColour());
    else
        std::vector<RGBTColour>().swap(aaExtra);
    std::vector<std::unique_ptr<AaCell[]>>().swap(aaChunks);
    aaLeafEnd = aaLeafLive = aaLeafDead = 0;
}

void ViewData::EndAaPlan()
{
    std::vector<float>().swap(aaLab);
    std::vector<AaFit>().swap(aaFit);
    std::deque<AaGeom>().swap(aaGeom);
    std::vector<RGBTColour>().swap(aaExtra);
    std::vector<std::unique_ptr<AaCell[]>>().swap(aaChunks);
    aaLeafEnd = aaLeafLive = aaLeafDead = 0;
    std::vector<AaSeg>().swap(aaSegs);
    std::vector<std::uint32_t>().swap(aaProbeList);
}

void ViewData::StartAaGeometry(bool dense)
{
    std::deque<AaGeom>().swap(aaGeom);
    if (!dense)
        return;
    aaGeom.assign(aaFit.size(), AaGeom());
    for (size_t i = 0; i < aaFit.size(); i++)
        aaFit[i].geo = std::int32_t(i);
}

void ViewData::ReserveAaSplits(const std::vector<size_t>& split)
{
    const size_t chunk = size_t(1) << kAaChunkBits;
    // runs left behind by moves are reclaimed once they pass half the live leaves: every run slides down, in order, in place
    if (aaLeafDead > aaLeafLive / 2)
    {
        std::vector<std::pair<std::int32_t, std::uint32_t>> runs;
        for (size_t i = 0; i < aaFit.size(); i++)
            if (aaFit[i].cells >= 0)
                runs.emplace_back(aaFit[i].cells, std::uint32_t(i));
        std::sort(runs.begin(), runs.end());
        size_t to = 0;
        for (const auto& r : runs)
        {
            AaFit& f = aaFit[r.second];
            if ((to & (chunk - 1)) + f.nCells > chunk)
                to = (to | (chunk - 1)) + 1;
            const AaCell* from = Leaves(f);
            f.cells = std::int32_t(to);
            std::copy(from, from + f.nCells, Leaves(f));
            to += f.nCells;
        }
        aaChunks.resize((to + chunk - 1) >> kAaChunkBits);
        aaLeafEnd = to;
        aaLeafDead = 0;
    }
    for (size_t i : split)
    {
        AaFit& f = aaFit[i];
        const size_t n = (f.cells >= 0) ? f.nCells : 1;
        if ((aaLeafEnd & (chunk - 1)) + n + 3 > chunk)
            aaLeafEnd = (aaLeafEnd | (chunk - 1)) + 1;
        while (aaChunks.size() <= (aaLeafEnd >> kAaChunkBits))
            aaChunks.emplace_back(new AaCell[chunk]);
        const AaCell* from = Leaves(f);
        const AaCell centre = from ? AaCell() : CentreLeaf(aaLeft + unsigned(i % aaWidth), aaTop + unsigned(i / aaWidth));
        f.cells = std::int32_t(aaLeafEnd);
        std::copy(from ? from : &centre, from ? from + n : &centre + 1, Leaves(f));
        aaLeafDead += from ? n : 0;
        aaLeafLive += from ? 3 : 4;
        f.nCells = std::uint16_t(n);
        aaLeafEnd += n + 3;
    }
}

void ViewData::AaStateBytes(double bytes[8]) const
{
    bytes[0] = double(latticeSamples.size()) * sizeof(RGBTColour);
    bytes[1] = double(aaLab.size()) * sizeof(float);
    bytes[2] = double(aaFit.size()) * sizeof(AaFit);
    bytes[3] = double(aaExtra.size()) * sizeof(RGBTColour);
    bytes[4] = double(aaHit.size()) * sizeof(std::uint32_t);
    bytes[5] = double(aaPigment.size()) * sizeof(float);
    bytes[6] = double(aaChunks.size()) * double(size_t(1) << kAaChunkBits) * sizeof(AaCell);
    bytes[7] = double(aaGeom.size()) * sizeof(AaGeom);
}

void View::QueuePass(const std::string& name, const std::vector<std::shared_ptr<TraceTask>>& workers,
                     const std::function<void(TraceTask&)>& setup)
{
    auto pass = std::make_shared<PassTimes>();
    pass->name = name;
    for (const std::shared_ptr<TraceTask>& worker : workers)
        pass->workers.push_back(dynamic_cast<ViewThreadData *>(worker->GetDataPtr()));
    renderTasks.AppendFunction([pass, workers, setup](TaskQueue&)
    {
        for (const std::shared_ptr<TraceTask>& worker : workers)
        {
            worker->Rearm();
            setup(*worker);
        }
        pass->start = std::chrono::steady_clock::now();
    });
    for (const std::shared_ptr<TraceTask>& worker : workers)
        renderTasks.AppendTask(worker);
    renderTasks.AppendSync();
    renderTasks.AppendFunction([this, pass](TaskQueue&) { ReportPass(*pass); });
}

void View::ReportPass(const PassTimes& pass)
{
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
    const double wall = std::chrono::duration<double>(end - pass.start).count();
    double busy = 0.0, cpu = 0.0, first = wall;
    for (const ViewThreadData* worker : pass.workers)
    {
        busy += double(worker->passRealTime) / 1000.0;
        cpu += double(worker->passCpuTime) / 1000.0;
        first = std::min(first, double(worker->passRealTime) / 1000.0);
    }
    if (passCount == 0)
        firstPassStart = pass.start;
    else
        passSerial += std::chrono::duration<double>(pass.start - lastPassEnd).count();
    lastPassEnd = end;
    passCount++;
    passWall += wall;
    passBusy += busy;
    passTail += std::max(0.0, wall - first);
    passThreads = int(pass.workers.size());
    if (wall < 0.5)
        return;
    MessageFactory(viewData.sceneData->warningLevel, "Render", viewData.sceneData->backendAddress, viewData.sceneData->frontendAddress,
                   viewData.sceneData->sceneId, viewData.viewId)
        .Info("Pass %s: %.1fs, %.1f of %d working, %.1f on CPU, tail %.1fs", pass.name.c_str(), wall, busy / wall,
              passThreads, cpu / wall, std::max(0.0, wall - first));
}

void View::PlanAntialias(TaskQueue&, int pass, int round)
{
    TraceTask::PlanM4(&viewData, pass, round);
}

void View::StartLevel(TaskQueue&, shared_ptr<ViewData::BlockIdSet> bsl, bool keepProgress, int level)
{
    viewData.SetNextRectangle(*bsl, 0, keepProgress);
    ViewData::RegionState& region = viewData.region;
    std::lock_guard<std::mutex> lock(viewData.nextBlockMutex);
    if ((region.firstLevel >= 0) && (level < region.firstLevel) && !region.hilbert.empty())
    {
        // the coarse levels sweep the whole image too: once the budget has spilled, they follow the Hilbert curve, so
        // neighbouring tiles share the cells held
        const bool binds = (region.mode == 2) || viewData.sceneData->cacheBudget->Spilled();
        region.arm = binds ? ViewData::RegionState::kOrder : ViewData::RegionState::kNone;
        if (binds)
            region.order = region.hilbert;
        return;
    }
    if (!region.active || (level < region.firstLevel))
    {
        region.arm = ViewData::RegionState::kNone;
        return;
    }
    if (level > region.lastLevel)
    {
        // passes after the lattice levels read neighbouring tiles' samples, so they run whole, in the schedule's order
        if (region.arm != ViewData::RegionState::kOrder)
        {
            region.checking = false;
            if ((viewData.sceneData->cacheBudget != nullptr) && (region.adviceGeneration != 0))
                viewData.sceneData->cacheBudget->EndAdvice();
            region.adviceGeneration = 0;
        }
        region.arm = ViewData::RegionState::kOrder;
        return;
    }
    if (region.armed)
    {
        // the first scheduled level's pass ran every scheduled level
        region.arm = ViewData::RegionState::kEmpty;
        return;
    }
    region.armed = true;
    // every tile finished the levels before this one; a continued render's tiles may be further on
    for (int& done : region.done)
        done = std::max(done, level - 1);
    region.units.clear();
    const size_t clusters = region.clusterStart.size();
    for (size_t k = 0; k < clusters; k++)
    {
        const size_t begin = region.clusterStart[k], end = (k + 1 < clusters) ? region.clusterStart[k + 1] : region.order.size();
        for (int at = level; at <= region.lastLevel; at++)
            for (size_t i = begin; i < end; i++)
                if (region.done[region.order[i]] < at)
                    region.units.push_back(ViewData::RegionState::Unit{ region.order[i], at, std::uint32_t(k) });
    }
    region.taken.assign(region.units.size(), 0);
    region.nextUnit = 0;
    region.advisedCluster = -1;
    region.arm = ViewData::RegionState::kUnits;
}

void View::PlanRegions(TaskQueue&, int recordedLevel)
{
    ViewData::RegionState& region = viewData.region;
    region.recording = false;
    CacheBudget *budget = viewData.sceneData->cacheBudget.get();
    MessageFactory messages(viewData.sceneData->warningLevel, "Render", viewData.sceneData->backendAddress, viewData.sceneData->frontendAddress,
                            viewData.sceneData->sceneId, viewData.viewId);
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    const unsigned int count = viewData.blockWidth * viewData.blockHeight;
    region.order.clear();
    region.clusterStart.clear();

    if (region.cells.empty())
    {
        // a continued render past the coarse passes follows the schedule it saved, if it saved one that holds every block once;
        // otherwise its levels run whole, each skipping the tiles that finished it
        const std::vector<int>& saved = region.persisted;
        if (!RegionScheduleValid(saved, count))
        {
            region.report = std::string("Region schedule: not used; ") +
                            (!saved.empty() ? "the saved schedule is not valid for this image, so the levels run whole." :
                             region.partial ? "the render continued inside the coarse passes, so their footprints are incomplete." :
                                              "no footprints were recorded.");
            messages.Info("%s", region.report.c_str());
            return;
        }
        region.clusterStart.assign(saved.begin() + 2, saved.begin() + 2 + saved[1]);
        region.order.assign(saved.begin() + 2 + saved[1], saved.end());
        region.MapClusters(count);
        // the file holds the schedule already
        region.orderSent = true;
        region.active = true;
        region.report = "Region schedule: continued in the saved order of " + std::to_string(region.clusterStart.size()) + " clusters.";
        messages.Info("%s", region.report.c_str());
        return;
    }

    // what the cells may hold: the budget less everything else it counts now
    std::uint64_t cellsResident = 0, unionBytes = 0;
    std::vector<char> resident(region.cells.size(), 0);
    for (size_t i = 0; i < region.cells.size(); i++)
    {
        unionBytes += region.bytes[i];
        if (region.cells[i]->Resident())
        {
            resident[i] = 1;
            cellsResident += region.bytes[i];
        }
    }
    // the caches that cannot spill may have been larger before now, and will be again
    const std::uint64_t others = std::max<std::uint64_t>((budget->Resident() > cellsResident) ? (budget->Resident() - cellsResident) : 0,
                                                         budget->UnspillablePeak());
    const std::uint64_t capacity = (budget->Bytes() > others) ? (budget->Bytes() - others) : 0;
    auto mib = [](std::uint64_t bytes) { return double(bytes) / 1048576.0; };
    if ((region.mode == 1) && (unionBytes <= capacity))
    {
        char text[256];
        std::snprintf(text, sizeof(text), "Region schedule: not needed; the %zu cells the coarse passes touched, %.1f MiB, fit the %.1f MiB "
                      "the budget leaves them.", region.cells.size(), mib(unionBytes), mib(capacity));
        region.report = text;
        messages.Info("%s", text);
        return;
    }

    const unsigned int wide = region.groupsWide, high = region.groupsHigh, tileCount = wide * high;
    std::vector<RegionTile> tiles(tileCount);
    std::uint32_t side = 1;
    while ((side < wide) || (side < high))
        side <<= 1;
    // a gather's ring reaches past its tile's edge, and the coarse samples are sparse, so a tile's footprint takes in its
    // eight neighbours' as well
    size_t most = 0, total = 0;
    for (unsigned int t = 0; t < tileCount; t++)
    {
        const unsigned int x = t % wide, y = t / wide;
        tiles[t].hilbert = RegionHilbert(side, x, y);
        std::vector<std::uint32_t>& blocks = tiles[t].blocks;
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++)
            {
                const int nx = int(x) + dx, ny = int(y) + dy;
                if ((nx < 0) || (ny < 0) || (nx >= int(wide)) || (ny >= int(high)))
                    continue;
                const std::vector<std::uint32_t>& other = region.tiles[size_t(ny) * wide + nx];
                blocks.insert(blocks.end(), other.begin(), other.end());
            }
        std::sort(blocks.begin(), blocks.end());
        blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
        most = std::max(most, blocks.size());
        total += blocks.size();
    }
    for (unsigned int t = 0; t < tileCount; t++)
        region.tiles[t] = tiles[t].blocks;
    // clusters keep a fifth of the room spare for the cells their footprints missed and the cells being read back
    const std::uint64_t room = capacity - capacity / 5;
    const RegionPlan plan = ::pov::PlanRegions(tiles, region.bytes, room, resident);
    // the render blocks of each tile, in serial order, follow the tiles' order
    std::vector<std::vector<unsigned int>> blocksOf(tileCount);
    for (unsigned int serial = 0; serial < count; serial++)
        blocksOf[region.tileOf[serial]].push_back(serial);
    for (size_t k = 0; k < plan.clusterStart.size(); k++)
    {
        region.clusterStart.push_back(std::uint32_t(region.order.size()));
        const size_t end = (k + 1 < plan.clusterStart.size()) ? plan.clusterStart[k + 1] : plan.order.size();
        for (size_t i = plan.clusterStart[k]; i < end; i++)
            region.order.insert(region.order.end(), blocksOf[plan.order[i]].begin(), blocksOf[plan.order[i]].end());
    }
    region.clustersOf = RegionUses(plan, region.cells.size());
    region.cursor.assign(region.cells.size(), 0);
    region.MapClusters(count);
    region.active = true;
    region.checking = true;
    region.readAtPlan = budget->Account("subsurface clouds", false).spillReadBytes.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(viewData.nextBlockMutex);
        region.adviceGeneration = budget->BeginAdvice();
    }
    viewData.SendRegionOrder();

    // the baseline it is reported against: a least-recently-used cache over line order, once per remaining level
    std::vector<std::uint32_t> lineOrder(tileCount);
    for (unsigned int t = 0; t < tileCount; t++)
        lineOrder[t] = t;
    const int remaining = region.lastLevel - recordedLevel;
    const std::uint64_t lineLoads = RegionLruLoads(tiles, region.bytes, lineOrder, capacity, remaining);
    char text[512];
    std::snprintf(text, sizeof(text), "Region schedule: %u tiles of %u blocks in %zu clusters; footprints of %.1f cells per tile (at most %zu) "
                  "from %zu cells of %.1f MiB against %.1f MiB of budget left for them; planned loads %.1f MiB, where line order would load about "
                  "%.1f MiB over %d levels; planned in %.3f s.", tileCount, count, plan.clusterStart.size(), double(total) / std::max(1u, tileCount), most,
                  region.cells.size(), mib(unionBytes), mib(capacity), mib(plan.plannedBytes), mib(lineLoads), remaining,
                  std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    region.report = text;
    messages.Info("%s", text);
}

void View::EndRadiosityStateFile(TaskQueue&, Path file)
{
    for (size_t id = 0; id < viewData.GetSceneData()->preparedSets.size(); ++id)
    {
        const auto& set = viewData.GetSceneData()->preparedSets[id];
        viewData.radiosityCaches[id]->EndAutosave();
        pov_base::Filesystem::DeleteFile(RadiosityCachePath(*viewData.GetSceneData(), *set, file)());
    }
}

void View::RenderControlThread()
{
    bool sentFailedResult = false;

    while(stopRequsted == false)
    {
        while((renderTasks.Process() == true) && (stopRequsted == false)) { }

        if((renderTasks.IsDone() == true) && (renderTasks.Failed() == true) && (sentFailedResult == false))
        {
            const std::string text = renderTasks.FailureText();
            if (text.empty())
                RenderBackend::SendViewFailedResult(viewData.viewId, renderTasks.FailureCode(kUncategorizedError), viewData.sceneData->frontendAddress);
            else
                RenderBackend::SendViewFailedResult(viewData.viewId, POV_EXCEPTION(renderTasks.FailureCode(kUncategorizedError), text), viewData.sceneData->frontendAddress);
            sentFailedResult = true;
        }
    }
}

RTRData::RTRData(ViewData& v, int mrt) :
    viewData(v),
    numRTRframes(0),
    numRenderThreads(mrt),
    numRenderThreadsCompleted(0),
    numPixelsCompleted(0)
{
    width = viewData.GetWidth();
    height = viewData.GetHeight();
    rtrPixels.resize(width * height * 5);
}

RTRData::~RTRData()
{
    event.notify_all();
};

// TODO: it will be more efficient using atomic operators on numRenderThreadsCompleted.
// as it stands, we only use counterMutex to avoid a race condition that exists (or
// if it's not that, then for some reason notify_all() isn't releasing all of the
// waiting threads on win32). currently the below code is slightly sub-optimal in
// that we only get about 95% CPU utilization, as compared to the 99-100% we were
// getting with the code as of rev #110 (see change #4275). however for now we put
// up with a few percent idle CPU time in order to avoid said race condition (which
// lead to all threads ending up waiting on the condition).
const Camera *RTRData::CompletedFrame()
{
    std::unique_lock<std::mutex> lock (counterMutex);

    vector<Camera>& cameras = viewData.GetSceneData()->cameras;
    bool ca = viewData.GetSceneData()->clocklessAnimation;

    if(true) // yes I know it's not needed, but I prefer this over headless code blocks
    {
        // test >= in case of weirdness due to the timed wait we use with the std::condition_variable
        if (++numRenderThreadsCompleted >= numRenderThreads)
        {
            viewData.SetNextRectangle(ViewData::BlockIdSet(), 0);
            try
            {
                POVMS_Message pixelblockmsg(kPOVObjectClass_PixelData, kPOVMsgClass_ViewImage, kPOVMsgIdent_PixelBlockSet);
                POVMS_Attribute pixelattr(rtrPixels);

                // we can release the other threads now.
                numRenderThreadsCompleted = 0;
                numRTRframes++;

                event.notify_all();

                pixelblockmsg.Set(kPOVAttrib_PixelBlock, pixelattr);
                pixelblockmsg.SetInt(kPOVAttrib_PixelSize, 1);
                pixelblockmsg.SetInt(kPOVAttrib_Left, 0);
                pixelblockmsg.SetInt(kPOVAttrib_Top, 0);
                pixelblockmsg.SetInt(kPOVAttrib_Right, width - 1);
                pixelblockmsg.SetInt(kPOVAttrib_Bottom, height - 1);

                pixelblockmsg.SetInt(kPOVAttrib_ViewId, viewData.GetViewId());
                pixelblockmsg.SetSourceAddress(viewData.GetSceneData()->backendAddress);
                pixelblockmsg.SetDestinationAddress(viewData.GetSceneData()->frontendAddress);

                POVMS_SendMessage(pixelblockmsg);

                numPixelsCompleted += width * height;
                POVMS_Object obj(kPOVObjectClass_RenderProgress);
                obj.SetInt(kPOVAttrib_Pixels, width * height);
                obj.SetInt(kPOVAttrib_PixelsPending, 0);
                obj.SetInt(kPOVAttrib_PixelsCompleted, numPixelsCompleted);
                RenderBackend::SendViewOutput(viewData.GetViewId(), viewData.GetSceneData()->frontendAddress, kPOVMsgIdent_Progress, obj);

                return (ca ? &cameras[numRTRframes % cameras.size()] : nullptr);
            }
            catch(pov_base::Exception&)
            {
                // TODO - work out what we should do here. until then, just re-raise the exception.
                // oh yeah, might want to release any waiting threads first ...
                event.notify_all();
                throw;
            }
        }
    }

    // this will cause us to wait until the other threads are done.
    // we use a timed lock so that we eventually pick up a render cancel request.
    // if we do exit as a result of a timeout, and there is not a cancel pending,
    // things could get out of whack.
    if (event.wait_for(lock, std::chrono::seconds(3)) == std::cv_status::timeout)
        numRenderThreadsCompleted--;

    return (ca ? &cameras[numRTRframes % cameras.size()] : nullptr);
}

}
// end of namespace pov
