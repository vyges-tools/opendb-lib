// SPDX-License-Identifier: Apache-2.0
// Vyges-owned access to a track grid's pattern masks, per axis.
//
// A track grid stores one (first mask, samemask) list for its X and Y patterns together, and
// the pinned odb appends to it in the order patterns are added while each axis reads it back by
// its own pattern index. So, at the pin, a grid whose X and Y patterns were added interleaved
// (a DEF that lists an unmasked Y before a masked X, say) reads the wrong mask on one axis or
// both, and the DEF writer writes what it reads.
//
// Our rule (the same as the carried odb fix of that storage): the list holds the X patterns'
// entries first, in their order, then the Y patterns'. The DEF writer emits X before Y, so a
// grid read from any odb-written DEF is already in that order. These functions read and write
// the list by that rule; the shim keeps every grid in it (adds, DEF read) and writes DEF from it.
//
// Compiled INTO libodb by our CMakeLists (like lint3d.cpp): the list is not reachable through
// odb's public API, and the prebuilt-bundle path ships only include/.
#pragma once
#include <map>
#include <string>
#include <vector>

namespace odb {
class dbTrackGrid;
}

namespace vyges {

struct TrackMask {
  int first_mask = 0;
  bool samemask = false;
  bool operator==(const TrackMask& o) const { return first_mask == o.first_mask && samemask == o.samemask; }
};

// The stored list, in storage order. Its length is the number of patterns added (X and Y).
std::vector<TrackMask> track_grid_mask_list(const odb::dbTrackGrid* grid);

// X pattern i is entry i; Y pattern j is entry nx + j. An entry the list does not hold reads as
// no mask.
void track_grid_masks(const odb::dbTrackGrid* grid, std::vector<TrackMask>& x, std::vector<TrackMask>& y);

// Store x then y. Their sizes must be the grid's X and Y pattern counts (false, nothing changed,
// otherwise).
bool set_track_grid_masks(odb::dbTrackGrid* grid, const std::vector<TrackMask>& x,
                          const std::vector<TrackMask>& y);

// The axis of every pattern a DEF file's TRACKS statements add, per layer, in file order (one
// 'X' or 'Y' per statement naming the layer). Reads plain or gzip DEF. Empty when the file
// cannot be read.
std::map<std::string, std::string> def_track_axes(const std::string& path);

}  // namespace vyges
