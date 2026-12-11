// SPDX-License-Identifier: Apache-2.0
// Implementation of the per-axis track mask access (see track_masks.h). Compiled into libodb by
// CMakeLists, because it reads the grid's internal storage.
#include "track_masks.h"

#include <zlib.h>

#include <cctype>
#include <cstddef>

#include "dbTrackGrid.h"  // odb/src/db — internal
#include "odb/db.h"

namespace vyges {

static const odb::_dbTrackGrid* impl(const odb::dbTrackGrid* grid)
{
  return reinterpret_cast<const odb::_dbTrackGrid*>(grid);
}

std::vector<TrackMask> track_grid_mask_list(const odb::dbTrackGrid* grid)
{
  std::vector<TrackMask> out;
  const odb::_dbTrackGrid* g = impl(grid);
  for (std::size_t k = 0; k < g->first_mask_.size(); k++) {
    out.push_back({g->first_mask_[k], k < g->samemask_.size() && static_cast<bool>(g->samemask_[k])});
  }
  return out;
}

void track_grid_masks(const odb::dbTrackGrid* grid, std::vector<TrackMask>& x, std::vector<TrackMask>& y)
{
  const std::vector<TrackMask> list = track_grid_mask_list(grid);
  const auto at = [&](std::size_t k) { return k < list.size() ? list[k] : TrackMask{}; };
  const auto nx = static_cast<std::size_t>(grid->getNumGridPatternsX());
  const auto ny = static_cast<std::size_t>(grid->getNumGridPatternsY());
  x.clear();
  y.clear();
  for (std::size_t i = 0; i < nx; i++) {
    x.push_back(at(i));
  }
  for (std::size_t j = 0; j < ny; j++) {
    y.push_back(at(nx + j));
  }
}

bool set_track_grid_masks(odb::dbTrackGrid* grid, const std::vector<TrackMask>& x,
                          const std::vector<TrackMask>& y)
{
  if (x.size() != static_cast<std::size_t>(grid->getNumGridPatternsX())
      || y.size() != static_cast<std::size_t>(grid->getNumGridPatternsY())) {
    return false;
  }
  odb::_dbTrackGrid* g = reinterpret_cast<odb::_dbTrackGrid*>(grid);
  g->first_mask_.clear();
  g->samemask_.clear();
  for (const auto* axis : {&x, &y}) {
    for (const TrackMask& m : *axis) {
      g->first_mask_.push_back(m.first_mask);
      g->samemask_.push_back(m.samemask);
    }
  }
  return true;
}

// DEF tokens: whitespace separated; '#' to end of line is a comment; a quoted string is one token.
static std::vector<std::string> tokens(const std::string& text)
{
  std::vector<std::string> out;
  std::size_t i = 0;
  const std::size_t n = text.size();
  while (i < n) {
    const char c = text[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      i++;
    } else if (c == '#') {
      while (i < n && text[i] != '\n') {
        i++;
      }
    } else if (c == '"') {
      std::size_t j = i + 1;
      while (j < n && text[j] != '"') {
        j += text[j] == '\\' ? 2 : 1;
      }
      out.emplace_back("\"");
      i = j + 1;
    } else {
      std::size_t j = i;
      while (j < n && !std::isspace(static_cast<unsigned char>(text[j]))) {
        j++;
      }
      out.emplace_back(text.substr(i, j - i));
      i = j;
    }
  }
  return out;
}

std::map<std::string, std::string> def_track_axes(const std::string& path)
{
  std::map<std::string, std::string> out;
  gzFile f = gzopen(path.c_str(), "rb");  // reads a plain file as it is
  if (f == nullptr) {
    return out;
  }
  std::string text;
  char buf[1 << 16];
  int got = 0;
  while ((got = gzread(f, buf, sizeof buf)) > 0) {
    text.append(buf, static_cast<std::size_t>(got));
  }
  gzclose(f);
  const std::vector<std::string> t = tokens(text);
  // TRACKS { X | Y } start DO num STEP step [MASK n [SAMEMASK]] [LAYER name ...] ;
  for (std::size_t k = 0; k + 1 < t.size(); k++) {
    if (t[k] != "TRACKS" || (t[k + 1] != "X" && t[k + 1] != "Y")) {
      continue;
    }
    const char axis = t[k + 1][0];
    std::size_t e = k + 2;
    while (e < t.size() && t[e] != ";" && t[e] != "LAYER") {
      e++;
    }
    if (e < t.size() && t[e] == "LAYER") {
      for (e++; e < t.size() && t[e] != ";"; e++) {
        out[t[e]].push_back(axis);
      }
    }
    k = e;
  }
  return out;
}

}  // namespace vyges
