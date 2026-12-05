// SPDX-License-Identifier: Apache-2.0
#include "shim.h"

#include <array>
#include <unordered_set>
#include "odb/util.h"  // odb::cutRows / odb::hasOneSiteMaster (tap delegates row cutting)
#include "odb/lefin.h"

#include "generated_resolvers.h"  // gen_mterm and friends — the by-name lookups
#include "lint3d.h"      // 3D structural lint (compiled into libodb; see that header)
#include "odb/dbShape.h"  // dbShape + dbWireShapeItr — db.h only forward-declares dbShape
#include "odb/dbWireCodec.h"  // dbWireEncoder (writing a net's routing)
#include "odb/defin.h"   // LEF/DEF I/O (libodb v1)
#include "odb/defout.h"
#include "odb/gdsUtil.h"  // GDS: createEmptyGDSLib
#include "odb/gdsin.h"
#include "odb/gdsout.h"
#include "odb/dbBlockCallBackObj.h"
#include "spdlog/sinks/callback_sink.h"   // forward libodb's utl::Logger -> Rust -> vyges-events
#include "vyges-opendb-lib/src/lib.rs.h"  // odb_forward_log (extern "Rust")

#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <algorithm>
#include <map>
#include <set>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <variant>
#include "boost/polygon/polygon.hpp"
#include "odb/geom_boost.h"  // odb::geom::toPolygonSet / extractPolygons — see polygon_bloat

using odb::dbBlock;
using odb::dbBox;
using odb::dbBPin;
using odb::dbBTerm;
using odb::dbInst;
using odb::dbITerm;
using odb::dbMaster;
using odb::dbNet;
using odb::dbObstruction;
using odb::dbTech;
using odb::dbTechLayer;

static std::string s(rust::Str v) { return std::string(v.data(), v.size()); }

static dbBlock* block_of(const OdbDb& h) {
  odb::dbChip* chip = h.db->getChip();
  return chip ? chip->getBlock() : nullptr;
}
static dbBlock* require_block(const OdbDb& h) {
  dbBlock* b = block_of(h);
  if (!b) throw std::runtime_error("vyges-opendb: no top block");
  return b;
}
static dbInst* require_inst(const OdbDb& h, rust::Str inst) {
  dbInst* i = require_block(h)->findInst(s(inst).c_str());
  if (!i) throw std::runtime_error("vyges-opendb: inst not found: " + s(inst));
  return i;
}
static dbITerm* require_iterm(const OdbDb& h, rust::Str inst, rust::Str pin) {
  dbITerm* t = require_inst(h, inst)->findITerm(s(pin).c_str());
  if (!t) throw std::runtime_error("vyges-opendb: pin not found: " + s(inst) + "/" + s(pin));
  return t;
}

// Route every libodb log message (already formatted by utl::Logger as "[INFO ODB-0127] …") to the
// Rust forwarder, which hands it to the installed events sink. Added alongside utl's default stdout
// sink (so nothing that already worked breaks); the forwarder is a no-op until the engine installs
// a sink, so this is free when unused.
//
// ⛔ Once the engine HAS installed a sink (`init_events_logging`), the stdout sink must go: libodb
// writes "[INFO ODB-…]" lines to STDOUT, and an engine's stdout is the JSON report its caller
// parses. utl::Logger gives no handle on that sink, so the logger is put in a permanent string
// redirect (which detaches every sink) and the forwarder is re-attached on top. Diagnostics then
// reach the events trail (stderr) and nothing else. The redirect's own buffer keeps the text; it is
// small (libodb's diagnostics, not the engine's output) and dropped on every capture.
static void enter_events_only(OdbDb& h) {
  h.logger.redirectStringBegin();
  h.logger.removeSink(h.forwarder);  // from the saved list, so re-adding does not duplicate it
  h.logger.addSink(h.forwarder);     // onto the redirected logger (and back into the saved list)
  h.events_only = true;
}

static void install_log_forwarding(OdbDb& h) {
  h.forwarder = std::make_shared<spdlog::sinks::callback_sink_mt>(
      [](const spdlog::details::log_msg& m) {
        odb_forward_log(static_cast<int32_t>(m.level),
                        rust::Str(m.payload.data(), m.payload.size()));
      });
  h.logger.addSink(h.forwarder);
  if (odb_log_sink_installed()) {
    enter_events_only(h);
  }
}

// ---- open / write ------------------------------------------------------------
std::unique_ptr<OdbDb> open_db(rust::Str path) {
  auto h = std::make_unique<OdbDb>();
  install_log_forwarding(*h);
  std::string p = s(path);
  std::ifstream in(p, std::ios::binary);
  if (!in) throw std::runtime_error("vyges-opendb: cannot open " + p);
  h->db->read(in);
  return h;
}
void write_db(const OdbDb& h, rust::Str path) {
  std::string p = s(path);
  std::ofstream out(p, std::ios::binary);
  if (!out) throw std::runtime_error("vyges-opendb: cannot write " + p);
  h.db->write(out);
}

// ---- read / inspect ----------------------------------------------------------
rust::String block_name(const OdbDb& h) {
  dbBlock* b = block_of(h);
  return rust::String(b ? b->getName() : std::string());
}
std::size_t num_insts(const OdbDb& h)  { dbBlock* b = block_of(h); return b ? b->getInsts().size()  : 0; }
std::size_t num_nets(const OdbDb& h)   { dbBlock* b = block_of(h); return b ? b->getNets().size()   : 0; }
std::size_t num_bterms(const OdbDb& h) { dbBlock* b = block_of(h); return b ? b->getBTerms().size() : 0; }

rust::String nth_inst_name(const OdbDb& h, std::size_t i) {
  dbBlock* b = block_of(h);
  if (!b) return rust::String();
  std::size_t k = 0;
  for (dbInst* inst : b->getInsts()) {
    if (k++ == i) return rust::String(inst->getName());
  }
  return rust::String();
}
rust::String first_master_name(const OdbDb& h) {
  for (odb::dbLib* lib : h.db->getLibs())
    for (dbMaster* m : lib->getMasters())
      return rust::String(m->getName());
  return rust::String();
}
rust::String find_master(const OdbDb& h, rust::Str substr) {
  std::string want = s(substr);
  for (odb::dbLib* lib : h.db->getLibs())
    for (dbMaster* m : lib->getMasters()) {
      std::string n = m->getName();
      if (n.find(want) != std::string::npos) return rust::String(n);
    }
  return rust::String();
}
// Inspect functions are total (never throw): return "" on a missing block/inst/pin.
rust::String input_pin(const OdbDb& h, rust::Str inst) {
  dbBlock* b = block_of(h);
  dbInst* i = b ? b->findInst(s(inst).c_str()) : nullptr;
  if (!i) return rust::String();
  for (dbITerm* t : i->getITerms())
    if (t->isInputSignal()) return rust::String(t->getMTerm()->getName());
  return rust::String();
}
rust::String output_pin(const OdbDb& h, rust::Str inst) {
  dbBlock* b = block_of(h);
  dbInst* i = b ? b->findInst(s(inst).c_str()) : nullptr;
  if (!i) return rust::String();
  for (dbITerm* t : i->getITerms())
    if (t->isOutputSignal()) return rust::String(t->getMTerm()->getName());
  return rust::String();
}
rust::String inst_master(const OdbDb& h, rust::Str inst) {
  dbBlock* b = block_of(h);
  dbInst* i = b ? b->findInst(s(inst).c_str()) : nullptr;
  dbMaster* m = i ? i->getMaster() : nullptr;
  return rust::String(m ? m->getName() : std::string());
}
std::size_t num_iterms(const OdbDb& h, rust::Str inst) {
  dbBlock* b = block_of(h);
  dbInst* i = b ? b->findInst(s(inst).c_str()) : nullptr;
  return i ? i->getITerms().size() : 0;
}
rust::String nth_iterm_name(const OdbDb& h, rust::Str inst, std::size_t idx) {
  dbBlock* b = block_of(h);
  dbInst* i = b ? b->findInst(s(inst).c_str()) : nullptr;
  if (!i) return rust::String();
  std::size_t k = 0;
  for (dbITerm* t : i->getITerms())
    if (k++ == idx) return rust::String(t->getMTerm()->getName());
  return rust::String();
}
rust::String net_of(const OdbDb& h, rust::Str inst, rust::Str pin) {
  dbBlock* b = block_of(h);
  dbInst* i = b ? b->findInst(s(inst).c_str()) : nullptr;
  dbITerm* t = i ? i->findITerm(s(pin).c_str()) : nullptr;
  dbNet* n = t ? t->getNet() : nullptr;
  return rust::String(n ? n->getName() : std::string());
}
int32_t inst_x(const OdbDb& h, rust::Str inst) {
  dbBlock* b = block_of(h);
  dbInst* i = b ? b->findInst(s(inst).c_str()) : nullptr;
  if (!i) return 0;
  int x = 0, y = 0;
  i->getLocation(x, y);
  return x;
}
rust::String nth_bterm_name(const OdbDb& h, std::size_t i) {
  dbBlock* b = block_of(h);
  if (!b) return rust::String();
  std::size_t k = 0;
  for (dbBTerm* bt : b->getBTerms()) {
    if (k++ == i) return rust::String(bt->getName());
  }
  return rust::String();
}
rust::String bterm_net(const OdbDb& h, rust::Str bterm) {
  dbBlock* b = block_of(h);
  dbBTerm* bt = b ? b->findBTerm(s(bterm).c_str()) : nullptr;
  dbNet* n = bt ? bt->getNet() : nullptr;
  return rust::String(n ? n->getName() : std::string());
}
int32_t bterm_x(const OdbDb& h, rust::Str bterm) {
  dbBlock* b = block_of(h);
  dbBTerm* bt = b ? b->findBTerm(s(bterm).c_str()) : nullptr;
  int x = 0, y = 0;
  if (bt) bt->getFirstPinLocation(x, y);
  return x;
}
int32_t bterm_y(const OdbDb& h, rust::Str bterm) {
  dbBlock* b = block_of(h);
  dbBTerm* bt = b ? b->findBTerm(s(bterm).c_str()) : nullptr;
  int x = 0, y = 0;
  if (bt) bt->getFirstPinLocation(x, y);
  return y;
}
int32_t inst_y(const OdbDb& h, rust::Str inst) {
  dbBlock* b = block_of(h);
  dbInst* i = b ? b->findInst(s(inst).c_str()) : nullptr;
  if (!i) return 0;
  int x = 0, y = 0;
  i->getLocation(x, y);
  return y;
}

// ---- write / ECO primitives --------------------------------------------------
void create_net(const OdbDb& h, rust::Str name) {
  dbBlock* b = require_block(h);
  if (b->findNet(s(name).c_str())) throw std::runtime_error("vyges-opendb: net exists: " + s(name));
  if (!dbNet::create(b, s(name).c_str())) throw std::runtime_error("vyges-opendb: create_net failed: " + s(name));
}
void create_inst(const OdbDb& h, rust::Str master, rust::Str name) {
  dbBlock* b = require_block(h);
  dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) throw std::runtime_error("vyges-opendb: master not found: " + s(master));
  if (!dbInst::create(b, m, s(name).c_str())) throw std::runtime_error("vyges-opendb: create_inst failed: " + s(name));
}
void set_inst_location(const OdbDb& h, rust::Str inst, int32_t x, int32_t y) {
  dbInst* i = require_inst(h, inst);
  i->setLocation(x, y);
  i->setPlacementStatus(odb::dbPlacementStatus::PLACED);
}
void set_inst_orient(const OdbDb& h, rust::Str inst, rust::Str orient) {
  // dbOrientType parses "R0"/"R90"/"R180"/"R270"/"MX"/"MY"/"MXR90"/"MYR90".
  require_inst(h, inst)->setOrient(odb::dbOrientType(s(orient).c_str()));
}
void set_inst_placement_status(const OdbDb& h, rust::Str inst, rust::Str status) {
  require_inst(h, inst)->setPlacementStatus(odb::dbPlacementStatus(s(status).c_str()));
}
bool tech_use_min_spacing_obs(const OdbDb& h) {
  odb::dbTech* t = h.db ? h.db->getTech() : nullptr;
  return t != nullptr && t->getUseMinSpacingObs() == odb::dbOnOffType::ON;
}
void set_inst_location_orient(const OdbDb& h, rust::Str inst, rust::Str orient) {
  require_inst(h, inst)->setLocationOrient(odb::dbOrientType(s(orient).c_str()));
}
// ⛔ **Track grids had READS but no WRITER**, so `make_tracks` could not be built at all — the
// familiar shape: every accessor `InitFloorplan::makeTracks` needs was already present, and only
// the write side was missing.
//
// 🔑 **Find-or-create, matching `makeTracks`**: it calls `block->findTrackGrid(layer)` and creates
// one only when absent, so repeated calls for one layer ADD patterns to the same grid rather than
// replacing it. A create-always shim would silently produce a second grid.
static odb::dbTrackGrid* grid_for(const OdbDb& h, rust::Str layer) {
  dbBlock* b = require_block(h);
  dbTech* tech = b->getTech();
  dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("vyges-opendb: tech layer not found: " + s(layer));
  odb::dbTrackGrid* g = b->findTrackGrid(l);
  if (!g) g = odb::dbTrackGrid::create(b, l);
  return g;
}
void add_track_pattern_x(const OdbDb& h, rust::Str layer, int32_t origin, int32_t count,
                         int32_t step) {
  grid_for(h, layer)->addGridPatternX(origin, count, step);
}
void add_track_pattern_y(const OdbDb& h, rust::Str layer, int32_t origin, int32_t count,
                         int32_t step) {
  grid_for(h, layer)->addGridPatternY(origin, count, step);
}
// A track mask is 1..3 (LEF/DEF allow three masks), or 0 for none.
static void check_track_mask(int32_t first_mask) {
  if (first_mask < 0 || first_mask > 3) {
    throw std::runtime_error("vyges-opendb: track mask " + std::to_string(first_mask) + " is not 0..3");
  }
}
void add_track_pattern_x_masked(const OdbDb& h, rust::Str layer, int32_t origin, int32_t count,
                                int32_t step, int32_t first_mask, bool samemask) {
  check_track_mask(first_mask);
  grid_for(h, layer)->addGridPatternX(origin, count, step, first_mask, samemask);
}
void add_track_pattern_y_masked(const OdbDb& h, rust::Str layer, int32_t origin, int32_t count,
                                int32_t step, int32_t first_mask, bool samemask) {
  check_track_mask(first_mask);
  grid_for(h, layer)->addGridPatternY(origin, count, step, first_mask, samemask);
}
void add_obstruction(const OdbDb& h, rust::Str layer, int32_t x1, int32_t y1, int32_t x2,
                     int32_t y2) {
  dbBlock* b = require_block(h);
  dbTech* tech = b->getTech();
  dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("vyges-opendb: tech layer not found: " + s(layer));
  dbObstruction::create(b, l, x1, y1, x2, y2);
}
// Route guides -- global routing's output. `grt` emits these from GlobalRouter::saveGuides via
// dbGuide::create(net, layer, via_layer, box, is_congested).
//
// ⚠️ via_layer is NOT optional in odb's signature. For a wire segment upstream passes the SAME
// layer twice; only a via segment passes two different ones. Callers must mirror that, because
// getViaLayer() is what tells a reader whether the guide is a via, and the .guideok goldens
// distinguish the two.
void add_guide(const OdbDb& h, rust::Str net, rust::Str layer, rust::Str via_layer,
               int32_t x1, int32_t y1, int32_t x2, int32_t y2, bool is_congested) {
  dbBlock* b = require_block(h);
  dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  dbTech* tech = b->getTech();
  dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("vyges-opendb: tech layer not found: " + s(layer));
  dbTechLayer* vl = tech ? tech->findLayer(s(via_layer).c_str()) : nullptr;
  if (!vl) throw std::runtime_error("vyges-opendb: tech layer not found: " + s(via_layer));
  // odb::Rect normalises (xlo,xhi) = minmax(x1,x2), so callers need not pre-order the corners.
  if (!odb::dbGuide::create(n, l, vl, odb::Rect(x1, y1, x2, y2), is_congested))
    throw std::runtime_error("vyges-opendb: add_guide failed for net " + s(net));
}
// ⛔ Put a net's guides back into CREATION order.
//
// This is the last thing GlobalRouter::saveGuides does, and it is easy to miss because it sits
// after the loop that does the visible work:
//
//   auto dbGuides = db_net->getGuides();
//   if (dbGuides.orderReversed() && dbGuides.reversible()) dbGuides.reverse();
//
// odb's dbSet PREPENDS, so a freshly written set iterates NEWEST-FIRST; upstream normalises that
// away so the guide file comes out in the order the segments were emitted. ⟹ An engine that
// writes guides and skips this produces the right guides in the wrong order, and every .guideok
// golden is an ordered diff. Returns whether a reversal was actually performed.
bool reverse_guides(const OdbDb& h, rust::Str net) {
  dbBlock* b = require_block(h);
  dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  auto guides = n->getGuides();
  if (guides.orderReversed() && guides.reversible()) {
    guides.reverse();
    return true;
  }
  return false;
}
std::size_t clear_guides(const OdbDb& h) {
  dbBlock* b = block_of(h);
  if (!b) return 0;
  std::size_t n = 0;
  for (dbNet* net : b->getNets()) { n += net->getGuides().size(); net->clearGuides(); }
  return n;
}
// ---- Global-routing congestion grid (dbGCellGrid) ------------------------------------------
// ONE per block. `grt`'s FastRouteCore::updateDbCongestion does: getGCellGrid() -> resetGrid()
// (or create) -> addGridPatternX/Y -> setCapacity/setUsage per (layer, x, y).
//
// ⚠️ Everything below is hand-written because the generator emits neither parameterised READ
// methods nor static factories; `setCapacity`/`setUsage` ARE generated and are not repeated here.
static odb::dbGCellGrid* gcell_of(const OdbDb& h) {
  dbBlock* b = block_of(h);
  return b ? b->getGCellGrid() : nullptr;
}
static odb::dbGCellGrid* require_gcell(const OdbDb& h) {
  odb::dbGCellGrid* g = gcell_of(h);
  if (!g) throw std::runtime_error("vyges-opendb: block has no gcell grid (call ensure_gcell_grid)");
  return g;
}
// Get-or-create, mirroring grt: an absent grid is created, an existing one is left alone.
void ensure_gcell_grid(const OdbDb& h) {
  dbBlock* b = require_block(h);
  if (!b->getGCellGrid()) odb::dbGCellGrid::create(b);
}
bool has_gcell_grid(const OdbDb& h) { return gcell_of(h) != nullptr; }
// ⚠️ resetGrid drops the grid PATTERNS as well as the congestion data; resetCongestionMap keeps
// the patterns and zeroes only usage/capacity. grt calls the former before re-adding its patterns.
void gcell_reset_grid(const OdbDb& h) { require_gcell(h)->resetGrid(); }
void gcell_reset_congestion_map(const OdbDb& h) { require_gcell(h)->resetCongestionMap(); }
void gcell_add_grid_pattern_x(const OdbDb& h, int32_t origin, int32_t count, int32_t step) {
  require_gcell(h)->addGridPatternX(origin, count, step);
}
void gcell_add_grid_pattern_y(const OdbDb& h, int32_t origin, int32_t count, int32_t step) {
  require_gcell(h)->addGridPatternY(origin, count, step);
}
rust::Vec<int32_t> gcell_grid_x(const OdbDb& h) {
  std::vector<int> v; require_gcell(h)->getGridX(v);
  rust::Vec<int32_t> out; out.reserve(v.size());
  for (int x : v) out.push_back(x);
  return out;
}
rust::Vec<int32_t> gcell_grid_y(const OdbDb& h) {
  std::vector<int> v; require_gcell(h)->getGridY(v);
  rust::Vec<int32_t> out; out.reserve(v.size());
  for (int y : v) out.push_back(y);
  return out;
}
// (origin, line_count, step) for pattern `i`. Three out-params flattened into three values.
rust::Vec<int32_t> gcell_grid_pattern_x(const OdbDb& h, std::size_t i) {
  odb::dbGCellGrid* g = require_gcell(h);
  if (static_cast<int>(i) >= g->getNumGridPatternsX())
    throw std::runtime_error("vyges-opendb: gcell grid pattern x index out of range");
  int origin = 0, count = 0, step = 0;
  g->getGridPatternX(static_cast<int>(i), origin, count, step);
  rust::Vec<int32_t> out; out.push_back(origin); out.push_back(count); out.push_back(step);
  return out;
}
rust::Vec<int32_t> gcell_grid_pattern_y(const OdbDb& h, std::size_t i) {
  odb::dbGCellGrid* g = require_gcell(h);
  if (static_cast<int>(i) >= g->getNumGridPatternsY())
    throw std::runtime_error("vyges-opendb: gcell grid pattern y index out of range");
  int origin = 0, count = 0, step = 0;
  g->getGridPatternY(static_cast<int>(i), origin, count, step);
  rust::Vec<int32_t> out; out.push_back(origin); out.push_back(count); out.push_back(step);
  return out;
}
uint32_t gcell_x_idx(const OdbDb& h, int32_t x) { return require_gcell(h)->getXIdx(x); }
uint32_t gcell_y_idx(const OdbDb& h, int32_t y) { return require_gcell(h)->getYIdx(y); }
static odb::dbTechLayer* gcell_layer(const OdbDb& h, rust::Str layer) {
  dbBlock* b = require_block(h);
  dbTech* tech = b->getTech();
  dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("vyges-opendb: tech layer not found: " + s(layer));
  return l;
}
float gcell_capacity(const OdbDb& h, rust::Str layer, uint32_t x, uint32_t y) {
  return require_gcell(h)->getCapacity(gcell_layer(h, layer), x, y);
}
float gcell_usage(const OdbDb& h, rust::Str layer, uint32_t x, uint32_t y) {
  return require_gcell(h)->getUsage(gcell_layer(h, layer), x, y);
}
// The congestion map, FLATTENED TO ROWS: four doubles per gcell -- x_idx, y_idx, usage, capacity.
//
// 🔑 A bulk read, deliberately. odb hands this back as `dbMatrix<GCellData>`, which does not cross
// cxx; and fetching a whole layer one `getCapacity` call at a time is O(nx*ny) FFI round trips,
// which is exactly what a correlation gate has to do for every layer of every design. Row-major,
// i over numRows (x) then j over numCols (y), so the order is the matrix's own.
//
// ⚠️ f64 rather than f32 for the whole row: it represents a u32 index exactly, so the indices stay
// lossless while usage/capacity widen from f32 without rounding.
static rust::Vec<double> flatten_congestion(const odb::dbMatrix<odb::dbGCellGrid::GCellData>& m) {
  rust::Vec<double> out;
  out.reserve(static_cast<std::size_t>(m.numRows()) * m.numCols() * 4);
  for (int i = 0; i < m.numRows(); i++) {
    for (int j = 0; j < m.numCols(); j++) {
      const odb::dbGCellGrid::GCellData& d = m(i, j);
      out.push_back(static_cast<double>(i));
      out.push_back(static_cast<double>(j));
      out.push_back(static_cast<double>(d.usage));
      out.push_back(static_cast<double>(d.capacity));
    }
  }
  return out;
}
rust::Vec<double> gcell_layer_congestion(const OdbDb& h, rust::Str layer) {
  return flatten_congestion(require_gcell(h)->getLayerCongestionMap(gcell_layer(h, layer)));
}
// `direction` is odb's own spelling ("HORIZONTAL" / "VERTICAL"); dbTechLayerDir has a const char*
// constructor, so the string crosses without a bespoke enum mapping.
rust::Vec<double> gcell_direction_congestion(const OdbDb& h, rust::Str direction) {
  odb::dbTechLayerDir dir(s(direction).c_str());
  return flatten_congestion(require_gcell(h)->getDirectionCongestionMap(dir));
}
std::size_t num_obstructions(const OdbDb& h) {
  dbBlock* b = block_of(h);
  return b ? b->getObstructions().size() : 0;
}
std::size_t clear_obstructions(const OdbDb& h) {
  dbBlock* b = block_of(h);
  if (!b) return 0;
  std::vector<dbObstruction*> obs(b->getObstructions().begin(), b->getObstructions().end());
  for (dbObstruction* o : obs) dbObstruction::destroy(o);
  return obs.size();
}
rust::String bterm_direction(const OdbDb& h, rust::Str bterm) {
  dbBlock* b = block_of(h);
  dbBTerm* bt = b ? b->findBTerm(s(bterm).c_str()) : nullptr;
  if (!bt) return rust::String();
  return rust::String(std::string(bt->getIoType().getString()));  // INPUT/OUTPUT/INOUT/…
}
std::uint64_t total_wire_length(const OdbDb& h) {
  dbBlock* b = block_of(h);
  if (!b) return 0;
  std::uint64_t total = 0;
  for (dbNet* n : b->getNets()) {
    odb::dbWire* w = n->getWire();
    if (w) total += w->getLength();
  }
  return total;
}
// One entry per net, in `getNets()` order (the order `nth_net_name` counts): the net's routed
// wire length as `dbWire::getLength` sums it — every non-via shape's |dx - dy| — or -1 when the
// net has no wire.
rust::Vec<int64_t> net_wire_lengths(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (dbNet* n : b->getNets()) {
    odb::dbWire* w = n->getWire();
    out.push_back(w ? static_cast<int64_t>(w->getLength()) : -1);
  }
  return out;
}
// ---- net traversal + connectivity graph (instrumentation core) ---------------
static dbNet* find_net(const OdbDb& h, rust::Str net) {
  dbBlock* b = block_of(h);
  return b ? b->findNet(s(net).c_str()) : nullptr;
}
rust::String nth_net_name(const OdbDb& h, std::size_t i) {
  dbBlock* b = block_of(h);
  if (!b) return rust::String();
  std::size_t k = 0;
  for (dbNet* n : b->getNets()) {
    if (k++ == i) return rust::String(n->getName());
  }
  return rust::String();
}
rust::String net_sigtype(const OdbDb& h, rust::Str net) {
  dbNet* n = find_net(h, net);
  return rust::String(n ? std::string(n->getSigType().getString()) : std::string());  // SIGNAL/POWER/…
}
bool net_is_special(const OdbDb& h, rust::Str net) {
  dbNet* n = find_net(h, net);
  return n ? n->isSpecial() : false;
}
std::size_t num_net_iterms(const OdbDb& h, rust::Str net) {
  dbNet* n = find_net(h, net);
  return n ? n->getITerms().size() : 0;
}
rust::String nth_net_iterm(const OdbDb& h, rust::Str net, std::size_t i) {
  dbNet* n = find_net(h, net);
  if (!n) return rust::String();
  std::size_t k = 0;
  for (dbITerm* t : n->getITerms()) {
    if (k++ == i) return rust::String(t->getInst()->getName() + "/" + t->getMTerm()->getName());
  }
  return rust::String();
}
std::size_t num_net_bterms(const OdbDb& h, rust::Str net) {
  dbNet* n = find_net(h, net);
  return n ? n->getBTerms().size() : 0;
}
rust::String nth_net_bterm(const OdbDb& h, rust::Str net, std::size_t i) {
  dbNet* n = find_net(h, net);
  if (!n) return rust::String();
  std::size_t k = 0;
  for (dbBTerm* bt : n->getBTerms()) {
    if (k++ == i) return rust::String(bt->getName());
  }
  return rust::String();
}
// ── coloured regular wiring in DEF ─────────────────────────────────────────
// The rule, as DEF 5.8 writes regular wiring: after a path's first point, each point, via and patch
// may carry the mask of the shape it adds: `[MASK n] ( x y [ext] )`, `[MASK tcb] via`,
// `[MASK n] RECT ( dx1 dy1 dx2 dy2 )`. upstream's DEF writer (the pinned odb) gets three of these
// wrong (OpenROAD #12271): a coloured patch comes out `RECT MASK <raw byte>` (the colour streamed as
// a char, and after RECT), which read_def rejects; a point's mask is written only on every other
// point and never on a point with an extension, so colours are lost; and the mask is glued to the
// previous `)`. The fix writes the wiring of every net that carries a colour again, from the db,
// with this writer, and puts it in place of upstream's text for that net; a net with no colour is
// left exactly as upstream wrote it. Public odb API only, no upstream source changed. Same result as
// the fix patch we carry in the -vyges OpenROAD build (upstream-fix 0018).
// Pinned by tests/def_wire_masks.rs.
static bool wire_has_colour(odb::dbWire* w) {
  odb::dbWireDecoder d;
  for (d.begin(w);;) {
    const odb::dbWireDecoder::OpCode op = d.next();
    if (op == odb::dbWireDecoder::END_DECODE) return false;
    if (d.getColor().has_value() || d.getViaColor().has_value()) return true;
  }
}

// The DEF text of a net's regular wiring, exactly what follows its connections and properties up
// to the first trailing property: "\n      + ROUTED M1 ( x y ) ..." (empty without a wire).
// `colour` false drops every mask (the form upstream writes for an uncoloured net).
static std::string wire_def_text(odb::dbNet* net, bool colour) {
  odb::dbWire* w = net->getWire();
  if (!w) return std::string();
  odb::dbTechNonDefaultRule* ndr = net->getNonDefaultRule();
  std::string o;
  odb::dbWireDecoder d;
  odb::dbWireType prev_type = odb::dbWireType::NONE;
  int points = 0, paths = 0, px = 0, py = 0, prev_junction = -1;
  bool have_prev = false, virtual_next = false;
  const auto n = [](int v) { return std::to_string(v); };
  // DEF distances are the block's DEF units, as upstream scales them (truncating)
  odb::dbBlock* blk = net->getBlock();
  const double f = static_cast<double>(blk->getDefUnits()) / static_cast<double>(blk->getDbUnitsPerMicron());
  const auto dd = [f](int v) { return static_cast<int>(static_cast<double>(v) * f); };
  const auto wrap = [&]() {
    if ((++points & 7) == 0) o += "\n    ";
  };
  for (d.begin(w);;) {
    const odb::dbWireDecoder::OpCode op = d.next();
    const std::optional<uint8_t> c = colour ? d.getColor() : std::nullopt;
    const std::optional<odb::dbWireDecoder::ViaColor> vc = colour ? d.getViaColor() : std::nullopt;
    switch (op) {
      case odb::dbWireDecoder::PATH:
      case odb::dbWireDecoder::SHORT:
      case odb::dbWireDecoder::VWIRE:
      case odb::dbWireDecoder::JUNCTION: {
        // a virtual wire back to the junction just left continues the path with a VIRTUAL point
        if (op == odb::dbWireDecoder::VWIRE && d.getJunctionValue() == prev_junction) {
          virtual_next = true;
          break;
        }
        odb::dbWireType t = d.getWireType();
        if (net->getWireType() == odb::dbWireType::FIXED) t = odb::dbWireType::FIXED;
        o += (paths == 0 || t != prev_type) ? std::string("\n      + ") + t.getString() + " " : std::string("\n      NEW ");
        o += d.getLayer()->getName();
        if (ndr && d.peek() != odb::dbWireDecoder::RULE) o += " TAPER";
        prev_type = t;
        points = 0;
        prev_junction = -1;
        virtual_next = false;
        ++paths;
        break;
      }
      case odb::dbWireDecoder::POINT:
      case odb::dbWireDecoder::POINT_EXT: {
        int x, y, e = 0;
        const bool ext = op == odb::dbWireDecoder::POINT_EXT;
        if (ext) d.getPoint(x, y, e); else d.getPoint(x, y);
        x = dd(x);
        y = dd(y);
        e = dd(e);
        wrap();
        if (virtual_next) {
          o += " VIRTUAL ( " + n(x) + " " + n(y) + " )";
          virtual_next = false;
        } else {
          const std::string tail = ext ? " " + n(e) + " )" : std::string(" )");
          std::string pt;
          if (points == 1 || !have_prev) pt = " ( " + n(x) + " " + n(y) + tail;
          else if (ext && x == px && y == py) pt = " ( * *" + tail;
          else if (x == px) pt = " ( * " + n(y) + tail;
          else if (y == py) pt = " ( " + n(x) + " *" + tail;
          if (points > 1 && c && !pt.empty()) o += " MASK " + n(*c);
          o += pt;
        }
        px = x;
        py = y;
        have_prev = true;
        prev_junction = d.getJunctionId();
        break;
      }
      case odb::dbWireDecoder::VIA:
      case odb::dbWireDecoder::TECH_VIA: {
        wrap();
        o += " ";
        if (vc) o += "MASK " + n(vc->top_color) + n(vc->cut_color) + n(vc->bottom_color) + " ";
        if (op == odb::dbWireDecoder::TECH_VIA) {
          o += d.getTechVia()->getName();
        } else {
          odb::dbVia* v = d.getVia();
          if (v->isViaRotated()) {
            o += v->getTechVia() ? v->getTechVia()->getName() : v->getBlockVia()->getName();
            o += std::string(" ") + v->getOrient().getString();
          } else {
            o += v->getName();
          }
        }
        break;
      }
      case odb::dbWireDecoder::RULE: {
        if (points == 0) {
          odb::dbTechNonDefaultRule* taper = d.getRule()->getNonDefaultRule();
          if (ndr == nullptr || ndr != taper) o += std::string(" TAPERRULE ") + taper->getName() + " ";
        }
        break;
      }
      case odb::dbWireDecoder::RECT: {
        int x1, y1, x2, y2;
        d.getRect(x1, y1, x2, y2);
        x1 = dd(x1);
        y1 = dd(y1);
        x2 = dd(x2);
        y2 = dd(y2);
        wrap();
        if (c) o += " MASK " + n(*c);
        o += " RECT ( " + n(x1) + " " + n(y1) + " " + n(x2) + " " + n(y2) + " ) ";
        break;
      }
      case odb::dbWireDecoder::ITERM:
      case odb::dbWireDecoder::BTERM:
        break;
      case odb::dbWireDecoder::END_DECODE:
        return o;
    }
  }
}

rust::String net_wire_def_text(const OdbDb& h, rust::Str net, bool colour) {
  odb::dbNet* nt = require_block(h)->findNet(s(net).c_str());
  if (!nt) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  return rust::String(wire_def_text(nt, colour));
}

// Replace, in a DEF upstream wrote, the wiring of every regular net that carries a colour.
// Returns how many nets were rewritten; throws when a coloured net's wiring cannot be found where
// upstream puts it (the text is then not ours to patch).
static std::size_t fix_def_coloured_wiring(dbBlock* b, const std::string& path) {
  std::vector<odb::dbNet*> todo;
  for (odb::dbNet* net : b->getNets())
    if (!net->isSpecial() && net->getWire() && wire_has_colour(net->getWire())) todo.push_back(net);
  if (todo.empty()) return 0;
  std::string text;
  {
    std::ifstream in(path, std::ios::binary);
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  const std::size_t nets_at = text.find("\nNETS ");
  if (nets_at == std::string::npos) throw std::runtime_error("vyges-opendb: DEF has no NETS section: " + path);
  // net entry start -> net, for the coloured nets, by name as upstream writes it
  std::map<std::string, odb::dbNet*> by_name;
  for (odb::dbNet* net : todo) by_name[net->getName()] = net;
  std::string out;
  out.reserve(text.size() + 1024);
  std::size_t at = 0, done = 0;
  std::size_t pos = nets_at;
  const std::size_t nets_end = text.find("\nEND NETS", nets_at);
  while (true) {
    const std::size_t e = text.find("\n    - ", pos);
    if (e == std::string::npos || e > nets_end) break;
    const std::size_t name_at = e + 7;
    std::size_t name_end = name_at;
    while (name_end < text.size() && text[name_end] != ' ' && text[name_end] != '\n') ++name_end;
    const std::string name = text.substr(name_at, name_end - name_at);
    const std::size_t entry_end = text.find(" ;\n", name_end);
    auto it = by_name.find(name);
    if (it != by_name.end() && entry_end != std::string::npos) {
      const std::size_t wire_at = text.find("\n      + ", name_end);
      if (wire_at == std::string::npos || wire_at > entry_end)
        throw std::runtime_error("vyges-opendb: no wiring found for coloured net " + name + " in " + path);
      std::size_t wire_end = entry_end;
      for (const char* p : {" + SOURCE ", " + FIXEDBUMP", " + WEIGHT ", " + PROPERTY "}) {
        const std::size_t k = text.find(p, wire_at);
        if (k != std::string::npos && k < wire_end) wire_end = k;
      }
      out.append(text, at, wire_at - at);
      out += wire_def_text(it->second, true);
      at = wire_end;
      ++done;
    }
    pos = entry_end == std::string::npos ? name_end : entry_end;
  }
  if (done != todo.size())
    throw std::runtime_error("vyges-opendb: " + std::to_string(todo.size() - done)
                             + " coloured net(s) not found in the NETS section of " + path);
  out.append(text, at, std::string::npos);
  std::ofstream o(path, std::ios::binary | std::ios::trunc);
  o << out;
  if (!o) throw std::runtime_error("vyges-opendb: could not rewrite " + path);
  return done;
}

void write_def(const OdbDb& h, rust::Str path) {
  dbBlock* b = require_block(h);
  // the OdbDb owns its logger; DefOut wants a non-const Logger* (logically mutable, like h.db).
  odb::DefOut writer(const_cast<utl::Logger*>(&h.logger));
  if (!writer.writeBlock(b, s(path).c_str())) {
    throw std::runtime_error("vyges-opendb: DEF write failed: " + s(path));
  }
  fix_def_coloured_wiring(b, s(path));
}
// Read a DEF into the db. mode: "default" (design from scratch), "floorplan" (update existing
// COMPONENTS/PINS/DIEAREA/TRACKS/ROWS/NETS — this is Odb.ApplyDEFTemplate), "incremental"
// (update COMPONENTS/PINS). Non-default modes require an existing design (chip + libs).
// ⛔ **Reading LEF was the last thing only OpenROAD could do.** `read_def` needed a tech and libs
// that nothing on our side could create, so every chain had to start from an OpenROAD-built `.odb`.
//
// 🔑 **Transcribes `read_lef`'s own rule** (`src/OpenRoad.tcl:7` and `OpenRoad.cc:336`): with
// neither `-tech` nor `-library` given, a library is ALWAYS made, and a tech is made only when the
// database has none — so the FIRST LEF read creates the tech and every later one adds a library to
// it. Both names come from the file's own rootname.
//
// ⚠️ `ignore_non_routing_layers` is FALSE, matching `odb::lefin lef_reader(db_, logger_, false)`.
// Passing true silently drops cut and masterslice layers, which a later via search then cannot find.
// ⛔ **Hand-written so the VERILOG HANDOFF does not need `gen-write`.** Both are otherwise
// schema-generated into `generated_write.cc` behind that feature, and `vyges-opendb` is the binary
// `vyges install opendb` ships — gating the whole of it on a mutation feature to reach two setters
// is the wrong trade. `generate-bindings.py` skips any method the hand-written shim already
// exports, so declaring them here MOVES them out of the gated surface rather than duplicating.
//
// 🔑 **Both call the real dbAPI, which matters for the first one:** `dbBTerm::setIoType`
// (`dbBTerm.cpp:310`) is not a field write — it captures the previous flags and calls
// `journal_->updateField`, so an ECO rollback depends on going through it. Writing the flag
// directly would leave the journal blind.
void bterm_set_io_type(const OdbDb& h, rust::Str bterm, rust::Str io_type) {
  dbBlock* b = require_block(h);
  dbBTerm* bt = b->findBTerm(s(bterm).c_str());
  if (!bt) throw std::runtime_error("vyges-opendb: bterm not found: " + s(bterm));
  bt->setIoType(odb::dbIoType(s(io_type).c_str()));
}

// ⚠️ **`def_units_` is NOT the database scale.** `getDbUnitsPerMicron` returns `dbu_per_micron_`,
// which `dbBlock` takes from the TECH when the block is created (`dbBlock.cpp:2953`) — so micron
// conversions work without this. What `setDefUnits` sets is the DEF output units, default 100;
// `Verilog2db::makeBlock` passes `tech->getLefUnits()` so a written DEF says 1000 on sky130 rather
// than 100. It is serialized and compared, so it is part of database equality.
void block_set_def_units(const OdbDb& h, int32_t units) {
  require_block(h)->setDefUnits(units);
}

// ⛔ **OUR FIX FOR OpenROAD #12176, in our layer — not a source patch, and not upstream's behaviour.**
// The rule, as LEF58_MINIMUMCUT writes it: a rule given as `MINIMUMCUT CUTCLASS <class> <n> ...`
// counts cuts PER CUT CLASS. upstream's LEF reader (the pinned odb) records each class's count on
// the rule but never sets the rule's per-cut-class flag, so any reader that asks
// `isPerCutClass()` (the reference router's tech conversion does) treats it as a plain rule.
// The fix sets the flag exactly when the reader recorded at least one class count, i.e. exactly
// where the reader parsed a CUTCLASS. Same result as the fix patch we carry in the -vyges
// OpenROAD build (upstream-fix 0003), done with public odb API so no upstream source ships.
//
// 🔑 **Only for a tech THIS read created.** lefin reads LAYER statements only while it is creating
// a tech; a library-only read touches no layer rule, and a tech that came from an `.odb` keeps
// what the tool that wrote it decided.
// ⚠️ A divergence from the CLEAN reference on one field: a gate that dumps `isPerCutClass` for
// such a rule must be scored against the fixed build. Remove when upstream merges a fix.
// Pinned by tests/mincut_per_cut_class.rs.
static void fix_min_cut_per_cut_class(odb::dbTech* tech) {
  if (tech == nullptr) return;
  for (odb::dbTechLayer* layer : tech->getLayers()) {
    for (odb::dbTechLayerMinCutRule* rule : layer->getTechLayerMinCutRules()) {
      if (!rule->getCutClassCutsMap().empty()) rule->setPerCutClass(true);
    }
  }
}

// The rule, as LEF 5.8 writes it: a macro's PIN PORT and OBS geometry may say which mask of a
// multi-patterned layer a rectangle is on (`RECT MASK n pt pt ;`). upstream's LEF reader (the
// pinned odb) parses the number and drops it, so every cell box reads back as mask 0 and a
// coloured library looks uncoloured to anything that asks dbBox::getLayerMask() (the colour step
// anchoring routing on cell pins, a check of cell metal against its mask).
// The fix re-reads the LEF's MACRO geometry and sets the mask on the box lefin created for each
// `RECT MASK n`, matched by master, pin (or OBS), layer and rectangle; only a box still at mask 0
// is set, so a later upstream fix (or a box set otherwise) is never overwritten. Public odb API
// only. ⚠️ RECT ITERATE, PATH and POLYGON MASK are not mapped (they are not boxes one for one).
// Returns {boxes set, RECT MASK statements with no box to set}. Pinned by
// tests/macro_rect_masks.rs. Carried, not upstreamed (colour support is out of upstream's scope);
// the -vyges OpenROAD build carries the same fix in its LEF reader.
static std::array<std::size_t, 2> fix_macro_rect_masks(odb::dbDatabase* db, const std::string& path) {
  std::array<std::size_t, 2> out{0, 0};
  std::ifstream in(path);
  if (!in) return out;
  // tokens, # comments dropped, ';' its own token, quoted strings kept whole
  std::vector<std::string> tok;
  std::string line;
  while (std::getline(in, line)) {
    std::size_t i = 0;
    while (i < line.size()) {
      char c = line[i];
      if (c == '#') break;
      if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
      if (c == ';') { tok.emplace_back(";"); ++i; continue; }
      if (c == '"') {
        std::size_t j = line.find('"', i + 1);
        if (j == std::string::npos) j = line.size() - 1;
        tok.emplace_back(line.substr(i, j - i + 1));
        i = j + 1;
        continue;
      }
      std::size_t j = i;
      while (j < line.size() && !std::isspace(static_cast<unsigned char>(line[j])) && line[j] != ';') ++j;
      tok.emplace_back(line.substr(i, j - i));
      i = j;
    }
  }
  odb::dbMaster* master = nullptr;
  std::string macro, pin, layer;
  bool in_port = false, in_obs = false;
  auto num = [](const std::string& t, double& v) {
    try { std::size_t k = 0; v = std::stod(t, &k); return k == t.size(); } catch (...) { return false; }
  };
  for (std::size_t i = 0; i < tok.size(); ++i) {
    const std::string& t = tok[i];
    const std::string next = i + 1 < tok.size() ? tok[i + 1] : std::string();
    if (macro.empty()) {
      if (t == "MACRO" && !next.empty()) { macro = next; master = db->findMaster(macro.c_str()); ++i; }
      continue;
    }
    if (t == "END") {
      if (in_port || in_obs) { in_port = in_obs = false; layer.clear(); }
      else if (!pin.empty() && next == pin) { pin.clear(); ++i; }
      else if (next == macro) { macro.clear(); master = nullptr; ++i; }
      continue;
    }
    if (!in_port && !in_obs) {
      if (t == "PIN" && pin.empty() && !next.empty()) { pin = next; ++i; }
      else if (t == "PORT" && !pin.empty()) in_port = true;
      else if (t == "OBS") in_obs = true;
      continue;
    }
    if (t == "LAYER" && !next.empty()) { layer = next; ++i; continue; }
    if (t != "RECT" || next != "MASK" || i + 7 >= tok.size()) continue;
    double m = 0, v[4];
    if (!num(tok[i + 2], m) || !num(tok[i + 3], v[0]) || !num(tok[i + 4], v[1]) || !num(tok[i + 5], v[2])
        || !num(tok[i + 6], v[3])) continue;
    i += 6;
    bool set = false;
    odb::dbTech* tech = master ? master->getLib()->getTech() : nullptr;
    odb::dbTechLayer* l = tech ? tech->findLayer(layer.c_str()) : nullptr;
    if (l) {
      const double f = tech->getDbUnitsPerMicron();
      const odb::Rect want(static_cast<int>(std::lround(std::min(v[0], v[2]) * f)), static_cast<int>(std::lround(std::min(v[1], v[3]) * f)),
                           static_cast<int>(std::lround(std::max(v[0], v[2]) * f)), static_cast<int>(std::lround(std::max(v[1], v[3]) * f)));
      auto try_box = [&](odb::dbBox* b) {
        if (set || b->isVia() || b->getTechLayer() != l || b->getLayerMask() != 0 || b->getBox() != want) return;
        b->setLayerMask(static_cast<uint32_t>(m));
        set = true;
      };
      if (in_obs) {
        for (odb::dbBox* b : master->getObstructions()) try_box(b);
      } else if (odb::dbMTerm* mt = master->findMTerm(pin.c_str())) {
        for (odb::dbMPin* p : mt->getMPins())
          for (odb::dbBox* b : p->getGeometry()) try_box(b);
      }
    }
    ++out[set ? 0 : 1];
  }
  return out;
}

rust::Vec<uint64_t> lef_apply_macro_masks(const OdbDb& h, rust::Str lef_path) {
  const auto r = fix_macro_rect_masks(h.db, s(lef_path));
  rust::Vec<uint64_t> out;
  out.push_back(r[0]);
  out.push_back(r[1]);
  return out;
}

void read_lef(const OdbDb& h, rust::Str lef_path) {
  odb::dbDatabase* db = h.db;
  std::string path = s(lef_path);
  // lib_name = [file rootname [file tail $filename]]
  std::string base = path;
  const size_t slash = base.find_last_of('/');
  if (slash != std::string::npos) base = base.substr(slash + 1);
  const size_t dot = base.find_last_of('.');
  if (dot != std::string::npos && dot > 0) base = base.substr(0, dot);

  odb::lefin reader(db, const_cast<utl::Logger*>(&h.logger), false);
  odb::dbTech* tech = db->getTech();
  // ⚠️ The returned LIBRARY is not a success flag: odb creates it lazily at the first MACRO, so a
  // technology-only LEF (layers, vias, no masters) returns null having read everything. OpenROAD's
  // `readLef` ignores the return for the same reason; a real LEF error is raised through the
  // logger (ODB-289) and throws on its own.
  if (!tech) {
    reader.createTechAndLib(base.c_str(), base.c_str(), path.c_str());
    if (!db->getTech())
      throw std::runtime_error("vyges-opendb: could not read tech from LEF: " + path);
    fix_min_cut_per_cut_class(db->getTech());
  } else {
    reader.createLib(tech, base.c_str(), path.c_str());
  }
  fix_macro_rect_masks(db, path);
}
// ── a DEF MASK belongs to one shape ────────────────────────────────────────
// The rule, as DEF 5.8 writes regular wiring: `MASK n` is the mask of the one point, via or patch it
// precedes; a shape with none has no mask. The db keeps a wire's colour as a state that holds until
// it is changed, and upstream's DEF reader (the pinned odb) sets that state at each MASK and never
// takes it back, but for the metal colour after a technology via. So a mask runs on into every later
// shape of the net that has none: the next point, the next path on another layer, the next via.
// The fix encodes the wiring of each net that carries a colour again, with each mask set before its
// shape and cleared after it. Public odb API only. Pinned by tests/def_partial_masks.rs.

// The colour ops' numbers in the wire's op stream (`dbWire::getOpcode`, low five bits): upstream's
// decoder consumes them, so only the stream tells `MASK 1 ( a ) MASK 1 ( b )` from `MASK 1 ( a ) ( b )`.
static constexpr int kWireOpMask = 0x1f, kWireOpColor = 16, kWireOpViaColor = 17;

// One wire, encoded again with its masks one shape long. Throws on an op the DEF reader does not
// make, before the wire is touched.
static void wire_masks_per_shape(odb::dbWire* w) {
  struct Item {
    odb::dbWireDecoder::OpCode op;
    odb::dbTechLayer* layer = nullptr;
    odb::dbTechLayerRule* rule = nullptr;
    odb::dbWireType type = odb::dbWireType::NONE;
    odb::dbTechVia* tech_via = nullptr;
    odb::dbVia* via = nullptr;
    int id = 0, junction = 0, a = 0, b = 0, c = 0, d = 0;
    int colour = 0, via_colour = 0;
  };
  std::vector<Item> items;
  odb::dbWireDecoder d;
  d.begin(w);
  int at = 0;  // the next entry of the op stream not looked at yet
  for (auto op = d.next(); op != odb::dbWireDecoder::END_DECODE; op = d.next()) {
    Item it;
    it.op = op;
    it.id = d.getJunctionId();
    for (; at <= it.id; ++at) {
      const int code = w->getOpcode(at) & kWireOpMask;
      if (code == kWireOpColor) it.colour = w->getData(at);
      if (code == kWireOpViaColor) it.via_colour = w->getData(at);
    }
    switch (op) {
      case odb::dbWireDecoder::PATH:
      case odb::dbWireDecoder::VWIRE:
        it.layer = d.getLayer();
        it.type = d.getWireType();
        if (op == odb::dbWireDecoder::VWIRE) it.junction = d.getJunctionValue();
        break;
      case odb::dbWireDecoder::RULE:
        // the path's own rule, straight after it; a later one repeats it
        if (!items.empty() && (items.back().op == odb::dbWireDecoder::PATH || items.back().op == odb::dbWireDecoder::VWIRE))
          items.back().rule = d.getRule();
        continue;
      case odb::dbWireDecoder::POINT:
        d.getPoint(it.a, it.b);
        break;
      case odb::dbWireDecoder::POINT_EXT:
        d.getPoint(it.a, it.b, it.c);
        break;
      case odb::dbWireDecoder::VIA:
        it.via = d.getVia();
        break;
      case odb::dbWireDecoder::TECH_VIA:
        it.tech_via = d.getTechVia();
        break;
      case odb::dbWireDecoder::RECT:
        d.getRect(it.a, it.b, it.c, it.d);
        break;
      default:
        throw std::runtime_error("vyges-opendb: net " + w->getNet()->getName() + ": wiring op "
                                 + std::to_string(static_cast<int>(op)) + " is not one the DEF reader makes");
    }
    items.push_back(it);
  }
  odb::dbWireEncoder enc;
  enc.begin(w);
  std::map<int, int> junction;  // an entry's number in the old stream -> in the new one
  for (const Item& it : items) {
    const bool metal = it.op == odb::dbWireDecoder::POINT || it.op == odb::dbWireDecoder::POINT_EXT || it.op == odb::dbWireDecoder::RECT;
    const bool via = it.op == odb::dbWireDecoder::VIA || it.op == odb::dbWireDecoder::TECH_VIA;
    if (metal && it.colour) enc.setColor(static_cast<uint8_t>(it.colour));
    if (via && it.via_colour)
      enc.setViaColor((it.via_colour >> 4) & 3, (it.via_colour >> 2) & 3, it.via_colour & 3);
    switch (it.op) {
      case odb::dbWireDecoder::PATH:
        if (it.rule) enc.newPath(it.layer, it.type, it.rule); else enc.newPath(it.layer, it.type);
        break;
      case odb::dbWireDecoder::VWIRE: {
        const int j = junction.at(it.junction);
        if (it.rule) enc.newPathVirtualWire(j, it.layer, it.type, it.rule); else enc.newPathVirtualWire(j, it.layer, it.type);
        break;
      }
      case odb::dbWireDecoder::POINT:
        junction[it.id] = enc.addPoint(it.a, it.b);
        break;
      case odb::dbWireDecoder::POINT_EXT:
        junction[it.id] = enc.addPoint(it.a, it.b, it.c, 0);
        break;
      case odb::dbWireDecoder::VIA:
        junction[it.id] = enc.addVia(it.via);
        break;
      case odb::dbWireDecoder::TECH_VIA:
        junction[it.id] = enc.addTechVia(it.tech_via);
        break;
      default:  // RECT: the only other op kept above
        enc.addRect(it.a, it.b, it.c, it.d);
        break;
    }
    if (metal && it.colour) enc.clearColor();
    if (via && it.via_colour) enc.clearViaColor();
  }
  enc.end();
}

// A wire's op stream, to tell a wire this read made from one that was there before it.
static std::vector<int> wire_stream(odb::dbWire* w) {
  std::vector<int> out;
  odb::dbWireDecoder d;
  int at = 0;
  d.begin(w);
  for (auto op = d.next(); op != odb::dbWireDecoder::END_DECODE; op = d.next())
    for (; at <= d.getJunctionId(); ++at) {
      out.push_back(w->getOpcode(at));
      out.push_back(w->getData(at));
    }
  return out;
}

// The coloured wires of the block's regular nets, by net id, with their streams.
static std::map<uint32_t, std::vector<int>> coloured_wires(dbBlock* b) {
  std::map<uint32_t, std::vector<int>> out;
  if (!b) return out;
  for (dbNet* net : b->getNets())
    if (net->getWire() && wire_has_colour(net->getWire())) out[net->getId()] = wire_stream(net->getWire());
  return out;
}

static void fix_def_mask_carry(dbBlock* b, const std::map<uint32_t, std::vector<int>>& before) {
  if (!b) return;
  for (dbNet* net : b->getNets()) {
    odb::dbWire* w = net->getWire();
    if (!w || !wire_has_colour(w)) continue;
    const auto had = before.find(net->getId());
    if (had != before.end() && had->second == wire_stream(w)) continue;
    wire_masks_per_shape(w);
  }
}

void read_def(const OdbDb& h, rust::Str def_path, rust::Str mode) {
  odb::dbDatabase* db = h.db;
  std::string ms = s(mode);
  odb::defin::MODE m = odb::defin::DEFAULT;
  if (ms == "floorplan") {
    m = odb::defin::FLOORPLAN;
  } else if (ms == "incremental") {
    m = odb::defin::INCREMENTAL;
  }
  odb::dbChip* chip = db->getChip();
  if (!chip) {
    if (m != odb::defin::DEFAULT) {
      throw std::runtime_error("vyges-opendb: no existing design for a floorplan/incremental DEF update");
    }
    chip = odb::dbChip::create(db, db->getTech());  // fresh chip (DEFAULT import into a tech-only db)
  }
  std::vector<odb::dbLib*> libs;
  for (odb::dbLib* lib : db->getLibs()) {
    libs.push_back(lib);
  }
  // a wire that was there before (an update of a design) already holds its colours as the db means them
  const auto before = coloured_wires(chip->getBlock());
  odb::defin reader(db, const_cast<utl::Logger*>(&h.logger), m);
  reader.readChip(libs, s(def_path).c_str(), chip);
  fix_def_mask_carry(chip->getBlock(), before);
}
void place_bterm(const OdbDb& h, rust::Str bterm, rust::Str layer, int32_t x1, int32_t y1,
                 int32_t x2, int32_t y2) {
  dbBlock* b = require_block(h);
  dbBTerm* bt = b->findBTerm(s(bterm).c_str());
  if (!bt) throw std::runtime_error("vyges-opendb: bterm not found: " + s(bterm));
  dbTech* tech = b->getTech();
  dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("vyges-opendb: tech layer not found: " + s(layer));
  dbBPin* bpin = dbBPin::create(bt);
  dbBox::create(bpin, l, x1, y1, x2, y2);
  bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
}
void connect(const OdbDb& h, rust::Str inst, rust::Str pin, rust::Str net) {
  dbNet* n = require_block(h)->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  require_iterm(h, inst, pin)->connect(n);
}
void disconnect(const OdbDb& h, rust::Str inst, rust::Str pin) {
  require_iterm(h, inst, pin)->disconnect();
}
// `dbBTerm::connect(net)`: the port moves onto `net` (off any net it was on).
void bterm_connect(const OdbDb& h, rust::Str bterm, rust::Str net) {
  dbBlock* b = require_block(h);
  dbBTerm* bt = b->findBTerm(s(bterm).c_str());
  if (!bt) throw std::runtime_error("vyges-opendb: port not found: " + s(bterm));
  dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  bt->connect(n);
}
std::size_t check_3dblox(const OdbDb& h) {
  if (!h.db->getChip()) throw std::runtime_error("vyges-opendb: no top chip to check");
  // Delegates to vyges::check_3dblox, which is compiled into libodb — see src/lint3d.h for why
  // odb::Checker is not constructed here.
  return vyges::check_3dblox(h.db, const_cast<utl::Logger*>(&h.logger));
}
// ---- 3D / chiplet construction ---------------------------------------------------------------
// odb's dbChip* creation statics. Unlike the read surface these cannot be generated: the
// signatures are heterogeneous (dbChipConn takes two std::vector<dbChipInst*> paths), so they
// follow the hand-written pattern of create_inst/create_net above. Objects are addressed by
// name in and out, so no odb pointer crosses the boundary.

static odb::dbChip::ChipType chip_type_of(rust::Str t) {
  const std::string v = s(t);
  if (v == "DIE") return odb::dbChip::ChipType::DIE;
  if (v == "RDL") return odb::dbChip::ChipType::RDL;
  if (v == "IP") return odb::dbChip::ChipType::IP;
  if (v == "SUBSTRATE") return odb::dbChip::ChipType::SUBSTRATE;
  if (v == "HIER") return odb::dbChip::ChipType::HIER;
  throw std::runtime_error("vyges-opendb: unknown chip type: " + v
                           + " (DIE|RDL|IP|SUBSTRATE|HIER)");
}

static odb::dbChipRegion::Side region_side_of(rust::Str t) {
  const std::string v = s(t);
  if (v == "FRONT") return odb::dbChipRegion::Side::FRONT;
  if (v == "BACK") return odb::dbChipRegion::Side::BACK;
  if (v == "INTERNAL") return odb::dbChipRegion::Side::INTERNAL;
  if (v == "INTERNAL_EXT") return odb::dbChipRegion::Side::INTERNAL_EXT;
  throw std::runtime_error("vyges-opendb: unknown region side: " + v
                           + " (FRONT|BACK|INTERNAL|INTERNAL_EXT)");
}

// Local lookups rather than the generated resolvers: this file is hand-written and should not
// depend on generator output, and each is one call on the public API.
static odb::dbChipRegion* find_region(const OdbDb& h, rust::Str chip, rust::Str region);
static odb::dbChipInst* find_chip_inst(const OdbDb& h, rust::Str chip, rust::Str inst);

static odb::dbChip* require_chip(const OdbDb& h, rust::Str name) {
  odb::dbChip* c = h.db->findChip(s(name).c_str());
  if (!c) throw std::runtime_error("vyges-opendb: chip not found: " + s(name));
  return c;
}

static odb::dbChipRegion* find_region(const OdbDb& h, rust::Str chip, rust::Str region) {
  return require_chip(h, chip)->findChipRegion(s(region));
}
static odb::dbChipInst* find_chip_inst(const OdbDb& h, rust::Str chip, rust::Str inst) {
  return require_chip(h, chip)->findChipInst(s(inst));
}

void chip_create(const OdbDb& h, rust::Str name, rust::Str tech, rust::Str chip_type) {
  // Per-chip dbTech is the load-bearing fact of the 3D model — it is what lets dies from
  // different processes coexist — so the tech is selectable by name. Empty means the database's
  // default, which is the single-process case.
  odb::dbTech* t = nullptr;
  if (tech.empty()) {
    // A chip may legitimately have no tech — upstream creates the design top that way
    // (3dblox.cpp createDesignTopChiplet), and a geometry-only read has no LEF to give it one.
    // With one technology in the database it is that one (the single-process case); with several,
    // none — `getTech()` is an error in a multi-tech database (ODB-0432), and upstream passes null.
    t = h.db->getTechs().size() == 1 ? *h.db->getTechs().begin() : nullptr;
  } else {
    t = h.db->findTech(s(tech).c_str());
    if (!t) throw std::runtime_error("vyges-opendb: tech not found: " + s(tech));
  }
  if (!odb::dbChip::create(h.db, t, s(name), chip_type_of(chip_type)))
    throw std::runtime_error("vyges-opendb: chip_create failed (duplicate name?): " + s(name));
}

// ⛔ **The generator skips `setBusDelimiters`** — it takes two chars rather than one scalar, so it
// sits in the registry as Unimpl. It is not optional for a design built from Verilog:
// `Verilog2db::makeBlock` calls `block_->setBusDelimiters('[', ']')` immediately after creating the
// block (`dbReadVerilog.cc:266`), and without it bus names do not round-trip — `a[3]` written back
// is not the name anything else looks up.
//
// ⚠️ The sibling call there, `setDefUnits(tech->getLefUnits())`, is already bridged as
// `block_set_def_units`; both are needed and neither is implied by block creation.
void block_set_bus_delimiters(const OdbDb& h, rust::Str left, rust::Str right) {
  dbBlock* b = require_block(h);
  const std::string l = s(left), r = s(right);
  if (l.size() != 1 || r.size() != 1)
    throw std::runtime_error("vyges-opendb: bus delimiters must be one character each");
  b->setBusDelimiters(l[0], r[0]);
}
void chip_block_create(const OdbDb& h, rust::Str chip, rust::Str name) {
  // A chip carries its own dbBlock — the die's design. The TOP chip needs one for the
  // block-level accessors to resolve through it, and a die needs one to hold the instances its
  // bumps wrap. Separate from chip_create because not every chip needs one.
  if (!odb::dbBlock::create(require_chip(h, chip), s(name).c_str()))
    throw std::runtime_error("vyges-opendb: chip_block_create failed: " + s(name));
}

void chip_inst_create(const OdbDb& h, rust::Str parent_chip, rust::Str master_chip,
                      rust::Str name) {
  // ORDER MATTERS: dbChipInst::create derives the region and bump instances from the MASTER
  // chip's regions and bumps as they exist right now. Regions added to the master afterwards
  // are silently not instantiated for this inst.
  odb::dbChip* parent = require_chip(h, parent_chip);
  odb::dbChip* master = require_chip(h, master_chip);
  if (!odb::dbChipInst::create(parent, master, s(name)))
    throw std::runtime_error("vyges-opendb: chip_inst_create failed: " + s(name));
}

void chip_region_create(const OdbDb& h, rust::Str chip, rust::Str name, rust::Str side,
                        rust::Str layer) {
  odb::dbChip* c = require_chip(h, chip);
  odb::dbTech* t = c->getTech();
  odb::dbTechLayer* l = nullptr;
  if (!layer.empty()) {
    if (!t) throw std::runtime_error("vyges-opendb: chip has no tech to resolve a layer against");
    l = t->findLayer(s(layer).c_str());
    if (!l) throw std::runtime_error("vyges-opendb: tech layer not found: " + s(layer));
  }
  if (!odb::dbChipRegion::create(c, s(name), region_side_of(side), l))
    throw std::runtime_error("vyges-opendb: chip_region_create failed: " + s(name));
}

void chip_region_set_box(const OdbDb& h, rust::Str chip, rust::Str region, int32_t x1, int32_t y1,
                         int32_t x2, int32_t y2) {
  // setBox takes a Rect, which the generated setter surface cannot marshal; without it a region
  // has no footprint and the bump-alignment and connection-region checks have nothing to test.
  odb::dbChipRegion* r = find_region(h, chip, region);
  if (!r) throw std::runtime_error("vyges-opendb: chip region not found: " + s(region));
  r->setBox(odb::Rect(x1, y1, x2, y2));
}

void chip_bump_create(const OdbDb& h, rust::Str chip, rust::Str region, rust::Str inst) {
  // A bump wraps a placed dbInst living in the OWNING CHIP's block, not the top block.
  odb::dbChipRegion* r = find_region(h, chip, region);
  if (!r) throw std::runtime_error("vyges-opendb: chip region not found: " + s(region));
  odb::dbBlock* b = require_chip(h, chip)->getBlock();
  if (!b) throw std::runtime_error("vyges-opendb: chip has no block to hold bump instances: "
                                   + s(chip));
  odb::dbInst* i = b->findInst(s(inst).c_str());
  if (!i) throw std::runtime_error("vyges-opendb: instance not found in chip block: " + s(inst));
  if (!odb::dbChipBump::create(r, i))
    throw std::runtime_error("vyges-opendb: chip_bump_create failed: " + s(inst));
}

void chip_conn_create(const OdbDb& h, rust::Str name, rust::Str parent_chip, rust::Str top_inst,
                      rust::Str top_region, rust::Str bottom_inst, rust::Str bottom_region,
                      int32_t thickness) {
  // odb takes a PATH of chip insts on each side, to name a region inside a nested assembly.
  // This binds the direct case — one hop per side — which is what a bond between two chips in
  // the same parent needs. Deeper paths are expressible upstream and not yet here; that wants a
  // list-valued parameter, and no caller has needed one.
  odb::dbChip* parent = require_chip(h, parent_chip);
  odb::dbChipInst* ti = find_chip_inst(h, parent_chip, top_inst);
  odb::dbChipInst* bi = find_chip_inst(h, parent_chip, bottom_inst);
  if (!ti) throw std::runtime_error("vyges-opendb: chip inst not found: " + s(top_inst));
  if (!bi) throw std::runtime_error("vyges-opendb: chip inst not found: " + s(bottom_inst));
  odb::dbChipRegionInst* tr = ti->findChipRegionInst(s(top_region));
  odb::dbChipRegionInst* br = bi->findChipRegionInst(s(bottom_region));
  if (!tr) throw std::runtime_error("vyges-opendb: region inst not found on " + s(top_inst)
                                    + ": " + s(top_region));
  if (!br) throw std::runtime_error("vyges-opendb: region inst not found on " + s(bottom_inst)
                                    + ": " + s(bottom_region));
  odb::dbChipConn* c = odb::dbChipConn::create(s(name), parent, {ti}, tr, {bi}, br);
  if (!c) throw std::runtime_error("vyges-opendb: chip_conn_create failed: " + s(name));
  c->setThickness(thickness);
}

void chip_net_create(const OdbDb& h, rust::Str chip, rust::Str name) {
  if (!odb::dbChipNet::create(require_chip(h, chip), s(name)))
    throw std::runtime_error("vyges-opendb: chip_net_create failed: " + s(name));
}

void chip_path_create(const OdbDb& h, rust::Str chip, rust::Str name) {
  if (!odb::dbChipPath::create(require_chip(h, chip), s(name).c_str()))
    throw std::runtime_error("vyges-opendb: chip_path_create failed: " + s(name));
}

// ⚠️ A new database forwards its logs too. It did not, so everything read into one — every engine's
// LEF and DEF — bypassed the events trail and wrote to stdout even with a sink installed.
std::unique_ptr<OdbDb> new_db() {
  auto h = std::make_unique<OdbDb>();
  install_log_forwarding(*h);
  return h;
}

void tech_from_lef(const OdbDb& h, rust::Str name, rust::Str lef_path) {
  // A .3dbv points each chiplet at its own APR_tech_file, and a per-chip dbTech is the whole
  // point of the 3D model — it is what lets dies from different processes coexist. lefin is
  // already compiled into this library; it was simply never exposed.
  odb::lefin reader(h.db, const_cast<utl::Logger*>(&h.logger), /*ignore_non_routing_layers=*/false);
  if (!reader.createTech(s(name).c_str(), s(lef_path).c_str()))
    throw std::runtime_error("vyges-opendb: could not create tech `" + s(name) + "` from "
                             + s(lef_path));
  fix_min_cut_per_cut_class(h.db->findTech(s(name).c_str()));
}

void tech_and_lib_from_lef(const OdbDb& h, rust::Str tech_name, rust::Str lib_name, rust::Str lef_path) {
  odb::lefin reader(h.db, const_cast<utl::Logger*>(&h.logger), /*ignore_non_routing_layers=*/false);
  // The library is made lazily, at the LEF's first macro or site: a tech-only LEF returns no lib
  // and still succeeded (the reference ignores the return value) — the technology is the test.
  reader.createTechAndLib(s(tech_name).c_str(), s(lib_name).c_str(), s(lef_path).c_str());
  if (!h.db->findTech(s(tech_name).c_str()))
    throw std::runtime_error("vyges-opendb: could not create tech `" + s(tech_name) + "` from "
                             + s(lef_path));
  fix_min_cut_per_cut_class(h.db->findTech(s(tech_name).c_str()));
  fix_macro_rect_masks(h.db, s(lef_path));
}

bool has_tech(const OdbDb& h, rust::Str name) {
  return h.db != nullptr && h.db->findTech(s(name).c_str()) != nullptr;
}

void lib_from_lef(const OdbDb& h, rust::Str lib_name, rust::Str tech_name, rust::Str lef_path) {
  // `createTech` reads a LEF's LAYERs and stops there; the cell MACROs need `createLib`. A bump
  // map names cell types (MICROBUMP, C4, ...) and those masters live in the `LEF_file` a .3dbv
  // already points at, so loading bumps means reading that LEF rather than inventing geometry.
  odb::dbTech* t = h.db->findTech(s(tech_name).c_str());
  if (!t) throw std::runtime_error("vyges-opendb: tech not found: " + s(tech_name));
  if (h.db->findLib(s(lib_name).c_str())) return;  // idempotent: a LEF read twice is not an error
  odb::lefin reader(h.db, const_cast<utl::Logger*>(&h.logger), /*ignore_non_routing_layers=*/false);
  if (!reader.createLib(t, s(lib_name).c_str(), s(lef_path).c_str()))
    throw std::runtime_error("vyges-opendb: could not create lib `" + s(lib_name) + "` from "
                             + s(lef_path));
  fix_macro_rect_masks(h.db, s(lef_path));
}

void bump_master_create(const OdbDb& h, rust::Str name, int32_t width, int32_t height) {
  // The fallback when no LEF defines a bump cell the map references. Deliberately ZERO-SIZED by
  // default, and that is not laziness: odb takes a bump's position from
  // `inst->getBBox()->getBox().center()` while a bump map records `inst->getOrigin()`. With any
  // other size the two disagree by half the master, so a map written out and read back moves.
  // A zero-sized master makes centre and origin the same point, so the loaded bump sits exactly
  // where the file says.
  odb::dbLib* lib = h.db->findLib("vyges_bumps");
  if (!lib) {
    odb::dbTech* t = h.db->getTech();
    if (!t) throw std::runtime_error("vyges-opendb: no technology to attach a bump library to");
    lib = odb::dbLib::create(h.db, "vyges_bumps", t, '/');
    if (!lib) throw std::runtime_error("vyges-opendb: could not create the bump library");
  }
  if (lib->findMaster(s(name).c_str())) return;  // idempotent
  odb::dbMaster* m = odb::dbMaster::create(lib, s(name).c_str());
  if (!m) throw std::runtime_error("vyges-opendb: bump_master_create failed: " + s(name));
  m->setWidth(width);
  m->setHeight(height);
  m->setType(odb::dbMasterType::COVER_BUMP);
  m->setFrozen();
}

bool iterm_is_output_signal(const OdbDb& h, rust::Str inst, rust::Str pin) {
  // `dbITerm::isOutputSignal(io = true)` — used by the diode placer to find a net's driver.
  // ⚠️ **INOUT counts as an output here**, because the default `io` argument is true and the
  // reference calls it with no argument. Reading it as "OUTPUT only" would miss every pad driver.
  auto* it = gen_iterm(h, inst, pin);
  return it ? it->isOutputSignal() : false;
}

bool bterm_first_pin_location(const OdbDb& h, rust::Str bterm, int32_t& x, int32_t& y) {
  // `dbBTerm::getFirstPinLocation` — the CENTRE of the first placed, non-via pin box.
  // ⚠️ It skips bpins whose placement status is UNPLACED or NONE, so an unplaced port answers
  // false rather than (0,0); the caller must not read the coordinates when this returns false.
  auto* bt = gen_bterm(h, bterm);
  if (!bt) { x = 0; y = 0; return false; }
  int xx = 0, yy = 0;
  const bool ok = bt->getFirstPinLocation(xx, yy);
  x = xx; y = yy;
  return ok;
}

bool mterm_has_diff_area(const OdbDb& h, rust::Str master, rust::Str term) {
  // ⚠️ **A PREDICATE, not the accessor, and that is the transcription.** `dbMTerm::getDiffArea()`
  // returns `vector<pair<double, dbTechLayer*>>`, but the reference
  // (`librelane/scripts/odbpy/check_antenna_properties.py`) only ever asks `len(diff_area)` —
  // whether the LEF states one at all. Marshalling the pairs across the bridge would be more
  // surface for a question nobody asks.
  // ⚠️ odb returns these through an OUT-PARAMETER (`void getDiffArea(vector<...>& data)`), not by
  // value — the Python binding's `len(mterm.getDiffArea())` hides that.
  auto* m = gen_mterm(h, master, term);
  if (!m) return false;
  std::vector<std::pair<double, odb::dbTechLayer*>> data;
  m->getDiffArea(data);
  return !data.empty();
}

bool mterm_has_gate_area(const OdbDb& h, rust::Str master, rust::Str term) {
  // The reference's expression is `getDefaultAntennaModel() and ...getGateArea() or []`, so a
  // missing MODEL and a model with an empty gate-area list are the same answer. Both are "the
  // LEF does not state it".
  auto* m = gen_mterm(h, master, term);
  if (!m || !m->hasDefaultAntennaModel()) return false;
  auto* model = m->getDefaultAntennaModel();
  if (!model) return false;
  std::vector<std::pair<double, odb::dbTechLayer*>> data;
  model->getGateArea(data);
  return !data.empty();
}

void fake_site_create(const OdbDb& h, rust::Str name, int32_t width, int32_t height) {
  // `ICeWall::makeFakeSite` — a site for a pad ring whose LEF defines no IO site of its own.
  //
  // ⛔ The library name is **`FAKE_IO`** and it is not decorative: `kFakeLibraryName` in
  // `ICeWall.h`, found-or-created, so repeated calls land in ONE library rather than accumulating
  // libraries. `skywater130_caravel` and `skywater130_coyote_tc` each call the command twice.
  //
  // 🔑 The class is **PAD**, which is what makes the site usable by `make_io_sites`; a site left
  // at the default class is found by name and then behaves as core.
  //
  // ⚠️ Width and height arrive in DATABASE UNITS. Upstream's Tcl wrapper converts with
  // `ord::microns_to_dbu` before reaching this function, so the conversion belongs at the CLI
  // boundary here too — not in this shim, which is the transcription of the C++ half only.
  odb::dbLib* lib = h.db->findLib("FAKE_IO");
  if (!lib) {
    odb::dbTech* t = h.db->getTech();
    if (!t) throw std::runtime_error("vyges-opendb: no technology to attach the FAKE_IO library to");
    // ⚠️ `'/'` is `dbLib::create`'s DEFAULT hierarchy delimiter, and upstream takes the default by
    // calling the three-argument form. Passing it explicitly is the same call, not a divergence.
    lib = odb::dbLib::create(h.db, "FAKE_IO", t, '/');
    if (!lib) throw std::runtime_error("vyges-opendb: could not create the FAKE_IO library");
  }
  odb::dbSite* site = odb::dbSite::create(lib, s(name).c_str());
  if (!site) throw std::runtime_error("vyges-opendb: fake_site_create failed: " + s(name));
  site->setWidth(width);
  site->setHeight(height);
  site->setClass(odb::dbSiteClass::PAD);
}

void tech_create(const OdbDb& h, rust::Str name) {
  // odb refuses to create a DIE chip without a technology, which is why a .3dbv points each
  // chiplet at its own APR_tech_file. A geometry-only read has no LEF to give it one, so it
  // needs a placeholder: no layers, no rules, only the precision the coordinates are in.
  odb::dbTech* t = odb::dbTech::create(h.db, s(name).c_str());
  if (!t) throw std::runtime_error("vyges-opendb: tech_create failed (one already exists?): "
                                   + s(name));
  // Precision is a database-level property (dbTech only exposes a getter), so the caller sets
  // it via set_dbu_per_micron BEFORE creating the tech.
}

int32_t dbu_per_micron(const OdbDb& h) { return h.db->getDbuPerMicron(); }

void set_dbu_per_micron(const OdbDb& h, int32_t dbu) {
  // A 3Dblox header declares the precision its coordinates are written at, and odb validates
  // the database's dbu against it. Coordinates in those files are microns, so this is what
  // makes the conversion to DBU well defined rather than assumed.
  h.db->setDbuPerMicron(dbu);
}

void chip_net_add_bump(const OdbDb& h, rust::Str chip, rust::Str net, rust::Str chip_inst,
                       rust::Str region, std::size_t bump_index) {
  // Associates a bump INSTANCE with a logical 3D net. The logical-connectivity check compares
  // the nets of physically aligned bump pairs, so without this the check has nothing to
  // disagree about and silently passes on any design.
  odb::dbChip* c = require_chip(h, chip);
  odb::dbChipNet* n = nullptr;
  for (odb::dbChipNet* cand : c->getChipNets()) {
    if (cand->getName() == s(net)) { n = cand; break; }
  }
  if (!n) throw std::runtime_error("vyges-opendb: chip net not found: " + s(net));
  odb::dbChipInst* ci = find_chip_inst(h, chip, chip_inst);
  if (!ci) throw std::runtime_error("vyges-opendb: chip inst not found: " + s(chip_inst));
  odb::dbChipRegionInst* ri = ci->findChipRegionInst(s(region));
  if (!ri) throw std::runtime_error("vyges-opendb: region inst not found: " + s(region));
  std::size_t i = 0;
  for (odb::dbChipBumpInst* b : ri->getChipBumpInsts()) {
    if (i++ == bump_index) { n->addBumpInst(b, {ci}); return; }
  }
  throw std::runtime_error("vyges-opendb: bump index out of range on " + s(chip_inst) + "/"
                           + s(region));
}

void alignment_marker_rule_create(const OdbDb& h, rust::Str master_a, rust::Str master_b,
                                  int32_t tolerance) {
  // The alignment-marker check returns immediately when no rules exist, so a design without
  // one is not "clean" so much as unexamined.
  odb::dbMaster* a = h.db->findMaster(s(master_a).c_str());
  odb::dbMaster* b = h.db->findMaster(s(master_b).c_str());
  if (!a) throw std::runtime_error("vyges-opendb: master not found: " + s(master_a));
  if (!b) throw std::runtime_error("vyges-opendb: master not found: " + s(master_b));
  odb::dbAlignmentMarkerRule* r = odb::dbAlignmentMarkerRule::create(a, b);
  if (!r) throw std::runtime_error("vyges-opendb: alignment_marker_rule_create failed");
  r->setTolerance(tolerance);
}

void set_top_chip(const OdbDb& h, rust::Str chip) {
  // Roots the assembly. dbUnfoldedBuilder::build() starts from dbDatabase::getChip() and walks
  // its chip insts, so with the top chip left pointing elsewhere every unfolded table reads
  // empty and nothing says why.
  h.db->setTopChip(require_chip(h, chip));
}

void construct_unfolded_model(const OdbDb& h) {
  if (!h.db->getChip()) throw std::runtime_error("vyges-opendb: no top chip to unfold");
  // The unfolded tables are derived, not stored: _dbDatabase::operator>> calls this on read.
  // A caller that moves a dbChipInst must call it again, or every unfolded query -- and the
  // 3D linter, which reads through them -- answers from the placement before the move.
  h.db->constructUnfoldedModel();
}
void log_capture_begin(const OdbDb& h) {
  // libodb's default sink writes to STDOUT, which corrupts any caller whose stdout is
  // machine-readable (our JSON subcommands). Capture instead, so the caller decides where the
  // human-readable text goes. utl::Logger's redirect detaches every sink for the duration --
  // including our events forwarder -- and restores them on end, so diagnostics emitted while
  // captured reach the events trail only via whatever the caller does with the returned text.
  //
  // Events-only: leave the permanent redirect first (a second redirect is an error in utl), then
  // capture as usual — which detaches the forwarder, as it always has.
  auto& m = const_cast<OdbDb&>(h);
  if (m.events_only) {
    m.logger.redirectStringEnd();
  }
  m.logger.redirectStringBegin();
}
rust::String log_capture_end(const OdbDb& h) {
  auto& m = const_cast<OdbDb&>(h);
  rust::String out(m.logger.redirectStringEnd());
  if (m.events_only) {
    enter_events_only(m);
  }
  return out;
}
void eco_begin(const OdbDb& h) { odb::dbDatabase::beginEco(require_block(h)); }
void eco_end(const OdbDb& h) { odb::dbDatabase::endEco(require_block(h)); }
void eco_commit(const OdbDb& h) { odb::dbDatabase::commitEco(require_block(h)); }
void eco_undo(const OdbDb& h) { odb::dbDatabase::undoEco(require_block(h)); }
bool eco_empty(const OdbDb& h) { return odb::dbDatabase::ecoEmpty(require_block(h)); }
// `dbNameUniquifyType` by its enumerator's name.
static odb::dbNameUniquifyType uniquify_type(rust::Str uniquify) {
  const std::string u = s(uniquify);
  if (u == "ALWAYS") return odb::dbNameUniquifyType::ALWAYS;
  if (u == "ALWAYS_WITH_UNDERSCORE") return odb::dbNameUniquifyType::ALWAYS_WITH_UNDERSCORE;
  if (u == "IF_NEEDED") return odb::dbNameUniquifyType::IF_NEEDED;
  if (u == "IF_NEEDED_WITH_UNDERSCORE") return odb::dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE;
  throw std::runtime_error("vyges-opendb: unknown uniquify mode: " + u);
}

// An instance pin `inst`/`pin`, or (inst empty) the block terminal `pin`.
static odb::dbObject* term_object(dbBlock* b, rust::Str inst, rust::Str pin) {
  const std::string pin_name = s(pin);
  if (s(inst).empty()) {
    odb::dbBTerm* t = b->findBTerm(pin_name.c_str());
    if (!t) throw std::runtime_error("vyges-opendb: port not found: " + pin_name);
    return t;
  }
  dbInst* i = b->findInst(s(inst).c_str());
  if (!i) throw std::runtime_error("vyges-opendb: instance not found: " + s(inst));
  odb::dbITerm* it = i->findITerm(pin_name.c_str());
  if (!it) throw std::runtime_error("vyges-opendb: pin not found: " + s(inst) + "/" + pin_name);
  return it;
}

static rust::String insert_buffer_at_term(const OdbDb& h, bool after_driver, rust::Str inst,
                                          rust::Str pin, rust::Str master, bool has_loc,
                                          int32_t x, int32_t y, rust::Str buf_base,
                                          rust::Str net_base, rust::Str uniquify) {
  dbBlock* b = require_block(h);
  dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) throw std::runtime_error("vyges-opendb: master not found: " + s(master));
  odb::dbObject* term = term_object(b, inst, pin);
  dbNet* n = term->getObjectType() == odb::dbITermObj ? static_cast<odb::dbITerm*>(term)->getNet()
                                                      : static_cast<odb::dbBTerm*>(term)->getNet();
  if (!n) throw std::runtime_error("vyges-opendb: the terminal has no net");
  const std::string buf_base_s = s(buf_base);
  const std::string net_base_s = s(net_base);
  const odb::Point loc(x, y);
  const odb::Point* at = has_loc ? &loc : nullptr;
  const char* nb = net_base_s.empty() ? ::kDefaultNetBaseName : net_base_s.c_str();
  dbInst* made = after_driver
                     ? n->insertBufferAfterDriver(term, m, at, buf_base_s.c_str(), nb, uniquify_type(uniquify))
                     : n->insertBufferBeforeLoad(term, m, at, buf_base_s.c_str(), nb, uniquify_type(uniquify));
  if (!made) throw std::runtime_error("vyges-opendb: buffer insertion failed on net " + n->getName());
  return rust::String(made->getName());
}

rust::String insert_buffer_after_driver(const OdbDb& h, rust::Str inst, rust::Str pin,
                                        rust::Str master, bool has_loc, int32_t x, int32_t y,
                                        rust::Str buf_base, rust::Str net_base,
                                        rust::Str uniquify) {
  return insert_buffer_at_term(h, true, inst, pin, master, has_loc, x, y, buf_base, net_base, uniquify);
}

rust::String insert_buffer_before_load(const OdbDb& h, rust::Str inst, rust::Str pin,
                                       rust::Str master, bool has_loc, int32_t x, int32_t y,
                                       rust::Str buf_base, rust::Str net_base,
                                       rust::Str uniquify) {
  return insert_buffer_at_term(h, false, inst, pin, master, has_loc, x, y, buf_base, net_base, uniquify);
}

rust::String insert_buffer_before_loads(const OdbDb& h, rust::Str net,
                                        rust::Slice<const rust::String> iterm_insts,
                                        rust::Slice<const rust::String> iterm_pins,
                                        rust::Slice<const rust::String> bterms, rust::Str master,
                                        bool has_loc, int32_t x, int32_t y, rust::Str buf_base,
                                        rust::Str net_base, rust::Str uniquify,
                                        bool loads_on_diff_nets) {
  dbBlock* b = require_block(h);
  dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) throw std::runtime_error("vyges-opendb: master not found: " + s(master));
  if (iterm_insts.size() != iterm_pins.size())
    throw std::runtime_error("vyges-opendb: insert_buffer_before_loads: instance and pin lists differ in length");
  odb::PtrSet<odb::dbObject> loads;
  for (std::size_t k = 0; k < iterm_insts.size(); ++k) {
    const std::string inst_name(iterm_insts[k]);
    const std::string pin_name(iterm_pins[k]);
    dbInst* i = b->findInst(inst_name.c_str());
    if (!i) throw std::runtime_error("vyges-opendb: instance not found: " + inst_name);
    odb::dbITerm* it = i->findITerm(pin_name.c_str());
    if (!it) throw std::runtime_error("vyges-opendb: pin not found: " + inst_name + "/" + pin_name);
    loads.insert(it);
  }
  for (const rust::String& bt : bterms) {
    const std::string name(bt);
    odb::dbBTerm* t = b->findBTerm(name.c_str());
    if (!t) throw std::runtime_error("vyges-opendb: port not found: " + name);
    loads.insert(t);
  }
  if (loads.empty()) throw std::runtime_error("vyges-opendb: insert_buffer_before_loads: no loads");
  dbNet* n = nullptr;
  if (!s(net).empty()) {
    n = b->findNet(s(net).c_str());
    if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  } else {
    // Resizer::insertBufferBeforeLoads with no net: the first load's, in the set's order.
    odb::dbObject* first = *loads.begin();
    n = first->getObjectType() == odb::dbITermObj ? static_cast<odb::dbITerm*>(first)->getNet()
                                                   : static_cast<odb::dbBTerm*>(first)->getNet();
    if (!n) throw std::runtime_error("vyges-opendb: Cannot infer net from loads.");
  }
  const std::string buf_base_s = s(buf_base);
  const std::string net_base_s = s(net_base);
  const odb::dbNameUniquifyType u = uniquify_type(uniquify);
  const odb::Point loc(x, y);
  dbInst* inst = n->insertBufferBeforeLoads(loads, m, has_loc ? &loc : nullptr,
                                            buf_base_s.c_str(),
                                            net_base_s.empty() ? nullptr : net_base_s.c_str(), u,
                                            loads_on_diff_nets);
  if (!inst) throw std::runtime_error("vyges-opendb: Failed to insert buffer before loads for net " + n->getName());
  return rust::String(inst->getName());
}

static dbITerm* require_iterm(dbBlock* b, const std::string& inst, const std::string& pin) {
  dbInst* i = b->findInst(inst.c_str());
  if (!i) throw std::runtime_error("vyges-opendb: instance not found: " + inst);
  dbITerm* it = i->findITerm(pin.c_str());
  if (!it) throw std::runtime_error("vyges-opendb: pin not found: " + inst + "/" + pin);
  return it;
}

// Resizer::eliminateDeadLogic(clean_nets), on the flat db (rsz/src/Resizer.cc). Mark and sweep:
//   roots  = the first driver of each top port's net (ports on a special supply net hidden, as
//            dbNetwork's pin iterator hides them); every leaf whose master is not CORE (macros, pads,
//            CORE_* subtypes) or is dont-touch, or that has a pin on a dont-touch net;
//   mark   = LIFO: for each kept instance, the first driver of every non-supply pin's net;
//   sweep  = unmarked leaves destroyed in block order; then, with clean_nets, every net that is not
//            dont-touch, not special, and has no iterm and no bterm.
// "Driver" is dbNetwork::drivers(net): ONE pin, dbNet::getFirstDriverTerm() (odb's own: not a supply
// net; first non-supply, non-clocked OUTPUT/INOUT iterm, else first INPUT/INOUT bterm).
// Refused on a hierarchical block: the reference walks dbModNets there, which is not modelled.
static bool edl_pg_supply_net(dbNet* n) { return n && n->isSpecial() && n->getSigType().isSupply(); }
static bool edl_pg_supply(dbITerm* it) { return it->getSigType().isSupply() || edl_pg_supply_net(it->getNet()); }

rust::Vec<int64_t> eliminate_dead_logic(const OdbDb& h, bool clean_nets) {
  dbBlock* b = require_block(h);
  if (!b->getTopModule()->getChildren().empty())
    throw std::runtime_error("vyges-opendb: eliminate_dead_logic: hierarchical block (module instances) not modelled");
  std::unordered_set<dbInst*> kept;
  std::vector<dbInst*> queue;
  auto keep = [&](dbInst* i) { if (i && kept.insert(i).second) queue.push_back(i); };
  // A net's driver cannot change during the mark, so each net is resolved once: getFirstDriverTerm
  // scans the net's pins, and resolving it per sink pin is quadratic on reset/clock nets.
  std::unordered_set<dbNet*> resolved;
  auto keep_driver_of = [&](dbNet* n) {
    if (!n || !resolved.insert(n).second) return;
    odb::dbObject* d = n->getFirstDriverTerm();
    if (d && d->getObjectType() == odb::dbITermObj) keep(static_cast<dbITerm*>(d)->getInst());
  };
  for (dbBTerm* bt : b->getBTerms()) {
    if (!bt->getSigType().isSupply() && edl_pg_supply_net(bt->getNet())) continue;  // isSupplyOnlyByNet
    keep_driver_of(bt->getNet());
  }
  for (dbInst* i : b->getInsts()) {
    if (i->getMaster()->getType() != odb::dbMasterType::CORE || i->isDoNotTouch()) {
      keep(i);
      continue;
    }
    for (dbITerm* it : i->getITerms()) {
      if (edl_pg_supply(it)) continue;
      dbNet* n = it->getNet();
      if (n && n->isDoNotTouch()) { keep(i); break; }
    }
  }
  while (!queue.empty()) {
    dbInst* i = queue.back();
    queue.pop_back();
    for (dbITerm* it : i->getITerms()) {
      if (edl_pg_supply(it)) continue;
      keep_driver_of(it->getNet());
    }
  }
  std::vector<dbInst*> dead;
  for (dbInst* i : b->getInsts()) if (!kept.count(i)) dead.push_back(i);
  for (dbInst* i : dead) dbInst::destroy(i);
  int64_t nets_removed = 0;
  if (clean_nets) {
    // The reference destroys while iterating block nets; collecting first removes the same set.
    std::vector<dbNet*> empty;
    for (dbNet* n : b->getNets())
      if (!n->isDoNotTouch() && !n->isSpecial() && n->getITerms().empty() && n->getBTerms().empty())
        empty.push_back(n);
    for (dbNet* n : empty) dbNet::destroy(n);
    nets_removed = static_cast<int64_t>(empty.size());
  }
  rust::Vec<int64_t> r;
  r.push_back(static_cast<int64_t>(dead.size()));
  r.push_back(nets_removed);
  return r;
}

rust::String remove_buffer(const OdbDb& h, rust::Str inst, rust::Str in_pin, rust::Str out_pin) {
  dbBlock* b = require_block(h);
  const std::string inst_name = s(inst);
  dbITerm* in_term = require_iterm(b, inst_name, s(in_pin));
  dbITerm* out_term = require_iterm(b, inst_name, s(out_pin));
  dbNet* in_net = in_term->getNet();
  dbNet* out_net = out_term->getNet();
  if (!in_net) throw std::runtime_error("vyges-opendb: remove_buffer: the input of " + inst_name + " is undriven");
  if (!out_net) {
    dbInst::destroy(b->findInst(inst_name.c_str()));
    return rust::String("");
  }
  odb::dbModNet* in_mod = in_term->getModNet();
  odb::dbModNet* out_mod = out_term->getModNet();
  // A feedthrough: both module nets in one module, one reaching an input port, the other an output.
  const bool feedthrough = in_mod && out_mod && in_mod->getParent() == out_mod->getParent()
                           && in_mod->isConnectedToInputPort() && out_mod->isConnectedToOutputPort();
  dbNet* keep = in_net;
  dbNet* gone = out_net;
  odb::dbModNet* keep_mod = in_mod;
  odb::dbModNet* gone_mod = out_mod;
  if (!feedthrough && in_net->getBTerms().empty() && !out_net->getBTerms().empty()) {
    std::swap(keep, gone);
    std::swap(keep_mod, gone_mod);
  }
  std::string new_name;
  bool rename_net = false;
  std::string new_mod_name;
  bool rename_mod = false;
  if (keep->isDeeperThan(gone)) {
    // A survivor module net on an input port keeps its port's name; the flat net then takes the
    // shallower name only if that name is not the removed module net's own.
    if (!(keep_mod && keep_mod->isConnectedToInputPort())) {
      new_name = gone->getName();
      rename_net = true;
      if (gone_mod) {
        new_mod_name = gone_mod->getName();
        rename_mod = true;
      }
    } else if (!gone_mod || gone_mod->getHierarchicalName() != gone->getName()) {
      new_name = gone->getName();
      rename_net = true;
    }
  }
  in_term->disconnect();
  out_term->disconnect();
  if (keep_mod && gone_mod) {
    keep_mod->mergeModNet(gone_mod);
  } else if (keep_mod) {
    keep_mod->connectTermsOf(gone);
  } else if (gone_mod) {
    keep_mod = gone_mod;
    keep_mod->connectTermsOf(keep);
    new_mod_name = b->getBaseName(keep->getName().c_str());
    rename_mod = true;
  }
  keep->mergeNet(gone);
  dbInst::destroy(b->findInst(inst_name.c_str()));
  if (rename_net) keep->rename(new_name.c_str());
  if (keep_mod && rename_mod) keep_mod->rename(new_mod_name.c_str());
  return rust::String(keep->getName());
}

bool swap_pins(const OdbDb& h, rust::Str inst, rust::Str pin1, rust::Str pin2) {
  dbBlock* b = require_block(h);
  const std::string inst_name = s(inst);
  dbITerm* t1 = require_iterm(b, inst_name, s(pin1));
  dbITerm* t2 = require_iterm(b, inst_name, s(pin2));
  dbNet* net1 = t1->getNet();
  dbNet* net2 = t2->getNet();
  if (!net1 || !net2) return false;
  odb::dbModNet* mod1 = t1->getModNet();
  odb::dbModNet* mod2 = t2->getModNet();
  t1->disconnect();
  t1->connect(net2);
  if (mod2) t1->connect(mod2);
  t2->disconnect();
  t2->connect(net1);
  if (mod1) t2->connect(mod1);
  return true;
}

rust::String make_new_inst_name(const OdbDb& h, rust::Str base, rust::Str uniquify) {
  dbBlock* b = require_block(h);
  const std::string base_s = s(base);
  return rust::String(b->makeNewInstName(nullptr, base_s.c_str(), uniquify_type(uniquify)));
}

rust::String make_new_net_name(const OdbDb& h, rust::Str base, rust::Str uniquify) {
  dbBlock* b = require_block(h);
  const std::string base_s = s(base);
  return rust::String(b->makeNewNetName(nullptr, base_s.c_str(), uniquify_type(uniquify)));
}

bool net_can_merge(const OdbDb& h, rust::Str survivor, rust::Str removed) {
  dbBlock* b = require_block(h);
  dbNet* keep = b->findNet(s(survivor).c_str());
  dbNet* gone = b->findNet(s(removed).c_str());
  if (!keep || !gone) throw std::runtime_error("vyges-opendb: net_can_merge: net not found");
  return keep->canMergeNet(gone);
}

// dbNetwork::visitConnectedPins(Net*, visitor, visited_nets) on a module net: its iterms, bterms
// and moditerms, then down each moditerm into the child module's net, then up each modbterm into
// the parent instance's moditerm net.
static void visit_mod_net(odb::dbModNet* mod_net, std::unordered_set<odb::dbModNet*>& visited,
                          rust::Vec<rust::String>& out) {
  if (!mod_net || !visited.insert(mod_net).second) return;
  for (odb::dbITerm* it : mod_net->getITerms())
    out.push_back(rust::String("I:" + it->getInst()->getName() + "/" + it->getMTerm()->getName()));
  for (odb::dbBTerm* bt : mod_net->getBTerms()) out.push_back(rust::String("B:" + bt->getName()));
  for (odb::dbModITerm* mit : mod_net->getModITerms())
    out.push_back(rust::String("M:" + std::string(mit->getParent()->getName()) + "/" + mit->getName()));
  for (odb::dbModITerm* mit : mod_net->getModITerms()) {
    odb::dbModule* module = mit->getParent()->getMaster();
    odb::dbModBTerm* below = module ? module->findModBTerm(mit->getName()) : nullptr;
    if (below) visit_mod_net(below->getModNet(), visited, out);
  }
  for (odb::dbModBTerm* mbt : mod_net->getModBTerms()) {
    odb::dbModule* module = mbt->getParent();
    if (!module) continue;
    odb::dbModInst* mod_inst = module->getModInst();
    if (!mod_inst) continue;
    odb::dbModITerm* above = mod_inst->findModITerm(mbt->getName());
    if (above) {
      out.push_back(rust::String("M:" + std::string(mod_inst->getName()) + "/" + above->getName()));
      visit_mod_net(above->getModNet(), visited, out);
    }
  }
}

rust::Vec<rust::String> visit_connected_pins(const OdbDb& h, rust::Str inst, rust::Str pin) {
  odb::dbITerm* it = require_inst(h, inst)->findITerm(s(pin).c_str());
  if (!it) throw std::runtime_error("vyges-opendb: pin not found: " + s(inst) + "/" + s(pin));
  rust::Vec<rust::String> out;
  if (odb::dbModNet* mnet = it->getModNet()) {
    std::unordered_set<odb::dbModNet*> visited;
    visit_mod_net(mnet, visited, out);
  } else if (dbNet* dnet = it->getNet()) {
    for (odb::dbITerm* i : dnet->getITerms())
      out.push_back(rust::String("I:" + i->getInst()->getName() + "/" + i->getMTerm()->getName()));
    for (odb::dbBTerm* bt : dnet->getBTerms()) out.push_back(rust::String("B:" + bt->getName()));
  } else {
    out.push_back(rust::String("I:" + s(inst) + "/" + s(pin)));
  }
  return out;
}

bool swap_master(const OdbDb& h, rust::Str inst, rust::Str master) {
  dbInst* i = require_inst(h, inst);
  std::string want = s(master);
  dbMaster* m = nullptr;
  for (odb::dbLib* lib : h.db->getLibs()) {
    if ((m = lib->findMaster(want.c_str()))) break;
  }
  if (!m) throw std::runtime_error("vyges-opendb: master not found: " + want);
  // odb throws (utl::Logger::error) on a dont_touch instance; let that propagate as a Result.
  return i->swapMaster(m);
}

// ---- antenna inputs (odb substrate) -----------------------------------------
// See shim.h for the contract and the double-counting bound.

// (area, perimeter) per routing-layer name, for one net's routed metal. Each entry point
// re-walks the net rather than caching, so cost is bounded by that net's shape count —
// not the block. Callers iterating every net pay per-net, which is what they want anyway.
static void wire_metal_by_layer(
    dbNet* n,
    std::map<std::string, std::pair<std::int64_t, std::int64_t>>& out) {
  if (!n) return;
  odb::dbWire* w = n->getWire();
  if (!w) return;  // unrouted net: no metal, not an error
  odb::dbWireShapeItr it;
  odb::dbShape shape;
  for (it.begin(w); it.next(shape);) {
    // Vias are cut geometry on a cut layer; the antenna numerator is metal. Via metal
    // ENCLOSURES (TECH_VIA_BOX) are on a routing layer and do count, and isVia() is false
    // for them, so they land here correctly.
    if (shape.isVia()) continue;
    odb::dbTechLayer* l = shape.getTechLayer();
    if (!l) continue;
    const std::int64_t dx = static_cast<std::int64_t>(shape.xMax()) - shape.xMin();
    const std::int64_t dy = static_cast<std::int64_t>(shape.yMax()) - shape.yMin();
    if (dx <= 0 || dy <= 0) continue;  // degenerate shape contributes nothing
    auto& e = out[l->getName()];
    e.first += dx * dy;
    e.second += 2 * (dx + dy);
  }
}

std::size_t num_net_wire_layers(const OdbDb& h, rust::Str net) {
  std::map<std::string, std::pair<std::int64_t, std::int64_t>> m;
  wire_metal_by_layer(find_net(h, net), m);
  return m.size();
}

rust::String nth_net_wire_layer(const OdbDb& h, rust::Str net, std::size_t i) {
  std::map<std::string, std::pair<std::int64_t, std::int64_t>> m;
  wire_metal_by_layer(find_net(h, net), m);
  std::size_t k = 0;
  for (const auto& e : m) {
    if (k++ == i) return rust::String(e.first);
  }
  return rust::String();
}

std::int64_t net_wire_area_on_layer(const OdbDb& h, rust::Str net, rust::Str layer) {
  std::map<std::string, std::pair<std::int64_t, std::int64_t>> m;
  wire_metal_by_layer(find_net(h, net), m);
  auto it = m.find(s(layer));
  return it == m.end() ? 0 : it->second.first;
}

std::int64_t net_wire_perimeter_on_layer(const OdbDb& h, rust::Str net, rust::Str layer) {
  std::map<std::string, std::pair<std::int64_t, std::int64_t>> m;
  wire_metal_by_layer(find_net(h, net), m);
  auto it = m.find(s(layer));
  return it == m.end() ? 0 : it->second.second;
}

std::int32_t layer_thickness(const OdbDb& h, rust::Str layer) {
  odb::dbTech* t = h.db->getTech();
  if (!t) return 0;
  dbTechLayer* l = t->findLayer(s(layer).c_str());
  if (!l) return 0;
  std::uint32_t thk = 0;
  // Returns false when the LEF states no THICKNESS; 0 then means "not stated", which the
  // caller must not confuse with a zero-thickness layer.
  return l->getThickness(thk) ? static_cast<std::int32_t>(thk) : 0;
}

static odb::dbMTerm* find_mterm(const OdbDb& h, rust::Str master, rust::Str term) {
  dbMaster* m = h.db->findMaster(s(master).c_str());
  return m ? m->findMTerm(s(term).c_str()) : nullptr;
}

// NOTE the asymmetry in odb, which is easy to assume away: GATE area lives on the pin's
// antenna MODEL (dbTechAntennaPinModel::getGateArea), while DIFFUSION area lives directly on
// the dbMTerm (dbMTerm::getDiffArea) — there is no getDiffArea on the model. So a pin can
// carry a diffusion area while having no antenna model at all.
static odb::dbTechAntennaPinModel* pin_antenna_model(const OdbDb& h, rust::Str master, rust::Str term) {
  odb::dbMTerm* mt = find_mterm(h, master, term);
  // No model means "not applicable", which the callers below render as 0.0 — never as an
  // assertion that the pin has zero gate area.
  if (!mt || !mt->hasDefaultAntennaModel()) return nullptr;
  return mt->getDefaultAntennaModel();
}

double mterm_antenna_gate_area(const OdbDb& h, rust::Str master, rust::Str term) {
  odb::dbTechAntennaPinModel* pm = pin_antenna_model(h, master, term);
  if (!pm) return 0.0;
  std::vector<std::pair<double, dbTechLayer*>> data;
  pm->getGateArea(data);
  // MAX, not sum. Entries may be layer-qualified (LEF ANTENNAGATEAREA ... LAYER) and describe
  // the SAME physical gate measured against different reference layers, so adding them counts
  // one gate several times. This matches OpenROAD's AntennaChecker::gateArea.
  double best = 0.0;
  for (const auto& d : data) best = std::max(best, d.first);
  return best;
}

double mterm_antenna_diff_area(const OdbDb& h, rust::Str master, rust::Str term) {
  odb::dbMTerm* mt = find_mterm(h, master, term);  // on the MTerm, not the model — see above
  if (!mt) return 0.0;
  std::vector<std::pair<double, dbTechLayer*>> data;
  mt->getDiffArea(data);
  // MAX for the same reason as gate area — matches OpenROAD's AntennaChecker::diffArea.
  double best = 0.0;
  for (const auto& d : data) best = std::max(best, d.first);
  return best;
}

// ---- routed-wire shape graph -------------------------------------------------
// See shim.h for the encoding and why it is returned flat.

rust::Vec<std::int64_t> net_wire_shapes(const OdbDb& h, rust::Str net) {
  rust::Vec<std::int64_t> out;
  dbNet* n = find_net(h, net);
  if (!n) return out;
  odb::dbWire* w = n->getWire();
  if (!w) return out;  // unrouted: no shapes, not an error

  odb::dbWireShapeItr it;
  odb::dbShape shape;
  for (it.begin(w); it.next(shape);) {
    std::int64_t layer_num = -1, bot = -1, top = -1;
    const bool is_via = shape.isVia();
    if (is_via) {
      // A via's own "layer" is its cut; what matters to connectivity is the pair it joins.
      if (odb::dbTechVia* tv = shape.getTechVia()) {
        if (auto* b = tv->getBottomLayer()) bot = b->getNumber();
        if (auto* t = tv->getTopLayer()) top = t->getNumber();
      } else if (odb::dbVia* bv = shape.getVia()) {
        if (auto* b = bv->getBottomLayer()) bot = b->getNumber();
        if (auto* t = bv->getTopLayer()) top = t->getNumber();
      }
    } else if (odb::dbTechLayer* l = shape.getTechLayer()) {
      layer_num = l->getNumber();
    }
    out.push_back(layer_num);
    out.push_back(shape.xMin());
    out.push_back(shape.yMin());
    out.push_back(shape.xMax());
    out.push_back(shape.yMax());
    out.push_back(is_via ? 1 : 0);
    out.push_back(bot);
    out.push_back(top);
  }
  return out;
}

rust::Vec<std::int64_t> net_wire_boxes(const OdbDb& h, rust::Str net) {
  rust::Vec<std::int64_t> out;
  dbNet* n = find_net(h, net);
  if (!n) return out;
  odb::dbWire* w = n->getWire();
  if (!w) return out;

  auto emit = [&out](odb::dbTechLayer* l, const odb::Rect& r, bool from_via) {
    if (!l) return;
    out.push_back(l->getNumber());
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
    out.push_back(l->getType() == odb::dbTechLayerType::ROUTING ? 1 : 0);
    out.push_back(from_via ? 1 : 0);
  };

  odb::dbWireShapeItr it;
  odb::dbShape shape;
  std::vector<odb::dbShape> via_boxes;
  for (it.begin(w); it.next(shape);) {
    if (shape.isVia()) {
      // lower enclosure + cut + upper enclosure, each on its own layer.
      odb::dbShape::getViaBoxes(shape, via_boxes);
      for (const odb::dbShape& b : via_boxes) {
        emit(b.getTechLayer(), b.getBox(), true);
      }
    } else {
      emit(shape.getTechLayer(), shape.getBox(), false);
    }
  }
  return out;
}

rust::String layer_name_by_number(const OdbDb& h, std::int64_t number) {
  odb::dbTech* t = h.db->getTech();
  if (!t || number < 0) return rust::String();
  dbTechLayer* l = t->findLayer(static_cast<int>(number));
  return l ? rust::String(l->getName()) : rust::String();
}

bool iterm_avg_xy(const OdbDb& h, rust::Str inst, rust::Str pin, std::int32_t& x, std::int32_t& y) {
  dbBlock* b = block_of(h);
  if (!b) return false;
  dbInst* i = b->findInst(s(inst).c_str());
  if (!i) return false;
  odb::dbITerm* t = i->findITerm(s(pin).c_str());
  if (!t) return false;
  int px = 0, py = 0;
  if (!t->getAvgXY(&px, &py)) return false;  // unplaced pin: say so rather than answer (0,0)
  x = px;
  y = py;
  return true;
}

rust::Vec<std::int64_t> iterm_pin_boxes(const OdbDb& h, rust::Str inst, rust::Str pin) {
  rust::Vec<std::int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  dbInst* i = b->findInst(s(inst).c_str());
  if (!i) return out;
  odb::dbITerm* t = i->findITerm(s(pin).c_str());
  if (!t) return out;
  odb::dbMTerm* mt = t->getMTerm();
  if (!mt) return out;

  // Master geometry is in cell coordinates; the instance transform places it.
  const odb::dbTransform xform = i->getTransform();
  for (odb::dbMPin* mp : mt->getMPins()) {
    for (odb::dbBox* box : mp->getGeometry()) {
      odb::dbTechLayer* l = box->getTechLayer();
      if (!l || l->getType() != odb::dbTechLayerType::ROUTING) {
        continue;  // a pin joins the wire through metal, not through a cut
      }
      odb::Rect r = box->getBox();
      xform.apply(r);
      out.push_back(l->getNumber());
      out.push_back(r.xMin());
      out.push_back(r.yMin());
      out.push_back(r.xMax());
      out.push_back(r.yMax());
    }
  }
  return out;
}

// The non-via shapes `dbITermShapeItr` yields for an instance terminal, placed, as (x0, y0, x1, y1)
// each in the iterator's own order. cts takes a clock sink's position as the mean of their centres
// (`computeITermPosition`); `iterm_pin_boxes` keeps ROUTING layers only, which is not that set.
rust::Vec<std::int32_t> iterm_shape_boxes(const OdbDb& h, rust::Str inst, rust::Str pin) {
  rust::Vec<std::int32_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  dbInst* i = b->findInst(s(inst).c_str());
  if (!i) return out;
  odb::dbITerm* t = i->findITerm(s(pin).c_str());
  if (!t) return out;
  odb::dbITermShapeItr itr;
  odb::dbShape shape;
  for (itr.begin(t); itr.next(shape);) {
    if (shape.isVia()) {
      continue;
    }
    out.push_back(shape.xMin());
    out.push_back(shape.yMin());
    out.push_back(shape.xMax());
    out.push_back(shape.yMax());
  }
  return out;
}

// ---- antenna diff-ratio PWL --------------------------------------------------
// See shim.h for why these are hand-written and what the vector-size convention means.

static odb::dbTechLayerAntennaRule* antenna_rule(const OdbDb& h, rust::Str layer) {
  odb::dbTech* t = h.db->getTech();
  if (!t) return nullptr;
  dbTechLayer* l = t->findLayer(s(layer).c_str());
  if (!l || !l->hasDefaultAntennaRule()) return nullptr;
  return l->getDefaultAntennaRule();
}

// `pwl_pair` holds references into the rule, so the copy returned here stays valid for as long
// as the rule does — which is the whole call.
static odb::dbTechLayerAntennaRule::pwl_pair diff_curve(odb::dbTechLayerAntennaRule* r,
                                                        const std::string& which) {
  if (which == "par") return r->getDiffPAR();
  if (which == "car") return r->getDiffCAR();
  if (which == "psr") return r->getDiffPSR();
  if (which == "csr") return r->getDiffCSR();
  if (which == "area_diff_reduce") return r->getAreaDiffReduce();
  if (which == "gate_plus_diff") return r->getGatePlusDiffPWL();
  // Loud rather than empty: an unrecognised selector returning 0 points would be
  // indistinguishable from "this layer states no such limit", i.e. a silent pass.
  throw std::runtime_error("vyges-opendb: unknown antenna diff curve: " + which);
}

std::size_t layerantenna_num_diff_pwl(const OdbDb& h, rust::Str layer, rust::Str which) {
  odb::dbTechLayerAntennaRule* r = antenna_rule(h, layer);
  if (!r) return 0;
  return diff_curve(r, s(which)).indices.size();
}

double layerantenna_diff_pwl_index(const OdbDb& h, rust::Str layer, rust::Str which, std::size_t i) {
  odb::dbTechLayerAntennaRule* r = antenna_rule(h, layer);
  if (!r) return 0.0;
  const auto p = diff_curve(r, s(which));
  return i < p.indices.size() ? p.indices[i] : 0.0;
}

double layerantenna_diff_pwl_ratio(const OdbDb& h, rust::Str layer, rust::Str which, std::size_t i) {
  odb::dbTechLayerAntennaRule* r = antenna_rule(h, layer);
  if (!r) return 0.0;
  const auto p = diff_curve(r, s(which));
  return i < p.ratios.size() ? p.ratios[i] : 0.0;
}

// ---- floorplan writes (vyges-ifp) ------------------------------------------------------
static odb::dbSite* find_site(const OdbDb& h, const std::string& name) {
  for (odb::dbLib* lib : h.db->getLibs())
    if (odb::dbSite* st = lib->findSite(name.c_str())) return st;
  return nullptr;
}
void block_set_die_area(const OdbDb& h, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  require_block(h)->setDieArea(odb::Rect(x1, y1, x2, y2));
}
void block_set_die_area_polygon(const OdbDb& h, rust::Slice<const int32_t> xy) {
  if (xy.size() % 2 != 0)
    throw std::runtime_error("vyges-opendb: die polygon needs an even number of coordinates");
  if (xy.size() < 8)
    throw std::runtime_error("vyges-opendb: die polygon needs at least 4 vertices");
  std::vector<odb::Point> pts;
  pts.reserve(xy.size() / 2);
  for (std::size_t i = 0; i + 1 < xy.size(); i += 2) pts.emplace_back(xy[i], xy[i + 1]);
  require_block(h)->setDieArea(odb::Polygon(pts));
}
void block_set_core_area(const OdbDb& h, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  require_block(h)->setCoreArea(odb::Rect(x1, y1, x2, y2));
}
void block_set_core_area_from_rows(const OdbDb& h) {
  dbBlock* b = require_block(h);
  b->setCoreArea(b->computeCoreArea());
}
rust::Vec<std::int32_t> block_compute_core_area(const OdbDb& h) {
  rust::Vec<std::int32_t> out;
  dbBlock* b = block_of(h);
  if (!b || b->getRows().empty()) return out;
  const odb::Rect r = b->computeCoreArea().getEnclosingRect();
  out.push_back(r.xMin());
  out.push_back(r.yMin());
  out.push_back(r.xMax());
  out.push_back(r.yMax());
  return out;
}
int32_t tech_manufacturing_grid(const OdbDb& h) {
  dbTech* tech = h.db->getTech();
  if (!tech || !tech->hasManufacturingGrid()) return 0;
  return tech->getManufacturingGrid();
}
void row_create(const OdbDb& h, rust::Str name, rust::Str site, int32_t x, int32_t y,
                rust::Str orient, rust::Str direction, int32_t num_sites, int32_t spacing) {
  dbBlock* b = require_block(h);
  odb::dbSite* st = find_site(h, s(site));
  if (!st) throw std::runtime_error("vyges-opendb: site not found: " + s(site));
  odb::dbRow::create(b, s(name).c_str(), st, x, y, odb::dbOrientType(s(orient).c_str()),
                odb::dbRowDir(s(direction).c_str()), num_sites, spacing);
}
std::size_t num_sites(const OdbDb& h) {
  std::size_t n = 0;
  for (odb::dbLib* lib : h.db->getLibs()) n += lib->getSites().size();
  return n;
}
rust::String nth_site_name(const OdbDb& h, std::size_t i) {
  std::size_t n = 0;
  for (odb::dbLib* lib : h.db->getLibs())
    for (odb::dbSite* st : lib->getSites())
      if (n++ == i) return rust::String(st->getName());
  return rust::String();
}
std::size_t num_rows(const OdbDb& h) {
  dbBlock* b = block_of(h);
  return b ? b->getRows().size() : 0;
}
std::size_t clear_rows(const OdbDb& h) {
  dbBlock* b = block_of(h);
  if (!b) return 0;
  std::vector<odb::dbRow*> rows(b->getRows().begin(), b->getRows().end());
  for (odb::dbRow* r : rows) odb::dbRow::destroy(r);
  return rows.size();
}
static const odb::dbSite::RowPattern* row_pattern_of(const OdbDb& h, rust::Str site,
                                                     odb::dbSite::RowPattern& storage) {
  odb::dbSite* st = find_site(h, s(site));
  if (!st || !st->hasRowPattern()) return nullptr;
  storage = st->getRowPattern();   // returns by value; keep it alive in the caller's frame
  return &storage;
}
std::size_t site_row_pattern_len(const OdbDb& h, rust::Str site) {
  odb::dbSite::RowPattern p;
  const odb::dbSite::RowPattern* rp = row_pattern_of(h, site, p);
  return rp ? rp->size() : 0;
}
rust::String site_row_pattern_site(const OdbDb& h, rust::Str site, std::size_t i) {
  odb::dbSite::RowPattern p;
  const odb::dbSite::RowPattern* rp = row_pattern_of(h, site, p);
  if (!rp || i >= rp->size())
    throw std::runtime_error("vyges-opendb: no row pattern entry " + std::to_string(i) +
                             " on site " + s(site));
  return rust::String((*rp)[i].site->getName());
}
rust::String site_row_pattern_orient(const OdbDb& h, rust::Str site, std::size_t i) {
  odb::dbSite::RowPattern p;
  const odb::dbSite::RowPattern* rp = row_pattern_of(h, site, p);
  if (!rp || i >= rp->size())
    throw std::runtime_error("vyges-opendb: no row pattern entry " + std::to_string(i) +
                             " on site " + s(site));
  return rust::String((*rp)[i].orientation.getString());
}
void block_cut_rows(const OdbDb& h, int32_t min_row_width, int32_t min_row_height,
                    rust::Slice<const rust::String> blockage_insts,
                    int32_t halo_x, int32_t halo_y) {
  dbBlock* b = require_block(h);
  std::vector<odb::dbBox*> blockages;
  blockages.reserve(blockage_insts.size());
  for (const rust::String& name : blockage_insts) {
    std::string n(name);
    odb::dbInst* inst = b->findInst(n.c_str());
    if (!inst) throw std::runtime_error("vyges-opendb: no such instance: " + n);
    blockages.push_back(inst->getBBox());
  }
  odb::cutRows(b, min_row_width, min_row_height, blockages, halo_x, halo_y,
               const_cast<utl::Logger*>(&h.logger));
}
bool has_one_site_master(const OdbDb& h) { return odb::hasOneSiteMaster(h.db); }
rust::String nth_row_name(const OdbDb& h, std::size_t i) {
  dbBlock* b = block_of(h);
  if (!b) return rust::String();
  std::size_t n = 0;
  for (odb::dbRow* r : b->getRows())
    if (n++ == i) return rust::String(r->getName());
  return rust::String();
}
rust::String site_get_class(const OdbDb& h, rust::Str site) {
  odb::dbSite* st = find_site(h, s(site));
  return st ? rust::String(st->getClass().getString()) : rust::String();
}
rust::String group_get_type(const OdbDb& h, rust::Str group) {
  dbBlock* b = require_block(h);
  odb::dbGroup* g = b->findGroup(s(group).c_str());
  // Throw rather than return "": an empty string would read as a type, and a caller filtering
  // for VOLTAGE_DOMAIN would silently skip a group it could not find.
  if (!g) throw std::runtime_error("vyges-opendb: no such group: " + s(group));
  return rust::String(g->getType().getString());
}
void block_cut_rows_at_blockages(const OdbDb& h, int32_t min_row_width, int32_t min_row_height,
                                 int32_t halo_x, int32_t halo_y) {
  dbBlock* b = require_block(h);
  // Every blockage in the block, which is exactly what `ifp`'s `makeRows` passes. `cutRows`
  // returns immediately on an empty vector, so this is a no-op on a design that declares none.
  std::vector<odb::dbBox*> blockages;
  for (odb::dbBlockage* blockage : b->getBlockages())
    blockages.push_back(blockage->getBBox());
  odb::cutRows(b, min_row_width, min_row_height, blockages, halo_x, halo_y,
               const_cast<utl::Logger*>(&h.logger));
}
void create_physical_inst(const OdbDb& h, rust::Str master, rust::Str name) {
  dbBlock* b = require_block(h);
  dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) throw std::runtime_error("vyges-opendb: master not found: " + s(master));
  if (!dbInst::create(b, m, s(name).c_str(), /*physical_only=*/true))
    throw std::runtime_error("vyges-opendb: create_physical_inst failed: " + s(name));
}
rust::Vec<int32_t> inst_bbox(const OdbDb& h, rust::Str inst) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  dbInst* i = b->findInst(s(inst).c_str());
  if (!i) return out;
  const odb::Rect r = i->getBBox()->getBox();
  out.push_back(r.xMin());
  out.push_back(r.yMin());
  out.push_back(r.xMax());
  out.push_back(r.yMax());
  return out;
}
rust::Vec<int32_t> master_placement_boundary(const OdbDb& h, rust::Str master) {
  rust::Vec<int32_t> out;
  dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  odb::Rect r;
  m->getPlacementBoundary(r);
  out.push_back(r.xMin());
  out.push_back(r.yMin());
  out.push_back(r.xMax());
  out.push_back(r.yMax());
  return out;
}
rust::Vec<rust::String> master_edge_type_names(const OdbDb& h, rust::Str master) {
  rust::Vec<rust::String> out;
  dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  for (odb::dbMasterEdgeType* e : m->getEdgeTypes()) out.push_back(rust::String(e->getEdgeType()));
  return out;
}
rust::Vec<int32_t> master_edge_type_params(const OdbDb& h, rust::Str master) {
  rust::Vec<int32_t> out;
  dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  for (odb::dbMasterEdgeType* e : m->getEdgeTypes()) {
    out.push_back(static_cast<int32_t>(e->getEdgeDir()));
    out.push_back(e->getCellRow());
    out.push_back(e->getHalfRow());
    out.push_back(e->getRangeBegin());
    out.push_back(e->getRangeEnd());
  }
  return out;
}
rust::Vec<rust::String> tech_cell_edge_spacing_types(const OdbDb& h) {
  rust::Vec<rust::String> out;
  odb::dbTech* t = h.db->getTech();
  if (!t) return out;
  for (odb::dbCellEdgeSpacing* r : t->getCellEdgeSpacingTable()) {
    out.push_back(rust::String(r->getFirstEdgeType()));
    out.push_back(rust::String(r->getSecondEdgeType()));
  }
  return out;
}
rust::Vec<int32_t> tech_cell_edge_spacing_params(const OdbDb& h) {
  rust::Vec<int32_t> out;
  odb::dbTech* t = h.db->getTech();
  if (!t) return out;
  for (odb::dbCellEdgeSpacing* r : t->getCellEdgeSpacingTable()) {
    out.push_back(r->getSpacing());
    out.push_back(r->isExact() ? 1 : 0);
    out.push_back(r->isExceptAbutted() ? 1 : 0);
  }
  return out;
}
std::size_t num_masters(const OdbDb& h) {
  std::size_t n = 0;
  for (odb::dbLib* lib : h.db->getLibs()) n += lib->getMasters().size();
  return n;
}
rust::String nth_master_name(const OdbDb& h, std::size_t i) {
  std::size_t n = 0;
  for (odb::dbLib* lib : h.db->getLibs())
    for (odb::dbMaster* m : lib->getMasters())
      if (n++ == i) return rust::String(m->getName());
  return rust::String();
}
rust::String master_get_type(const OdbDb& h, rust::Str master) {
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  return m ? rust::String(m->getType().getString()) : rust::String();
}
static odb::dbRow* nth_row(const OdbDb& h, std::size_t i) {
  dbBlock* b = block_of(h);
  if (!b) return nullptr;
  std::size_t n = 0;
  for (odb::dbRow* r : b->getRows())
    if (n++ == i) return r;
  return nullptr;
}
rust::Vec<int32_t> nth_row_bbox(const OdbDb& h, std::size_t i) {
  rust::Vec<int32_t> out;
  odb::dbRow* r = nth_row(h, i);
  if (!r) return out;
  const odb::Rect b = r->getBBox();
  out.push_back(b.xMin());
  out.push_back(b.yMin());
  out.push_back(b.xMax());
  out.push_back(b.yMax());
  return out;
}
rust::String nth_row_site(const OdbDb& h, std::size_t i) {
  odb::dbRow* r = nth_row(h, i);
  odb::dbSite* st = r ? r->getSite() : nullptr;
  return st ? rust::String(st->getName()) : rust::String();
}
rust::String nth_row_orient(const OdbDb& h, std::size_t i) {
  odb::dbRow* r = nth_row(h, i);
  return r ? rust::String(r->getOrient().getString()) : rust::String();
}
// The direction the row's sites step in, as the DEF states it ("HORIZONTAL"/"VERTICAL").
// ⚠️ NOT derivable from the bounding box: a row of one site is square in the only sense the box
// records, and the direction still decides which way the rails on it run.
rust::String nth_row_direction(const OdbDb& h, std::size_t i) {
  odb::dbRow* r = nth_row(h, i);
  if (!r) return rust::String();
  return rust::String(r->getDirection() == odb::dbRowDir::HORIZONTAL ? "HORIZONTAL" : "VERTICAL");
}
void destroy_inst(const OdbDb& h, rust::Str inst) {
  dbInst* i = require_inst(h, inst);
  dbInst::destroy(i);
}
rust::Vec<int64_t> inst_shapes(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  odb::dbShape shape;
  odb::dbInstShapeItr it(/*expand_vias=*/false);
  for (odb::dbInst* inst : b->getInsts()) {
    if (!inst->isPlaced()) continue;
    for (it.begin(inst, odb::dbInstShapeItr::ALL); it.next(shape);) {
      odb::dbTechLayer* layer = shape.getTechLayer();
      if (!layer) continue;   // a via cut with no layer of its own
      const odb::Rect r = shape.getBox();
      out.push_back(layer->getNumber());
      out.push_back(r.xMin());
      out.push_back(r.yMin());
      out.push_back(r.xMax());
      out.push_back(r.yMax());
    }
  }
  return out;
}
// The obstructions a pin placement keeps clear of (`IOPlacer::getBlockedRegionsFromDbObstructions`):
// every one with a layer, except a system-reserved one (the outside of a polygon die) and a fill or
// slot obstruction (routing metal may still run over those). Flat (layer number, x0, y0, x1, y1).
rust::Vec<int64_t> pin_obstruction_boxes(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbObstruction* o : b->getObstructions()) {
    if (o->isSystemReserved() || o->isFillObstruction() || o->isSlotObstruction()) continue;
    odb::dbBox* box = o->getBBox();
    if (!box) continue;
    odb::dbTechLayer* layer = box->getTechLayer();
    if (!layer) continue;
    out.push_back(layer->getNumber());
    out.push_back(box->xMin());
    out.push_back(box->yMin());
    out.push_back(box->xMax());
    out.push_back(box->yMax());
  }
  return out;
}

// Every obstruction with a layer, in `getObstructions()` order, WITH the DEF spacing rules it
// carries. Flat, 8 per obstruction: (layer number, x0, y0, x1, y1, min spacing, effective width,
// flags). A rule the obstruction does not carry is -1, the sentinel the pin placer's
// `BlockingShape` uses, so "absent" never reads as a zero rule. flags: 1 system-reserved,
// 2 fill, 4 slot -- the caller filters, because the boundary pass and the top-layer pass keep
// different subsets (the latter keeps system-reserved ones).
rust::Vec<int64_t> obstruction_shapes_with_rules(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbObstruction* o : b->getObstructions()) {
    odb::dbBox* box = o->getBBox();
    if (!box) continue;
    odb::dbTechLayer* layer = box->getTechLayer();
    if (!layer) continue;
    out.push_back(layer->getNumber());
    out.push_back(box->xMin());
    out.push_back(box->yMin());
    out.push_back(box->xMax());
    out.push_back(box->yMax());
    out.push_back(o->hasMinSpacing() ? o->getMinSpacing() : -1);
    out.push_back(o->hasEffectiveWidth() ? o->getEffectiveWidth() : -1);
    out.push_back((o->isSystemReserved() ? 1 : 0) | (o->isFillObstruction() ? 2 : 0)
                  | (o->isSlotObstruction() ? 4 : 0));
  }
  return out;
}
// Every box of every bpin whose OWN placement status is fixed, in getBTerms / getBPins / getBoxes
// order, WITH the bpin's DEF spacing rules. Flat, 9 per box: (layer number, x0, y0, x1, y1,
// min spacing, effective width, first-pin-fixed, supply). Rules absent are -1. The bpin's own
// status is the filter because a multi-bpin term can mix statuses; whether the TERM counts as
// fixed (its first pin) and whether it is a supply are returned, not filtered, since the pin
// placer's callers disagree on both.
rust::Vec<int64_t> bpin_shapes_with_rules(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (dbBTerm* t : b->getBTerms()) {
    const int64_t first_fixed = t->getFirstPinPlacementStatus().isFixed() ? 1 : 0;
    const int64_t supply = t->getSigType().isSupply() ? 1 : 0;
    for (odb::dbBPin* p : t->getBPins()) {
      if (!p->getPlacementStatus().isFixed()) continue;
      const int64_t ms = p->hasMinSpacing() ? p->getMinSpacing() : -1;
      const int64_t ew = p->hasEffectiveWidth() ? p->getEffectiveWidth() : -1;
      for (odb::dbBox* box : p->getBoxes()) {
        odb::dbTechLayer* layer = box->getTechLayer();
        if (!layer) continue;
        const odb::Rect r = box->getBox();
        out.push_back(layer->getNumber());
        out.push_back(r.xMin());
        out.push_back(r.yMin());
        out.push_back(r.xMax());
        out.push_back(r.yMax());
        out.push_back(ms);
        out.push_back(ew);
        out.push_back(first_fixed);
        out.push_back(supply);
      }
    }
  }
  return out;
}
rust::Vec<int64_t> obstruction_boxes(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbObstruction* o : b->getObstructions()) {
    odb::dbBox* box = o->getBBox();
    if (!box) continue;
    odb::dbTechLayer* layer = box->getTechLayer();
    if (!layer) continue;
    out.push_back(layer->getNumber());
    out.push_back(box->xMin());
    out.push_back(box->yMin());
    out.push_back(box->xMax());
    out.push_back(box->yMax());
  }
  return out;
}
// ⛔ **Only `+ FILLS` obstructions**, mirroring upstream `DensityFill.cpp::orNonFills()`:
//     if (obstruction->isFillObstruction() && box->getTechLayer() == layer)
// A plain ROUTING obstruction does not exclude metal fill — it constrains the router, and fill is
// not routed. OpenROAD issue #11285 (ours) -> PR#11380.
//
// 🔑 **Filtered HERE and not in Rust over `obstruction_boxes`.** That function SKIPS any
// obstruction whose box carries no tech layer, so its output is not a dense index into
// `getObstructions()` — pairing it with the indexed `obs_is_fill_obstruction(i)` would be off by
// one per skipped obstruction, silently and only on designs that have one.
rust::Vec<int64_t> fill_obstruction_boxes(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbObstruction* o : b->getObstructions()) {
    if (!o->isFillObstruction()) continue;
    odb::dbBox* box = o->getBBox();
    if (!box) continue;
    odb::dbTechLayer* layer = box->getTechLayer();
    if (!layer) continue;
    out.push_back(layer->getNumber());
    out.push_back(box->xMin());
    out.push_back(box->yMin());
    out.push_back(box->xMax());
    out.push_back(box->yMax());
  }
  return out;
}
rust::Vec<int32_t> blockage_boxes(const OdbDb& h) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbBlockage* g : b->getBlockages()) {
    odb::dbBox* box = g->getBBox();
    if (!box) continue;
    out.push_back(box->xMin());
    out.push_back(box->yMin());
    out.push_back(box->xMax());
    out.push_back(box->yMax());
  }
  return out;
}
void blockage_create(const OdbDb& h, int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                     rust::Str inst, bool soft) {
  dbBlock* b = require_block(h);
  // An empty name means "not associated with an instance"; upstream passes nullptr there.
  dbInst* i = inst.empty() ? nullptr : require_inst(h, inst);
  odb::dbBlockage* g = odb::dbBlockage::create(b, x1, y1, x2, y2, i);
  if (!g) throw std::runtime_error("vyges-opendb: blockage_create failed");
  // ⚠️ Order matters to nothing here, but upstream sets soft AFTER create
  // (mpl hier_rtlmp.cpp: create(...) then ->setSoft()), so we match it.
  if (soft) g->setSoft();
}
std::size_t num_blockages(const OdbDb& h) {
  dbBlock* b = block_of(h);
  return b ? b->getBlockages().size() : 0;
}
void blockage_destroy(const OdbDb& h, std::size_t idx) {
  dbBlock* b = require_block(h);
  std::size_t i = 0;
  for (odb::dbBlockage* g : b->getBlockages()) {
    if (i++ == idx) {
      odb::dbBlockage::destroy(g);
      return;
    }
  }
  throw std::runtime_error("vyges-opendb: blockage index out of range: " + std::to_string(idx));
}
void fill_create(const OdbDb& h, bool needs_opc, uint32_t mask, rust::Str layer,
                 int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  dbBlock* b = require_block(h);
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("vyges-opendb: layer not found: " + s(layer));
  if (!odb::dbFill::create(b, needs_opc, mask, l, x1, y1, x2, y2))
    throw std::runtime_error("vyges-opendb: fill_create failed");
}
std::size_t num_fills(const OdbDb& h) {
  dbBlock* b = block_of(h);
  return b ? b->getFills().size() : 0;
}
std::size_t clear_fills(const OdbDb& h) {
  dbBlock* b = block_of(h);
  if (!b) return 0;
  std::vector<odb::dbFill*> fills(b->getFills().begin(), b->getFills().end());
  for (odb::dbFill* f : fills) odb::dbFill::destroy(f);
  return fills.size();
}
// Every fill of the block as flat (layer number, mask, x0, y0, x1, y1), in getFills() order. The
// mask is dbFill::maskNumber() (0: none). A fill without a tech layer is skipped.
rust::Vec<int64_t> fill_records(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbFill* f : b->getFills()) {
    odb::dbTechLayer* layer = f->getTechLayer();
    if (!layer) continue;
    odb::Rect r;
    f->getRect(r);
    out.push_back(layer->getNumber());
    out.push_back(f->maskNumber());
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
  }
  return out;
}
std::size_t num_layers(const OdbDb& h) {
  odb::dbTech* t = h.db->getTech();
  return t ? t->getLayers().size() : 0;
}
rust::String nth_layer_name(const OdbDb& h, std::size_t i) {
  odb::dbTech* t = h.db->getTech();
  if (!t) return rust::String();
  std::size_t n = 0;
  for (odb::dbTechLayer* l : t->getLayers())
    if (n++ == i) return rust::String(l->getName());
  return rust::String();
}
rust::String layer_direction(const OdbDb& h, rust::Str layer) {
  odb::dbTech* t = h.db->getTech();
  odb::dbTechLayer* l = t ? t->findLayer(s(layer).c_str()) : nullptr;
  return l ? rust::String(l->getDirection().getString()) : rust::String();
}
// The metal of every special-net VIA, decomposed onto its layers by `dbSBox::getViaBoxes` (block
// AND tech vias, cut layers included), in getNets / getSWires / getWires / getViaBoxes order. Flat
// (layer number, x0, y0, x1, y1). What dpl's `Grid::markBlocked` collects as via metal; the wire
// boxes are `special_wire_boxes`. ⚠️ Not `swire_boxes`: that one asks no specialness and resolves
// only block vias, by hand.
rust::Vec<int64_t> special_via_boxes(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  std::vector<odb::dbShape> via_shapes;
  for (odb::dbNet* net : b->getNets()) {
    if (!net->isSpecial()) continue;
    for (odb::dbSWire* sw : net->getSWires()) {
      for (odb::dbSBox* sbox : sw->getWires()) {
        if (!sbox->isVia()) continue;
        via_shapes.clear();
        sbox->getViaBoxes(via_shapes);
        for (const odb::dbShape& vs : via_shapes) {
          odb::dbTechLayer* layer = vs.getTechLayer();
          if (!layer) continue;
          const odb::Rect r = vs.getBox();
          out.push_back(layer->getNumber());
          out.push_back(r.xMin());
          out.push_back(r.yMin());
          out.push_back(r.xMax());
          out.push_back(r.yMax());
        }
      }
    }
  }
  return out;
}
rust::Vec<int64_t> swire_boxes(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  auto push = [&out](odb::dbTechLayer* layer, const odb::Rect& r) {
    if (!layer) return;
    out.push_back(layer->getNumber());
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
  };
  std::vector<odb::dbShape> via_shapes;
  for (odb::dbNet* net : b->getNets()) {
    for (odb::dbSWire* sw : net->getSWires()) {
      for (odb::dbSBox* sbox : sw->getWires()) {
        if (sbox->isVia()) {
          // A via is a cut plus an enclosure above and below; the enclosures are metal on those
          // layers and fill must clear them too.
          odb::dbVia* via = sbox->getBlockVia();
          if (!via) continue;
          odb::dbShape shape;
          shape.setVia(via, sbox->getBox());
          via_shapes.clear();
          odb::dbShape::getViaBoxes(shape, via_shapes);
          for (const odb::dbShape& vs : via_shapes) push(vs.getTechLayer(), vs.getBox());
        } else {
          push(sbox->getTechLayer(), sbox->getBox());
        }
      }
    }
  }
  return out;
}
// The same walk and the same skips as swire_boxes, so the masks and nets line up with its boxes.
template <typename Emit>
static void walk_swire_boxes(const OdbDb& h, Emit emit) {
  dbBlock* b = block_of(h);
  if (!b) return;
  std::vector<odb::dbShape> via_shapes;
  for (odb::dbNet* net : b->getNets()) {
    for (odb::dbSWire* sw : net->getSWires()) {
      for (odb::dbSBox* sbox : sw->getWires()) {
        if (sbox->isVia()) {
          odb::dbVia* via = sbox->getBlockVia();
          if (!via) continue;
          odb::dbShape shape;
          shape.setVia(via, sbox->getBox());
          via_shapes.clear();
          odb::dbShape::getViaBoxes(shape, via_shapes);
          for (const odb::dbShape& vs : via_shapes) {
            odb::dbTechLayer* l = vs.getTechLayer();
            if (!l) continue;
            const uint32_t m = l == via->getBottomLayer() ? sbox->getViaBottomLayerMask()
                               : l == via->getTopLayer()  ? sbox->getViaTopLayerMask()
                                                          : sbox->getViaCutLayerMask();
            emit(net, static_cast<int32_t>(m));
          }
        } else {
          if (!sbox->getTechLayer()) continue;
          emit(net, static_cast<int32_t>(sbox->getLayerMask()));
        }
      }
    }
  }
}
rust::Vec<int32_t> swire_box_masks(const OdbDb& h) {
  rust::Vec<int32_t> out;
  walk_swire_boxes(h, [&out](odb::dbNet*, int32_t m) { out.push_back(m); });
  return out;
}
rust::Vec<rust::String> swire_box_nets(const OdbDb& h) {
  rust::Vec<rust::String> out;
  walk_swire_boxes(h, [&out](odb::dbNet* n, int32_t) { out.push_back(rust::String(n->getName())); });
  return out;
}
rust::Vec<int64_t> special_wire_boxes(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbNet* net : b->getNets()) {
    if (!net->isSpecial()) continue;
    for (odb::dbSWire* sw : net->getSWires()) {
      for (odb::dbSBox* sbox : sw->getWires()) {
        if (sbox->isVia()) continue;
        odb::dbTechLayer* layer = sbox->getTechLayer();
        if (!layer) continue;
        const odb::Rect r = sbox->getBox();
        out.push_back(layer->getNumber());
        out.push_back(r.xMin());
        out.push_back(r.yMin());
        out.push_back(r.xMax());
        out.push_back(r.yMax());
        out.push_back(static_cast<int64_t>(sbox->getWireShapeType().getValue()));
      }
    }
  }
  return out;
}
// The non-via boxes of every net's special wiring, each with the address the setter below takes:
// per box [swire index, sbox index, layer number, x0, y0, x1, y1, layer mask, shape type value].
// Same walk as swire_boxes (every net, its swires, their boxes), vias skipped.
rust::Vec<int64_t> special_sbox_records(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbNet* net : b->getNets()) {
    int64_t wi = 0;
    for (odb::dbSWire* sw : net->getSWires()) {
      int64_t bi = 0;
      for (odb::dbSBox* sbox : sw->getWires()) {
        odb::dbTechLayer* layer = sbox->isVia() ? nullptr : sbox->getTechLayer();
        if (layer) {
          const odb::Rect r = sbox->getBox();
          for (int64_t v : {wi, bi, static_cast<int64_t>(layer->getNumber()), static_cast<int64_t>(r.xMin()),
                            static_cast<int64_t>(r.yMin()), static_cast<int64_t>(r.xMax()), static_cast<int64_t>(r.yMax()),
                            static_cast<int64_t>(sbox->getLayerMask()),
                            static_cast<int64_t>(sbox->getWireShapeType().getValue())}) {
            out.push_back(v);
          }
        }
        ++bi;
      }
      ++wi;
    }
  }
  return out;
}
// The net of each record special_sbox_records returns, record for record.
rust::Vec<rust::String> special_sbox_record_nets(const OdbDb& h) {
  rust::Vec<rust::String> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (odb::dbNet* net : b->getNets()) {
    for (odb::dbSWire* sw : net->getSWires()) {
      for (odb::dbSBox* sbox : sw->getWires()) {
        if (!sbox->isVia() && sbox->getTechLayer()) {
          out.push_back(rust::String(net->getName()));
        }
      }
    }
  }
  return out;
}
// Cell metal, placed, with the mask its LEF gives each box (`RECT MASK n`; 0 when none). A
// multi-patterned layer's colours must agree with the cell's own: a routed wire that lands on a pin
// takes the pin's mask, and wires near cell metal keep the same-mask spacing to it. One walk shared
// by the records and their nets, so the two cannot drift.
template <typename F>
static void walk_inst_master_boxes(const OdbDb& h, F&& f) {
  dbBlock* b = block_of(h);
  if (!b) return;
  for (odb::dbInst* inst : b->getInsts()) {
    if (!inst->isPlaced()) continue;
    const odb::dbTransform xform = inst->getTransform();
    odb::dbMaster* m = inst->getMaster();
    for (odb::dbMTerm* t : m->getMTerms()) {
      odb::dbITerm* it = inst->getITerm(t);
      odb::dbNet* net = it ? it->getNet() : nullptr;
      for (odb::dbMPin* p : t->getMPins())
        for (odb::dbBox* box : p->getGeometry()) {
          if (!box->getTechLayer() || box->isVia()) continue;
          f(box, xform, net, false);
        }
    }
    for (odb::dbBox* box : m->getObstructions()) {
      if (!box->getTechLayer() || box->isVia()) continue;
      f(box, xform, nullptr, true);
    }
  }
}
rust::Vec<int64_t> inst_master_box_records(const OdbDb& h) {
  rust::Vec<int64_t> out;
  walk_inst_master_boxes(h, [&](odb::dbBox* box, const odb::dbTransform& xform, odb::dbNet*, bool obs) {
    odb::Rect r = box->getBox();
    xform.apply(r);
    for (int64_t v : {static_cast<int64_t>(box->getTechLayer()->getNumber()), static_cast<int64_t>(r.xMin()),
                      static_cast<int64_t>(r.yMin()), static_cast<int64_t>(r.xMax()), static_cast<int64_t>(r.yMax()),
                      static_cast<int64_t>(box->getLayerMask()), static_cast<int64_t>(obs ? 1 : 0)}) {
      out.push_back(v);
    }
  });
  return out;
}
rust::Vec<rust::String> inst_master_box_nets(const OdbDb& h) {
  rust::Vec<rust::String> out;
  walk_inst_master_boxes(h, [&](odb::dbBox*, const odb::dbTransform&, odb::dbNet* net, bool) {
    out.push_back(rust::String(net ? net->getName() : std::string()));
  });
  return out;
}
// The layer mask of one non-via special box (dbBox::setLayerMask, which dbSBox inherits), addressed
// as special_sbox_records lists it. A via box is refused: its masks are per layer.
void sbox_set_layer_mask(const OdbDb& h, rust::Str net, std::size_t swire_idx, std::size_t sbox_idx, uint32_t mask) {
  odb::dbSBox* p = gen_sbox(h, net, swire_idx, sbox_idx);
  if (!p) throw std::runtime_error("vyges-opendb: dbSBox not found");
  if (p->isVia()) throw std::runtime_error("vyges-opendb: sbox_set_layer_mask on a via box; use sbox_set_via_layer_mask");
  if (mask > 3) throw std::runtime_error("vyges-opendb: a layer mask is 0..3");
  p->setLayerMask(mask);
}
// Every block-via special box, one 16-value record each: [swire idx, sbox idx, bottom layer number,
// bottom x0, y0, x1, y1, top layer number, top x0, y0, x1, y1, bottom mask, cut mask, top mask, 0].
// A layer's rect is the bounding box of the via's shapes on that layer (its landing metal).
template <typename Emit>
static void walk_special_vias(const OdbDb& h, Emit emit) {
  dbBlock* b = block_of(h);
  if (!b) return;
  std::vector<odb::dbShape> via_shapes;
  for (odb::dbNet* net : b->getNets()) {
    int64_t wi = 0;
    for (odb::dbSWire* sw : net->getSWires()) {
      int64_t bi = 0;
      for (odb::dbSBox* sbox : sw->getWires()) {
        odb::dbVia* via = sbox->isVia() ? sbox->getBlockVia() : nullptr;
        if (via && via->getBottomLayer() && via->getTopLayer()) {
          odb::dbShape shape;
          shape.setVia(via, sbox->getBox());
          via_shapes.clear();
          odb::dbShape::getViaBoxes(shape, via_shapes);
          odb::Rect bot, top;
          bot.mergeInit();
          top.mergeInit();
          for (const odb::dbShape& vs : via_shapes) {
            if (vs.getTechLayer() == via->getBottomLayer()) bot.merge(vs.getBox());
            if (vs.getTechLayer() == via->getTopLayer()) top.merge(vs.getBox());
          }
          emit(net, std::array<int64_t, 16>{wi, bi, via->getBottomLayer()->getNumber(), bot.xMin(), bot.yMin(),
                                            bot.xMax(), bot.yMax(), via->getTopLayer()->getNumber(), top.xMin(),
                                            top.yMin(), top.xMax(), top.yMax(), sbox->getViaBottomLayerMask(),
                                            sbox->getViaCutLayerMask(), sbox->getViaTopLayerMask(), 0});
        }
        ++bi;
      }
      ++wi;
    }
  }
}
rust::Vec<int64_t> special_via_records(const OdbDb& h) {
  rust::Vec<int64_t> out;
  walk_special_vias(h, [&out](odb::dbNet*, const std::array<int64_t, 16>& r) {
    for (int64_t v : r) out.push_back(v);
  });
  return out;
}
rust::Vec<rust::String> special_via_record_nets(const OdbDb& h) {
  rust::Vec<rust::String> out;
  walk_special_vias(h, [&out](odb::dbNet* n, const std::array<int64_t, 16>&) { out.push_back(rust::String(n->getName())); });
  return out;
}
// The three layer masks of one via special box (dbSBox::setViaLayerMask), addressed as
// special_via_records lists it.
void sbox_set_via_masks(const OdbDb& h, rust::Str net, std::size_t swire_idx, std::size_t sbox_idx, uint32_t bottom,
                        uint32_t cut, uint32_t top) {
  odb::dbSBox* p = gen_sbox(h, net, swire_idx, sbox_idx);
  if (!p) throw std::runtime_error("vyges-opendb: dbSBox not found");
  if (!p->isVia()) throw std::runtime_error("vyges-opendb: sbox_set_via_masks on a non-via box; use sbox_set_layer_mask");
  if (bottom > 3 || cut > 3 || top > 3) throw std::runtime_error("vyges-opendb: a layer mask is 0..3");
  p->setViaLayerMask(bottom, cut, top);
}
rust::String wire_shape_type_name(int32_t value) {
  return rust::String(
      odb::dbWireShapeType(static_cast<odb::dbWireShapeType::Value>(value)).getString());
}
static rust::Vec<int32_t> track_grid(const OdbDb& h, rust::Str layer, bool horizontal) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  odb::dbTech* tech = h.db->getTech();
  if (!b || !tech) return out;
  odb::dbTechLayer* l = tech->findLayer(s(layer).c_str());
  if (!l) return out;
  odb::dbTrackGrid* g = b->findTrackGrid(l);
  if (!g) return out;
  std::vector<int> coords;
  if (horizontal) {
    g->getGridY(coords);
  } else {
    g->getGridX(coords);
  }
  out.reserve(coords.size());
  for (int c : coords) out.push_back(c);
  return out;
}
rust::Vec<int32_t> track_grid_x(const OdbDb& h, rust::Str layer) {
  return track_grid(h, layer, false);
}
rust::Vec<int32_t> track_grid_y(const OdbDb& h, rust::Str layer) {
  return track_grid(h, layer, true);
}
static rust::Vec<int32_t> track_patterns(const OdbDb& h, rust::Str layer, bool horizontal) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  odb::dbTech* tech = h.db->getTech();
  if (!b || !tech) return out;
  odb::dbTechLayer* l = tech->findLayer(s(layer).c_str());
  if (!l) return out;
  odb::dbTrackGrid* g = b->findTrackGrid(l);
  if (!g) return out;
  const int n = horizontal ? g->getNumGridPatternsY() : g->getNumGridPatternsX();
  for (int i = 0; i < n; i++) {
    int origin = 0, count = 0, step = 0;
    if (horizontal) {
      g->getGridPatternY(i, origin, count, step);
    } else {
      g->getGridPatternX(i, origin, count, step);
    }
    out.push_back(origin);
    out.push_back(count);
    out.push_back(step);
  }
  return out;
}
static rust::Vec<int32_t> track_pattern_masks(const OdbDb& h, rust::Str layer, bool horizontal) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  odb::dbTech* tech = h.db->getTech();
  if (!b || !tech) return out;
  odb::dbTechLayer* l = tech->findLayer(s(layer).c_str());
  if (!l) return out;
  odb::dbTrackGrid* g = b->findTrackGrid(l);
  if (!g) return out;
  const int n = horizontal ? g->getNumGridPatternsY() : g->getNumGridPatternsX();
  for (int i = 0; i < n; i++) {
    int origin = 0, count = 0, step = 0, first_mask = 0;
    bool samemask = false;
    if (horizontal) {
      g->getGridPatternY(i, origin, count, step, first_mask, samemask);
    } else {
      g->getGridPatternX(i, origin, count, step, first_mask, samemask);
    }
    out.push_back(first_mask);
    out.push_back(samemask ? 1 : 0);
  }
  return out;
}
rust::Vec<int32_t> track_pattern_masks_x(const OdbDb& h, rust::Str layer) {
  return track_pattern_masks(h, layer, false);
}
rust::Vec<int32_t> track_pattern_masks_y(const OdbDb& h, rust::Str layer) {
  return track_pattern_masks(h, layer, true);
}
rust::Vec<int32_t> track_patterns_x(const OdbDb& h, rust::Str layer) {
  return track_patterns(h, layer, false);
}
rust::Vec<int32_t> track_patterns_y(const OdbDb& h, rust::Str layer) {
  return track_patterns(h, layer, true);
}
rust::Vec<int32_t> bterm_constraint_region(const OdbDb& h, rust::Str bterm) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  dbBTerm* bt = b ? b->findBTerm(s(bterm).c_str()) : nullptr;
  if (!bt) return out;
  auto region = bt->getConstraintRegion();
  if (!region) return out;
  out.push_back(region->xMin());
  out.push_back(region->yMin());
  out.push_back(region->xMax());
  out.push_back(region->yMax());
  return out;
}
std::size_t num_bterm_groups(const OdbDb& h) {
  dbBlock* b = block_of(h);
  return b ? b->getBTermGroups().size() : 0;
}
rust::Vec<rust::String> nth_bterm_group(const OdbDb& h, std::size_t i) {
  rust::Vec<rust::String> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  auto groups = b->getBTermGroups();
  if (i >= groups.size()) return out;
  for (dbBTerm* t : groups[i].bterms) out.push_back(rust::String(t->getName()));
  return out;
}
bool nth_bterm_group_ordered(const OdbDb& h, std::size_t i) {
  dbBlock* b = block_of(h);
  if (!b) return false;
  auto groups = b->getBTermGroups();
  return i < groups.size() && groups[i].order;
}
rust::Vec<int32_t> blocked_regions_for_pins(const OdbDb& h) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (const odb::Rect& r : b->getBlockedRegionsForPins()) {
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
  }
  return out;
}
rust::Vec<int64_t> fixed_bterm_shapes(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (dbBTerm* t : b->getBTerms()) {
    if (!t->getFirstPinPlacementStatus().isFixed()) continue;
    for (odb::dbBPin* p : t->getBPins()) {
      for (odb::dbBox* box : p->getBoxes()) {
        odb::dbTechLayer* layer = box->getTechLayer();
        if (!layer) continue;
        const odb::Rect r = box->getBox();
        out.push_back(layer->getNumber());
        out.push_back(r.xMin());
        out.push_back(r.yMin());
        out.push_back(r.xMax());
        out.push_back(r.yMax());
      }
    }
  }
  return out;
}
rust::Vec<int32_t> bterm_top_layer_grid(const OdbDb& h) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  auto grid = b->getBTermTopLayerGrid();
  if (!grid) return out;
  const odb::Rect r = grid->region.getEnclosingRect();
  out.push_back(grid->x_step);
  out.push_back(grid->y_step);
  out.push_back(grid->pin_width);
  out.push_back(grid->pin_height);
  out.push_back(grid->keepout);
  out.push_back(r.xMin());
  out.push_back(r.yMin());
  out.push_back(r.xMax());
  out.push_back(r.yMax());
  return out;
}
rust::String bterm_top_layer_grid_layer(const OdbDb& h) {
  dbBlock* b = block_of(h);
  if (!b) return rust::String();
  auto grid = b->getBTermTopLayerGrid();
  if (!grid || !grid->layer) return rust::String();
  return rust::String(grid->layer->getName());
}
bool bterm_top_layer_grid_is_rect(const OdbDb& h) {
  dbBlock* b = block_of(h);
  if (!b) return false;
  auto grid = b->getBTermTopLayerGrid();
  return grid && grid->region.isRect();
}
rust::Vec<int32_t> die_area_polygon(const OdbDb& h) {
  rust::Vec<int32_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (const odb::Point& p : b->getDieAreaPolygon().getPoints()) {
    out.push_back(p.getX());
    out.push_back(p.getY());
  }
  return out;
}
static void push_box(rust::Vec<int32_t>& out, odb::dbTechLayer* layer, const odb::Rect& r) {
  if (!layer) return;
  out.push_back(layer->getNumber());
  out.push_back(r.xMin());
  out.push_back(r.yMin());
  out.push_back(r.xMax());
  out.push_back(r.yMax());
}
rust::Vec<int32_t> master_obstruction_boxes(const OdbDb& h, rust::Str master) {
  rust::Vec<int32_t> out;
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  for (odb::dbBox* b : m->getObstructions()) push_box(out, b->getTechLayer(), b->getBox());
  return out;
}
// Each master obstruction's DESIGNRULEWIDTH and SPACING, as (width, spacing) pairs in the order
// master_obstruction_boxes returns the boxes; -1 where the LEF gave none. The detailed router
// keeps an obstruction carrying either as a blockage of its own, with its own rule, instead of
// merging it into the layer's shapes — so a caller that cannot model that must see the values.
rust::Vec<int32_t> master_obstruction_rules(const OdbDb& h, rust::Str master) {
  rust::Vec<int32_t> out;
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  for (odb::dbBox* b : m->getObstructions()) {
    out.push_back(b->getDesignRuleWidth());
    out.push_back(b->getMinSpacing());
  }
  return out;
}
// Every terminal of a master, as "name\tSIGTYPE" per entry.
//
// 🔑 The SIGNAL TYPE has to come across with the name. `dpl`'s power-rail alignment
// (`getMasterPwrs`) selects terminals by `dbSigType::POWER` / `GROUND`, and a caller that gets
// only names has no way to tell a supply pin from a signal pin without guessing at conventions.
//
// ⚠️ One string per terminal rather than two parallel vectors, so the pairing cannot drift.
rust::Vec<rust::String> master_mterms(const OdbDb& h, rust::Str master) {
  rust::Vec<rust::String> out;
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  for (odb::dbMTerm* t : m->getMTerms()) {
    std::string row = t->getName();
    row += '\t';
    row += t->getSigType().getString();
    out.push_back(rust::String(row));
  }
  return out;
}
rust::Vec<int32_t> mterm_pin_boxes(const OdbDb& h, rust::Str master, rust::Str term) {
  rust::Vec<int32_t> out;
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  odb::dbMTerm* t = m->findMTerm(s(term).c_str());
  if (!t) return out;
  for (odb::dbMPin* p : t->getMPins())
    for (odb::dbBox* b : p->getGeometry()) push_box(out, b->getTechLayer(), b->getBox());
  return out;
}
// A boolean property on an instance terminal, or on the master terminal behind it.
//
// 🔑 Returns -1 when the property is ABSENT, 0 or 1 when present. Absent is not false: the
// reference skips a terminal only when the property exists AND is false, so the three states have
// to survive the boundary.
// Block-level bool properties. `grt` stamps one on the block in saveGuides:
//
//   if (auto* prop = dbBoolProperty::find(block_, kUseCugrProperty)) prop->setValue(use_cugr_);
//   else dbBoolProperty::create(block_, kUseCugrProperty, use_cugr_);
//
// ⚠️ Tri-state, matching the existing `*_bool_property` accessors: -1 = the property is ABSENT,
// 0/1 = present and false/true. Absent and false are different facts — a reader that folded them
// together could not tell "this design was not routed by CUGR" from "nobody recorded which".
int32_t block_bool_property(const OdbDb& h, rust::Str name) {
  odb::dbBlock* b = block_of(h);
  if (!b) return -1;
  odb::dbBoolProperty* p = odb::dbBoolProperty::find(b, s(name).c_str());
  return p ? (p->getValue() ? 1 : 0) : -1;
}
// `dbDatabase::hasHierarchy`: the database was linked hierarchically (stored in the .odb). The
// timer's network then names instances and nets (not pins) without their parent prefix.
bool db_has_hierarchy(const OdbDb& h) {
  return h.db->hasHierarchy();
}
// The module an instance belongs to, as the resizer's `getOwningInstanceParent` reads it: the
// instance's dbModule when the database is hierarchical and that module is not the top one;
// nullptr (the top) otherwise. New objects made "beside" an instance are scoped to it.
static odb::dbModule* owning_module(const OdbDb& h, rust::Str inst) {
  if (!h.db->hasHierarchy()) return nullptr;
  dbBlock* b = require_block(h);
  odb::dbModule* m = require_inst(h, inst)->getModule();
  return (m == nullptr || m == b->getTopModule()) ? nullptr : m;
}
// `makeNewInstName(parent_mod_inst, base, uniquify)` in the owning module of `owner`.
rust::String make_new_inst_name_beside(const OdbDb& h, rust::Str owner, rust::Str base, rust::Str uniquify) {
  odb::dbModule* m = owning_module(h, owner);
  const std::string base_s = s(base);
  return rust::String(require_block(h)->makeNewInstName(m ? m->getModInst() : nullptr, base_s.c_str(), uniquify_type(uniquify)));
}
// `makeNewNetName(parent_module, base, uniquify)` in the owning module of `owner`.
rust::String make_new_net_name_beside(const OdbDb& h, rust::Str owner, rust::Str base, rust::Str uniquify) {
  odb::dbModule* m = owning_module(h, owner);
  const std::string base_s = s(base);
  return rust::String(require_block(h)->makeNewNetName(m, base_s.c_str(), uniquify_type(uniquify)));
}
// `dbNetwork::makeInstance(cell, name, parent)`: at the top, `dbInst::create(block, master, name)`;
// in a module, the same with that module as the instance's parent.
void create_inst_beside(const OdbDb& h, rust::Str master, rust::Str name, rust::Str owner) {
  dbBlock* b = require_block(h);
  dbMaster* mm = h.db->findMaster(s(master).c_str());
  if (!mm) throw std::runtime_error("vyges-opendb: master not found: " + s(master));
  odb::dbModule* m = owning_module(h, owner);
  dbInst* i = m ? dbInst::create(b, mm, s(name).c_str(), false, m) : dbInst::create(b, mm, s(name).c_str());
  if (!i) throw std::runtime_error("vyges-opendb: create_inst failed: " + s(name));
}
// The hierarchical net (`odb::dbModNet`) of `from_inst/from_pin`, also on `inst/pin` (`iterm->connect(modnet)`);
// false when `from` has none.
bool connect_mod_net_of(const OdbDb& h, rust::Str inst, rust::Str pin, rust::Str from_inst, rust::Str from_pin) {
  odb::dbModNet* mn = require_iterm(h, from_inst, from_pin)->getModNet();
  if (!mn) return false;
  require_iterm(h, inst, pin)->connect(mn);
  return true;
}
// `dbModNet::destroy` of the hierarchical net on pin `inst/pin` (`dbNetwork::hierNet`), or on port
// `pin` when `inst` is empty; false when the pin has none. cts drops the clock driver's module net
// this way once its sinks have moved to the tree (`TritonCTS::destroyClockModNet`).
bool destroy_pin_mod_net(const OdbDb& h, rust::Str inst, rust::Str pin) {
  odb::dbModNet* mn = nullptr;
  if (inst.empty()) {
    dbBTerm* bt = require_block(h)->findBTerm(s(pin).c_str());
    if (!bt) throw std::runtime_error("vyges-opendb: port not found: " + s(pin));
    mn = bt->getModNet();
  } else {
    mn = require_iterm(h, inst, pin)->getModNet();
  }
  if (!mn) return false;
  odb::dbModNet::destroy(mn);
  return true;
}
// The netlist half of the resizer's BufferToInvertersMove (`BufferToInvertersCandidate::apply`), in
// its order: both nets (flat and module) of buffer `inst` resolved first, its pins disconnected, the
// buffer destroyed, then `<name>_inv1` and `<name>_inv2` (`makeNewInstName(parent, .., IF_NEEDED)`)
// created in the buffer's module, the mid net `<name>_mid_net` (`makeNewNetName`, a flat net with
// the input net's signal type), the chain input -> inv1 -> mid -> inv2 -> output, and the module
// nets re-attached to inv1's input and inv2's output. `<name>` is `dbNetwork::name(instance)`: the
// last path element inside a module, the whole name at the top.
// Destroying before creating is what upstream does, and it is visible: odb reuses the freed slot,
// so inv1 takes the buffer's id. Returns {inv1, inv2, mid net}; EMPTY (nothing changed) when a pin
// has no flat net, as the candidate rejects before mutating.
rust::Vec<rust::String> buffer_to_inverters(const OdbDb& h, rust::Str inst, rust::Str in_pin, rust::Str out_pin,
                                            rust::Str inv_master, rust::Str inv_in, rust::Str inv_out) {
  rust::Vec<rust::String> out;
  dbBlock* b = require_block(h);
  dbInst* buf = require_inst(h, inst);
  dbMaster* mm = h.db->findMaster(s(inv_master).c_str());
  if (!mm) throw std::runtime_error("vyges-opendb: master not found: " + s(inv_master));
  dbITerm* in_term = require_iterm(h, inst, in_pin);
  dbITerm* out_term = require_iterm(h, inst, out_pin);
  dbNet* in_net = in_term->getNet();
  dbNet* out_net = out_term->getNet();
  if (!in_net || !out_net) return out;
  odb::dbModNet* in_mod = in_term->getModNet();
  odb::dbModNet* out_mod = out_term->getModNet();
  odb::dbModule* m = owning_module(h, inst);
  std::string name = buf->getName();
  if (m) {
    const size_t k = name.rfind('/');
    if (k != std::string::npos) name = name.substr(k + 1);
  }
  const odb::dbSigType sig = in_net->getSigType();
  in_term->disconnect();
  out_term->disconnect();
  dbInst::destroy(buf);
  dbInst* inv[2];
  for (int k = 0; k < 2; ++k) {
    const std::string base = name + (k == 0 ? "_inv1" : "_inv2");
    const std::string full = b->makeNewInstName(m ? m->getModInst() : nullptr, base.c_str(),
                                                odb::dbNameUniquifyType::IF_NEEDED);
    inv[k] = m ? dbInst::create(b, mm, full.c_str(), false, m) : dbInst::create(b, mm, full.c_str());
    if (!inv[k]) throw std::runtime_error("vyges-opendb: buffer_to_inverters: create failed: " + full);
  }
  const std::string mid_base = name + "_mid_net";
  const std::string mid_name = b->makeNewNetName(m, mid_base.c_str(), odb::dbNameUniquifyType::IF_NEEDED);
  dbNet* mid = dbNet::create(b, mid_name.c_str(), false);
  if (!mid) throw std::runtime_error("vyges-opendb: buffer_to_inverters: net create failed: " + mid_name);
  mid->setSigType(sig);
  const std::string a = s(inv_in), z = s(inv_out);
  dbITerm* i1a = inv[0]->findITerm(a.c_str());
  dbITerm* i1z = inv[0]->findITerm(z.c_str());
  dbITerm* i2a = inv[1]->findITerm(a.c_str());
  dbITerm* i2z = inv[1]->findITerm(z.c_str());
  if (!i1a || !i1z || !i2a || !i2z) throw std::runtime_error("vyges-opendb: buffer_to_inverters: inverter pins");
  i1a->connect(in_net);
  i1z->connect(mid);
  i2a->connect(mid);
  i2z->connect(out_net);
  if (in_mod) i1a->connect(in_mod);
  if (out_mod) i2z->connect(out_mod);
  out.push_back(rust::String(inv[0]->getName()));
  out.push_back(rust::String(inv[1]->getName()));
  out.push_back(rust::String(mid->getName()));
  return out;
}
// Whether two instances have the same owning module (`getOwningInstanceParent`).
bool same_owning_module(const OdbDb& h, rust::Str a, rust::Str b) {
  return owning_module(h, a) == owning_module(h, b);
}
// ---- Hierarchical connection (a leaf pin to a leaf pin anywhere in the module hierarchy) ----
//
// The resizer's timing network keeps the module hierarchy (dbModNet / dbModBTerm / dbModITerm)
// overlaid on the flat netlist (dbNet). Connecting a driver to a load in another module therefore
// also punches module ports and nets up to the lowest module both share. What follows reproduces
// that edit on the database alone, in the same order of odb calls — the order of odb's own sets
// (a net's iterms, a modnet's moditerms) is read later, so it is part of the result.

namespace hconn {

// A pin of the timing network: an instance pin, a top-level port, or a module instance's pin.
struct Pin {
  dbITerm* iterm = nullptr;
  dbBTerm* bterm = nullptr;
  odb::dbModITerm* moditerm = nullptr;
  bool operator==(const Pin& o) const { return iterm == o.iterm && bterm == o.bterm && moditerm == o.moditerm; }
};
// A net of the timing network: flat or hierarchical.
struct Net {
  dbNet* flat = nullptr;
  odb::dbModNet* mod = nullptr;
  bool null() const { return !flat && !mod; }
  bool operator<(const Net& o) const { return flat != o.flat ? flat < o.flat : mod < o.mod; }
};

// The net a pin reports: an instance pin its modnet when it has one, else its flat net; a module
// instance pin its modnet; a top port none (it is reached through its net, not as a pin).
static Net pin_net(const Pin& p) {
  if (p.iterm) {
    if (odb::dbModNet* m = p.iterm->getModNet()) return {nullptr, m};
    if (dbNet* n = p.iterm->getNet()) return {n, nullptr};
  }
  if (p.moditerm) {
    if (odb::dbModNet* m = p.moditerm->getModNet()) return {nullptr, m};
  }
  return {};
}

// Every pin on a net, across module boundaries: a modnet's instance pins, ports and module
// instance pins, then down through each module instance pin into the child module's net, then up
// through each module port to the parent's module instance pin and its net; a flat net's instance
// pins and ports. Each net once.
template <class V>
static void visit_connected(const Net& net, V&& visit, std::set<Net>& seen) {
  if (net.null() || seen.count(net)) return;
  seen.insert(net);
  if (net.mod) {
    odb::dbModNet* mn = net.mod;
    for (dbITerm* it : mn->getITerms()) visit(Pin{it, nullptr, nullptr});
    for (dbBTerm* bt : mn->getBTerms()) visit(Pin{nullptr, bt, nullptr});
    for (odb::dbModITerm* mi : mn->getModITerms()) visit(Pin{nullptr, nullptr, mi});
    for (odb::dbModITerm* mi : mn->getModITerms()) {
      odb::dbModule* child = mi->getParent()->getMaster();
      std::string name = mi->getName();
      if (odb::dbModBTerm* mb = child->findModBTerm(name.c_str())) {
        if (odb::dbModNet* below = mb->getModNet()) visit_connected(Net{nullptr, below}, visit, seen);
      }
    }
    for (odb::dbModBTerm* mb : mn->getModBTerms()) {
      odb::dbModule* owner = mb->getParent();
      if (!owner) continue;
      odb::dbModInst* inst = owner->getModInst();
      if (!inst) continue;
      std::string name = mb->getName();
      if (odb::dbModITerm* above = inst->findModITerm(name.c_str())) {
        Pin ap{nullptr, nullptr, above};
        visit(ap);
        Net an = pin_net(ap);
        if (!an.null()) visit_connected(an, visit, seen);
      }
    }
  } else if (net.flat) {
    for (dbITerm* it : net.flat->getITerms()) visit(Pin{it, nullptr, nullptr});
    for (dbBTerm* bt : net.flat->getBTerms()) visit(Pin{nullptr, bt, nullptr});
  }
}

static dbNet* flat_net(const Pin& p) {
  if (p.iterm) return p.iterm->getNet();
  if (p.bterm) return p.bterm->getNet();
  return nullptr;
}
static odb::dbModNet* hier_net(const Pin& p) {
  if (p.iterm) return p.iterm->getModNet();
  if (p.bterm) return p.bterm->getModNet();
  if (p.moditerm) return p.moditerm->getModNet();
  return nullptr;
}
// Disconnect a pin from the given kind of net only.
static void disconnect_from(const Pin& p, const Net& n) {
  if (p.iterm) {
    if (n.flat) p.iterm->disconnectDbNet();
    if (n.mod) p.iterm->disconnectDbModNet();
  } else if (p.bterm) {
    if (n.flat) p.bterm->disconnectDbNet();
    if (n.mod) p.bterm->disconnectDbModNet();
  } else if (p.moditerm) {
    p.moditerm->disconnect();
  }
}
// Disconnect a pin from everything.
static void disconnect_all(const Pin& p) {
  if (p.iterm) p.iterm->disconnect();
  else if (p.bterm) p.bterm->disconnect();
  else if (p.moditerm) p.moditerm->disconnect();
}
// Connect a pin to one net (flat to an instance pin or port; modnet to any).
static void connect_one(const Pin& p, const Net& n) {
  if (n.flat) {
    if (p.iterm) p.iterm->connect(n.flat);
    else if (p.bterm) p.bterm->connect(n.flat);
    else throw std::runtime_error("vyges-opendb: a flat net on a module instance pin");
  } else if (n.mod) {
    if (p.iterm) p.iterm->connect(n.mod);
    else if (p.bterm) p.bterm->connect(n.mod);
    else if (p.moditerm) p.moditerm->connect(n.mod);
  }
}

// The module of a flat net's driver (its first instance driver pin in the net's order), else the
// top — consulted only when the net reaches a top port. ⚠️ The timing network takes the first of
// its driver SET; with one driver (every net this has been measured on) the two agree.
static odb::dbModule* flat_net_driver_module(dbBlock* b, dbNet* n) {
  for (dbITerm* it : n->getITerms()) {
    if (it->isOutputSignal() || it->getIoType() == odb::dbIoType::INOUT) {
      if (odb::dbModule* m = it->getInst()->getModule()) return m;
      break;
    }
  }
  return b->getTopModule();
}

// One modnet, one flat net: every pin reached through the modnet moves to `new_flat` (from
// `orig_flat`, or from any when that is null); every instance pin of `new_flat` in the modnet's
// module joins the modnet. A modnet in its driver's module on a net reaching a top port takes the
// port's name.
static void reassociate_hier_flat(dbBlock* b, odb::dbModNet* mod, dbNet* new_flat, dbNet* orig_flat) {
  dbBTerm* io = nullptr;
  {
    std::set<Net> seen;
    visit_connected(Net{new_flat, nullptr}, [&](const Pin& p) { if (p.bterm) io = p.bterm; }, seen);
  }
  if (io && mod->getParent() == flat_net_driver_module(b, new_flat)) {
    std::string name = io->getName();
    mod->rename(name.c_str());
  }
  {
    std::set<Net> seen;
    visit_connected(Net{nullptr, mod}, [&](const Pin& p) {
      if (p.moditerm) return;
      dbNet* cur = flat_net(p);
      if (cur == new_flat) return;
      if (cur == orig_flat || orig_flat == nullptr) {
        disconnect_from(p, Net{cur, nullptr});
        connect_one(p, Net{new_flat, nullptr});
      } else {
        throw std::runtime_error("vyges-opendb: a hierarchical net with two flat nets");
      }
    }, seen);
  }
  {
    odb::dbModule* owner = mod->getParent();
    std::set<Net> seen;
    visit_connected(Net{new_flat, nullptr}, [&](const Pin& p) {
      if (p.moditerm || !p.iterm) return;
      if (p.iterm->getInst()->getModule() != owner) return;
      odb::dbModNet* existing = p.iterm->getModNet();
      if (existing) {
        if (existing == mod) return;
        disconnect_from(p, Net{nullptr, existing});
      }
      connect_one(p, Net{nullptr, mod});
    }, seen);
  }
}

// Connect a pin to its flat net, then its modnet, then (`reassociate`) make the two one.
static void connect_flat_and_hier(dbBlock* b, const Pin& p, dbNet* flat, odb::dbModNet* mod, bool reassociate = true) {
  if (flat) connect_one(p, Net{flat, nullptr});
  if (mod) {
    connect_one(p, Net{nullptr, mod});
    if (flat && reassociate) reassociate_hier_flat(b, mod, flat, nullptr);
  }
}

// A pin with a modnet: disconnected from both and connected again to both (re-associated).
static void reassociate_pin(dbBlock* b, const Pin& p) {
  if (odb::dbModNet* mod = hier_net(p)) {
    dbNet* flat = flat_net(p);
    disconnect_all(p);
    connect_flat_and_hier(b, p, flat, mod);
  }
}

// A port/net name in `module`: `name` (with `_<io>` when given), brackets made underscores,
// uniquified there with an underscore only if needed; its base name.
static std::string unique_name(dbBlock* b, odb::dbModule* module, const std::string& name, const char* io) {
  std::string base = io ? name + "_" + io : name;
  base = odb::replaceBracketsWithUnderscores(base);
  std::string full = b->makeNewNetName(module, base.c_str(), odb::dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  return std::string(b->getBaseName(full.c_str()));
}

// The module chain from `m` up to the top (inclusive), bottom first.
static std::vector<odb::dbModule*> up_chain(dbBlock* b, odb::dbModule* m) {
  std::vector<odb::dbModule*> chain;
  odb::dbModule* top = b->getTopModule();
  for (odb::dbModule* cur = m; cur;) {
    chain.push_back(cur);
    if (cur == top) break;
    cur = cur->getModInst() ? cur->getModInst()->getParent() : nullptr;
  }
  return chain;
}
// The last module two chains share walking down from the top (the top when they part at once).
static odb::dbModule* lowest_common(dbBlock* b, const std::vector<odb::dbModule*>& a, const std::vector<odb::dbModule*>& c) {
  odb::dbModule* common = b->getTopModule();
  size_t n = std::min(a.size(), c.size());
  for (size_t i = 0; i < n; i++) {
    odb::dbModule* x = a[a.size() - 1 - i];
    if (x != c[c.size() - 1 - i]) return common;
    common = x;
  }
  return common;
}

// Ports and nets from `pin`'s module up to `common`: in each module a port (and its modnet, made
// unless one of that name exists) of direction `io`, the pin joined to the first (off its old
// modnet); in each parent a module instance pin on the port, on a new modnet — for an input, not
// in `common` itself. Returns the last module instance pin and modnet.
static void build_up(dbBlock* b, const Pin& pin, odb::dbModule* common, odb::dbIoType io, const std::string& name,
                     odb::dbModNet*& top_net, odb::dbModITerm*& top_iterm) {
  odb::dbModule* cur = pin.iterm ? pin.iterm->getInst()->getModule() : (pin.moditerm ? pin.moditerm->getParent()->getParent() : nullptr);
  if (!cur) throw std::runtime_error("vyges-opendb: a pin without a module");
  const char* io_s = io == odb::dbIoType::OUTPUT ? "o" : "i";
  std::string term_name = unique_name(b, cur, name, io_s);
  odb::dbModNet* net = nullptr;
  int level = 0;
  while (cur != common) {
    odb::dbModBTerm* port = odb::dbModBTerm::create(cur, term_name.c_str());
    net = cur->getModNet(term_name.c_str());
    if (!net) net = odb::dbModNet::create(cur, term_name.c_str());
    port->connect(net);
    port->setIoType(io);
    port->setSigType(odb::dbSigType::SIGNAL);
    if (level == 0) {
      if (odb::dbModNet* old = hier_net(pin)) disconnect_from(pin, Net{nullptr, old});
      connect_one(pin, Net{nullptr, net});
    }
    odb::dbModInst* inst = cur->getModInst();
    cur = inst->getParent();
    level++;
    odb::dbModITerm* iterm = odb::dbModITerm::create(inst, term_name.c_str(), port);
    term_name = unique_name(b, cur, name, io_s);
    if (io == odb::dbIoType::OUTPUT || cur != common) {
      net = odb::dbModNet::create(cur, term_name.c_str());
      iterm->connect(net);
    }
    top_iterm = iterm;
    top_net = net;
  }
}

static std::string base_name(dbBlock* b, const char* name) { return b->getBaseName(name); }

// `src` (a driver's instance pin) to `dst` (a load's instance pin), named `connection`.
static void connect(dbBlock* b, bool hierarchy, dbITerm* src, dbITerm* dst, const char* connection) {
  std::string name = base_name(b, connection);
  dbNet* src_net = src->getNet();
  dbNet* dst_net = dst->getNet();
  odb::dbModule* src_parent = src->getInst()->getModule();
  odb::dbModule* top = b->getTopModule();
  auto make_flat = [&]() {
    odb::dbModule* scope = (src_parent == top) ? nullptr : src_parent;
    std::string full = b->makeNewNetName(scope, name.c_str(), odb::dbNameUniquifyType::IF_NEEDED);
    return dbNet::create(b, full.c_str(), false);
  };
  if (!hierarchy) {
    if (!src_net && !dst_net) {
      src_net = make_flat();
      src->connect(src_net);
    }
    if (src_net) dst->connect(src_net);
    else src->connect(dst_net);
    return;
  }
  // The flat connection first.
  if (!src_net) {
    src_net = make_flat();
    name = src_net->getConstName();
    src->connect(src_net);
  }
  {
    bool connected = false;
    std::set<Net> seen;
    Pin sp{src, nullptr, nullptr}, dp{dst, nullptr, nullptr};
    visit_connected(pin_net(sp), [&](const Pin& p) { if (p == dp) connected = true; }, seen);
    if (!connected) dst->connect(src_net);
  }
  odb::dbModule* src_mod = src->getInst()->getModule();
  odb::dbModule* dst_mod = dst->getInst()->getModule();
  odb::dbModNet* src_mod_net = src->getModNet();
  if (src_mod == dst_mod) return;
  // An existing way into the destination module (a module port of it on the source's net).
  {
    odb::dbModBTerm* way_in = nullptr;
    std::set<Net> seen;
    visit_connected(pin_net(Pin{src, nullptr, nullptr}), [&](const Pin& p) {
      if (p.moditerm) {
        odb::dbModBTerm* child = p.moditerm->getChildModBTerm();
        if (child && child->getParent() == dst_mod) way_in = child;
      }
    }, seen);
    if (way_in) {
      if (odb::dbModNet* way_net = way_in->getModNet()) {
        Pin dp{dst, nullptr, nullptr};
        dbNet* flat = flat_net(dp);
        disconnect_all(dp);
        connect_flat_and_hier(b, dp, flat, way_net);
        return;
      }
    }
  }
  std::vector<odb::dbModule*> src_chain = up_chain(b, src_mod);
  std::vector<odb::dbModule*> dst_chain = up_chain(b, dst_mod);
  odb::dbModule* common = lowest_common(b, src_chain, dst_chain);
  odb::dbModNet* top_src_net = src_mod_net;
  odb::dbModITerm* top_src_iterm = nullptr;
  if (src_mod != common) {
    build_up(b, Pin{src, nullptr, nullptr}, common, odb::dbIoType::OUTPUT, name, top_src_net, top_src_iterm);
  }
  odb::dbModNet* top_dst_net = nullptr;
  odb::dbModITerm* top_dst_iterm = nullptr;
  if (dst_mod != common) {
    build_up(b, Pin{dst, nullptr, nullptr}, common, odb::dbIoType::INPUT, name, top_dst_net, top_dst_iterm);
  }
  if (top_dst_iterm) {
    if (!top_src_net) {
      // A modnet in the common module for the source, named after its flat net.
      Pin sp{src, nullptr, nullptr};
      dbNet* sflat = flat_net(sp);
      // The flat net's name as the timing network gives it: its base name under hierarchy.
      std::string un = unique_name(b, common, base_name(b, sflat->getConstName()), nullptr);
      odb::dbModNet* mn = odb::dbModNet::create(common, un.c_str());
      top_dst_iterm->connect(mn);
      disconnect_all(sp);
      connect_flat_and_hier(b, sp, sflat, mn);
      top_src_net = mn;
    } else {
      top_dst_iterm->connect(top_src_net);
    }
  } else {
    dst->connect(top_src_net);
  }
  reassociate_pin(b, Pin{src, nullptr, nullptr});
  reassociate_pin(b, Pin{dst, nullptr, nullptr});
  src_net->renameWithModNetInHighestHier();
  // Ports and pins the edit left unused, on each module instance of either chain once.
  std::unordered_set<odb::dbModInst*> cleaned;  // membership only: the order is the chains'
  for (auto* chain : {&src_chain, &dst_chain}) {
    for (odb::dbModule* m : *chain) {
      if (odb::dbModInst* mi = m->getModInst()) {
        if (cleaned.insert(mi).second) mi->removeUnusedPortsAndPins();
      }
    }
  }
}

}  // namespace hconn

// `src_inst/src_pin` (a driver) connected to `dst_inst/dst_pin` (a load) through the module
// hierarchy, `connection` naming any port or net made.
void hierarchical_connect(const OdbDb& h, rust::Str src_inst, rust::Str src_pin, rust::Str dst_inst, rust::Str dst_pin, rust::Str connection) {
  dbBlock* b = require_block(h);
  const std::string c = s(connection);
  hconn::connect(b, h.db->hasHierarchy(), require_iterm(h, src_inst, src_pin), require_iterm(h, dst_inst, dst_pin), c.c_str());
}

// The database's two views as lines, in odb's orders (for comparing an edit with another tool's):
// each flat net and its instance pins and ports; each module, its ports (and their modnets), its
// modnets (and their pins), its module instances (and their pins' modnets).
rust::Vec<rust::String> dump_hierarchy(const OdbDb& h) {
  dbBlock* b = require_block(h);
  rust::Vec<rust::String> out;
  auto push = [&](const std::string& x) { out.push_back(rust::String(x)); };
  for (dbNet* n : b->getNets()) {
    std::string l = "net " + n->getName() + " :";
    for (dbITerm* it : n->getITerms()) l += " " + it->getName();
    for (dbBTerm* bt : n->getBTerms()) l += " " + bt->getName();
    push(l);
  }
  for (dbBTerm* bt : b->getBTerms()) {
    push("port " + bt->getName() + " net " + (bt->getNet() ? bt->getNet()->getName() : "-") + " modnet " + (bt->getModNet() ? bt->getModNet()->getName() : "-"));
  }
  for (odb::dbModule* m : b->getModules()) {
    std::string mn = m->getName();
    push("module " + mn);
    for (odb::dbModBTerm* mb : m->getModBTerms()) {
      push("  modport " + std::string(mb->getName()) + " io " + mb->getIoType().getString() + " modnet " + (mb->getModNet() ? mb->getModNet()->getName() : "-"));
    }
    for (odb::dbModNet* net : m->getModNets()) {
      std::string l = "  modnet " + std::string(net->getName()) + " :";
      for (dbITerm* it : net->getITerms()) l += " " + it->getName();
      for (dbBTerm* bt : net->getBTerms()) l += " port:" + bt->getName();
      for (odb::dbModITerm* mi : net->getModITerms()) l += " " + std::string(mi->getParent()->getName()) + "/" + mi->getName();
      for (odb::dbModBTerm* mb : net->getModBTerms()) l += " modport:" + std::string(mb->getName());
      push(l);
    }
    for (odb::dbModInst* mi : m->getModInsts()) {
      push("  modinst " + std::string(mi->getName()) + " of " + mi->getMaster()->getName());
      for (odb::dbModITerm* t : mi->getModITerms()) {
        push("    modpin " + std::string(t->getName()) + " modnet " + (t->getModNet() ? t->getModNet()->getName() : "-"));
      }
    }
  }
  return out;
}

// ---- Hierarchy kept by the Verilog link (`Verilog2db::makeDbModule` / `makeChildInsts`) ----
//
// The link names each module itself (the unique-name rule is unit-tested at its site in the
// linker) and creates it here; every call is addressed by name and refuses when odb refuses, so a
// divergence from odb's own rules is an error, not a silently different database.
static odb::dbModule* module_or_top(const OdbDb& h, rust::Str module) {
  dbBlock* b = require_block(h);
  odb::dbModule* m = module.empty() ? b->getTopModule() : b->findModule(s(module).c_str());
  if (!m) throw std::runtime_error("vyges-opendb: module not found: " + s(module));
  return m;
}
// `dbModule::create(block, name)`; fails when the name is taken.
void module_create(const OdbDb& h, rust::Str name) {
  if (!odb::dbModule::create(require_block(h), s(name).c_str())) {
    throw std::runtime_error("vyges-opendb: module name taken: " + s(name));
  }
}
// `dbModInst::create(parent, master, name)`; "" is the top module.
void mod_inst_create(const OdbDb& h, rust::Str parent, rust::Str module, rust::Str name) {
  odb::dbModule* p = module_or_top(h, parent);
  odb::dbModule* m = module_or_top(h, module);
  if (!odb::dbModInst::create(p, m, s(name).c_str())) {
    throw std::runtime_error("vyges-opendb: module instance not created: " + s(name) + " of " + s(module));
  }
}
// `dbInst::create(block, master, name, false, module)`: the instance owned by `module` ("" = top).
void create_inst_in_module(const OdbDb& h, rust::Str master, rust::Str name, rust::Str module) {
  dbBlock* b = require_block(h);
  dbMaster* mm = h.db->findMaster(s(master).c_str());
  if (!mm) throw std::runtime_error("vyges-opendb: master not found: " + s(master));
  odb::dbModule* m = module_or_top(h, module);
  if (!dbInst::create(b, mm, s(name).c_str(), false, m)) {
    throw std::runtime_error("vyges-opendb: create_inst failed: " + s(name));
  }
}
// The end of `makeChildInsts`: a module's child and instance lists put back in creation order
// when odb holds them reversed.
void module_unreverse_lists(const OdbDb& h, rust::Str module) {
  odb::dbModule* m = module_or_top(h, module);
  if (m->getChildren().reversible() && m->getChildren().orderReversed()) {
    m->getChildren().reverse();
  }
  if (m->getInsts().reversible() && m->getInsts().orderReversed()) {
    m->getInsts().reverse();
  }
}
// ---- Module ports and module-instance pins (`Verilog2db::makeModBTerms` / `makeModITerms`, -hier) ----
static odb::dbIoType io_type_of(rust::Str io) {
  const std::string t = s(io);
  if (t == "INPUT") return odb::dbIoType::INPUT;
  if (t == "OUTPUT") return odb::dbIoType::OUTPUT;
  if (t == "INOUT") return odb::dbIoType::INOUT;
  throw std::runtime_error("vyges-opendb: unknown io type: " + t);
}
static odb::dbModBTerm* require_mod_bterm(odb::dbModule* m, rust::Str name) {
  odb::dbModBTerm* t = m->findModBTerm(s(name).c_str());
  if (!t) throw std::runtime_error("vyges-opendb: module port not found: " + s(name) + " of " + m->getName());
  return t;
}
// `dbModBTerm::create(module, name)`, then `setIoType`.
void mod_bterm_create(const OdbDb& h, rust::Str module, rust::Str name, rust::Str io) {
  odb::dbModule* m = module_or_top(h, module);
  odb::dbModBTerm* t = odb::dbModBTerm::create(m, s(name).c_str());
  if (!t) throw std::runtime_error("vyges-opendb: module port not created: " + s(name));
  t->setIoType(io_type_of(io));
}
// `dbBusPort::create(module, root, from, to)`, then `root->setBusPort`.
void bus_port_create(const OdbDb& h, rust::Str module, rust::Str root, int32_t from, int32_t to) {
  odb::dbModule* m = module_or_top(h, module);
  odb::dbModBTerm* r = require_mod_bterm(m, root);
  odb::dbBusPort* bp = odb::dbBusPort::create(m, r, from, to);
  if (!bp) throw std::runtime_error("vyges-opendb: bus port not created: " + s(root));
  r->setBusPort(bp);
}
// The bus port of `root`: `setMembers` (first) or `setLast` (last) to `member`.
void bus_port_set_member(const OdbDb& h, rust::Str module, rust::Str root, rust::Str member, bool last) {
  odb::dbModule* m = module_or_top(h, module);
  odb::dbBusPort* bp = require_mod_bterm(m, root)->getBusPort();
  if (!bp) throw std::runtime_error("vyges-opendb: not a bus port: " + s(root));
  odb::dbModBTerm* t = require_mod_bterm(m, member);
  if (last) bp->setLast(t); else bp->setMembers(t);
}
// `module->getModBTerms().reverse()` (the end of `makeModBTerms`).
void module_reverse_mod_bterms(const OdbDb& h, rust::Str module) {
  module_or_top(h, module)->getModBTerms().reverse();
}
// `dbModITerm::create(modinst, name, child modbterm)`; the module instance is `name` of `parent`.
void mod_iterm_create(const OdbDb& h, rust::Str parent, rust::Str modinst, rust::Str name) {
  odb::dbModInst* mi = module_or_top(h, parent)->findModInst(s(modinst).c_str());
  if (!mi) throw std::runtime_error("vyges-opendb: module instance not found: " + s(modinst));
  odb::dbModBTerm* child = require_mod_bterm(mi->getMaster(), name);
  if (!odb::dbModITerm::create(mi, s(name).c_str(), child)) {
    throw std::runtime_error("vyges-opendb: module instance pin not created: " + s(name));
  }
}
// ---- Module nets (`Verilog2db::constructModNet` / `makeModNetsForSubmodule`, -hier) ----
// `module->getModNet(name)`, else `dbModNet::create(module, name)`; true when created.
bool mod_net_find_or_create(const OdbDb& h, rust::Str module, rust::Str name) {
  odb::dbModule* m = module_or_top(h, module);
  const std::string n = s(name);
  if (m->getModNet(n.c_str())) return false;
  if (!odb::dbModNet::create(m, n.c_str())) throw std::runtime_error("vyges-opendb: module net not created: " + n);
  return true;
}
// `<terminal>->connect(modnet)` for module net `net` of `module`. kind: "iterm" (a = instance,
// b = pin), "bterm" (a = port), "moditerm" (a = module instance of `module`, b = its pin),
// "modbterm" (a = port of `module`).
void mod_net_connect(const OdbDb& h, rust::Str module, rust::Str net, rust::Str kind, rust::Str a, rust::Str b) {
  odb::dbModule* m = module_or_top(h, module);
  odb::dbModNet* mn = m->getModNet(s(net).c_str());
  if (!mn) throw std::runtime_error("vyges-opendb: module net not found: " + s(net) + " in " + m->getName());
  const std::string k = s(kind);
  if (k == "iterm") {
    require_iterm(h, a, b)->connect(mn);
  } else if (k == "bterm") {
    dbBTerm* bt = require_block(h)->findBTerm(s(a).c_str());
    if (!bt) throw std::runtime_error("vyges-opendb: port not found: " + s(a));
    bt->connect(mn);
  } else if (k == "moditerm") {
    odb::dbModInst* mi = m->findModInst(s(a).c_str());
    if (!mi) throw std::runtime_error("vyges-opendb: module instance not found: " + s(a));
    odb::dbModITerm* t = mi->findModITerm(s(b).c_str());
    if (!t) throw std::runtime_error("vyges-opendb: module instance pin not found: " + s(a) + "/" + s(b));
    t->connect(mn);
  } else if (k == "modbterm") {
    require_mod_bterm(m, a)->connect(mn);
  } else {
    throw std::runtime_error("vyges-opendb: unknown terminal kind: " + k);
  }
}
// The owner of a property: "block" (owner ignored), "inst" (flat name), "module" (name, "" = top).
static odb::dbObject* property_owner(const OdbDb& h, rust::Str kind, rust::Str owner) {
  dbBlock* b = require_block(h);
  const std::string k = s(kind);
  odb::dbObject* o = nullptr;
  if (k == "block") {
    o = b;
  } else if (k == "inst") {
    o = b->findInst(s(owner).c_str());
  } else if (k == "module") {
    o = owner.empty() ? b->getTopModule() : b->findModule(s(owner).c_str());
  } else {
    throw std::runtime_error("vyges-opendb: unknown property owner kind: " + k);
  }
  if (!o) throw std::runtime_error("vyges-opendb: " + k + " not found: " + s(owner));
  return o;
}
// `dbStringProperty::create(owner, name, value)`; fails when the owner already has `name`.
void create_string_property(const OdbDb& h, rust::Str kind, rust::Str owner, rust::Str name, rust::Str value) {
  if (!odb::dbStringProperty::create(property_owner(h, kind, owner), s(name).c_str(), s(value).c_str())) {
    throw std::runtime_error("vyges-opendb: property exists: " + s(name) + " on " + s(owner));
  }
}
// `dbStringProperty::create` on module instance `name` of module `parent` ("" = top), found by its
// local name (`dbModule::findModInst`), so an escaped `/` in a name needs no path parsing.
void create_mod_inst_string_property(const OdbDb& h, rust::Str parent, rust::Str name, rust::Str key, rust::Str value) {
  odb::dbModInst* mi = module_or_top(h, parent)->findModInst(s(name).c_str());
  if (!mi) throw std::runtime_error("vyges-opendb: module instance not found: " + s(name));
  if (!odb::dbStringProperty::create(mi, s(key).c_str(), s(value).c_str())) {
    throw std::runtime_error("vyges-opendb: property exists: " + s(key) + " on " + s(name));
  }
}
// `dbIntProperty::create(owner, name, value)`; fails when the owner already has `name`.
void create_int_property(const OdbDb& h, rust::Str kind, rust::Str owner, rust::Str name, int32_t value) {
  if (!odb::dbIntProperty::create(property_owner(h, kind, owner), s(name).c_str(), value)) {
    throw std::runtime_error("vyges-opendb: property exists: " + s(name) + " on " + s(owner));
  }
}
// Every property of an object in odb's list order, `name:<s|b|i|d>=value`, space separated.
static std::string property_list(odb::dbObject* o) {
  std::string r;
  for (odb::dbProperty* p : odb::dbProperty::getProperties(o)) {
    std::string n = p->getName();
    std::string v;
    char t = '?';
    switch (p->getType()) {
      case odb::dbProperty::STRING_PROP: t = 's'; v = ((odb::dbStringProperty*) p)->getValue(); break;
      case odb::dbProperty::BOOL_PROP: t = 'b'; v = ((odb::dbBoolProperty*) p)->getValue() ? "1" : "0"; break;
      case odb::dbProperty::INT_PROP: t = 'i'; v = std::to_string(((odb::dbIntProperty*) p)->getValue()); break;
      case odb::dbProperty::DOUBLE_PROP: t = 'd'; v = std::to_string(((odb::dbDoubleProperty*) p)->getValue()); break;
    }
    if (!r.empty()) r += " ";
    r += n + ":" + t + "=" + v;
  }
  return r;
}
// The module view and the properties as lines, the format of the reference-side gate dump
// (hierarchical-import probes): modules in block order with their properties, child module
// instances and instances (with `nets`, their dbModNets and members; with `ports`, their
// dbModBTerms); module instances (with `ports`, their dbModITerms); block and instance
// properties; child blocks.
rust::Vec<rust::String> dump_modules(const OdbDb& h, bool ports, bool nets) {
  dbBlock* b = require_block(h);
  rust::Vec<rust::String> out;
  auto push = [&](const std::string& x) { out.push_back(rust::String(x)); };
  auto join = [](const std::vector<std::string>& v) {
    std::string r;
    for (size_t i = 0; i < v.size(); i++) { if (i) r += " "; r += v[i]; }
    return r;
  };
  push("== MODULES");
  for (odb::dbModule* m : b->getModules()) {
    odb::dbModInst* mi = m->getModInst();
    push("MODULE " + std::string(m->getName()) + " modinst=" + (mi ? mi->getHierarchicalName() : std::string("-")) + " props=" + property_list(m));
    std::vector<std::string> c;
    for (odb::dbModInst* x : m->getChildren()) c.push_back(x->getName());
    push("  CHILDREN " + join(c));
    c.clear();
    for (dbInst* x : m->getInsts()) c.push_back(x->getName());
    push("  INSTS " + join(c));
    if (nets) {
      for (odb::dbModNet* n : m->getModNets()) {
        std::vector<std::string> it, bt, mi, mb;
        for (dbITerm* x : n->getITerms()) it.push_back(x->getInst()->getName() + "/" + x->getMTerm()->getName());
        for (dbBTerm* x : n->getBTerms()) bt.push_back(x->getName());
        for (odb::dbModITerm* x : n->getModITerms()) mi.push_back(std::string(x->getParent()->getName()) + "/" + x->getName());
        for (odb::dbModBTerm* x : n->getModBTerms()) mb.push_back(x->getName());
        push("  MODNET " + std::string(n->getName()) + " iterms=" + join(it) + " bterms=" + join(bt) + " moditerms=" + join(mi) + " modbterms=" + join(mb));
      }
    }
    if (ports) {
      for (odb::dbModBTerm* x : m->getModBTerms()) {
        odb::dbBusPort* bp = x->getBusPort();
        std::string bus = "-";
        if (bp) {
          bus = std::to_string(bp->getFrom()) + ":" + std::to_string(bp->getTo()) + ":" + (bp->getMembers() ? bp->getMembers()->getName() : "NULL") + ":" + (bp->getLast() ? bp->getLast()->getName() : "NULL");
        }
        odb::dbModITerm* pm = x->getParentModITerm();
        push("  MODBTERM " + std::string(x->getName()) + " " + x->getIoType().getString() + " busport=" + (x->isBusPort() ? "1" : "0") + " bus=" + bus + " parent_moditerm=" + (pm ? pm->getName() : "-"));
      }
    }
  }
  push("== MODINSTS");
  for (odb::dbModInst* m : b->getModInsts()) {
    push("MODINST " + m->getHierarchicalName() + " master=" + m->getMaster()->getName() + " parent=" + m->getParent()->getName() + " props=" + property_list(m));
    if (ports) {
      for (odb::dbModITerm* x : m->getModITerms()) {
        push("  MODITERM " + std::string(x->getName()) + " child=" + (x->getChildModBTerm() ? x->getChildModBTerm()->getName() : "NULL"));
      }
    }
  }
  push("== PROPS");
  push("BLOCK props=" + property_list(b));
  for (dbInst* i : b->getInsts()) {
    std::string p = property_list(i);
    if (!p.empty()) push("IPROP " + i->getName() + " " + p);
  }
  push("== CHILD_BLOCKS");
  for (dbBlock* c : b->getChildren()) {
    push("CHILD " + c->getName() + " insts=" + std::to_string(c->getInsts().size()) + " modules=" + std::to_string(c->getModules().size()));
  }
  return out;
}

// A block-level double property: empty when ABSENT, else its value (`Resizer::initBlock` reads
// `limit_sizing_area` / `limit_sizing_leakage`, which `set_opt_config` writes).
rust::Vec<double> block_double_property(const OdbDb& h, rust::Str name) {
  rust::Vec<double> out;
  odb::dbBlock* b = block_of(h);
  if (!b) return out;
  if (odb::dbDoubleProperty* p = odb::dbDoubleProperty::find(b, s(name).c_str())) {
    out.push_back(p->getValue());
  }
  return out;
}
rust::Vec<rust::String> block_string_property(const OdbDb& h, rust::Str name) {
  rust::Vec<rust::String> out;
  odb::dbBlock* b = block_of(h);
  if (!b) return out;
  if (odb::dbStringProperty* p = odb::dbStringProperty::find(b, s(name).c_str())) {
    out.push_back(rust::String(p->getValue()));
  }
  return out;
}
rust::Vec<int32_t> block_int_property(const OdbDb& h, rust::Str name) {
  rust::Vec<int32_t> out;
  odb::dbBlock* b = block_of(h);
  if (!b) return out;
  if (odb::dbIntProperty* p = odb::dbIntProperty::find(b, s(name).c_str())) {
    out.push_back(p->getValue());
  }
  return out;
}
// Set-or-create (`set_opt_config` writes the sizing limits this way).
void block_set_double_property(const OdbDb& h, rust::Str name, double value) {
  odb::dbBlock* b = require_block(h);
  std::string n = s(name);
  if (odb::dbDoubleProperty* p = odb::dbDoubleProperty::find(b, n.c_str())) {
    p->setValue(value);
  } else {
    odb::dbDoubleProperty::create(b, n.c_str(), value);
  }
}
// Set-or-create, the same order grt uses: an existing property is updated in place rather than
// duplicated.
void block_set_bool_property(const OdbDb& h, rust::Str name, bool value) {
  odb::dbBlock* b = require_block(h);
  std::string n = s(name);
  if (odb::dbBoolProperty* p = odb::dbBoolProperty::find(b, n.c_str())) {
    p->setValue(value);
  } else if (!odb::dbBoolProperty::create(b, n.c_str(), value)) {
    throw std::runtime_error("vyges-opendb: could not create bool property " + n);
  }
}
int32_t iterm_bool_property(const OdbDb& h, rust::Str iterm, rust::Str name) {
  odb::dbBlock* b = h.db->getChip() ? h.db->getChip()->getBlock() : nullptr;
  if (!b) return -1;
  std::string full = s(iterm);
  std::size_t slash = full.rfind('/');
  if (slash == std::string::npos) return -1;
  odb::dbInst* inst = b->findInst(full.substr(0, slash).c_str());
  if (!inst) return -1;
  odb::dbITerm* it = inst->findITerm(full.substr(slash + 1).c_str());
  if (!it) return -1;
  odb::dbBoolProperty* p = odb::dbBoolProperty::find(it, s(name).c_str());
  return p ? (p->getValue() ? 1 : 0) : -1;
}
int32_t mterm_bool_property(const OdbDb& h, rust::Str master, rust::Str term, rust::Str name) {
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return -1;
  odb::dbMTerm* t = m->findMTerm(s(term).c_str());
  if (!t) return -1;
  odb::dbBoolProperty* p = odb::dbBoolProperty::find(t, s(name).c_str());
  return p ? (p->getValue() ? 1 : 0) : -1;
}
// ⚠️ `dbMPin::getGeometry()` defaults to include_decomposed_polygons = TRUE, so a POLYGON port
// comes back as the rectangles it decomposes into. A caller that also reads `getPolygonGeometry()`
// would then see the same shape twice, in two different forms. This variant passes FALSE.
rust::Vec<int32_t> mterm_pin_boxes_excluding_polygons(const OdbDb& h, rust::Str master,
                                                      rust::Str term) {
  rust::Vec<int32_t> out;
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  odb::dbMTerm* t = m->findMTerm(s(term).c_str());
  if (!t) return out;
  for (odb::dbMPin* p : t->getMPins())
    for (odb::dbBox* b : p->getGeometry(false)) push_box(out, b->getTechLayer(), b->getBox());
  return out;
}
// The POLYGON ports of an instance terminal, already through the instance transform.
//
// Flattened as `layer, point count, x0, y0, x1, y1, ...` per polygon. The transform is applied
// here so callers do not have to reimplement `dbTransform` on a polygon.
rust::Vec<int32_t> iterm_pin_polygons(const OdbDb& h, rust::Str iterm) {
  rust::Vec<int32_t> out;
  odb::dbBlock* b = h.db->getChip() ? h.db->getChip()->getBlock() : nullptr;
  if (!b) return out;
  std::string full = s(iterm);
  std::size_t slash = full.rfind('/');
  if (slash == std::string::npos) return out;
  odb::dbInst* inst = b->findInst(full.substr(0, slash).c_str());
  if (!inst) return out;
  odb::dbITerm* it = inst->findITerm(full.substr(slash + 1).c_str());
  if (!it) return out;
  const odb::dbTransform xform = inst->getTransform();
  for (odb::dbMPin* p : it->getMTerm()->getMPins()) {
    for (odb::dbPolygon* geom : p->getPolygonGeometry()) {
      odb::dbTechLayer* layer = geom->getTechLayer();
      if (!layer) continue;
      odb::Polygon poly = geom->getPolygon();
      xform.apply(poly);
      const std::vector<odb::Point> pts = poly.getPoints();
      out.push_back(layer->getNumber());
      out.push_back(static_cast<int32_t>(pts.size()));
      for (const odb::Point& pt : pts) { out.push_back(pt.x()); out.push_back(pt.y()); }
    }
  }
  return out;
}
// `odb::Polygon::bloat` — boost::polygon's resize, returning a closed counter-clockwise ring.
//
// 🔑 Bound rather than reimplemented: a 45-degree polygon's offset is not a per-edge shift, and a
// hand-rolled version would diverge from the reference silently.
//
// ⛔ UPSTREAM REMOVED `Polygon::bloat` in `dd643b2e74` (odb, 2026-08-26) — it had no caller left in
// OpenROAD, and we were its only consumer. **The four lines below are that deleted body verbatim**,
// re-expressed against the `odb::geom` helpers it already called, so this stays a transcription of
// the reference rather than a reimplementation of it:
//
//     const geom::BoostPolygonSet poly_out_set = geom::toPolygonSet(*this) + margin;
//     const auto polygons = geom::extractPolygons(poly_out_set);
//     if (polygons.empty()) { return Polygon(); }
//     return polygons[0];
//
// 🔑 `operator+` on a polygon SET is boost's resize (bloat), not a union — the `using` declaration
// below is what selects it, and dropping it silently changes the meaning. An empty result yields an
// empty ring, which is upstream's `Polygon()`.
rust::Vec<int32_t> polygon_bloat(rust::Slice<const int32_t> pts, int32_t margin) {
  using boost::polygon::operators::operator+;
  rust::Vec<int32_t> out;
  if (pts.size() < 6 || pts.size() % 2 != 0) return out;
  std::vector<odb::Point> in;
  in.reserve(pts.size() / 2);
  for (std::size_t i = 0; i + 1 < pts.size(); i += 2) in.emplace_back(pts[i], pts[i + 1]);
  const odb::Polygon poly(in);
  const odb::geom::BoostPolygonSet bloated = odb::geom::toPolygonSet(poly) + margin;
  const std::vector<odb::Polygon> polygons = odb::geom::extractPolygons(bloated);
  if (polygons.empty()) return out;
  for (const odb::Point& pt : polygons[0].getPoints()) {
    out.push_back(pt.x());
    out.push_back(pt.y());
  }
  return out;
}
// The clock-tree builder's blockage merge, in the reference's own loops and boost::polygon calls:
// every placed BLOCK-master instance's box grown by its hard halo (transformed), then every hard
// placement blockage, into one 90-degree set; bloated then shrunk by the margins (which closes gaps
// narrower than twice them); each resulting polygon's extents in `get_polygons` order.
// Returns `[macros max dx, macros max dy, x0, y0, x1, y1, ...]` (empty without a block).
rust::Vec<int32_t> cts_merge_blockages(const OdbDb& h, int32_t bloat_w, int32_t bloat_h) {
  namespace gtl = boost::polygon;
  using boost::polygon::operators::operator+=;
  rust::Vec<int32_t> out;
  dbBlock* block = block_of(h);
  if (!block) return out;
  uint32_t max_dx = 0, max_dy = 0;
  gtl::polygon_90_set_data<int> set;
  for (odb::dbInst* inst : block->getInsts()) {
    if (inst->getMaster()->getType().isBlock() && inst->getPlacementStatus().isPlaced()) {
      odb::dbBox* halo = inst->getHalo();
      odb::Rect th = odb::Rect();
      if (halo != nullptr && !halo->isSoft()) {
        th = inst->getTransformedHalo();
      }
      odb::Rect ib = inst->getBBox()->getBox();
      odb::Rect box(ib.xMin() - th.xMin(), ib.yMin() - th.yMin(), ib.xMax() + th.xMax(), ib.yMax() + th.yMax());
      max_dx = std::max(max_dx, static_cast<uint32_t>(box.dx()));
      max_dy = std::max(max_dy, static_cast<uint32_t>(box.dy()));
      set += box;
    }
  }
  for (odb::dbBlockage* b : block->getBlockages()) {
    if (!b->isSoft()) {
      set += b->getBBox()->getBox();
    }
  }
  gtl::bloat(set, bloat_w, bloat_w, bloat_h, bloat_h);
  gtl::shrink(set, bloat_w, bloat_w, bloat_h, bloat_h);
  std::vector<gtl::polygon_90_with_holes_data<int>> polys;
  set.get_polygons(polys);
  out.push_back(static_cast<int32_t>(max_dx));
  out.push_back(static_cast<int32_t>(max_dy));
  for (const auto& poly : polys) {
    odb::Rect r;
    gtl::extents(r, poly);
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
  }
  return out;
}
// `RDLSegment::preprocess`'s geometry, in the reference's own boost::polygon calls and order.
//
// 🔑 **Bound rather than reimplemented, and `interact` is the reason.** `polygon_90_set_data::
// interact(that)` is TOUCH connectivity, not a boolean AND: it decomposes the set, builds a touch
// graph through `touch_90_operation` -- the same scanline machinery behind
// `connectivity_extraction_90` -- and keeps WHOLE polygons whose label touches `that`'s. Two shapes
// sharing an edge with zero gap interact; their intersection is empty. Substituting `a & b` reads
// as an obvious simplification and silently routes a pair the reference locks.
//
// The bloat/union/shrink/subtract below is boost's standard morphological closing, which is how the
// reference builds the stub that bridges a sub-spacing gap.
//
// Returns `[verdict, x0, y0, x1, y1, ...]`:
//   0  the shapes do not interact, even bloated -- a route is needed
//   1  the shapes interact as they are -- locked, and NO wire is written
//   2  they interact once bloated by `min_dist` -- locked, and the rects that follow are the stubs
rust::Vec<int32_t> rdl_preprocess(rust::Slice<const int32_t> source_rects,
                                  rust::Slice<const int32_t> dest_rects,
                                  int32_t min_dist) {
  using Rectangle = boost::polygon::rectangle_data<int>;
  using Polygon90Set = boost::polygon::polygon_90_set_data<int>;
  using boost::polygon::operators::operator+=;
  using boost::polygon::operators::operator-=;

  rust::Vec<int32_t> out;
  if (source_rects.size() % 4 != 0 || dest_rects.size() % 4 != 0) return out;
  if (source_rects.empty() || dest_rects.empty()) {
    out.push_back(0);
    return out;
  }

  auto build = [](rust::Slice<const int32_t> r) {
    Polygon90Set ps;
    for (std::size_t i = 0; i + 3 < r.size(); i += 4) {
      ps += Rectangle(r[i], r[i + 1], r[i + 2], r[i + 3]);
    }
    return ps;
  };

  const Polygon90Set source = build(source_rects);
  const Polygon90Set dest = build(dest_rects);

  // 1. "check if route is even needed, ie, shapes overlap"
  {
    Polygon90Set check = dest;
    check.interact(source);
    if (!check.empty()) {
      out.push_back(1);
      return out;
    }
  }

  // 2. within the layer's spacing: locked, and the gap is filled with stubs
  {
    Polygon90Set check = dest;
    check.bloat(min_dist, min_dist, min_dist, min_dist);
    check.interact(source);
    if (!check.empty()) {
      Polygon90Set source_bloat = source;
      source_bloat.bloat(min_dist, min_dist, min_dist, min_dist);
      check += source_bloat;
      check.shrink(min_dist, min_dist, min_dist, min_dist);
      check -= source;
      std::vector<Rectangle> rects;
      check.get_rectangles(rects);
      out.push_back(2);
      for (const Rectangle& r : rects) {
        out.push_back(boost::polygon::xl(r));
        out.push_back(boost::polygon::yl(r));
        out.push_back(boost::polygon::xh(r));
        out.push_back(boost::polygon::yh(r));
      }
      return out;
    }
  }

  out.push_back(0);
  return out;
}

rust::Vec<int32_t> mpin_boxes(const OdbDb& h, rust::Str master, rust::Str term, std::size_t idx) {
  rust::Vec<int32_t> out;
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  odb::dbMTerm* t = m->findMTerm(s(term).c_str());
  if (!t) return out;
  std::size_t k = 0;
  for (odb::dbMPin* p : t->getMPins()) {
    if (k++ != idx) continue;
    for (odb::dbBox* b : p->getGeometry()) push_box(out, b->getTechLayer(), b->getBox());
    return out;
  }
  return out;
}
rust::Vec<std::int64_t> inst_halo(const OdbDb& h, rust::Str inst) {
  rust::Vec<std::int64_t> out;
  dbBlock* b = h.db->getChip() ? h.db->getChip()->getBlock() : nullptr;
  if (!b) return out;
  dbInst* i = b->findInst(s(inst).c_str());
  if (!i) return out;
  odb::dbBox* halo = i->getHalo();
  if (!halo) return out;
  odb::Rect r = halo->getBox();
  out.push_back(r.xMin());
  out.push_back(r.yMin());
  out.push_back(r.xMax());
  out.push_back(r.yMax());
  out.push_back(halo->isSoft() ? 1 : 0);
  return out;
}
rust::Vec<int32_t> techvialayerrule_rect(const OdbDb& h, std::size_t gen_idx, std::size_t layer_idx) {
  rust::Vec<int32_t> out;
  odb::dbTech* tech = h.db->getTech();
  if (!tech) return out;
  std::size_t k = 0;
  for (odb::dbTechViaGenerateRule* g : tech->getViaGenerateRules()) {
    if (k++ != gen_idx) continue;
    if (layer_idx >= g->getViaLayerRuleCount()) return out;
    odb::dbTechViaLayerRule* lr = g->getViaLayerRule(layer_idx);
    if (!lr || !lr->hasRect()) return out;
    odb::Rect r;
    lr->getRect(r);
    out.push_back(r.xMin()); out.push_back(r.yMin());
    out.push_back(r.xMax()); out.push_back(r.yMax());
    return out;
  }
  return out;
}

void via_create_generated(const OdbDb& h, rust::Str name, rust::Str rule,
                          rust::Str bottom, rust::Str cut, rust::Str top,
                          int32_t cut_w, int32_t cut_h,
                          int32_t spacing_x, int32_t spacing_y,
                          int32_t bot_enc_x, int32_t bot_enc_y,
                          int32_t top_enc_x, int32_t top_enc_y,
                          int32_t rows, int32_t cols,
                          int32_t origin_x, int32_t origin_y) {
  dbBlock* b = require_block(h);
  if (b->findVia(s(name).c_str())) return;  // already there; leave it as it stands
  odb::dbTech* tech = h.db->getTech();
  if (!tech) throw std::runtime_error("no tech");
  odb::dbTechLayer* bl = tech->findLayer(s(bottom).c_str());
  odb::dbTechLayer* cl = tech->findLayer(s(cut).c_str());
  odb::dbTechLayer* tl = tech->findLayer(s(top).c_str());
  if (!bl || !cl || !tl) throw std::runtime_error("unknown layer for via " + s(name));
  odb::dbVia* v = odb::dbVia::create(b, s(name).c_str());
  if (!rule.empty()) {
    for (odb::dbTechViaGenerateRule* r : tech->getViaGenerateRules()) {
      if (r->getName() == s(rule)) { v->setViaGenerateRule(r); break; }
    }
  }
  odb::dbViaParams p = v->getViaParams();
  p.setBottomLayer(bl);
  p.setCutLayer(cl);
  p.setTopLayer(tl);
  p.setXCutSize(cut_w);
  p.setYCutSize(cut_h);
  p.setXCutSpacing(spacing_x);
  p.setYCutSpacing(spacing_y);
  p.setXBottomEnclosure(bot_enc_x);
  p.setYBottomEnclosure(bot_enc_y);
  p.setXTopEnclosure(top_enc_x);
  p.setYTopEnclosure(top_enc_y);
  p.setNumCutRows(rows);
  p.setNumCutCols(cols);
  // A via built from a technology-declared one is offset by that via's own cut centre; a via
  // built from a generate rule is centred already and passes 0 here.
  p.setXOrigin(origin_x);
  p.setYOrigin(origin_y);
  v->setViaParams(p);
}

void swire_add_via(const OdbDb& h, rust::Str net, bool fixed, rust::Str via,
                   int32_t x, int32_t y, rust::Str shape) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  // A generated via is a BLOCK via and a technology-declared one is not, and they take different
  // `dbSBox::create` overloads. Looking only in the block finds every via this engine generated
  // and none of the technology's -- so a level that falls back to a tech via was chosen, counted
  // and then silently dropped at the write. On a technology with no applicable VIARULE GENERATE
  // that is every via of that level: 742 of 1484 on one ASAP7 design.
  odb::dbVia* v = b->findVia(s(via).c_str());
  odb::dbTechVia* tv = nullptr;
  if (!v) {
    odb::dbTech* t = b->getDb()->getTech();
    tv = t ? t->findVia(s(via).c_str()) : nullptr;
  }
  if (!v && !tv) throw std::runtime_error("no via named " + s(via));
  const odb::dbWireType want = fixed ? odb::dbWireType::FIXED : odb::dbWireType::ROUTED;
  odb::dbSWire* w = nullptr;
  // ⚠️ The FIRST match is the NEWEST swire: `dbSet` iterates a net's swires in reverse
  // creation order. `writeToDb` creates one per segment and writes into the one it just
  // made, so "most recently created" is what this has to find — and here that is the first,
  // not the last. Taking the last put every segment's wires into swire number one and left
  // the rest empty, which the DEF shows as a run of bare `+ FIXED` entries.
  for (odb::dbSWire* e : n->getSWires()) { if (e->getWireType() == want) { w = e; break; } }
  if (!w) w = odb::dbSWire::create(n, want);
  const odb::dbWireShapeType st(s(shape).c_str());
  if (v) {
    odb::dbSBox::create(w, v, x, y, st);
  } else {
    odb::dbSBox::create(w, tv, x, y, st);
  }
}

// The spacing the DATABASE would use for a shape of this width running `prl` alongside another --
// `dbTechLayer::getSpacing(width, length)`, which is three rules and a default, not one table:
//
//   1. V5.4 SPACING rules with a RANGE: the smallest whose range covers the width
//   2. the V5.5 SPACINGTABLE, which OVERWRITES whatever (1) found
//   3. failing both, the smallest V5.4 rule whose range ends BELOW the width
//   4. failing all three, the layer's plain SPACING
//
// ⚠️ **`layer_find_v55_spacing` is only step 2**, and answers 0 where the layer has no V5.5 table
// at all. A caller that reads it as "the spacing" gets a keep-out short by whatever the range
// rules add, and a caller that patches the gap with the plain SPACING alone skips step 1 -- which
// is a different wrong answer, not a fix.
int32_t layer_get_spacing_for(const OdbDb& h, rust::Str layer, int32_t width, int32_t length) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return 0;
  return l->getSpacing(width, length);
}

int32_t layer_find_v55_spacing(const OdbDb& h, rust::Str layer, int32_t width, int32_t prl) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l || !l->hasV55SpacingRules()) return 0;
  return l->findV55Spacing(width, prl);
}

// The TWOWIDTHS spacing table's answer for two shapes of the given widths running `prl` alongside
// each other, 0 where the layer declares no such table.
//
// ⚠️ **Not an alternative to the V55 rules but a companion to them.** A layer may declare both,
// and a caller asking how far to keep clear must take the LARGER: OpenROAD's own
// `TechLayer::getSpacing` is `std::max(layer->getSpacing(width, length),
// layer->findTwSpacing(width, width, length))`. Asking only one of the two answers with a keep-out
// that is short by whatever the other rule adds.
int32_t layer_find_tw_spacing(const OdbDb& h, rust::Str layer, int32_t width1, int32_t width2,
                              int32_t prl) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l || !l->hasTwoWidthsSpacingRules()) return 0;
  return l->findTwSpacing(width1, width2, prl);
}

// The minimum area a shape on this layer must have, 0 if the layer sets none.
//
// Where LEF58 AREA rules exist the LARGEST of them governs and the layer's own AREA is ignored
// entirely rather than combined with them; a rule of 0 is skipped, not treated as a minimum.
// Every box of a named tech via as flat (layer_number, x0, y0, x1, y1) quintuples.
//
// A tech via is a fixed piece of geometry: cut boxes on its cut layer and metal boxes on its two
// routing layers. Everything the generator needs — the cut rect, the cut centres, and the two
// enclosure rects — is derived from these and nothing else.
// Every box of one block pin as flat (layer_number, x0, y0, x1, y1) quintuples.
//
// ⚠️ A pin's bounding box is already exposed, and it is not the same thing: a pin may carry boxes
// on several layers, and an obstruction belongs to the layer its box is on.
rust::Vec<int32_t> bpin_layer_boxes(const OdbDb& h, rust::Str bterm, std::size_t pin) {
  rust::Vec<int32_t> out;
  dbBlock* b = require_block(h);
  odb::dbBTerm* bt = b->findBTerm(s(bterm).c_str());
  if (!bt) return out;
  std::size_t k = 0;
  for (odb::dbBPin* bp : bt->getBPins()) {
    if (k++ != pin) continue;
    for (odb::dbBox* box : bp->getBoxes()) {
      auto* layer = box->getTechLayer();
      if (layer == nullptr) continue;
      out.push_back(static_cast<int32_t>(layer->getNumber()));
      out.push_back(box->xMin());
      out.push_back(box->yMin());
      out.push_back(box->xMax());
      out.push_back(box->yMax());
    }
    break;
  }
  return out;
}

rust::Vec<int32_t> bpin_layer_box_masks(const OdbDb& h, rust::Str bterm, std::size_t pin) {
  rust::Vec<int32_t> out;
  dbBlock* b = require_block(h);
  odb::dbBTerm* bt = b->findBTerm(s(bterm).c_str());
  if (!bt) return out;
  std::size_t k = 0;
  for (odb::dbBPin* bp : bt->getBPins()) {
    if (k++ != pin) continue;
    for (odb::dbBox* box : bp->getBoxes()) {
      if (box->getTechLayer() == nullptr) continue;  // as bpin_layer_boxes skips it
      out.push_back(static_cast<int32_t>(box->getLayerMask()));
    }
    break;
  }
  return out;
}

// Every boundary rectangle of a named region, flattened as x0,y0,x1,y1 per box.
//
// A region may carry more than one box -- DEF allows a non-rectangular region, expressed as
// several rectangles -- so all of them are returned rather than the first.
rust::Vec<int32_t> region_boundaries(const OdbDb& h, rust::Str region) {
  rust::Vec<int32_t> out;
  dbBlock* b = require_block(h);
  odb::dbRegion* r = b->findRegion(s(region).c_str());
  if (!r) return out;
  for (odb::dbBox* box : r->getBoundaries()) {
    out.push_back(box->xMin());
    out.push_back(box->yMin());
    out.push_back(box->xMax());
    out.push_back(box->yMax());
  }
  return out;
}

// Every special-wire box of one net, flattened as
// layer number, x0, y0, x1, y1, wire shape type, octilinear -- seven values per box.
//
// The wire shape type is odb::dbWireShapeType::Value: 0 NONE, 1 RING, 2 PADRING, 3 BLOCKRING,
// 4 STRIPE, 5 FOLLOWPIN, 6 IOWIRE, 7 COREWIRE, 8 BLOCKWIRE, 9 BLOCKAGEWIRE, 10 FILLWIRE,
// 11 DRCFILL. A caller deciding what a shape may connect to needs it: a stripe and a ring are
// landing targets where a follow pin or a fill wire is not.
//
// A VIA box is decomposed into the metal it occupies on each layer, placed at the via's own
// coordinates -- the enclosures above and below are real metal and anything reasoning about
// occupied space needs them, not the cut alone.
//
// The octilinear flag marks a box whose direction is diagonal. Its two corners do NOT describe
// the metal: the shape is a 45-degree segment inside that bounding box, so a caller must treat it
// as occupied space rather than as something to connect to.
//
// ⚠️ Distinct from swire_boxes, which flattens every net's boxes together with no net, no type
// and no octilinear flag. That is enough for density fill, which only asks *is this occupied*;
// it is not enough for anything that must also ask *whose is it, and of what kind*.
rust::Vec<int64_t> net_swire_shapes(const OdbDb& h, rust::Str net) {
  rust::Vec<int64_t> out;
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) return out;
  auto push = [&out](odb::dbTechLayer* layer, const odb::Rect& r, int type, bool octilinear) {
    if (!layer) return;
    out.push_back(layer->getNumber());
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
    out.push_back(type);
    out.push_back(octilinear ? 1 : 0);
  };
  std::vector<odb::dbShape> via_shapes;
  for (odb::dbSWire* sw : n->getSWires()) {
    for (odb::dbSBox* sbox : sw->getWires()) {
      const int type = sbox->getWireShapeType().getValue();
      if (sbox->isVia()) {
        odb::dbShape shape;
        if (odb::dbVia* via = sbox->getBlockVia()) {
          shape.setVia(via, sbox->getBox());
        } else if (odb::dbTechVia* techvia = sbox->getTechVia()) {
          shape.setVia(techvia, sbox->getBox());
        } else {
          continue;
        }
        via_shapes.clear();
        odb::dbShape::getViaBoxes(shape, via_shapes);
        for (const odb::dbShape& vs : via_shapes) push(vs.getTechLayer(), vs.getBox(), type, false);
      } else {
        push(sbox->getTechLayer(), sbox->getBox(), type,
             sbox->getDirection() == odb::dbSBox::OCTILINEAR);
      }
    }
  }
  return out;
}

// Every special-wire box of one net, in the form `RDLRouter::populateObstructions` needs:
// `(layer number, is_fixed, is_octilinear, x0, y0, x1, y1, width)`.
//
// The router inserts every swire box on its routing layer as an obstruction, and discriminates on
// the SWIRE's wire type -- `swire->getWireType() != dbWireType::FIXED` -- to skip the wires it is
// about to destroy and rebuild on the nets it is routing now. `net_swire_shapes` cannot answer
// that: it reports each box's `getWireShapeType()` (IOWIRE/STRIPE), which is a different field,
// and it flattens an octagon to its bounding rectangle.
//
// For an OCTILINEAR box the two points are the octagon's centre-low and centre-high and `width`
// is its width, so the caller can rebuild the true shape; for a rectangle they are the box and
// `width` is 0. A via box carries no tech layer and is skipped, which is what the reference's own
// `box->getTechLayer() != layer_` test does with it.
rust::Vec<int64_t> net_swire_obstacles(const OdbDb& h, rust::Str net) {
  rust::Vec<int64_t> out;
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) return out;
  for (odb::dbSWire* sw : n->getSWires()) {
    const int64_t is_fixed = sw->getWireType() == odb::dbWireType::FIXED ? 1 : 0;
    for (odb::dbSBox* sbox : sw->getWires()) {
      odb::dbTechLayer* layer = sbox->getTechLayer();
      if (layer == nullptr) continue;
      out.push_back(layer->getNumber());
      out.push_back(is_fixed);
      if (sbox->getDirection() == odb::dbSBox::OCTILINEAR) {
        const odb::Oct o = sbox->getOct();
        const odb::Point lo = o.getCenterLow();
        const odb::Point hi = o.getCenterHigh();
        out.push_back(1);
        out.push_back(lo.x());
        out.push_back(lo.y());
        out.push_back(hi.x());
        out.push_back(hi.y());
        out.push_back(o.getWidth());
      } else {
        const odb::Rect r = sbox->getBox();
        out.push_back(0);
        out.push_back(r.xMin());
        out.push_back(r.yMin());
        out.push_back(r.xMax());
        out.push_back(r.yMax());
        out.push_back(0);
      }
    }
  }
  return out;
}

rust::Vec<int32_t> tech_via_boxes(const OdbDb& h, rust::Str via) {
  rust::Vec<int32_t> out;
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechVia* v = tech ? tech->findVia(s(via).c_str()) : nullptr;
  if (!v) return out;
  for (auto* box : v->getBoxes()) {
    auto* layer = box->getTechLayer();
    if (layer == nullptr) continue;
    const odb::Rect r = box->getBox();
    out.push_back(static_cast<int32_t>(layer->getNumber()));
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
  }
  return out;
}

// The name of a tech via's bottom or top routing layer; empty when there is no such via.
rust::String tech_via_layer(const OdbDb& h, rust::Str via, rust::Str which) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechVia* v = tech ? tech->findVia(s(via).c_str()) : nullptr;
  if (!v) return rust::String("");
  odb::dbTechLayer* l = s(which) == "top" ? v->getTopLayer() : v->getBottomLayer();
  return rust::String(l ? l->getName() : "");
}

// A routing layer's own minimum AREA, as `dbTechLayer::getArea` returns it: the layer's AREA value,
// 0 when it sets none. ⚠️ NOT `layer_min_area`, which lets LEF58 AREA rules govern — a reader that
// takes the raw field (the CUGR router's min-length rule) needs this one.
int64_t layer_get_area(const OdbDb& h, rust::Str layer) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  return l ? l->getArea() : 0;
}

// A layer's V55 parallel-run spacing table exactly as its two getters return it, flattened:
//   [ok_wl, n_widths, n_lengths, widths..., lengths..., ok_table, rows, cols, table row-major...]
// `ok_wl` is `getV55SpacingWidthsAndLengths`' result (false unless the layer has V55 rules) and
// `ok_table` is `getV55SpacingTable`'s (false when the matrix holds no element). The two are
// independent calls upstream, so both flags are reported rather than one standing for the other.
// Rows are widths, columns lengths.
rust::Vec<uint32_t> layer_v55_spacing_table(const OdbDb& h, rust::Str layer) {
  rust::Vec<uint32_t> out;
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  std::vector<uint32_t> widths, lengths;
  const bool ok_wl = l != nullptr && l->getV55SpacingWidthsAndLengths(widths, lengths);
  out.push_back(ok_wl ? 1 : 0);
  out.push_back(static_cast<uint32_t>(widths.size()));
  out.push_back(static_cast<uint32_t>(lengths.size()));
  for (uint32_t w : widths) out.push_back(w);
  for (uint32_t v : lengths) out.push_back(v);
  std::vector<std::vector<uint32_t>> table;
  const bool ok_table = l != nullptr && l->getV55SpacingTable(table);
  out.push_back(ok_table ? 1 : 0);
  out.push_back(static_cast<uint32_t>(table.size()));
  out.push_back(static_cast<uint32_t>(table.empty() ? 0 : table[0].size()));
  for (const auto& row : table) {
    for (uint32_t v : row) out.push_back(v);
  }
  return out;
}

// A layer's classic TWOWIDTHS spacing table as its getters return it, flattened:
//   [has, n, widths..., prls..., table row-major (n x n)...]
// `has` is `hasTwoWidthsSpacingRules` (index rows present AND a non-empty matrix); without it the
// rest is empty. A row without PRL keeps odb's -1 (lefin's default for a width with no PRL).
rust::Vec<int32_t> layer_two_widths_spacing_table(const OdbDb& h, rust::Str layer) {
  rust::Vec<int32_t> out;
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (l == nullptr || !l->hasTwoWidthsSpacingRules()) {
    out.push_back(0);
    return out;
  }
  const uint32_t n = l->getTwoWidthsSpacingTableNumWidths();
  out.push_back(1);
  out.push_back(static_cast<int32_t>(n));
  for (uint32_t i = 0; i < n; i++) out.push_back(static_cast<int32_t>(l->getTwoWidthsSpacingTableWidth(i)));
  for (uint32_t i = 0; i < n; i++) out.push_back(static_cast<int32_t>(l->getTwoWidthsSpacingTablePRL(i)));
  for (uint32_t i = 0; i < n; i++) {
    for (uint32_t j = 0; j < n; j++) out.push_back(static_cast<int32_t>(l->getTwoWidthsSpacingTableEntry(i, j)));
  }
  return out;
}

// `dbNet::getFirstDriverTerm`, by name: "I:<inst>/<mterm>" for an instance terminal, "B:<bterm>"
// for a block terminal, "" when there is none (a supply net, or no driving terminal).
rust::String net_first_driver_term(const OdbDb& h, rust::Str net) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  odb::dbObject* t = n ? n->getFirstDriverTerm() : nullptr;
  if (t == nullptr) return rust::String("");
  if (t->getObjectType() == odb::dbITermObj) {
    auto* it = static_cast<odb::dbITerm*>(t);
    return rust::String("I:" + it->getInst()->getName() + "/" + it->getMTerm()->getName());
  }
  return rust::String("B:" + static_cast<odb::dbBTerm*>(t)->getName());
}

// Every box of a net's special wires with each VIA expanded into its shapes (`dbSBox::getViaBoxes`,
// the via's boxes moved to its point), flat `(layer number, from_via, x0, y0, x1, y1)`, in
// `getSWires()` then `getWires()` order. A box with no tech layer reports layer number -1. An
// octilinear wire box reports its bounding box, as `getBox` does.
rust::Vec<int64_t> net_swire_expanded_boxes(const OdbDb& h, rust::Str net) {
  rust::Vec<int64_t> out;
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) return out;
  auto push = [&](odb::dbTechLayer* layer, int64_t from_via, const odb::Rect& r) {
    out.push_back(layer ? layer->getNumber() : -1);
    out.push_back(from_via);
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
  };
  std::vector<odb::dbShape> via_boxes;
  for (odb::dbSWire* sw : n->getSWires()) {
    for (odb::dbSBox* sbox : sw->getWires()) {
      if (sbox->isVia()) {
        sbox->getViaBoxes(via_boxes);
        for (const odb::dbShape& shape : via_boxes) push(shape.getTechLayer(), 1, shape.getBox());
      } else {
        push(sbox->getTechLayer(), 0, sbox->getBox());
      }
    }
  }
  return out;
}

// LEF58 cut spacing tables, addressed by (layer, index).
//
// ⚠️ These take a CUT CLASS and side flags, so the binding generator cannot synthesise them —
// it emits only argument-free getters. The rule set is also a nameless dbSet, so it had no count
// accessor either and could not be enumerated at all.
//
// 🔑 Where a cut layer states no `SPACING` of its own — which every ASAP7 cut layer does — this
// table is the ONLY place the cut pitch comes from.
static odb::dbTechLayerCutSpacingTableDefRule* cst_rule(const OdbDb& h, rust::Str layer,
                                                        std::size_t idx) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return nullptr;
  std::size_t k = 0;
  for (odb::dbTechLayerCutSpacingTableDefRule* r : l->getTechLayerCutSpacingTableDefRules()) {
    if (k++ == idx) return r;
  }
  return nullptr;
}

// ── LEF58 ARRAYSPACING ────────────────────────────────────────────────────────────────────────
//
// A cut layer's ARRAYSPACING rules say that once a via holds enough cuts in a row, the cuts must be
// grouped: N per group at the ordinary cut pitch, with a wider `SPACING` between groups.
//
//     ARRAYSPACING CUTSPACING 0.114
//       ARRAYCUTS 3 SPACING 1.0
//       ARRAYCUTS 4 SPACING 1.5
//       ARRAYCUTS 5 SPACING 2.0 ;
//
// ⚠️ **A rule naming no cut class applies to every via**, which is what `ViaGenerator::isCutClass`
// says by returning true whenever either side is null — so an empty class here is "any", never
// "none".
static odb::dbTechLayerArraySpacingRule* array_rule(const OdbDb& h, rust::Str layer,
                                                    std::size_t idx) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return nullptr;
  std::size_t i = 0;
  for (auto* r : l->getTechLayerArraySpacingRules()) {
    if (i++ == idx) return r;
  }
  return nullptr;
}

// ── V5.4 ADJACENTCUTS spacing ──────────────────────────────────────────────
// A cut layer's LEF 5.4 `SPACING <s> ADJACENTCUTS <n> WITHIN <w>` rules, which a via array must
// honour once enough of its cuts are adjacent. Exposed raw so the rule that reads them stays in
// Rust where it can be tested; `within` is not exposed because the generator never consults it.
static odb::dbTechLayerSpacingRule* v54_rule(const OdbDb& h, rust::Str layer, std::size_t idx) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return nullptr;
  // ⚠️ The pinned API answers with a `dbSet`, not an out-parameter, so index by walking it —
  // which is also the order the generator sees them in.
  std::size_t i = 0;
  for (auto* r : l->getV54SpacingRules()) {
    if (i++ == idx) return r;
  }
  return nullptr;
}

std::size_t num_v54_spacing_rules(const OdbDb& h, rust::Str layer) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return 0;
  std::size_t n = 0;
  for (auto* r : l->getV54SpacingRules()) {
    (void) r;
    n++;
  }
  return n;
}

rust::Vec<int32_t> v54_spacing_rule_eol(const OdbDb& h, rust::Str layer, std::size_t idx) {
  rust::Vec<int32_t> out;
  auto* r = v54_rule(h, layer, idx);
  uint32_t width = 0, within = 0, par_space = 0, par_within = 0;
  bool parallel = false, two_edges = false;
  if (!r || !r->getEol(width, within, parallel, par_space, par_within, two_edges)) return out;
  for (int32_t v : {static_cast<int32_t>(width), static_cast<int32_t>(within), static_cast<int32_t>(parallel),
                    static_cast<int32_t>(par_space), static_cast<int32_t>(par_within), static_cast<int32_t>(two_edges)}) {
    out.push_back(v);
  }
  return out;
}

// 0 where the rule carries no adjacent-cut clause at all.
uint32_t v54_spacing_rule_adjacent_cuts(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = v54_rule(h, layer, idx);
  uint32_t numcuts = 0, within = 0, spacing = 0;
  bool except_same_pgnet = false;
  if (!r || !r->getAdjacentCuts(numcuts, within, spacing, except_same_pgnet)) return 0;
  return numcuts;
}

int32_t v54_spacing_rule_adjacent_spacing(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = v54_rule(h, layer, idx);
  uint32_t numcuts = 0, within = 0, spacing = 0;
  bool except_same_pgnet = false;
  if (!r || !r->getAdjacentCuts(numcuts, within, spacing, except_same_pgnet)) return 0;
  return static_cast<int32_t>(spacing);
}

bool v54_spacing_rule_adjacent_except_same_pgnet(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = v54_rule(h, layer, idx);
  uint32_t numcuts = 0, within = 0, spacing = 0;
  bool except_same_pgnet = false;
  if (!r || !r->getAdjacentCuts(numcuts, within, spacing, except_same_pgnet)) return false;
  return except_same_pgnet;
}

// ── Whether a net has a routed wire at all ─────────────────────────────────────
// `dbNet::getWire() != nullptr` — the object, not its content: a global router's "has wires"
// flag is exactly this, and a net can carry a wire object before any segment is decoded from it.
bool net_has_wire(const OdbDb& h, rust::Str net) {
  dbBlock* b = block_of(h);
  odb::dbNet* n = b ? b->findNet(s(net).c_str()) : nullptr;
  return n && n->getWire() != nullptr;
}

// ── A tech via's string property ──────────────────────────────────────────────
// Whether a via carries a string property of this name. ⚠️ Not `dbTechVia::isDefault`: the
// `OR_DEFAULT` property that `dbBlock::getDefaultVias` reads is a separate LEF `PROPERTY`, and a
// `DEFAULT` via without it is not one of those defaults.
bool techvia_has_string_property(const OdbDb& h, rust::Str via, rust::Str name) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechVia* v = tech ? tech->findVia(s(via).c_str()) : nullptr;
  return v && odb::dbStringProperty::find(v, s(name).c_str()) != nullptr;
}

// ── V5.4 spacing, the rule itself ──────────────────────────────────────────────
// A routing layer's LEF 5.4 `SPACING <s> [RANGE <min> <max>]` rules: the spacing, and the width
// range the rule is limited to — empty where it has none (`hasRange` false).
uint32_t v54_spacing_rule_spacing(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = v54_rule(h, layer, idx);
  return r ? r->getSpacing() : 0;
}

rust::Vec<uint32_t> v54_spacing_rule_range(const OdbDb& h, rust::Str layer, std::size_t idx) {
  rust::Vec<uint32_t> out;
  auto* r = v54_rule(h, layer, idx);
  if (r && r->hasRange()) {
    uint32_t rmin = 0, rmax = 0;
    r->getRange(rmin, rmax);
    out.push_back(rmin);
    out.push_back(rmax);
  }
  return out;
}

std::size_t num_array_spacing_rules(const OdbDb& h, rust::Str layer) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return 0;
  std::size_t n = 0;
  for (auto* r : l->getTechLayerArraySpacingRules()) { (void) r; n++; }
  return n;
}

// The cut class the rule is restricted to, or "" where it names none -- which means EVERY class.
rust::String array_spacing_rule_cut_class(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = array_rule(h, layer, idx);
  if (!r) return rust::String("");
  odb::dbTechLayerCutClassRule* c = r->getCutClass();
  return rust::String(c ? c->getName() : "");
}

bool array_spacing_rule_is_parallel_overlap(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = array_rule(h, layer, idx);
  return r ? r->isParallelOverlap() : false;
}

bool array_spacing_rule_is_long_array(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = array_rule(h, layer, idx);
  return r ? r->isLongArray() : false;
}

// ⚠️ Zero means the rule states no width limit, not a limit of nothing: the reference skips a rule
// only when `getArrayWidth() != 0 && getArrayWidth() > width`.
int32_t array_spacing_rule_array_width(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = array_rule(h, layer, idx);
  return r ? r->getArrayWidth() : 0;
}

// ⚠️ Zero likewise means the rule states none, and the via keeps the cut pitch it already had.
int32_t array_spacing_rule_cut_spacing(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = array_rule(h, layer, idx);
  return r ? r->getCutSpacing() : 0;
}

// The ARRAYCUTS table flattened to (cuts, spacing) pairs, in the map's own ascending order.
rust::Vec<int32_t> array_spacing_rule_cuts_spacing(const OdbDb& h, rust::Str layer,
                                                   std::size_t idx) {
  rust::Vec<int32_t> out;
  auto* r = array_rule(h, layer, idx);
  if (!r) return out;
  for (const auto& [cuts, spacing] : r->getCutsArraySpacing()) {
    out.push_back(cuts);
    out.push_back(spacing);
  }
  return out;
}

std::size_t num_cut_spacing_table_rules(const OdbDb& h, rust::Str layer) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return 0;
  std::size_t n = 0;
  for (auto* r : l->getTechLayerCutSpacingTableDefRules()) { (void) r; n++; }
  return n;
}

int32_t cut_spacing_table_max_spacing(const OdbDb& h, rust::Str layer, std::size_t idx,
                                      rust::Str cls) {
  auto* r = cst_rule(h, layer, idx);
  if (!r) return 0;
  // pdn's square-cut pitch (`ViaGenerator::determineCutSpacing`): the LARGER of the class pair's
  // two values (upstream b68d654714, in the pin 4155ac31; MIN at 27288f5).
  return r->getMaxSpacing(s(cls), s(cls),
                          odb::dbTechLayerCutSpacingTableDefRule::MAX);
}

int32_t cut_spacing_table_spacing(const OdbDb& h, rust::Str layer, std::size_t idx,
                                  rust::Str cls, bool side1, bool side2) {
  auto* r = cst_rule(h, layer, idx);
  if (!r) return 0;
  return r->getSpacing(s(cls), side1, s(cls), side2);
}

bool cut_spacing_table_is_center_and_edge(const OdbDb& h, rust::Str layer, std::size_t idx,
                                          rust::Str cls) {
  auto* r = cst_rule(h, layer, idx);
  return r ? r->isCenterAndEdge(s(cls), s(cls)) : false;
}

bool cut_spacing_table_is_center_to_center(const OdbDb& h, rust::Str layer, std::size_t idx,
                                           rust::Str cls) {
  auto* r = cst_rule(h, layer, idx);
  return r ? r->isCenterToCenter(s(cls), s(cls)) : false;
}

int64_t layer_min_area(const OdbDb& h, rust::Str layer) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return 0;
  auto rules = l->getTechLayerAreaRules();
  if (!rules.empty()) {
    int64_t most = 0;
    for (auto* r : rules) {
      const int64_t a = r->getArea();
      if (a > most) most = a;
    }
    return most;
  }
  return l->hasArea() ? l->getArea() : 0;
}

void swire_add_box_shaped(const OdbDb& h, rust::Str net, bool fixed, rust::Str layer,
                          int32_t x1, int32_t y1, int32_t x2, int32_t y2, rust::Str shape) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("no layer named " + s(layer));
  const odb::dbWireType want = fixed ? odb::dbWireType::FIXED : odb::dbWireType::ROUTED;
  odb::dbSWire* w = nullptr;
  // ⚠️ The FIRST match is the NEWEST swire: `dbSet` iterates a net's swires in reverse
  // creation order. `writeToDb` creates one per segment and writes into the one it just
  // made, so "most recently created" is what this has to find — and here that is the first,
  // not the last. Taking the last put every segment's wires into swire number one and left
  // the rest empty, which the DEF shows as a run of bare `+ FIXED` entries.
  for (odb::dbSWire* e : n->getSWires()) { if (e->getWireType() == want) { w = e; break; } }
  if (!w) w = odb::dbSWire::create(n, want);
  odb::dbSBox::create(w, l, x1, y1, x2, y2, odb::dbWireShapeType(s(shape).c_str()));
}

void swire_add_box_octilinear(const OdbDb& h, rust::Str net, bool fixed, rust::Str layer,
                              int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                              int32_t width, rust::Str shape) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("no layer named " + s(layer));
  if (width <= 0) throw std::runtime_error("a diagonal wire needs a positive width");
  const odb::dbWireType want = fixed ? odb::dbWireType::FIXED : odb::dbWireType::ROUTED;
  odb::dbSWire* w = nullptr;
  // ⚠️ The FIRST match is the NEWEST swire: `dbSet` iterates a net's swires in reverse
  // creation order. `writeToDb` creates one per segment and writes into the one it just
  // made, so "most recently created" is what this has to find — and here that is the first,
  // not the last. Taking the last put every segment's wires into swire number one and left
  // the rest empty, which the DEF shows as a run of bare `+ FIXED` entries.
  for (odb::dbSWire* e : n->getSWires()) { if (e->getWireType() == want) { w = e; break; } }
  if (!w) w = odb::dbSWire::create(n, want);
  // ⛔ Endpoints, NOT a bounding box: the two points are the segment's centre line and `width`
  // is carried separately. Passing a bbox here would place a rectangle where a 45 belongs.
  odb::dbSBox::create(w, l, x1, y1, x2, y2, odb::dbWireShapeType(s(shape).c_str()),
                      odb::dbSBox::OCTILINEAR, width);
}

void swire_add_box(const OdbDb& h, rust::Str net, bool fixed, rust::Str layer,
                   int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("no layer named " + s(layer));
  const odb::dbWireType want = fixed ? odb::dbWireType::FIXED : odb::dbWireType::ROUTED;
  odb::dbSWire* w = nullptr;
  // ⚠️ The FIRST match is the NEWEST swire: `dbSet` iterates a net's swires in reverse
  // creation order. `writeToDb` creates one per segment and writes into the one it just
  // made, so "most recently created" is what this has to find — and here that is the first,
  // not the last. Taking the last put every segment's wires into swire number one and left
  // the rest empty, which the DEF shows as a run of bare `+ FIXED` entries.
  for (odb::dbSWire* e : n->getSWires()) { if (e->getWireType() == want) { w = e; break; } }
  if (!w) w = odb::dbSWire::create(n, want);
  odb::dbSBox::create(w, l, x1, y1, x2, y2, odb::dbWireShapeType::IOWIRE);
}
// Start a fresh special wire on a net, so what follows is grouped separately.
//
// 🔑 `RDLRouter::writeToDb` calls `dbSWire::create` once per SEGMENT, so a routed net ends up with
// one swire per segment rather than one for the whole net. That grouping is visible in the DEF —
// each swire prints its own status keyword and the rest of its wires print `NEW` — so a writer that
// creates one swire per net emits a different file for identical geometry.
void net_new_swire(const OdbDb& h, rust::Str net, bool fixed) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  odb::dbSWire::create(n, fixed ? odb::dbWireType::FIXED : odb::dbWireType::ROUTED);
}
std::size_t swire_clear_routed(const OdbDb& h, rust::Str net) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  std::size_t removed = 0;
  auto wires = n->getSWires();
  for (auto it = wires.begin(); it != wires.end();) {
    if ((*it)->getWireType() == odb::dbWireType::FIXED) { ++it; continue; }
    it = odb::dbSWire::destroy(it);
    ++removed;
  }
  return removed;
}
rust::Vec<uint32_t> block_net_ids(const OdbDb& h) {
  rust::Vec<uint32_t> out;
  dbBlock* b = block_of(h);
  if (!b) return out;
  for (dbNet* n : b->getNets()) {
    out.push_back(n->getId());
  }
  return out;
}
rust::Vec<uint32_t> insts_iterm_ids(const OdbDb& h, rust::Slice<const rust::String> insts) {
  rust::Vec<uint32_t> out;
  dbBlock* b = block_of(h);
  for (const rust::String& name : insts) {
    odb::dbInst* i = b ? b->findInst(std::string(name).c_str()) : nullptr;
    if (!i) {
      out.push_back(4);
      out.push_back(0);
      continue;
    }
    out.push_back((i->isDoNotTouch() ? 1u : 0u) | (i->isFixed() ? 2u : 0u));
    odb::dbMaster* m = i->getMaster();
    out.push_back(m->getMTermCount());
    // the master's pin order, the order its pin names are listed in
    for (odb::dbMTerm* t : m->getMTerms()) {
      odb::dbITerm* it = i->getITerm(t);
      out.push_back(it ? it->getId() : 0);
    }
  }
  return out;
}
uint32_t inst_get_id(const OdbDb& h, rust::Str inst) {
  dbBlock* b = require_block(h);
  odb::dbInst* i = b->findInst(s(inst).c_str());
  if (!i) throw std::runtime_error("no instance named " + s(inst));
  return i->getId();
}
uint32_t net_get_id(const OdbDb& h, rust::Str net) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  return n->getId();
}
rust::Vec<std::int64_t> net_iterm_places(const OdbDb& h, rust::Str net) {
  rust::Vec<std::int64_t> out;
  odb::dbNet* n = gen_net(h, net);
  if (!n) return out;
  for (odb::dbITerm* t : n->getITerms()) {
    odb::dbInst* i = t->getInst();
    int x = 0, y = 0;
    if (!t->getAvgXY(&x, &y)) {
      x = i->getOrigin().getX();
      y = i->getOrigin().getY();
    }
    out.push_back(t->getId());
    out.push_back(x);
    out.push_back(y);
    out.push_back(i->isPlaced() ? 1 : 0);
  }
  return out;
}
uint32_t iterm_get_id(const OdbDb& h, rust::Str inst, rust::Str pin) {
  dbBlock* b = require_block(h);
  odb::dbInst* i = b->findInst(s(inst).c_str());
  if (!i) throw std::runtime_error("no instance named " + s(inst));
  odb::dbITerm* t = i->findITerm(s(pin).c_str());
  if (!t) throw std::runtime_error("no terminal " + s(pin) + " on " + s(inst));
  return t->getId();
}
uint32_t bterm_get_id(const OdbDb& h, rust::Str bterm) {
  dbBlock* b = require_block(h);
  odb::dbBTerm* t = b->findBTerm(s(bterm).c_str());
  if (!t) throw std::runtime_error("no block terminal named " + s(bterm));
  return t->getId();
}
void bterm_create(const OdbDb& h, rust::Str net, rust::Str name) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  if (!odb::dbBTerm::create(n, s(name).c_str()))
    throw std::runtime_error("cannot create block terminal " + s(name));
}
// Remove every bpin on a terminal that a person did not pin in place.
// ⚠️ **FIXED is the exemption and it is the whole rule** — a generator owns what it produced and
// must leave alone what was placed deliberately. Same contract as `swire_clear_routed`.
// Remove a block terminal outright.
// 🔑 **A generator destroys the terminals IT created that ended up carrying no pin geometry**, and
// only those — a terminal the design arrived with stays, empty or not. Without this a design that
// asks for no pins at all still gains a shapeless terminal per supply net.
void bterm_destroy(const OdbDb& h, rust::Str bterm) {
  dbBlock* b = require_block(h);
  odb::dbBTerm* t = b->findBTerm(s(bterm).c_str());
  if (t) odb::dbBTerm::destroy(t);
}

std::size_t bterm_clear_unfixed_bpins(const OdbDb& h, rust::Str bterm) {
  dbBlock* b = require_block(h);
  odb::dbBTerm* t = b->findBTerm(s(bterm).c_str());
  if (!t) return 0;
  auto bpins = t->getBPins();
  odb::PtrSet<odb::dbBPin> pins(bpins.begin(), bpins.end());
  std::size_t n = 0;
  for (odb::dbBPin* p : pins) {
    if (!p->getPlacementStatus().isFixed()) {
      odb::dbBPin::destroy(p);
      n++;
    }
  }
  return n;
}

// Add one rectangle to a terminal's pin geometry, and report whether it was new.
//
// 🔑 **Every box goes on ONE bpin, not one bpin per box.** A dbBPin is a PORT in the DEF, so a
// terminal built box-per-pin writes several PORT blocks with separate placements where the
// reference writes one PORT carrying several LAYER lines — a difference visible in the DEF for
// geometry that is otherwise identical. The reference reuses the FIRST existing pin and creates
// one only when the terminal has none.
//
// ⚠️ **A rectangle already present on this layer is not added twice**, and the placement status is
// still set: two components can legitimately produce the same shape.
bool bterm_add_pin_box(const OdbDb& h, rust::Str bterm, rust::Str layer,
                       int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  dbBlock* b = require_block(h);
  odb::dbBTerm* t = b->findBTerm(s(bterm).c_str());
  if (!t) throw std::runtime_error("no block terminal named " + s(bterm));
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("no layer named " + s(layer));
  const odb::Rect want(x1, y1, x2, y2);

  odb::dbBPin* pin = nullptr;
  auto pins = t->getBPins();
  for (odb::dbBPin* p : pins) {
    for (odb::dbBox* box : p->getBoxes()) {
      if (box->getTechLayer() == l && box->getBox() == want) {
        pin = p;
      }
    }
  }

  bool added = false;
  if (pin == nullptr) {
    pin = pins.empty() ? odb::dbBPin::create(t) : *pins.begin();
    odb::dbBox::create(pin, l, x1, y1, x2, y2);
    added = true;
  }
  pin->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  return added;
}

std::size_t bterm_create_pin(const OdbDb& h, rust::Str bterm, rust::Str layer,
                             int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  dbBlock* b = require_block(h);
  odb::dbBTerm* t = b->findBTerm(s(bterm).c_str());
  if (!t) throw std::runtime_error("no block terminal named " + s(bterm));
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) throw std::runtime_error("no layer named " + s(layer));
  odb::dbBPin* p = odb::dbBPin::create(t);
  if (!p) throw std::runtime_error("cannot create a pin on " + s(bterm));
  odb::dbBox::create(p, l, x1, y1, x2, y2);
  std::size_t i = 0;
  for (odb::dbBPin* q : t->getBPins()) { if (q == p) return i; ++i; }
  return i;
}
void net_destroy(const OdbDb& h, rust::Str net) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net named " + s(net));
  odb::dbNet::destroy(n);
}
rust::Vec<int32_t> master_pin_boxes(const OdbDb& h, rust::Str master) {
  rust::Vec<int32_t> out;
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) return out;
  for (odb::dbMTerm* t : m->getMTerms())
    for (odb::dbMPin* p : t->getMPins())
      for (odb::dbBox* b : p->getGeometry()) push_box(out, b->getTechLayer(), b->getBox());
  return out;
}
rust::String layer_get_type(const OdbDb& h, rust::Str layer) {
  odb::dbTech* t = h.db->getTech();
  odb::dbTechLayer* l = t ? t->findLayer(s(layer).c_str()) : nullptr;
  return l ? rust::String(l->getType().getString()) : rust::String();
}

// ── LEF58 WIDTHTABLE ───────────────────────────────────────────────────────
// A routing layer may declare the only widths a wire on it is allowed to take. Exposed raw — the
// count, the WRONGDIRECTION flag and the table itself — because the rule that reads them is
// conditional in three ways (direction, an empty table, a width past the last entry) and belongs
// in Rust where it can be tested without a technology.
static odb::dbTechLayerWidthTableRule* width_table_rule(const OdbDb& h, rust::Str layer,
                                                        std::size_t idx) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return nullptr;
  std::size_t i = 0;
  for (auto* r : l->getTechLayerWidthTableRules()) {
    if (i++ == idx) return r;
  }
  return nullptr;
}

std::size_t num_width_table_rules(const OdbDb& h, rust::Str layer) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return 0;
  std::size_t n = 0;
  for (auto* r : l->getTechLayerWidthTableRules()) { (void) r; n++; }
  return n;
}

// ⚠️ WRONGDIRECTION INVERTS which shapes the table applies to: a plain table constrains a wire
// running the layer's own way, a WRONGDIRECTION one constrains a wire running across it. Reading
// the flag as "also applies" instead of "applies instead" checks the wrong shapes both ways round.
bool width_table_rule_is_wrong_direction(const OdbDb& h, rust::Str layer, std::size_t idx) {
  auto* r = width_table_rule(h, layer, idx);
  return r ? r->isWrongDirection() : false;
}

// The allowed widths, in the order the rule states them, in database units.
rust::Vec<int32_t> width_table_rule_widths(const OdbDb& h, rust::Str layer, std::size_t idx) {
  rust::Vec<int32_t> out;
  auto* r = width_table_rule(h, layer, idx);
  if (!r) return out;
  for (int w : r->getWidthTable()) {
    out.push_back(w);
  }
  return out;
}

bool ndr_create(const OdbDb& h, rust::Str name) {
  dbBlock* b = require_block(h);
  return odb::dbTechNonDefaultRule::create(b, s(name).c_str()) != nullptr;
}
bool ndr_layer_rule_set(const OdbDb& h, rust::Str ndr, rust::Str layer, int32_t what, int32_t value) {
  odb::dbTechNonDefaultRule* r = gen_ndr(h, ndr);
  dbTech* tech = h.db->getTech();
  dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!r || !l) return false;
  odb::dbTechLayerRule* lr = r->getLayerRule(l);
  if (!lr) lr = odb::dbTechLayerRule::create(r, l);
  if (!lr) return false;
  if (what == 0) lr->setWidth(value); else lr->setSpacing(value);
  return true;
}
bool ndr_add_use_via(const OdbDb& h, rust::Str ndr, rust::Str via) {
  odb::dbTechNonDefaultRule* r = gen_ndr(h, ndr);
  dbTech* tech = h.db->getTech();
  odb::dbTechVia* v = tech ? tech->findVia(s(via).c_str()) : nullptr;
  if (!r || !v) return false;
  r->addUseVia(v);
  return true;
}
rust::Vec<rust::String> ndr_use_vias(const OdbDb& h, rust::Str ndr) {
  rust::Vec<rust::String> out;
  odb::dbTechNonDefaultRule* r = gen_ndr(h, ndr);
  if (!r) return out;
  std::vector<odb::dbTechVia*> vias;
  r->getUseVias(vias);
  for (odb::dbTechVia* v : vias) out.push_back(rust::String(v->getName()));
  return out;
}
rust::Vec<rust::String> ndr_use_via_rules(const OdbDb& h, rust::Str ndr) {
  rust::Vec<rust::String> out;
  odb::dbTechNonDefaultRule* r = gen_ndr(h, ndr);
  if (!r) return out;
  std::vector<odb::dbTechViaGenerateRule*> rules;
  r->getUseViaRules(rules);
  for (odb::dbTechViaGenerateRule* g : rules) out.push_back(rust::String(g->getName()));
  return out;
}
rust::Vec<int32_t> ndr_layer_rule_wire_exts(const OdbDb& h, rust::Str ndr) {
  rust::Vec<int32_t> out;
  odb::dbTechNonDefaultRule* r = gen_ndr(h, ndr);
  if (!r) return out;
  std::vector<odb::dbTechLayerRule*> rules;
  r->getLayerRules(rules);
  for (odb::dbTechLayerRule* lr : rules) out.push_back(lr->getWireExtension());
  return out;
}
rust::Vec<rust::String> ndr_layer_rule_layers(const OdbDb& h, rust::Str ndr) {
  rust::Vec<rust::String> out;
  odb::dbTechNonDefaultRule* r = gen_ndr(h, ndr);
  if (!r) return out;
  std::vector<odb::dbTechLayerRule*> rules;
  r->getLayerRules(rules);
  for (odb::dbTechLayerRule* lr : rules) out.push_back(rust::String(lr->getLayer()->getName()));
  return out;
}
rust::Vec<int32_t> ndr_layer_rule_params(const OdbDb& h, rust::Str ndr) {
  rust::Vec<int32_t> out;
  odb::dbTechNonDefaultRule* r = gen_ndr(h, ndr);
  if (!r) return out;
  std::vector<odb::dbTechLayerRule*> rules;
  r->getLayerRules(rules);
  for (odb::dbTechLayerRule* lr : rules) {
    out.push_back(lr->getWidth());
    out.push_back(lr->getSpacing());
  }
  return out;
}

// An instance terminal's PREFERRED access points (`dbITerm::getPrefAccessPoints`, in its order:
// by master pin id), flattened as x, y, routing level per point. The point is as stored —
// relative to the instance's location.
rust::Vec<int32_t> iterm_pref_access_points(const OdbDb& h, rust::Str inst, rust::Str pin) {
  rust::Vec<int32_t> out;
  dbITerm* t = require_inst(h, inst)->findITerm(s(pin).c_str());
  if (!t) return out;
  for (odb::dbAccessPoint* ap : t->getPrefAccessPoints()) {
    const odb::Point p = ap->getPoint();
    out.push_back(p.x());
    out.push_back(p.y());
    out.push_back(ap->getLayer() != nullptr ? ap->getLayer()->getRoutingLevel() : 0);
  }
  return out;
}

// EVERY access point of an instance terminal (`dbITerm::getAccessPoints`), in that map's order:
// master pins ascending by id (the map compares by object id), each pin's points in stored order,
// for the instance's pin-access index. Flattened as x, y, routing level per point; the point is
// as stored -- relative to the instance's location.
rust::Vec<int32_t> iterm_access_points(const OdbDb& h, rust::Str inst, rust::Str pin) {
  rust::Vec<int32_t> out;
  dbITerm* t = require_inst(h, inst)->findITerm(s(pin).c_str());
  if (!t) return out;
  for (const auto& [mpin, aps] : t->getAccessPoints()) {
    for (odb::dbAccessPoint* ap : aps) {
      const odb::Point p = ap->getPoint();
      out.push_back(p.x());
      out.push_back(p.y());
      out.push_back(ap->getLayer() != nullptr ? ap->getLayer()->getRoutingLevel() : 0);
    }
  }
  return out;
}

// How many access points an instance terminal has over ALL its master pins (`getAccessPoints`).
std::size_t iterm_access_point_count(const OdbDb& h, rust::Str inst, rust::Str pin) {
  dbITerm* t = require_inst(h, inst)->findITerm(s(pin).c_str());
  if (!t) return 0;
  std::size_t n = 0;
  for (const auto& [mpin, aps] : t->getAccessPoints()) n += aps.size();
  return n;
}

// A block pin's access points (`dbBPin::getAccessPoints`, stored order), flattened as x, y,
// routing level — absolute coordinates.
rust::Vec<int32_t> bpin_access_points(const OdbDb& h, rust::Str bterm, std::size_t pin) {
  rust::Vec<int32_t> out;
  dbBlock* b = require_block(h);
  odb::dbBTerm* bt = b->findBTerm(s(bterm).c_str());
  if (!bt) return out;
  std::size_t k = 0;
  for (odb::dbBPin* bp : bt->getBPins()) {
    if (k++ != pin) continue;
    for (odb::dbAccessPoint* ap : bp->getAccessPoints()) {
      const odb::Point p = ap->getPoint();
      out.push_back(p.x());
      out.push_back(p.y());
      out.push_back(ap->getLayer() != nullptr ? ap->getLayer()->getRoutingLevel() : 0);
    }
    break;
  }
  return out;
}

rust::Vec<rust::String> net_guides(const OdbDb& h, rust::Str net) {
  rust::Vec<rust::String> out;
  odb::dbNet* n = require_block(h)->findNet(s(net).c_str());
  if (!n) return out;
  for (odb::dbGuide* g : n->getGuides()) {
    const odb::Rect b = g->getBox();
    const std::string via = g->getViaLayer() ? g->getViaLayer()->getName() : std::string();
    out.push_back(rust::String(g->getLayer()->getName() + "," + via + "," + std::to_string(b.xMin()) + "," +
                               std::to_string(b.yMin()) + "," + std::to_string(b.xMax()) + "," + std::to_string(b.yMax()) + "," +
                               std::to_string(static_cast<int>(g->isCongested()))));
  }
  return out;
}

rust::Vec<rust::String> net_wire_decode(const OdbDb& h, rust::Str net) {
  rust::Vec<rust::String> out;
  odb::dbNet* n = require_block(h)->findNet(s(net).c_str());
  if (!n || !n->getWire()) return out;
  odb::dbWireDecoder d;
  d.begin(n->getWire());
  odb::dbWireDecoder::OpCode op = d.next();
  out.push_back(rust::String(std::string("T|") + d.getWireType().getString()));
  const auto num = [](int v) { return std::to_string(v); };
  while (true) {
    std::string r = num(static_cast<int>(op));
    switch (op) {
      case odb::dbWireDecoder::PATH:
      case odb::dbWireDecoder::JUNCTION:
      case odb::dbWireDecoder::SHORT:
      case odb::dbWireDecoder::VWIRE:
        r += "|" + std::string(d.getLayer()->getName());
        break;
      case odb::dbWireDecoder::POINT: {
        int x, y;
        d.getPoint(x, y);
        r += "|" + num(x) + "|" + num(y);
        break;
      }
      case odb::dbWireDecoder::POINT_EXT: {
        int x, y, e;
        d.getPoint(x, y, e);
        r += "|" + num(x) + "|" + num(y) + "|" + num(e);
        break;
      }
      case odb::dbWireDecoder::VIA: {
        odb::dbVia* v = d.getVia();
        r += "|" + std::string(v->getName()) + "|" + v->getBottomLayer()->getName() + "|" + v->getTopLayer()->getName();
        break;
      }
      case odb::dbWireDecoder::TECH_VIA: {
        odb::dbTechVia* v = d.getTechVia();
        r += "|" + std::string(v->getName()) + "|" + v->getBottomLayer()->getName() + "|" + v->getTopLayer()->getName();
        break;
      }
      case odb::dbWireDecoder::RECT: {
        int l, b, rr, t;
        d.getRect(l, b, rr, t);
        r += "|" + num(l) + "|" + num(b) + "|" + num(rr) + "|" + num(t);
        break;
      }
      default:
        break;
    }
    out.push_back(rust::String(r));
    if (op == odb::dbWireDecoder::END_DECODE) break;
    op = d.next();
  }
  return out;
}

// ---- Mask colour on a routed wire (see shim.h) ----------------------------------------------------
static int32_t pack_via_color(const std::optional<odb::dbWireDecoder::ViaColor>& vc) {
  if (!vc) return 0;
  return (static_cast<int32_t>(vc->bottom_color) << 4) | (static_cast<int32_t>(vc->cut_color) << 2) | vc->top_color;
}

// The same walk as net_wire_decode, record for record, so the two line up by index.
rust::Vec<int32_t> net_wire_decode_masks(const OdbDb& h, rust::Str net) {
  rust::Vec<int32_t> out;
  odb::dbNet* n = require_block(h)->findNet(s(net).c_str());
  if (!n || !n->getWire()) return out;
  odb::dbWireDecoder d;
  d.begin(n->getWire());
  odb::dbWireDecoder::OpCode op = d.next();
  out.push_back(0);  // the `T|` header
  out.push_back(0);
  while (true) {
    out.push_back(d.getColor().value_or(0));
    out.push_back(pack_via_color(d.getViaColor()));
    if (op == odb::dbWireDecoder::END_DECODE) break;
    op = d.next();
  }
  return out;
}

// dbWireShapeItr skips the colour ops, so the colour of each shape is looked up by its shape id:
// both the iterator (shape_id_) and the decoder (jct_id_) number a shape by the index of the op
// that made it, taken after any colour ops before it are consumed.
rust::Vec<int32_t> net_wire_box_masks(const OdbDb& h, rust::Str net) {
  rust::Vec<int32_t> out;
  dbNet* n = find_net(h, net);
  if (!n) return out;
  odb::dbWire* w = n->getWire();
  if (!w) return out;
  // op index -> (metal colour, packed via colour). (dbWire::length() is the path LENGTH, not
  // the op count, so this is a map rather than a vector sized by it.)
  std::map<int, std::pair<int32_t, int32_t>> state;
  odb::dbWireDecoder d;
  d.begin(w);
  for (auto op = d.next(); op != odb::dbWireDecoder::END_DECODE; op = d.next()) {
    state[d.getJunctionId()] = {d.getColor().value_or(0), pack_via_color(d.getViaColor())};
  }
  // The same iteration and the same skips as net_wire_boxes, so the two line up by index.
  odb::dbWireShapeItr it;
  odb::dbShape shape;
  std::vector<odb::dbShape> via_boxes;
  for (it.begin(w); it.next(shape);) {
    const auto at = state.find(it.getShapeId());
    const int32_t metal = at == state.end() ? 0 : at->second.first;
    const int32_t vc = at == state.end() ? 0 : at->second.second;
    if (shape.isVia()) {
      odb::dbTechLayer* bottom = nullptr;
      odb::dbTechLayer* top = nullptr;
      if (odb::dbTechVia* tv = shape.getTechVia()) {
        bottom = tv->getBottomLayer();
        top = tv->getTopLayer();
      } else if (odb::dbVia* bv = shape.getVia()) {
        bottom = bv->getBottomLayer();
        top = bv->getTopLayer();
      }
      odb::dbShape::getViaBoxes(shape, via_boxes);
      for (const odb::dbShape& b : via_boxes) {
        odb::dbTechLayer* l = b.getTechLayer();
        if (!l) continue;
        out.push_back(l == bottom ? (vc >> 4) & 3 : l == top ? vc & 3 : (vc >> 2) & 3);
      }
    } else {
      if (!shape.getTechLayer()) continue;
      out.push_back(metal);
    }
  }
  return out;
}

// ---- Writing access points (see shim.h) ----------------------------------------------------------
static void fill_access_point(const OdbDb& h, odb::dbAccessPoint* ap, int32_t x, int32_t y, rust::Str layer, uint8_t accesses,
                              int32_t low_type, int32_t high_type, rust::Slice<const rust::String> vias,
                              rust::Slice<const int32_t> segs) {
  odb::dbTech* tech = h.db->getTech();
  ap->setPoint(odb::Point(x, y));
  const odb::dbDirection::Value dirs[] = {odb::dbDirection::NORTH, odb::dbDirection::SOUTH, odb::dbDirection::EAST,
                                          odb::dbDirection::WEST, odb::dbDirection::UP, odb::dbDirection::DOWN};
  for (int k = 0; k < 6; k++) {
    if (accesses & (1 << k)) ap->setAccess(true, dirs[k]);
  }
  odb::dbTechLayer* l = tech->findLayer(s(layer).c_str());
  if (!l) throw std::runtime_error("access point: no layer " + s(layer));
  ap->setLayer(l);
  ap->setLowType(static_cast<odb::dbAccessType::Value>(low_type));
  ap->setHighType(static_cast<odb::dbAccessType::Value>(high_type));
  for (const rust::String& v : vias) {
    const std::string name(v);
    if (odb::dbTechVia* tv = tech->findVia(name.c_str())) {
      ap->addTechVia(1, tv);
    } else if (odb::dbVia* bv = require_block(h)->findVia(name.c_str())) {
      ap->addBlockVia(1, bv);
    } else {
      throw std::runtime_error("access point: no via " + name);
    }
  }
  for (std::size_t k = 0; k + 5 < segs.size(); k += 6) {
    ap->addSegment(odb::Rect(odb::Point(segs[k], segs[k + 1]), odb::Point(segs[k + 2], segs[k + 3])), segs[k + 4] != 0,
                   segs[k + 5] != 0);
  }
}

int32_t mpin_add_access_point(const OdbDb& h, rust::Str master, rust::Str term, std::size_t pin, uint32_t pin_access_idx,
                              int32_t x, int32_t y, rust::Str layer, uint8_t accesses, int32_t low_type, int32_t high_type,
                              rust::Slice<const rust::String> vias, rust::Slice<const int32_t> segs) {
  odb::dbMTerm* mt = find_mterm(h, master, term);
  if (!mt) throw std::runtime_error("no terminal " + s(master) + "/" + s(term));
  std::size_t k = 0;
  for (odb::dbMPin* mp : mt->getMPins()) {
    if (k++ != pin) continue;
    odb::dbAccessPoint* ap = odb::dbAccessPoint::create(require_block(h), mp, pin_access_idx);
    fill_access_point(h, ap, x, y, layer, accesses, low_type, high_type, vias, segs);
    const auto pa = mp->getPinAccess();
    return pin_access_idx < pa.size() ? static_cast<int32_t>(pa[pin_access_idx].size()) - 1 : -1;
  }
  throw std::runtime_error("no pin " + std::to_string(pin) + " of " + s(master) + "/" + s(term));
}

// The pin's preferred point: the `ap`-th of its master pin's points at `pin_access_idx` — none
// when `ap` is negative.
void iterm_set_access_point(const OdbDb& h, rust::Str inst, rust::Str term, std::size_t pin, uint32_t pin_access_idx, int32_t ap) {
  dbITerm* t = require_inst(h, inst)->findITerm(s(term).c_str());
  if (!t) throw std::runtime_error("no terminal " + s(inst) + "/" + s(term));
  std::size_t k = 0;
  for (odb::dbMPin* mp : t->getMTerm()->getMPins()) {
    if (k++ != pin) continue;
    odb::dbAccessPoint* p = nullptr;
    if (ap >= 0) {
      const auto pa = mp->getPinAccess();
      if (pin_access_idx >= pa.size() || static_cast<std::size_t>(ap) >= pa[pin_access_idx].size()) {
        throw std::runtime_error("no access point " + std::to_string(ap) + " on " + s(inst) + "/" + s(term));
      }
      p = pa[pin_access_idx][ap];
    }
    t->setAccessPoint(mp, p);
    return;
  }
  throw std::runtime_error("no pin " + std::to_string(pin) + " of " + s(inst) + "/" + s(term));
}

void bpin_add_access_point(const OdbDb& h, rust::Str bterm, std::size_t pin, int32_t x, int32_t y, rust::Str layer, uint8_t accesses,
                           int32_t low_type, int32_t high_type, rust::Slice<const rust::String> vias, rust::Slice<const int32_t> segs) {
  odb::dbBTerm* bt = require_block(h)->findBTerm(s(bterm).c_str());
  if (!bt) throw std::runtime_error("no block terminal " + s(bterm));
  std::size_t k = 0;
  for (odb::dbBPin* bp : bt->getBPins()) {
    if (k++ != pin) continue;
    fill_access_point(h, odb::dbAccessPoint::create(bp), x, y, layer, accesses, low_type, high_type, vias, segs);
    return;
  }
  throw std::runtime_error("no pin " + std::to_string(pin) + " of " + s(bterm));
}

void net_write_wire(const OdbDb& h, rust::Str net, rust::Slice<const int32_t> ops, rust::Slice<const rust::String> names) {
  dbBlock* b = require_block(h);
  odb::dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("no net " + s(net));
  odb::dbTech* tech = h.db->getTech();
  auto name = [&](int32_t k) -> std::string {
    if (k < 0 || static_cast<std::size_t>(k) >= names.size()) throw std::runtime_error("net_write_wire: name index out of range");
    return std::string(names[k]);
  };
  if (odb::dbWire* old = n->getWire()) odb::dbWire::destroy(old);
  odb::dbWire* wire = odb::dbWire::create(n);
  odb::dbWireEncoder enc;
  enc.begin(wire);
  std::size_t i = 0;
  auto need = [&](std::size_t k) {
    if (i + k > ops.size()) throw std::runtime_error("net_write_wire: truncated op");
  };
  while (i < ops.size()) {
    int32_t op = ops[i++];
    switch (op) {
      case 0: {
        need(2);
        odb::dbTechLayer* l = tech->findLayer(name(ops[i]).c_str());
        if (!l) throw std::runtime_error("net_write_wire: no layer " + name(ops[i]));
        if (ops[i + 1] && n->getNonDefaultRule()) {
          enc.newPath(l, odb::dbWireType("ROUTED"), n->getNonDefaultRule()->getLayerRule(l));
        } else {
          enc.newPath(l, odb::dbWireType("ROUTED"));
        }
        i += 2;
        break;
      }
      case 1:
        need(2);
        enc.addPoint(ops[i], ops[i + 1]);
        i += 2;
        break;
      case 2:
        need(3);
        enc.addPoint(ops[i], ops[i + 1], ops[i + 2], 0);
        i += 3;
        break;
      case 3: {
        need(1);
        odb::dbTechVia* v = tech->findVia(name(ops[i]).c_str());
        if (!v) throw std::runtime_error("net_write_wire: no tech via " + name(ops[i]));
        enc.addTechVia(v);
        i += 1;
        break;
      }
      case 4: {
        need(1);
        odb::dbVia* v = b->findVia(name(ops[i]).c_str());
        if (!v) throw std::runtime_error("net_write_wire: no block via " + name(ops[i]));
        enc.addVia(v);
        i += 1;
        break;
      }
      case 5:
        need(4);
        enc.addRect(ops[i], ops[i + 1], ops[i + 2], ops[i + 3]);
        i += 4;
        break;
      // Mask colour: state ops in the wire's stream, as the DEF reader writes them
      // (definNet::pathColor / pathViaColor). Ranges checked here so a bad value is an error
      // naming the op rather than a logger error from inside the encoder.
      case 6:
        need(1);
        if (ops[i] < 1 || ops[i] > 3) {
          enc.clear();
          throw std::runtime_error("net_write_wire: mask colour " + std::to_string(ops[i]) + " is not 1..3");
        }
        enc.setColor(static_cast<uint8_t>(ops[i]));
        i += 1;
        break;
      case 7:
        enc.clearColor();
        break;
      case 8:
        need(3);
        for (int k = 0; k < 3; k++) {
          if (ops[i + k] < 0 || ops[i + k] > 3) {
            enc.clear();
            throw std::runtime_error("net_write_wire: via mask colour " + std::to_string(ops[i + k]) + " is not 0..3");
          }
        }
        enc.setViaColor(static_cast<uint8_t>(ops[i]), static_cast<uint8_t>(ops[i + 1]), static_cast<uint8_t>(ops[i + 2]));
        i += 3;
        break;
      case 9:
        enc.clearViaColor();
        break;
      default:
        enc.clear();
        throw std::runtime_error("net_write_wire: unknown op " + std::to_string(op));
    }
  }
  enc.end();
  // Rewritten wire contents are no longer normalized. Since upstream 6c9cd4571 the flag lives on
  // the dbWire (the normalizer skips a wire already marked), not on the dbNet; c52e84234 renamed it.
  if (odb::dbWire* w = n->getWire()) w->setNormalizedConnectivity(false);
}

void block_create_via(const OdbDb& h, rust::Str name, rust::Str layer1, rust::Str cut, rust::Str layer2, rust::Slice<const int32_t> boxes) {
  dbBlock* b = require_block(h);
  if (b->findVia(s(name).c_str())) return;
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* ls[3] = {tech->findLayer(s(layer1).c_str()), tech->findLayer(s(cut).c_str()), tech->findLayer(s(layer2).c_str())};
  for (auto* l : ls) {
    if (!l) throw std::runtime_error("block_create_via: a layer of " + s(name) + " is not in the technology");
  }
  if (boxes.size() % 5 != 0) throw std::runtime_error("block_create_via: boxes are records of 5");
  odb::dbVia* v = odb::dbVia::create(b, s(name).c_str());
  v->setDefault(true);
  for (std::size_t k = 0; k < boxes.size(); k += 5) {
    int32_t t = boxes[k];
    if (t < 0 || t > 2) throw std::runtime_error("block_create_via: box layer tag");
    odb::dbBox::create(v, ls[t], boxes[k + 1], boxes[k + 2], boxes[k + 3], boxes[k + 4]);
  }
}

void block_set_gcell_grid(const OdbDb& h, int32_t x0, int32_t nx, int32_t sx, int32_t y0, int32_t ny, int32_t sy) {
  dbBlock* b = require_block(h);
  odb::dbGCellGrid* g = b->getGCellGrid();
  if (g) {
    // libodb has no way to remove a grid or its patterns: an identical one is kept, a
    // different one refused.
    int ox = 0, cx = 0, px = 0, oy = 0, cy = 0, py = 0;
    if (g->getNumGridPatternsX() == 1 && g->getNumGridPatternsY() == 1) {
      g->getGridPatternX(0, ox, cx, px);
      g->getGridPatternY(0, oy, cy, py);
      if (ox == x0 && cx == nx && px == sx && oy == y0 && cy == ny && py == sy) return;
    }
    throw std::runtime_error("block_set_gcell_grid: the block already has a different gcell grid");
  }
  g = odb::dbGCellGrid::create(b);
  g->addGridPatternX(x0, nx, sx);
  g->addGridPatternY(y0, ny, sy);
}

// The block's gcell grid, REPLACED: get or create it, resetGrid() (which clears the patterns and
// the congestion map), then one pattern per axis -- global routing's updateDbCongestion (FastRoute
// and CUGR alike) writes it this way after every route. Unlike block_set_gcell_grid, a grid already
// present is replaced, not refused: a database a previous route wrote carries one.
void block_reset_gcell_grid(const OdbDb& h, int32_t x0, int32_t nx, int32_t sx, int32_t y0, int32_t ny, int32_t sy) {
  dbBlock* b = require_block(h);
  odb::dbGCellGrid* g = b->getGCellGrid();
  if (g) {
    g->resetGrid();
  } else {
    g = odb::dbGCellGrid::create(b);
  }
  g->addGridPatternX(x0, nx, sx);
  g->addGridPatternY(y0, ny, sy);
}

// A routing layer's MINENCLOSEDAREA rules, as the detailed router keeps them (io::Parser): the area
// of each rule WITHOUT a width -- a rule with one is skipped there ("not supported", DRT-139).
// Empty when the layer has none or is not found.
rust::Vec<int64_t> layer_min_enclosed_areas(const OdbDb& h, rust::Str layer) {
  rust::Vec<int64_t> out;
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return out;
  std::vector<odb::dbTechMinEncRule*> rules;
  l->getMinEnclosureRules(rules);
  for (odb::dbTechMinEncRule* r : rules) {
    uint32_t width = 0;
    if (r->getEnclosureWidth(width)) continue;
    int64_t area = 0;
    r->getEnclosure(area);
    out.push_back(area);
  }
  return out;
}

// A LEF58_MINIMUMCUT rule's per-cut-class counts (MINIMUMCUT CUTCLASS c n ...), read-only, as
// "class\tcount" in odb's map order (by class name), the order a reader that walks
// getCutClassCutsMap sees them. Empty for a rule written without CUTCLASS, or one not found.
rust::Vec<rust::String> mincutrule_cut_class_cuts(const OdbDb& h, rust::Str layer, std::size_t idx) {
  rust::Vec<rust::String> out;
  odb::dbTechLayerMinCutRule* r = gen_mincutrule(h, layer, idx);
  if (!r) return out;
  for (const auto& [cls, n] : r->getCutClassCutsMap()) {
    out.push_back(rust::String(cls + "\t" + std::to_string(n)));
  }
  return out;
}

std::size_t block_access_point_count(const OdbDb& h) {
  dbBlock* b = require_block(h);
  std::size_t n = 0;
  for (odb::dbInst* inst : b->getInsts()) {
    for (odb::dbITerm* it : inst->getITerms()) n += it->getPrefAccessPoints().size();
  }
  for (odb::dbBTerm* bt : b->getBTerms()) {
    for (odb::dbBPin* bp : bt->getBPins()) n += bp->getAccessPoints().size();
  }
  return n;
}

rust::String layer_lef58_type(const OdbDb& h, rust::Str layer) {
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return rust::String("");
  return rust::String(l->getLef58TypeString());
}

// A layer's string properties, read-only, as "name\tvalue" in the order odb returns them. lefin
// stores every LEF layer PROPERTY this way, parsed or not, so a consumer can list the ones odb
// left unparsed (its ODB-0388 INFO) from the database alone.
rust::Vec<rust::String> layer_string_properties(const OdbDb& h, rust::Str layer) {
  rust::Vec<rust::String> out;
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return out;
  for (odb::dbProperty* prop : odb::dbProperty::getProperties(l)) {
    if (prop->getType() == odb::dbProperty::STRING_PROP) {
      out.push_back(rust::String(prop->getName() + "\t" + static_cast<odb::dbStringProperty*>(prop)->getValue()));
    }
  }
  return out;
}

// The rule families a layer carries, for a consumer to refuse what it does not model: each
// family present, as "family=count". LEF 5.4 cut spacing rules are split by their clauses (a
// plain rule is "cut_spacing"); the technology-wide width-via map is reported on every layer it
// names as its cut layer.
rust::Vec<rust::String> layer_rule_census(const OdbDb& h, rust::Str layer) {
  rust::Vec<rust::String> out;
  odb::dbTech* tech = h.db->getTech();
  odb::dbTechLayer* l = tech ? tech->findLayer(s(layer).c_str()) : nullptr;
  if (!l) return out;
  auto put = [&](const char* name, std::size_t n) {
    if (n) out.push_back(rust::String(std::string(name) + "=" + std::to_string(n)));
  };
  auto count = [](auto set) {
    std::size_t n = 0;
    for (auto* r : set) {
      (void) r;
      n++;
    }
    return n;
  };
  put("min_step", l->hasMinStep() ? 1 : 0);
  put("lef58_min_step", count(l->getTechLayerMinStepRules()));
  put("min_cut", count(l->getMinCutRules()));
  put("lef58_min_cut", count(l->getTechLayerMinCutRules()));
  put("two_widths_spacing", l->hasTwoWidthsSpacingRules() ? 1 : 0);
  put("v55_influence", count(l->getV55InfluenceRules()));
  put("lef58_cut_class", count(l->getTechLayerCutClassRules()));
  put("lef58_cut_spacing", count(l->getTechLayerCutSpacingRules()));
  put("lef58_cut_spacing_table", count(l->getTechLayerCutSpacingTableDefRules()) + count(l->getTechLayerCutSpacingTableOrthRules()));
  put("lef58_spacing_eol", count(l->getTechLayerSpacingEolRules()));
  put("lef58_eol_keepout", count(l->getTechLayerEolKeepOutRules()));
  put("lef58_eol_extension", count(l->getTechLayerEolExtensionRules()));
  put("lef58_spacing_table_prl", count(l->getTechLayerSpacingTablePrlRules()));
  put("lef58_corner_spacing", count(l->getTechLayerCornerSpacingRules()));
  put("lef58_area", count(l->getTechLayerAreaRules()));
  put("lef58_forbidden_spacing", count(l->getTechLayerForbiddenSpacingRules()));
  put("lef58_keepout_zone", count(l->getTechLayerKeepOutZoneRules()));
  std::size_t plain = 0, clause = 0;
  if (l->getType() == odb::dbTechLayerType::CUT) {
    for (auto* r : l->getV54SpacingRules()) {
      odb::dbTechLayer* second = nullptr;
      uint32_t numcuts = 0, within = 0, spacing = 0;
      bool except = false;
      if (r->getCutStacking() || r->getCutCenterToCenter() || r->getCutSameNet() || r->getCutParallelOverlap()
          || r->getCutLayer4Spacing(second) || r->getAdjacentCuts(numcuts, within, spacing, except)) {
        clause++;
      } else {
        plain++;
      }
    }
  }
  put("cut_spacing", plain);
  put("cut_spacing_with_clauses", clause);
  std::size_t wvm = 0;
  for (auto* m : tech->getMetalWidthViaMap()) {
    if (m->getCutLayer() == l) wvm++;
  }
  put("metal_width_via_map", wvm);
  return out;
}

// ---- edit log ----------------------------------------------------------------
namespace {
class EditLog : public odb::dbBlockCallBackObj {
 public:
  std::vector<std::string> events;
  // The observer's: each net event also carries the net's database id (`|id`), the identity a
  // rename (which raises no callback) keeps.
  bool with_ids = false;
  std::string id(dbNet* n) const { return with_ids ? "|" + std::to_string(n->getId()) : std::string(); }
  static std::string iterm(dbITerm* t) { return t->getInst()->getName() + "/" + t->getMTerm()->getName(); }
  static std::string net(dbNet* n) { return n ? n->getName() : std::string(); }
  // The net's terminals as they stand: instance pins `I/P`, then ports `B` — what a timer's graph
  // has on the net at this moment (a connect is reported after it, a disconnect before it).
  static std::string pins(dbNet* n) {
    std::string out;
    if (n == nullptr) {
      return out;
    }
    for (dbITerm* t : n->getITerms()) {
      out += (out.empty() ? "" : ",") + iterm(t);
    }
    for (dbBTerm* b : n->getBTerms()) {
      out += (out.empty() ? "" : ",") + b->getName();
    }
    return out;
  }
  // The net's terminals that can drive it: every instance pin the LEF does not call INPUT, every
  // port it does not call OUTPUT — a superset of the drivers, which the timer narrows by its own
  // directions. A swap's readers take only a term net's drivers from it (an input pin's
  // capacitance change invalidates them), so listing every terminal made a resize of an instance
  // on a clock net copy that whole net, per callback, per resize. Kept per net as the timer keeps
  // `Network::drivers(net)` (OpenSTA's `net_drvr_pin_map_`): dropped when a terminal of the net
  // that can drive it connects, disconnects or goes, the net goes, or an instance on it changes
  // the direction of a terminal.
  // by the net's id (odb orders no container by pointer); a destroyed net's id is dropped with it
  std::map<uint32_t, std::string> drivers_kept;
  void drivers_invalid(dbNet* n) {
    if (n != nullptr) {
      drivers_kept.erase(n->getId());
    }
  }
  std::string driver_pins(dbNet* n) {
    if (n == nullptr) {
      return std::string();
    }
    if (auto kept = drivers_kept.find(n->getId()); kept != drivers_kept.end()) {
      return kept->second;
    }
    std::string out;
    for (dbITerm* t : n->getITerms()) {
      if (t->getIoType() != odb::dbIoType::INPUT) {
        out += (out.empty() ? "" : ",") + iterm(t);
      }
    }
    for (dbBTerm* b : n->getBTerms()) {
      if (b->getIoType() != odb::dbIoType::OUTPUT) {
        out += (out.empty() ? "" : ",") + b->getName();
      }
    }
    drivers_kept.emplace(n->getId(), out);
    return out;
  }
  // An instance's terminals with their nets and each net's driving terminals: `T=net=drivers;…`.
  // A power or ground terminal lists none: it is no timing port (a `pg_pin`), so no reader takes
  // its drivers, and its net's would be every cell's supply pin — the whole design, per resize.
  std::string inst_pins(dbInst* i) {
    std::string out;
    for (dbITerm* t : i->getITerms()) {
      odb::dbSigType sig = t->getMTerm()->getSigType();
      bool supply = sig == odb::dbSigType::POWER || sig == odb::dbSigType::GROUND;
      out += (out.empty() ? "" : ";") + t->getMTerm()->getName() + "=" + net(t->getNet()) + "=" + (supply ? std::string() : driver_pins(t->getNet()));
    }
    return out;
  }
  void inDbInstCreate(dbInst* i) override { events.push_back("inst_create|" + i->getName() + "|" + i->getMaster()->getName()); }
  void inDbInstDestroy(dbInst* i) override { events.push_back("inst_destroy|" + i->getName()); }
  // A swap keeps the kept drivers when every terminal keeps its direction (a resize does).
  bool swap_keeps_io = true;
  void inDbInstSwapMasterBefore(dbInst* i, odb::dbMaster* m) override {
    swap_keeps_io = true;
    for (dbITerm* t : i->getITerms()) {
      odb::dbMTerm* to = m->findMTerm(t->getMTerm()->getName().c_str());
      swap_keeps_io = swap_keeps_io && to != nullptr && to->getIoType() == t->getIoType();
    }
    events.push_back("swap_before|" + i->getName() + "|" + i->getMaster()->getName() + "|" + m->getName() + "|" + inst_pins(i));
  }
  void inDbInstSwapMasterAfter(dbInst* i) override {
    for (dbITerm* t : i->getITerms()) {
      if (!swap_keeps_io) {
        drivers_invalid(t->getNet());
      }
    }
    events.push_back("swap_after|" + i->getName() + "|" + inst_pins(i));
  }
  void inDbNetCreate(dbNet* n) override { events.push_back("net_create|" + n->getName() + id(n)); }
  void inDbNetDestroy(dbNet* n) override {
    drivers_invalid(n);
    events.push_back("net_destroy|" + n->getName() + "|" + pins(n) + id(n));
  }
  void inDbNetPostMerge(dbNet* n, dbNet* removed) override {
    drivers_invalid(n);
    drivers_invalid(removed);
    events.push_back("net_merge|" + net(n) + "|" + net(removed));
  }
  // Whether a terminal can drive its net (the drivers listed above): only its coming or going
  // changes them.
  static bool drives(dbITerm* t) { return t->getIoType() != odb::dbIoType::INPUT; }
  static bool drives(dbBTerm* b) { return b->getIoType() != odb::dbIoType::OUTPUT; }
  // A connect's or disconnect's terminal list: every terminal of the net for one that can drive
  // (its loads gain or lose a wire from it), the net's drivers for a load (its wires come from
  // them only). Listing the whole net for each load made a fanout repair O(fanout^2) in time and
  // in the log it fills.
  std::string connect_pins(dbNet* n, bool driver) { return driver ? pins(n) : driver_pins(n); }
  void inDbITermPostConnect(dbITerm* t) override {
    if (drives(t)) drivers_invalid(t->getNet());
    events.push_back("iterm_connect|" + iterm(t) + "|" + net(t->getNet()) + "|" + connect_pins(t->getNet(), drives(t)));
  }
  void inDbITermPreDisconnect(dbITerm* t) override {
    std::string listed = connect_pins(t->getNet(), drives(t));
    if (drives(t)) drivers_invalid(t->getNet());
    events.push_back("iterm_disconnect|" + iterm(t) + "|" + net(t->getNet()) + "|" + listed);
  }
  void inDbITermDestroy(dbITerm* t) override {
    if (drives(t)) drivers_invalid(t->getNet());
    events.push_back("iterm_destroy|" + iterm(t) + "|" + net(t->getNet()));
  }
  void inDbBTermCreate(dbBTerm* b) override { events.push_back("bterm_create|" + b->getName()); }
  void inDbBTermDestroy(dbBTerm* b) override {
    if (drives(b)) drivers_invalid(b->getNet());
    events.push_back("bterm_destroy|" + b->getName());
  }
  void inDbBTermPostConnect(dbBTerm* b) override {
    if (drives(b)) drivers_invalid(b->getNet());
    events.push_back("bterm_connect|" + b->getName() + "|" + net(b->getNet()) + "|" + connect_pins(b->getNet(), drives(b)));
  }
  void inDbBTermPreDisconnect(dbBTerm* b) override {
    std::string listed = connect_pins(b->getNet(), drives(b));
    if (drives(b)) drivers_invalid(b->getNet());
    events.push_back("bterm_disconnect|" + b->getName() + "|" + net(b->getNet()) + "|" + listed);
  }
};
}  // namespace

void edit_log_start(const OdbDb& h) {
  dbBlock* b = require_block(h);
  auto log = std::make_shared<EditLog>();
  log->addOwner(b);
  h.edit_log = log;  // the previous log (if any) is released and detaches itself
}

void observer_log_start(const OdbDb& h) {
  dbBlock* b = require_block(h);
  auto log = std::make_shared<EditLog>();
  log->with_ids = true;
  log->addOwner(b);
  h.observer_log = log;  // the previous observer (if any) is released and detaches itself
}

rust::Vec<rust::String> observer_log_take(const OdbDb& h) {
  rust::Vec<rust::String> out;
  auto* log = static_cast<EditLog*>(h.observer_log.get());
  if (log) {
    for (auto& e : log->events) {
      out.push_back(rust::String(e));
    }
    log->events.clear();
  }
  return out;
}

rust::Vec<rust::String> edit_log_take(const OdbDb& h) {
  rust::Vec<rust::String> out;
  auto* log = static_cast<EditLog*>(h.edit_log.get());
  if (log) {
    for (auto& e : log->events) {
      out.push_back(rust::String(e));
    }
    log->events.clear();
  }
  return out;
}

rust::Vec<rust::String> pwr_domain_elements(const OdbDb& h, rust::Str domain) {
  rust::Vec<rust::String> out;
  dbBlock* b = block_of(h);
  odb::dbPowerDomain* d = b ? b->findPowerDomain(s(domain).c_str()) : nullptr;
  if (!d) return out;
  for (const std::string& e : d->getElements()) out.push_back(rust::String(e));
  return out;
}

rust::String logic_port_direction(const OdbDb& h, rust::Str port) {
  dbBlock* b = block_of(h);
  odb::dbLogicPort* p = b ? b->findLogicPort(s(port).c_str()) : nullptr;
  return rust::String(p ? p->getDirection() : std::string());
}

rust::Vec<rust::String> pwr_switch_records(const OdbDb& h, rust::Str sw, rust::Str field) {
  rust::Vec<rust::String> out;
  auto rec = [&](const std::string& a, const std::string& b, const std::string& c) {
    out.push_back(rust::String(a));
    out.push_back(rust::String(b));
    out.push_back(rust::String(c));
  };
  const std::string f = s(field);
  dbBlock* b = block_of(h);
  odb::dbPowerSwitch* p = b ? b->findPowerSwitch(s(sw).c_str()) : nullptr;
  if (f == "output") {
    if (p) {
      auto o = p->getOutputSupplyPort();
      rec(o.port_name, o.supply_net_name, "");
    }
  } else if (f == "input") {
    if (p) for (const auto& o : p->getInputSupplyPorts()) rec(o.port_name, o.supply_net_name, "");
  } else if (f == "control") {
    if (p) for (const auto& c : p->getControlPorts()) rec(c.port_name, c.net_name, "");
  } else if (f == "on_state") {
    if (p) for (const auto& st : p->getOnStates()) rec(st.state_name, st.input_supply_port, st.boolean_expression);
  } else if (f == "ack") {
    if (p) for (const auto& a : p->getAcknowledgePorts()) rec(a.port_name, a.net_name, a.boolean_expression);
  } else if (f == "port_map") {
    if (p) for (const auto& [port, term] : p->getPortMap()) rec(port, term ? term->getName() : std::string(), "");
  } else {
    throw std::runtime_error("vyges-opendb: unknown power switch field: " + f);
  }
  return out;
}

rust::Vec<rust::String> level_shifter_records(const OdbDb& h, rust::Str ls, rust::Str field) {
  rust::Vec<rust::String> out;
  const std::string f = s(field);
  dbBlock* b = block_of(h);
  odb::dbLevelShifter* l = b ? b->findLevelShifter(s(ls).c_str()) : nullptr;
  if (f == "elements") {
    if (l) for (const std::string& e : l->getElements()) out.push_back(rust::String(e));
  } else if (f == "exclude_elements") {
    if (l) for (const std::string& e : l->getExcludeElements()) out.push_back(rust::String(e));
  } else if (f == "instances") {
    if (l) for (const auto& [inst, port] : l->getInstances()) {
      out.push_back(rust::String(inst));
      out.push_back(rust::String(port));
    }
  } else {
    throw std::runtime_error("vyges-opendb: unknown level shifter field: " + f);
  }
  return out;
}

// ---- power intent: creates and adders (see shim.h) ----

static odb::dbPowerDomain* req_pd(const OdbDb& h, rust::Str n) {
  odb::dbPowerDomain* p = require_block(h)->findPowerDomain(s(n).c_str());
  if (!p) throw std::runtime_error("vyges-opendb: power domain not found: " + s(n));
  return p;
}
static odb::dbPowerSwitch* req_ps(const OdbDb& h, rust::Str n) {
  odb::dbPowerSwitch* p = require_block(h)->findPowerSwitch(s(n).c_str());
  if (!p) throw std::runtime_error("vyges-opendb: power switch not found: " + s(n));
  return p;
}
static odb::dbIsolation* req_iso(const OdbDb& h, rust::Str n) {
  odb::dbIsolation* p = require_block(h)->findIsolation(s(n).c_str());
  if (!p) throw std::runtime_error("vyges-opendb: isolation not found: " + s(n));
  return p;
}
static odb::dbLevelShifter* req_ls(const OdbDb& h, rust::Str n) {
  odb::dbLevelShifter* p = require_block(h)->findLevelShifter(s(n).c_str());
  if (!p) throw std::runtime_error("vyges-opendb: level shifter not found: " + s(n));
  return p;
}

bool upf_find(const OdbDb& h, rust::Str kind, rust::Str name) {
  const std::string k = s(kind), n = s(name);
  if (k == "master") {
    for (odb::dbLib* lib : h.db->getLibs()) {
      if (lib->findMaster(n.c_str())) return true;
    }
    return false;
  }
  dbBlock* b = require_block(h);
  if (k == "power_domain") return b->findPowerDomain(n.c_str()) != nullptr;
  if (k == "logic_port") return b->findLogicPort(n.c_str()) != nullptr;
  if (k == "power_switch") return b->findPowerSwitch(n.c_str()) != nullptr;
  if (k == "isolation") return b->findIsolation(n.c_str()) != nullptr;
  if (k == "level_shifter") return b->findLevelShifter(n.c_str()) != nullptr;
  if (k == "inst") return b->findInst(n.c_str()) != nullptr;
  if (k == "net") return b->findNet(n.c_str()) != nullptr;
  throw std::runtime_error("vyges-opendb: upf_find: unknown kind " + k);
}
bool pwr_domain_create(const OdbDb& h, rust::Str name) {
  return odb::dbPowerDomain::create(require_block(h), s(name).c_str()) != nullptr;
}
void pwr_domain_add_element(const OdbDb& h, rust::Str domain, rust::Str element) {
  req_pd(h, domain)->addElement(s(element));
}
void pwr_domain_add_power_switch(const OdbDb& h, rust::Str domain, rust::Str sw) {
  req_pd(h, domain)->addPowerSwitch(req_ps(h, sw));
}
void pwr_domain_add_isolation(const OdbDb& h, rust::Str domain, rust::Str iso) {
  req_pd(h, domain)->addIsolation(req_iso(h, iso));
}
void pwr_domain_set_area(const OdbDb& h, rust::Str domain, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  req_pd(h, domain)->setArea(odb::Rect(x1, y1, x2, y2));
}
bool logic_port_create(const OdbDb& h, rust::Str name, rust::Str direction) {
  return odb::dbLogicPort::create(require_block(h), s(name).c_str(), s(direction)) != nullptr;
}
bool pwr_switch_create(const OdbDb& h, rust::Str name) {
  return odb::dbPowerSwitch::create(require_block(h), s(name).c_str()) != nullptr;
}
void pwr_switch_add_in_supply_port(const OdbDb& h, rust::Str sw, rust::Str port, rust::Str net) {
  req_ps(h, sw)->addInSupplyPort(s(port), s(net));
}
void pwr_switch_add_control_port(const OdbDb& h, rust::Str sw, rust::Str port, rust::Str net) {
  req_ps(h, sw)->addControlPort(s(port), s(net));
}
void pwr_switch_add_acknowledge_port(const OdbDb& h, rust::Str sw, rust::Str port, rust::Str net, rust::Str expr) {
  req_ps(h, sw)->addAcknowledgePort(s(port), s(net), s(expr));
}
void pwr_switch_add_on_state(const OdbDb& h, rust::Str sw, rust::Str state, rust::Str port, rust::Str expr) {
  req_ps(h, sw)->addOnState(s(state), s(port), s(expr));
}
void pwr_switch_add_port_map(const OdbDb& h, rust::Str sw, rust::Str model_port, rust::Str switch_port) {
  req_ps(h, sw)->addPortMap(s(model_port), s(switch_port));
}
bool isolation_create(const OdbDb& h, rust::Str name) {
  return odb::dbIsolation::create(require_block(h), s(name).c_str()) != nullptr;
}
void isolation_add_isolation_cell(const OdbDb& h, rust::Str iso, rust::Str cell) {
  req_iso(h, iso)->addIsolationCell(s(cell));
}
bool level_shifter_create(const OdbDb& h, rust::Str name, rust::Str domain) {
  dbBlock* b = require_block(h);
  return odb::dbLevelShifter::create(b, s(name).c_str(), b->findPowerDomain(s(domain).c_str())) != nullptr;
}
void level_shifter_add_element(const OdbDb& h, rust::Str ls, rust::Str element) {
  req_ls(h, ls)->addElement(s(element));
}
void level_shifter_add_exclude_element(const OdbDb& h, rust::Str ls, rust::Str element) {
  req_ls(h, ls)->addExcludeElement(s(element));
}
void level_shifter_add_instance(const OdbDb& h, rust::Str ls, rust::Str inst, rust::Str port) {
  req_ls(h, ls)->addInstance(s(inst), s(port));
}
rust::Vec<int32_t> pwr_domain_area(const OdbDb& h, rust::Str domain) {
  rust::Vec<int32_t> out;
  odb::Rect r;
  if (req_pd(h, domain)->getArea(r)) {
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
  }
  return out;
}
static odb::dbRegion* req_region(const OdbDb& h, rust::Str n) {
  odb::dbRegion* r = require_block(h)->findRegion(s(n).c_str());
  if (!r) throw std::runtime_error("vyges-opendb: region not found: " + s(n));
  return r;
}
static odb::dbGroup* req_group(const OdbDb& h, rust::Str n) {
  odb::dbGroup* g = require_block(h)->findGroup(s(n).c_str());
  if (!g) throw std::runtime_error("vyges-opendb: group not found: " + s(n));
  return g;
}
bool region_create(const OdbDb& h, rust::Str name) {
  return odb::dbRegion::create(require_block(h), s(name).c_str()) != nullptr;
}
void region_set_type(const OdbDb& h, rust::Str region, rust::Str type) {
  const std::string t = s(type);
  odb::dbRegionType v;
  if (t == "INCLUSIVE") v = odb::dbRegionType::INCLUSIVE;
  else if (t == "EXCLUSIVE") v = odb::dbRegionType::EXCLUSIVE;
  else if (t == "SUGGESTED") v = odb::dbRegionType::SUGGESTED;
  else throw std::runtime_error("vyges-opendb: unknown region type: " + t);
  req_region(h, region)->setRegionType(v);
}
bool region_add_boundary(const OdbDb& h, rust::Str region, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
  return odb::dbBox::create(req_region(h, region), x1, y1, x2, y2) != nullptr;
}
bool group_create_in_region(const OdbDb& h, rust::Str region, rust::Str name) {
  return odb::dbGroup::create(req_region(h, region), s(name).c_str()) != nullptr;
}
void group_set_type(const OdbDb& h, rust::Str group, rust::Str type) {
  const std::string t = s(type);
  odb::dbGroupType v;
  if (t == "PHYSICAL_CLUSTER") v = odb::dbGroupType::PHYSICAL_CLUSTER;
  else if (t == "VOLTAGE_DOMAIN") v = odb::dbGroupType::VOLTAGE_DOMAIN;
  else if (t == "POWER_DOMAIN") v = odb::dbGroupType::POWER_DOMAIN;
  else if (t == "VISUAL_DEBUG") v = odb::dbGroupType::VISUAL_DEBUG;
  else throw std::runtime_error("vyges-opendb: unknown group type: " + t);
  req_group(h, group)->setType(v);
}
void group_add_inst(const OdbDb& h, rust::Str group, rust::Str inst) {
  odb::dbInst* i = require_block(h)->findInst(s(inst).c_str());
  if (!i) throw std::runtime_error("vyges-opendb: instance not found: " + s(inst));
  req_group(h, group)->addInst(i);
}
bool net_try_create(const OdbDb& h, rust::Str name) {
  return odb::dbNet::create(require_block(h), s(name).c_str()) != nullptr;
}
bool bterm_try_create(const OdbDb& h, rust::Str net, rust::Str name) {
  odb::dbNet* n = require_block(h)->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  return odb::dbBTerm::create(n, s(name).c_str()) != nullptr;
}
rust::Vec<rust::String> module_children_paths(const OdbDb& h, rust::Str module) {
  dbBlock* b = require_block(h);
  odb::dbModule* m = module.empty() ? b->getTopModule() : b->findModule(s(module).c_str());
  if (!m) throw std::runtime_error("vyges-opendb: module not found: " + s(module));
  rust::Vec<rust::String> out;
  for (odb::dbModInst* mi : m->getChildren()) {
    out.push_back(rust::String(mi->getHierarchicalName()));
    out.push_back(rust::String(mi->getMaster()->getName()));
  }
  return out;
}
static std::string io_name(odb::dbIoType t) {
  return t.getString();
}
rust::Vec<rust::String> inst_iterm_info(const OdbDb& h, rust::Str inst) {
  odb::dbInst* i = require_block(h)->findInst(s(inst).c_str());
  if (!i) throw std::runtime_error("vyges-opendb: instance not found: " + s(inst));
  rust::Vec<rust::String> out;
  for (odb::dbITerm* t : i->getITerms()) {
    out.push_back(rust::String(t->getMTerm()->getName()));
    out.push_back(rust::String(io_name(t->getIoType())));
    out.push_back(rust::String(t->getNet() ? t->getNet()->getName() : std::string()));
  }
  return out;
}
rust::Vec<rust::String> net_iterm_pairs(const OdbDb& h, rust::Str net) {
  odb::dbNet* n = require_block(h)->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  rust::Vec<rust::String> out;
  for (odb::dbITerm* t : n->getITerms()) {
    out.push_back(rust::String(t->getInst()->getName()));
    out.push_back(rust::String(t->getMTerm()->getName()));
  }
  return out;
}
rust::Vec<rust::String> pwr_domain_isolations(const OdbDb& h, rust::Str domain) {
  rust::Vec<rust::String> out;
  for (odb::dbIsolation* iso : req_pd(h, domain)->getIsolations()) out.push_back(rust::String(iso->getName()));
  return out;
}
rust::Vec<rust::String> pwr_domain_level_shifters(const OdbDb& h, rust::Str domain) {
  rust::Vec<rust::String> out;
  for (odb::dbLevelShifter* ls : req_pd(h, domain)->getLevelShifters()) out.push_back(rust::String(ls->getName()));
  return out;
}
rust::Vec<rust::String> isolation_cell_masters(const OdbDb& h, rust::Str iso) {
  rust::Vec<rust::String> out;
  for (odb::dbMaster* m : req_iso(h, iso)->getIsolationCells()) out.push_back(rust::String(m ? m->getName() : std::string()));
  return out;
}
rust::Vec<rust::String> masters_in_lib_order(const OdbDb& h) {
  rust::Vec<rust::String> out;
  for (odb::dbLib* lib : h.db->getLibs()) {
    for (odb::dbMaster* m : lib->getMasters()) out.push_back(rust::String(m->getName()));
  }
  return out;
}
static odb::dbMaster* req_master(const OdbDb& h, rust::Str master) {
  odb::dbMaster* m = h.db->findMaster(s(master).c_str());
  if (!m) throw std::runtime_error("vyges-opendb: master not found: " + s(master));
  return m;
}
rust::Vec<rust::String> master_mterm_io(const OdbDb& h, rust::Str master) {
  rust::Vec<rust::String> out;
  for (odb::dbMTerm* t : req_master(h, master)->getMTerms()) {
    out.push_back(rust::String(t->getName()));
    out.push_back(rust::String(io_name(t->getIoType())));
  }
  return out;
}
int64_t master_area(const OdbDb& h, rust::Str master) {
  return req_master(h, master)->getArea();
}
bool inst_try_create(const OdbDb& h, rust::Str master, rust::Str name) {
  return odb::dbInst::create(require_block(h), req_master(h, master), s(name).c_str()) != nullptr;
}
rust::Vec<rust::String> inst_module_paths(const OdbDb& h) {
  dbBlock* b = require_block(h);
  rust::Vec<rust::String> out;
  for (odb::dbInst* i : b->getInsts()) {
    odb::dbModule* m = i->getModule();
    out.push_back(rust::String(i->getName()));
    if (!m) out.push_back(rust::String(""));
    else if (m == b->getTopModule()) out.push_back(rust::String("."));
    else out.push_back(rust::String(m->getModInst()->getHierarchicalName()));
  }
  return out;
}

// ---- Power-grid network inputs: one flat read per net, in the database's own iteration order ----
//
// The power-grid engine builds its network from a supply net's special wires, instance terminals and
// block-terminal pins, walking each in its `dbSet` order. Reading them here in that order, in one call,
// keeps the walk where the database defines it; the engine decodes the stream in the same order.
//
// `psm_tech_layers`: [dbus, first front-side routing layer number (-1), first back-side (-1), count],
// then per tech layer in `getLayers()` order:
//   id, number, routing level, pitch, direction (0 none, 1 horizontal, 2 vertical), backside,
//   upper layer number (-1), cut-class rule count, then per rule:
//   cuts valid, width, length valid, length, number of cuts.
rust::Vec<int64_t> psm_tech_layers(const OdbDb& h) {
  rust::Vec<int64_t> out;
  dbBlock* b = require_block(h);
  dbTech* tech = b->getTech();
  out.push_back(b->getDbUnitsPerMicron());
  dbTechLayer* front = tech->firstFrontsideRoutingLayer();
  dbTechLayer* back = tech->firstBacksideRoutingLayer();
  out.push_back(front ? front->getNumber() : -1);
  out.push_back(back ? back->getNumber() : -1);
  out.push_back(tech->getLayers().size());
  for (dbTechLayer* l : tech->getLayers()) {
    out.push_back(l->getId());
    out.push_back(l->getNumber());
    out.push_back(l->getRoutingLevel());
    out.push_back(l->getPitch());
    const auto dir = l->getDirection().getValue();
    out.push_back(dir == odb::dbTechLayerDir::HORIZONTAL ? 1 : dir == odb::dbTechLayerDir::VERTICAL ? 2 : 0);
    out.push_back(l->isBackside() ? 1 : 0);
    dbTechLayer* up = l->getUpperLayer();
    out.push_back(up ? up->getNumber() : -1);
    auto rules = l->getTechLayerCutClassRules();
    out.push_back(rules.size());
    for (odb::dbTechLayerCutClassRule* r : rules) {
      out.push_back(r->isCutsValid() ? 1 : 0);
      out.push_back(r->getWidth());
      out.push_back(r->isLengthValid() ? 1 : 0);
      out.push_back(r->getLength());
      out.push_back(r->getNumCuts());
    }
  }
  return out;
}

// `psm_solve_inputs`: die area, core area (x0 y0 x1 y1 each), the tech layer count, then per tech
// layer in `getLayers()` order: type (1 ROUTING, 2 CUT, 0 other), width, database resistance; then
// the net's sig type (1 POWER, 2 GROUND, 0 other), its iterm count and per iterm in `getITerms()`
// order the instance's id.
rust::Vec<double> psm_solve_inputs(const OdbDb& h, rust::Str net_name) {
  rust::Vec<double> out;
  dbBlock* b = require_block(h);
  dbNet* net = b->findNet(std::string(net_name).c_str());
  if (net == nullptr) {
    throw std::runtime_error("net not found: " + std::string(net_name));
  }
  for (const odb::Rect& r : {b->getDieArea(), b->getCoreArea()}) {
    out.push_back(r.xMin());
    out.push_back(r.yMin());
    out.push_back(r.xMax());
    out.push_back(r.yMax());
  }
  dbTech* tech = b->getTech();
  out.push_back(tech->getLayers().size());
  for (dbTechLayer* l : tech->getLayers()) {
    const auto type = l->getType().getValue();
    out.push_back(type == odb::dbTechLayerType::ROUTING ? 1 : type == odb::dbTechLayerType::CUT ? 2 : 0);
    out.push_back(l->getWidth());
    out.push_back(l->getResistance());
  }
  const auto sig = net->getSigType().getValue();
  out.push_back(sig == odb::dbSigType::POWER ? 1 : sig == odb::dbSigType::GROUND ? 2 : 0);
  out.push_back(net->getITerms().size());
  for (dbITerm* it : net->getITerms()) {
    out.push_back(it->getInst()->getId());
  }
  return out;
}

static void psm_push_rect(rust::Vec<int64_t>& out, const odb::Rect& r) {
  out.push_back(r.xMin());
  out.push_back(r.yMin());
  out.push_back(r.xMax());
  out.push_back(r.yMax());
}

// A box's via shapes (every layer, cut included), each moved by `t`: count, then layer number + rect.
static void psm_push_via_shapes(rust::Vec<int64_t>& out, const dbBox* box, const odb::dbTransform& t) {
  std::vector<odb::dbShape> shapes;
  box->getViaBoxes(shapes);
  out.push_back(shapes.size());
  for (const odb::dbShape& sh : shapes) {
    dbTechLayer* l = sh.getTechLayer();
    odb::Rect r = sh.getBox();
    t.apply(r);
    out.push_back(l ? l->getNumber() : -1);
    psm_push_rect(out, r);
  }
}

// `psm_net`: [is supply, swire count], then per swire its box count and per box:
//   via 0: layer number, rect
//   via 1: rect, via x, via y, top layer number, bottom layer number, via shapes (above)
// then [iterm count] and per iterm in `getITerms()` order:
//   id, inst placed, inst FIXED, bbox inverted, avg ok, avg x, avg y, master is backside bridge,
//   geometry count over every mpin in order, and per geometry: is via, tech layer number (-1),
//   rect moved by the instance transform, via shapes moved by it (count 0 when not a via)
// then [bterm count] and per bterm its bpin count, per bpin: id, placed (any placed status),
//   PSM_DISCONNECT set, box count, and per box: is via, tech layer number (-1), rect,
//   PSM_DISCONNECT set, via shapes.
rust::Vec<int64_t> psm_net(const OdbDb& h, rust::Str net) {
  rust::Vec<int64_t> out;
  dbBlock* b = require_block(h);
  dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  const odb::dbTransform identity;
  out.push_back(n->getSigType().isSupply() ? 1 : 0);
  out.push_back(n->getSWires().size());
  for (odb::dbSWire* sw : n->getSWires()) {
    out.push_back(sw->getWires().size());
    for (odb::dbSBox* box : sw->getWires()) {
      out.push_back(box->isVia() ? 1 : 0);
      if (!box->isVia()) {
        dbTechLayer* l = box->getTechLayer();
        out.push_back(l ? l->getNumber() : -1);
        psm_push_rect(out, box->getBox());
        continue;
      }
      psm_push_rect(out, box->getBox());
      const odb::Point xy = box->getViaXY();
      out.push_back(xy.x());
      out.push_back(xy.y());
      dbTechLayer* top = nullptr;
      dbTechLayer* bottom = nullptr;
      if (odb::dbTechVia* tv = box->getTechVia()) {
        top = tv->getTopLayer();
        bottom = tv->getBottomLayer();
      } else if (odb::dbVia* bv = box->getBlockVia()) {
        top = bv->getTopLayer();
        bottom = bv->getBottomLayer();
      }
      out.push_back(top ? top->getNumber() : -1);
      out.push_back(bottom ? bottom->getNumber() : -1);
      psm_push_via_shapes(out, box, identity);
    }
  }
  out.push_back(n->getITerms().size());
  for (dbITerm* it : n->getITerms()) {
    dbInst* inst = it->getInst();
    out.push_back(it->getId());
    out.push_back(inst->isPlaced() ? 1 : 0);
    out.push_back(inst->getPlacementStatus().isFixed() ? 1 : 0);
    out.push_back(it->getBBox().isInverted() ? 1 : 0);
    int x = 0, y = 0;
    out.push_back(it->getAvgXY(&x, &y) ? 1 : 0);
    out.push_back(x);
    out.push_back(y);
    out.push_back(inst->getMaster()->isBacksideBridge() ? 1 : 0);
    const odb::dbTransform t = inst->getTransform();
    std::vector<dbBox*> geoms;
    for (odb::dbMPin* mpin : it->getMTerm()->getMPins()) {
      for (dbBox* g : mpin->getGeometry()) geoms.push_back(g);
    }
    out.push_back(geoms.size());
    for (dbBox* g : geoms) {
      out.push_back(g->isVia() ? 1 : 0);
      dbTechLayer* l = g->getTechLayer();
      out.push_back(l ? l->getNumber() : -1);
      odb::Rect r = g->getBox();
      t.apply(r);
      psm_push_rect(out, r);
      if (g->isVia()) psm_push_via_shapes(out, g, t);
      else out.push_back(0);
    }
  }
  auto disconnect = [](odb::dbObject* o) -> int64_t {
    odb::dbBoolProperty* p = odb::dbBoolProperty::find(o, "PSM_DISCONNECT");
    return p != nullptr && p->getValue() ? 1 : 0;
  };
  out.push_back(n->getBTerms().size());
  for (dbBTerm* bt : n->getBTerms()) {
    out.push_back(bt->getBPins().size());
    for (dbBPin* pin : bt->getBPins()) {
      out.push_back(pin->getId());
      out.push_back(pin->getPlacementStatus().isPlaced() ? 1 : 0);
      out.push_back(disconnect(pin));
      out.push_back(pin->getBoxes().size());
      for (dbBox* g : pin->getBoxes()) {
        out.push_back(g->isVia() ? 1 : 0);
        dbTechLayer* l = g->getTechLayer();
        out.push_back(l ? l->getNumber() : -1);
        psm_push_rect(out, g->getBox());
        out.push_back(disconnect(g));
        if (g->isVia()) psm_push_via_shapes(out, g, identity);
        else out.push_back(0);
      }
    }
  }
  return out;
}

// `psm_net_45`: what `psm_net` leaves out for shapes with 45 degree edges, in its order.
//   [swire count], per swire its box count and per box: octilinear, and for an octilinear box
//     the point count, then x y per point of `getOct().getPoints()` (closed)
//   [iterm count], per iterm in `getITerms()` order: mpin count, per mpin: its `getGeometry()`
//     box count, then polygon count, per polygon of `getPolygonGeometry()`: tech layer number
//     (-1), point count, x y per point moved by the instance transform, then the count of the
//     polygon's own boxes and the position of each in the mpin's `getGeometry()`
rust::Vec<int64_t> psm_net_45(const OdbDb& h, rust::Str net) {
  rust::Vec<int64_t> out;
  dbBlock* b = require_block(h);
  dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  out.push_back(n->getSWires().size());
  for (odb::dbSWire* sw : n->getSWires()) {
    out.push_back(sw->getWires().size());
    for (odb::dbSBox* box : sw->getWires()) {
      const bool oct = box->getDirection() == odb::dbSBox::OCTILINEAR;
      out.push_back(oct ? 1 : 0);
      if (!oct) continue;
      const std::vector<odb::Point> pts = box->getOct().getPoints();
      out.push_back(pts.size());
      for (const odb::Point& pt : pts) {
        out.push_back(pt.x());
        out.push_back(pt.y());
      }
    }
  }
  out.push_back(n->getITerms().size());
  for (dbITerm* it : n->getITerms()) {
    const odb::dbTransform t = it->getInst()->getTransform();
    out.push_back(it->getMTerm()->getMPins().size());
    for (odb::dbMPin* mpin : it->getMTerm()->getMPins()) {
      std::vector<dbBox*> geoms;
      for (dbBox* g : mpin->getGeometry()) geoms.push_back(g);
      out.push_back(geoms.size());
      out.push_back(mpin->getPolygonGeometry().size());
      for (odb::dbPolygon* poly : mpin->getPolygonGeometry()) {
        dbTechLayer* l = poly->getTechLayer();
        out.push_back(l ? l->getNumber() : -1);
        odb::Polygon polygon = poly->getPolygon();
        t.apply(polygon);
        const std::vector<odb::Point> pts = polygon.getPoints();
        out.push_back(pts.size());
        for (const odb::Point& pt : pts) {
          out.push_back(pt.x());
          out.push_back(pt.y());
        }
        std::vector<int64_t> at;
        for (dbBox* g : poly->getGeometry()) {
          for (std::size_t i = 0; i < geoms.size(); i++) {
            if (geoms[i] == g) at.push_back(int64_t(i));
          }
        }
        out.push_back(at.size());
        for (int64_t i : at) out.push_back(i);
      }
    }
  }
  return out;
}

// The names `psm_net` cannot carry, in its order: every iterm's name, then every bterm's.
rust::Vec<rust::String> psm_net_names(const OdbDb& h, rust::Str net) {
  rust::Vec<rust::String> out;
  dbBlock* b = require_block(h);
  dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  for (dbITerm* it : n->getITerms()) out.push_back(rust::String(it->getName()));
  for (dbBTerm* bt : n->getBTerms()) out.push_back(rust::String(bt->getName()));
  return out;
}

// `psm_short_inputs`: everything the power-grid short check walks besides the net itself, in the
// database's own order. Names go to `psm_short_names` (same call order); the stream holds indices
// into it (-1 for none). Layers are by number (-1 for none). A "via shapes" list is a count, then
// layer + rect per shape (every layer, cut included).
//
//   [net sig type, other-net count], per other net in `getNets()` order:
//     name, bterm count, per bterm: name, bpin count, per bpin: placed, fixed, box count, per box:
//       is via, layer, rect, via shapes
//     swire box count (all swires in order), per box: octilinear, is via, layer, rect, via shapes
//     wire shape count, per shape of `dbWireShapeItr`: is via, layer, rect, via shapes
//   [inst count], per inst in `getInsts()` order:
//     name, placed, fixed, master index, orient, offset x, offset y, iterm count, per iterm in
//     `getITerms()` order: name, on the checked net, net name (-1 none), sig type, mterm index
//   [master count], per master in first-use order:
//     placement boundary rect, mterm count, per mterm: box count, per box of every mpin's
//     `getGeometry(false)` (polygons NOT decomposed): is via, layer, rect, via shapes; polygon
//     count, per polygon of every mpin's `getPolygonGeometry()`: layer, point count, x y per point;
//     obstruction box count, per box of `getObstructions(false)`: is via, layer, rect, via shapes;
//     obstruction polygon count, per polygon of `getPolygonObstructions()`: as the pin polygons
//   [block obstruction count], per obstruction: except-PG-nets, slot, fill, layer, rect, inst name
//   [fill count], per fill: layer, rect, mask number
static void psm_push_box(rust::Vec<int64_t>& out, dbBox* g) {
  out.push_back(g->isVia() ? 1 : 0);
  dbTechLayer* l = g->getTechLayer();
  out.push_back(l ? l->getNumber() : -1);
  psm_push_rect(out, g->getBox());
  if (g->isVia()) psm_push_via_shapes(out, g, odb::dbTransform());
  else out.push_back(0);
}

static void psm_push_polygon(rust::Vec<int64_t>& out, odb::dbPolygon* p) {
  dbTechLayer* l = p->getTechLayer();
  out.push_back(l ? l->getNumber() : -1);
  const std::vector<odb::Point> pts = p->getPolygon().getPoints();
  out.push_back(pts.size());
  for (const odb::Point& pt : pts) {
    out.push_back(pt.x());
    out.push_back(pt.y());
  }
}

static rust::Vec<int64_t> psm_short_walk(const OdbDb& h, rust::Str net, rust::Vec<rust::String>* names) {
  rust::Vec<int64_t> out;
  dbBlock* b = require_block(h);
  dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  // Both calls walk the same order, so the n-th name is index n in either.
  int64_t next_name = 0;
  auto name = [&](const std::string& v) -> int64_t {
    if (names) names->push_back(rust::String(v));
    return next_name++;
  };
  out.push_back(n->getSigType().getValue());
  out.push_back(int64_t(b->getNets().size()) - 1);
  for (dbNet* other : b->getNets()) {
    if (other == n) continue;
    out.push_back(name(other->getName()));
    out.push_back(other->getBTerms().size());
    for (dbBTerm* bt : other->getBTerms()) {
      out.push_back(name(bt->getName()));
      out.push_back(bt->getBPins().size());
      for (dbBPin* pin : bt->getBPins()) {
        out.push_back(pin->getPlacementStatus().isPlaced() ? 1 : 0);
        out.push_back(pin->getPlacementStatus().isFixed() ? 1 : 0);
        out.push_back(pin->getBoxes().size());
        for (dbBox* g : pin->getBoxes()) psm_push_box(out, g);
      }
    }
    std::vector<odb::dbSBox*> sboxes;
    for (odb::dbSWire* sw : other->getSWires()) {
      for (odb::dbSBox* sb : sw->getWires()) sboxes.push_back(sb);
    }
    out.push_back(sboxes.size());
    for (odb::dbSBox* sb : sboxes) {
      out.push_back(sb->getDirection() == odb::dbSBox::OCTILINEAR ? 1 : 0);
      psm_push_box(out, sb);
    }
    std::vector<odb::dbShape> shapes;
    if (odb::dbWire* w = other->getWire()) {
      odb::dbWireShapeItr itr;
      itr.begin(w);
      odb::dbShape sh;
      while (itr.next(sh)) shapes.push_back(sh);
    }
    out.push_back(shapes.size());
    for (const odb::dbShape& sh : shapes) {
      out.push_back(sh.isVia() ? 1 : 0);
      dbTechLayer* l = sh.getTechLayer();
      out.push_back(l ? l->getNumber() : -1);
      psm_push_rect(out, sh.getBox());
      if (sh.isVia()) {
        std::vector<odb::dbShape> vb;
        odb::dbShape::getViaBoxes(sh, vb);
        out.push_back(vb.size());
        for (const odb::dbShape& v : vb) {
          dbTechLayer* vl = v.getTechLayer();
          out.push_back(vl ? vl->getNumber() : -1);
          psm_push_rect(out, v.getBox());
        }
      } else {
        out.push_back(0);
      }
    }
  }
  // A lookup only (the order is first use). Not by id: a master's id is only unique in its library.
  std::map<std::uintptr_t, int64_t> master_index;
  std::vector<dbMaster*> masters;
  out.push_back(b->getInsts().size());
  for (dbInst* inst : b->getInsts()) {
    out.push_back(name(inst->getName()));
    out.push_back(inst->getPlacementStatus().isPlaced() ? 1 : 0);
    out.push_back(inst->getPlacementStatus().isFixed() ? 1 : 0);
    dbMaster* m = inst->getMaster();
    auto found = master_index.find(reinterpret_cast<std::uintptr_t>(m));
    if (found == master_index.end()) {
      found = master_index.emplace(reinterpret_cast<std::uintptr_t>(m), int64_t(masters.size())).first;
      masters.push_back(m);
    }
    out.push_back(found->second);
    const odb::dbTransform t = inst->getTransform();
    out.push_back(t.getOrient().getValue());
    out.push_back(t.getOffset().x());
    out.push_back(t.getOffset().y());
    out.push_back(inst->getITerms().size());
    for (dbITerm* it : inst->getITerms()) {
      out.push_back(name(it->getName()));
      out.push_back(it->getNet() == n ? 1 : 0);
      out.push_back(it->getNet() ? name(it->getNet()->getName()) : -1);
      out.push_back(it->getSigType().getValue());
      int64_t idx = 0;
      for (odb::dbMTerm* mt : m->getMTerms()) {
        if (mt == it->getMTerm()) break;
        idx++;
      }
      out.push_back(idx);
    }
  }
  out.push_back(masters.size());
  for (dbMaster* m : masters) {
    odb::Rect boundary;
    m->getPlacementBoundary(boundary);
    psm_push_rect(out, boundary);
    out.push_back(m->getMTerms().size());
    for (odb::dbMTerm* mt : m->getMTerms()) {
      std::vector<dbBox*> boxes;
      std::vector<odb::dbPolygon*> polygons;
      for (odb::dbMPin* mpin : mt->getMPins()) {
        for (dbBox* g : mpin->getGeometry(false)) boxes.push_back(g);
        for (odb::dbPolygon* p : mpin->getPolygonGeometry()) polygons.push_back(p);
      }
      out.push_back(boxes.size());
      for (dbBox* g : boxes) psm_push_box(out, g);
      out.push_back(polygons.size());
      for (odb::dbPolygon* p : polygons) psm_push_polygon(out, p);
    }
    out.push_back(m->getObstructions(false).size());
    for (dbBox* g : m->getObstructions(false)) psm_push_box(out, g);
    out.push_back(m->getPolygonObstructions().size());
    for (odb::dbPolygon* p : m->getPolygonObstructions()) psm_push_polygon(out, p);
  }
  out.push_back(b->getObstructions().size());
  for (dbObstruction* obs : b->getObstructions()) {
    out.push_back(obs->isExceptPGNetsObstruction() ? 1 : 0);
    out.push_back(obs->isSlotObstruction() ? 1 : 0);
    out.push_back(obs->isFillObstruction() ? 1 : 0);
    dbBox* box = obs->getBBox();
    dbTechLayer* l = box->getTechLayer();
    out.push_back(l ? l->getNumber() : -1);
    psm_push_rect(out, box->getBox());
    out.push_back(obs->getInstance() ? name(obs->getInstance()->getName()) : -1);
  }
  out.push_back(b->getFills().size());
  for (odb::dbFill* f : b->getFills()) {
    dbTechLayer* l = f->getTechLayer();
    out.push_back(l ? l->getNumber() : -1);
    odb::Rect r;
    f->getRect(r);
    psm_push_rect(out, r);
    out.push_back(f->maskNumber());
  }
  return out;
}

rust::Vec<int64_t> psm_short_inputs(const OdbDb& h, rust::Str net) {
  return psm_short_walk(h, net, nullptr);
}

rust::Vec<rust::String> psm_short_names(const OdbDb& h, rust::Str net) {
  rust::Vec<rust::String> names;
  psm_short_walk(h, net, &names);
  return names;
}

// `psm_write_error_file`: the power-grid check's markers for one net, recorded in the database the
// way the check records them, then that net's marker group written as a TR report to `path`
// (nothing is written when the net ends with no group). Stream (names index `names`):
//   [shape group made 0/1, marker count, per marker: layer number, rect]
//   [instance group made 0/1, terminal count, per unconnected instance terminal: name] — one
//     marker per INSTANCE of those terminals, deduplicated and in instance-id order here
//   [short count, per short: layer number, rect, source count, per source: kind, name]
//     kind 0 net, 1 block terminal, 2 instance terminal, 3 instance, 4 block obstruction (the
//     value is its position in `getObstructions()`, not a name)
// Every marker's first source is the checked net (the instance group's markers have none).
void psm_write_error_file(const OdbDb& h, rust::Str net, rust::Slice<const int64_t> v,
                          rust::Slice<const rust::String> names, rust::Str path) {
  dbBlock* b = require_block(h);
  dbNet* n = b->findNet(s(net).c_str());
  if (!n) throw std::runtime_error("vyges-opendb: net not found: " + s(net));
  std::size_t at = 0;
  auto next = [&]() -> int64_t {
    if (at >= v.size()) throw std::runtime_error("vyges-opendb: psm_write_error_file: stream ends");
    return v[at++];
  };
  auto name = [&](int64_t i) -> std::string {
    if (i < 0 || std::size_t(i) >= names.size()) throw std::runtime_error("vyges-opendb: psm_write_error_file: name index");
    return std::string(names[i]);
  };
  auto rect = [&]() {
    const int xl = next(), yl = next(), xh = next(), yh = next();
    return odb::Rect(xl, yl, xh, yh);
  };
  auto layer = [&](int64_t number) -> dbTechLayer* {
    return number < 0 ? nullptr : b->getTech()->findLayer(int(number));
  };
  // The check first drops what an earlier check of this net recorded.
  if (odb::dbMarkerCategory* tool = b->findMarkerCategory("PSM")) {
    if (odb::dbMarkerCategory* old = tool->findMarkerCategory(n->getName().c_str())) {
      odb::dbMarkerCategory::destroy(old);
    }
  }
  auto net_group = [&]() {
    odb::dbMarkerCategory* tool = odb::dbMarkerCategory::createOrGet(b, "PSM");
    tool->setSource("PSM");
    return odb::dbMarkerCategory::createOrGet(tool, n->getName().c_str());
  };
  // Each group's count is in the stream whether or not the group is made.
  const bool shape_group = next();
  const int64_t shape_count = next();
  if (shape_group || shape_count > 0) {
    odb::dbMarkerCategory* group = odb::dbMarkerCategory::createOrReplace(net_group(), "Unconnected shape");
    for (int64_t i = 0; i < shape_count; i++) {
      dbTechLayer* l = layer(next());
      const odb::Rect r = rect();
      odb::dbMarker* m = odb::dbMarker::create(group);
      if (!m) continue;
      m->addSource(n);
      m->setTechLayer(l);
      m->addShape(r);
    }
  }
  const bool inst_group = next();
  const int64_t iterm_count = next();
  if (inst_group || iterm_count > 0) {
    auto by_id = [](dbInst* a, dbInst* c) { return a->getId() < c->getId(); };
    std::set<dbInst*, decltype(by_id)> insts(by_id);
    for (int64_t i = 0; i < iterm_count; i++) {
      const std::string tname = name(next());
      dbITerm* it = b->findITerm(tname.c_str());
      if (!it) throw std::runtime_error("vyges-opendb: instance terminal not found: " + tname);
      insts.insert(it->getInst());
    }
    odb::dbMarkerCategory* group = odb::dbMarkerCategory::createOrReplace(net_group(), "Unconnected instance");
    for (dbInst* inst : insts) {
      odb::dbMarker* m = odb::dbMarker::create(group);
      if (!m) continue;
      m->addSource(inst);
      m->addShape(inst->getBBox()->getBox());
    }
  }
  const int64_t shorts = next();
  if (shorts > 0) {
    odb::dbMarkerCategory* group = odb::dbMarkerCategory::createOrReplace(net_group(), "Shorts");
    std::vector<dbObstruction*> obstructions(b->getObstructions().begin(), b->getObstructions().end());
    for (int64_t i = 0; i < shorts; i++) {
      dbTechLayer* l = layer(next());
      const odb::Rect r = rect();
      std::vector<odb::dbObject*> sources;
      for (int64_t j = 0, k = next(); j < k; j++) {
        const int64_t kind = next();
        const int64_t value = next();
        odb::dbObject* o = nullptr;
        switch (kind) {
          case 0: o = b->findNet(name(value).c_str()); break;
          case 1: o = b->findBTerm(name(value).c_str()); break;
          case 2: o = b->findITerm(name(value).c_str()); break;
          case 3: o = b->findInst(name(value).c_str()); break;
          case 4:
            if (value >= 0 && std::size_t(value) < obstructions.size()) o = obstructions[value];
            break;
        }
        if (!o) throw std::runtime_error("vyges-opendb: psm_write_error_file: source not found");
        sources.push_back(o);
      }
      odb::dbMarker* m = odb::dbMarker::create(group);
      if (!m) continue;
      m->addSource(n);
      for (odb::dbObject* o : sources) m->addSource(o);
      m->setTechLayer(l);
      m->addShape(r);
    }
  }
  if (at != v.size()) throw std::runtime_error("vyges-opendb: psm_write_error_file: values left over");
  if (path.empty()) return;
  odb::dbMarkerCategory* tool = b->findMarkerCategory("PSM");
  if (!tool) return;
  odb::dbMarkerCategory* group = tool->findMarkerCategory(n->getName().c_str());
  if (!group) return;
  group->writeTR(s(path));
}

// ── dft: scan replacement's instance walk ──────────────────────────────────────────────────────
// The library half (which masters are scan cells, and which scan master replaces which flop with
// what port mapping) is decided by the caller; this is the design half, run in the database's own
// order so ids, module instance lists and names come out as a replacement made there would leave
// them. `masters[i]` is classed by `classes[i]`: 1 leave it (not sequential, or a clock gate),
// 2 already a scan cell, 3 replace it with `to_masters[i]` mapping ports by `port_maps[i]`
// ("from\tto" lines), 4 no scan equivalent; a master not listed has no Liberty cell. Per block
// (then its child blocks, depth first), per instance in the block's order, skipping one made by
// this walk, a dont_touch one, one on a dont_touch net and a hierarchical one. Events, in order,
// as "kind\tinstance\tmaster": no-lib (a CORE master, once per master per block), already-scan,
// no-equivalent, replaced.
//
// A replacement makes the new instance FIRST (named tmp_scan_flop, in the old one's module), gives
// it the old one's transform, placement status, source type, region and group, destroys the old
// one, connects each of the old one's FLAT nets (in its iterm order) to the mapped pin, and takes
// the old name.
namespace {
struct DftReplace {
  odb::dbMaster* to;
  std::map<std::string, std::string> ports;
};

void dft_copy_properties(odb::dbInst* from, odb::dbInst* to) {
  for (odb::dbProperty* prop : odb::dbProperty::getProperties(from)) {
    const std::string name = prop->getName();
    switch (prop->getType()) {
      case odb::dbProperty::STRING_PROP:
        odb::dbStringProperty::create(to, name.c_str(), static_cast<odb::dbStringProperty*>(prop)->getValue().c_str());
        break;
      case odb::dbProperty::BOOL_PROP:
        odb::dbBoolProperty::create(to, name.c_str(), static_cast<odb::dbBoolProperty*>(prop)->getValue());
        break;
      case odb::dbProperty::INT_PROP:
        odb::dbIntProperty::create(to, name.c_str(), static_cast<odb::dbIntProperty*>(prop)->getValue());
        break;
      case odb::dbProperty::DOUBLE_PROP:
        odb::dbDoubleProperty::create(to, name.c_str(), static_cast<odb::dbDoubleProperty*>(prop)->getValue());
        break;
    }
  }
}

void dft_walk(odb::dbDatabase* db, dbBlock* block, const std::map<std::string, int64_t>& cls,
              const std::map<std::string, DftReplace>& rep, rust::Vec<rust::String>& events) {
  std::unordered_set<odb::dbInst*> made;
  std::unordered_set<odb::dbMaster*> warned;
  auto event = [&](const char* kind, const std::string& inst, const std::string& master) {
    events.push_back(rust::String(std::string(kind) + "\t" + inst + "\t" + master));
  };
  for (odb::dbInst* inst : block->getInsts()) {
    if (made.count(inst) || inst->isDoNotTouch()) continue;
    bool dont_touch_net = false;
    for (dbITerm* it : inst->getITerms()) {
      if (it->getNet() && it->getNet()->isDoNotTouch()) dont_touch_net = true;
    }
    if (dont_touch_net || inst->isHierarchical()) continue;
    odb::dbMaster* master = inst->getMaster();
    auto c = cls.find(master->getName());
    if (c == cls.end()) {
      if (master->getType() == odb::dbMasterType::CORE && warned.insert(master).second) {
        event("no-lib", inst->getName(), master->getName());
      }
      continue;
    }
    if (c->second == 1) continue;
    if (c->second == 2) { event("already-scan", inst->getName(), master->getName()); continue; }
    if (c->second == 4) { event("no-equivalent", inst->getName(), master->getName()); continue; }
    const DftReplace& r = rep.at(master->getName());
    std::vector<std::pair<std::string, dbNet*>> nets;
    for (dbITerm* it : inst->getITerms()) nets.emplace_back(it->getMTerm()->getName(), it->getNet());
    const std::string name = inst->getName();
    odb::dbInst* fresh = odb::dbInst::create(block, r.to, "tmp_scan_flop", false, inst->getModule());
    if (!fresh) throw std::runtime_error("vyges-opendb: could not create the scan instance for " + name);
    fresh->setTransform(inst->getTransform());
    fresh->setPlacementStatus(inst->getPlacementStatus());
    fresh->setSourceType(inst->getSourceType());
    if (odb::dbRegion* region = inst->getRegion()) region->addInst(fresh);
    if (odb::dbGroup* group = inst->getGroup()) group->addInst(fresh);
    // Every property of the old instance is copied (upstream 4dcac1a1e0 for `src`, generalised by
    // d7de4fc0e9 at the pin, unchanged 4155ac31..a6e7f507): string, bool, int and double, in the
    // old instance's property order.
    dft_copy_properties(inst, fresh);
    odb::dbInst::destroy(inst);
    for (const auto& [port, net] : nets) {
      if (!net) continue;
      auto to = r.ports.find(port);
      if (to == r.ports.end()) throw std::runtime_error("vyges-opendb: no scan pin mapped for " + name + "/" + port);
      dbITerm* pin = fresh->findITerm(to->second.c_str());
      if (!pin) throw std::runtime_error("vyges-opendb: scan master has no pin " + to->second);
      pin->connect(net);
    }
    fresh->rename(name.c_str());
    made.insert(fresh);
    event("replaced", name, r.to->getName());
  }
  for (dbBlock* child : block->getChildren()) dft_walk(db, child, cls, rep, events);
}
}  // namespace

rust::Vec<rust::String> dft_scan_replace(const OdbDb& h, rust::Slice<const rust::String> masters,
                                         rust::Slice<const int64_t> classes,
                                         rust::Slice<const rust::String> to_masters,
                                         rust::Slice<const rust::String> port_maps) {
  dbBlock* top = require_block(h);
  if (classes.size() != masters.size() || to_masters.size() != masters.size() || port_maps.size() != masters.size()) {
    throw std::runtime_error("vyges-opendb: dft_scan_replace: one class, target and port map per master");
  }
  std::map<std::string, int64_t> cls;
  std::map<std::string, DftReplace> rep;
  for (size_t i = 0; i < masters.size(); ++i) {
    const std::string m(masters[i]);
    cls[m] = classes[i];
    if (classes[i] != 3) continue;
    DftReplace r{h.db->findMaster(std::string(to_masters[i]).c_str()), {}};
    if (!r.to) throw std::runtime_error("vyges-opendb: no master " + std::string(to_masters[i]));
    std::string text(port_maps[i]);
    size_t at = 0;
    while (at < text.size()) {
      size_t end = text.find('\n', at);
      if (end == std::string::npos) end = text.size();
      const std::string line = text.substr(at, end - at);
      const size_t tab = line.find('\t');
      if (tab == std::string::npos) throw std::runtime_error("vyges-opendb: bad port map line: " + line);
      r.ports[line.substr(0, tab)] = line.substr(tab + 1);
      at = end + 1;
    }
    rep[m] = r;
  }
  rust::Vec<rust::String> events;
  dft_walk(h.db, top, cls, rep, events);
  return events;
}

// Scan chains as `execute_dft_plan` records them, after the stitch: per chain, in order, a
// odb::dbScanChain (named), ONE partition "default", ONE scan list; per cell in chain order the list's
// `add`, then bits, scan enable, access pins (scan in / scan out), scan clock and clock edge; then
// the chain's scan enable, scan in, scan out. Rows (tab-separated; a term is three fields: "B",
// port, "" or "I", instance, mterm):
//   chain  name
//   cell   inst  bits  <enable term>  <in term>  <out term>  clock  rising|falling
//   ends   <enable term>  <in term>  <out term>      (the chain's own, after its cells)
static std::variant<dbBTerm*, dbITerm*> dft_term(dbBlock* b, const std::vector<std::string>& f, size_t at) {
  if (f.at(at) == "B") {
    dbBTerm* t = b->findBTerm(f.at(at + 1).c_str());
    if (!t) throw std::runtime_error("vyges-opendb: dft: no port " + f.at(at + 1));
    return t;
  }
  dbInst* i = b->findInst(f.at(at + 1).c_str());
  dbITerm* t = i ? i->findITerm(f.at(at + 2).c_str()) : nullptr;
  if (!t) throw std::runtime_error("vyges-opendb: dft: no terminal " + f.at(at + 1) + "/" + f.at(at + 2));
  return t;
}

// `Dft::writeToOdb` (OpenROAD #12097): the block's scan chains, pins and scan insts are reset first;
// each list is turned to run scan-in to scan-out (`add` inserts at the front) once its cells are in,
// as the DEF reader stores it; the block is then marked scan-inserted.
void dft_write_scan_chains(const OdbDb& h, rust::Slice<const rust::String> rows) {
  dbBlock* top = require_block(h);
  odb::dbDft* dft = top->getDft();
  dft->reset();
  odb::dbScanChain* sc = nullptr;
  odb::dbScanList* list = nullptr;
  // A chain's cells end at its `ends` row.
  auto in_to_out = [&list]() {
    if (!list) return;
    odb::dbSet<odb::dbScanInst> insts = list->getScanInsts();
    if (insts.reversible() && insts.orderReversed()) insts.reverse();
  };
  for (const rust::String& row : rows) {
    std::vector<std::string> f;
    std::string text(row);
    size_t at = 0;
    for (size_t tab; (tab = text.find('\t', at)) != std::string::npos; at = tab + 1) f.push_back(text.substr(at, tab - at));
    f.push_back(text.substr(at));
    if (f.at(0) == "chain") {
      if (f.size() != 2) throw std::runtime_error("vyges-opendb: dft: bad chain row: " + text);
      sc = odb::dbScanChain::create(dft);
      sc->setName(f[1]);
      odb::dbScanPartition* part = odb::dbScanPartition::create(sc);
      part->setName("default");
      list = odb::dbScanList::create(part);
      continue;
    }
    if (f.at(0) == "cell") {
      if (f.size() != 14 || !list) throw std::runtime_error("vyges-opendb: dft: bad cell row: " + text);
      dbInst* inst = top->findInst(f[1].c_str());
      if (!inst) throw std::runtime_error("vyges-opendb: dft: no instance " + f[1]);
      odb::dbScanInst* si = list->add(inst);
      si->setBits(static_cast<uint32_t>(std::stoul(f[2])));
      std::visit([&](auto* t) { si->setScanEnable(t); }, dft_term(top, f, 3));
      si->setAccessPins({.scan_in = dft_term(top, f, 6), .scan_out = dft_term(top, f, 9)});
      si->setScanClock(f[12]);
      si->setClockEdge(f[13] == "falling" ? odb::dbScanInst::ClockEdge::Falling : odb::dbScanInst::ClockEdge::Rising);
      continue;
    }
    if (f.at(0) == "ends") {
      if (f.size() != 10 || !sc) throw std::runtime_error("vyges-opendb: dft: bad ends row: " + text);
      in_to_out();
      std::visit([&](auto* t) { sc->setScanEnable(t); }, dft_term(top, f, 1));
      std::visit([&](auto* t) { sc->setScanIn(t); }, dft_term(top, f, 4));
      std::visit([&](auto* t) { sc->setScanOut(t); }, dft_term(top, f, 7));
      continue;
    }
    throw std::runtime_error("vyges-opendb: dft: bad row: " + text);
  }
  dft->setScanInserted(true);
}

// ---- GDS (odb gdsin / gdsout) ----------------------------------------------------------------
namespace {
odb::dbGDSLib* gds_lib(const OdbDb& h, std::size_t lib) {
  if (lib >= h.gds_libs.size()) throw std::runtime_error("vyges-opendb: no GDS library " + std::to_string(lib));
  return h.gds_libs[lib];
}
odb::dbGDSStructure* gds_str(const OdbDb& h, std::size_t lib, rust::Str name) {
  odb::dbGDSStructure* s = gds_lib(h, lib)->findGDSStructure(std::string(name).c_str());
  if (!s) throw std::runtime_error("vyges-opendb: no GDS structure " + std::string(name));
  return s;
}
void gds_put_xy(rust::Vec<int64_t>& v, const std::vector<odb::Point>& xy) {
  v.push_back(static_cast<int64_t>(xy.size()));
  for (const odb::Point& p : xy) { v.push_back(p.x()); v.push_back(p.y()); }
}
void gds_put_trans(rust::Vec<double>& r, const odb::dbGDSSTrans& t) {
  r.push_back(t.flipX_ ? 1.0 : 0.0); r.push_back(t.mag_); r.push_back(t.angle_);
}
template <typename T>
void gds_put_props(rust::Vec<int64_t>& v, rust::Vec<rust::String>& s, T* el) {
  const auto& props = el->getPropattr();
  v.push_back(static_cast<int64_t>(props.size()));
  for (const auto& [attr, value] : props) { v.push_back(attr); s.push_back(rust::String(value)); }
}
// A cursor over gds_add's three input streams; running off the end throws.
struct GdsIn {
  rust::Slice<const int64_t> ints; rust::Slice<const double> reals; rust::Slice<const rust::String> strs;
  std::size_t i = 0, r = 0, s = 0;
  int64_t next() {
    if (i >= ints.size()) throw std::runtime_error("vyges-opendb: gds_add: ints truncated");
    return ints[i++];
  }
  double real() {
    if (r >= reals.size()) throw std::runtime_error("vyges-opendb: gds_add: reals truncated");
    return reals[r++];
  }
  std::string str() {
    if (s >= strs.size()) throw std::runtime_error("vyges-opendb: gds_add: strs truncated");
    return std::string(strs[s++]);
  }
  odb::Point point() { const int x = next(); return {x, static_cast<int>(next())}; }
  std::vector<odb::Point> xy() {
    const int64_t n = next();
    std::vector<odb::Point> pts;
    for (int64_t k = 0; k < n; ++k) pts.push_back(point());
    return pts;
  }
  odb::dbGDSSTrans trans() { const bool f = real() != 0.0; const double m = real(); return {f, m, real()}; }
  template <typename T> void props(T* el) {
    const int64_t n = next();
    for (int64_t k = 0; k < n; ++k) { const auto attr = static_cast<int16_t>(next()); el->addPropattr(attr, str()); }
  }
};
}  // namespace

std::size_t gds_read(const OdbDb& h, rust::Str path) {
  odb::gds::GDSReader reader(const_cast<utl::Logger*>(&h.logger));
  h.gds_libs.push_back(reader.read_gds(std::string(path), h.db));
  return h.gds_libs.size() - 1;
}
void gds_write(const OdbDb& h, std::size_t lib, rust::Str path) {
  odb::gds::GDSWriter writer(const_cast<utl::Logger*>(&h.logger));
  writer.write_gds(gds_lib(h, lib), std::string(path));
}
std::size_t gds_create_lib(const OdbDb& h, rust::Str name) {
  h.gds_libs.push_back(odb::gds::createEmptyGDSLib(h.db, std::string(name)));
  return h.gds_libs.size() - 1;
}
rust::String gds_lib_name(const OdbDb& h, std::size_t lib) { return rust::String(gds_lib(h, lib)->getLibname()); }
rust::Vec<double> gds_lib_units(const OdbDb& h, std::size_t lib) {
  const auto [uu, m] = gds_lib(h, lib)->getUnits();
  rust::Vec<double> v; v.push_back(uu); v.push_back(m);
  return v;
}
void gds_lib_set_units(const OdbDb& h, std::size_t lib, double uu_per_dbu, double dbu_per_meter) {
  gds_lib(h, lib)->setUnits(uu_per_dbu, dbu_per_meter);
}
rust::Vec<rust::String> gds_structure_names(const OdbDb& h, std::size_t lib) {
  rust::Vec<rust::String> v;
  for (odb::dbGDSStructure* s : gds_lib(h, lib)->getGDSStructures()) v.push_back(rust::String(s->getName()));
  return v;
}
void gds_structure_create(const OdbDb& h, std::size_t lib, rust::Str name) {
  // dbGDSStructure::create returns null for a name already in the library.
  if (!odb::dbGDSStructure::create(gds_lib(h, lib), std::string(name).c_str()))
    throw std::runtime_error("vyges-opendb: GDS structure exists: " + std::string(name));
}
void gds_structure_destroy(const OdbDb& h, std::size_t lib, rust::Str name) {
  odb::dbGDSStructure::destroy(gds_str(h, lib, name));
}
rust::Vec<int64_t> gds_elements(const OdbDb& h, std::size_t lib, rust::Str structure,
                                rust::Vec<double>& reals, rust::Vec<rust::String>& strs) {
  odb::dbGDSStructure* str = gds_str(h, lib, structure);
  rust::Vec<int64_t> v;
  for (odb::dbGDSBoundary* b : str->getGDSBoundaries()) {
    v.push_back(0); v.push_back(b->getLayer()); v.push_back(b->getDatatype());
    gds_put_xy(v, b->getXY()); gds_put_props(v, strs, b);
  }
  for (odb::dbGDSBox* b : str->getGDSBoxs()) {
    const odb::Rect r = b->getBounds();
    v.push_back(1); v.push_back(b->getLayer()); v.push_back(b->getDatatype());
    v.push_back(r.xMin()); v.push_back(r.yMin()); v.push_back(r.xMax()); v.push_back(r.yMax());
    gds_put_props(v, strs, b);
  }
  for (odb::dbGDSPath* p : str->getGDSPaths()) {
    v.push_back(2); v.push_back(p->getLayer()); v.push_back(p->getDatatype());
    v.push_back(p->getPathType()); v.push_back(p->getWidth());
    gds_put_xy(v, p->getXY()); gds_put_props(v, strs, p);
  }
  for (odb::dbGDSSRef* s : str->getGDSSRefs()) {
    v.push_back(3); v.push_back(s->getOrigin().x()); v.push_back(s->getOrigin().y());
    gds_put_trans(reals, s->getTransform()); strs.push_back(rust::String(s->getStructure()->getName()));
    gds_put_props(v, strs, s);
  }
  for (odb::dbGDSARef* a : str->getGDSARefs()) {
    v.push_back(4);
    for (const odb::Point& p : {a->getOrigin(), a->getLr(), a->getUl()}) { v.push_back(p.x()); v.push_back(p.y()); }
    v.push_back(a->getNumRows()); v.push_back(a->getNumColumns());
    gds_put_trans(reals, a->getTransform()); strs.push_back(rust::String(a->getStructure()->getName()));
    gds_put_props(v, strs, a);
  }
  for (odb::dbGDSText* t : str->getGDSTexts()) {
    v.push_back(5); v.push_back(t->getLayer()); v.push_back(t->getDatatype());
    v.push_back(t->getOrigin().x()); v.push_back(t->getOrigin().y());
    v.push_back(t->getPresentation().v_pres_); v.push_back(t->getPresentation().h_pres_);
    gds_put_trans(reals, t->getTransform()); strs.push_back(rust::String(t->getText()));
    gds_put_props(v, strs, t);
  }
  return v;
}
void gds_add(const OdbDb& h, std::size_t lib, rust::Str structure, rust::Slice<const int64_t> ints,
             rust::Slice<const double> reals, rust::Slice<const rust::String> strs) {
  odb::dbGDSStructure* str = gds_str(h, lib, structure);
  GdsIn in{ints, reals, strs};
  while (in.i < ints.size()) {
    switch (in.next()) {
      case 0: {
        auto* b = odb::dbGDSBoundary::create(str);
        b->setLayer(static_cast<int16_t>(in.next())); b->setDatatype(static_cast<int16_t>(in.next()));
        b->setXy(in.xy()); in.props(b);
        break;
      }
      case 1: {
        auto* b = odb::dbGDSBox::create(str);
        b->setLayer(static_cast<int16_t>(in.next())); b->setDatatype(static_cast<int16_t>(in.next()));
        const odb::Point lo = in.point(); const odb::Point hi = in.point();
        b->setBounds(odb::Rect(lo, hi)); in.props(b);
        break;
      }
      case 2: {
        auto* p = odb::dbGDSPath::create(str);
        p->setLayer(static_cast<int16_t>(in.next())); p->setDatatype(static_cast<int16_t>(in.next()));
        p->setPathType(static_cast<int16_t>(in.next())); p->setWidth(static_cast<int>(in.next()));
        p->setXy(in.xy()); in.props(p);
        break;
      }
      case 3: {
        const odb::Point o = in.point(); const odb::dbGDSSTrans t = in.trans();
        auto* s = odb::dbGDSSRef::create(str, gds_str(h, lib, in.str()));
        s->setOrigin(o); s->setTransform(t); in.props(s);
        break;
      }
      case 4: {
        const odb::Point o = in.point(); const odb::Point lr = in.point(); const odb::Point ul = in.point();
        const auto rows = static_cast<int16_t>(in.next()); const auto cols = static_cast<int16_t>(in.next());
        const odb::dbGDSSTrans t = in.trans();
        auto* a = odb::dbGDSARef::create(str, gds_str(h, lib, in.str()));
        a->setOrigin(o); a->setLr(lr); a->setUl(ul); a->setNumRows(rows); a->setNumColumns(cols);
        a->setTransform(t); in.props(a);
        break;
      }
      case 5: {
        auto* t = odb::dbGDSText::create(str);
        t->setLayer(static_cast<int16_t>(in.next())); t->setDatatype(static_cast<int16_t>(in.next()));
        t->setOrigin(in.point());
        const auto vp = static_cast<odb::dbGDSTextPres::VPres>(in.next());
        t->setPresentation(odb::dbGDSTextPres(vp, static_cast<odb::dbGDSTextPres::HPres>(in.next())));
        t->setTransform(in.trans()); t->setText(in.str()); in.props(t);
        break;
      }
      default: throw std::runtime_error("vyges-opendb: gds_add: bad element kind");
    }
  }
}

// The markers of one top-level marker category and of every category under it, in the order
// dbMarkerCategory::getAllMarkers gives them (an id-ordered set: a marker id is per category, so
// equal ids from sibling categories sit together, ordered by their category). The category is
// found as dbBlock::findMarkerCategory finds it (by name on the chip); none gives empty lists.
// Per marker, 6 values: [has a layer (0/1), x0, y0, x1, y1 (the marker bbox), number of NET
// sources]. marker_category_all_layers gives each marker layer name ("" for none), and
// marker_category_all_source_nets the net sources of every marker in turn, each in
// dbMarker::getSources order, other source kinds (instances, terminals, obstructions) left out.
// Read-only.
static odb::dbMarkerCategory* top_marker_category(const OdbDb& h, rust::Str name) {
  dbBlock* b = block_of(h);
  return b ? b->findMarkerCategory(s(name).c_str()) : nullptr;
}
rust::Vec<int64_t> marker_category_all_records(const OdbDb& h, rust::Str name) {
  rust::Vec<int64_t> out;
  odb::dbMarkerCategory* c = top_marker_category(h, name);
  if (!c) return out;
  for (odb::dbMarker* m : c->getAllMarkers()) {
    const odb::Rect r = m->getBBox();
    int64_t nets = 0;
    for (odb::dbObject* src : m->getSources()) {
      if (src->getObjectType() == odb::dbNetObj) ++nets;
    }
    for (int64_t v : {static_cast<int64_t>(m->getTechLayer() != nullptr), static_cast<int64_t>(r.xMin()),
                      static_cast<int64_t>(r.yMin()), static_cast<int64_t>(r.xMax()), static_cast<int64_t>(r.yMax()), nets}) {
      out.push_back(v);
    }
  }
  return out;
}
rust::Vec<rust::String> marker_category_all_layers(const OdbDb& h, rust::Str name) {
  rust::Vec<rust::String> out;
  odb::dbMarkerCategory* c = top_marker_category(h, name);
  if (!c) return out;
  for (odb::dbMarker* m : c->getAllMarkers()) {
    odb::dbTechLayer* l = m->getTechLayer();
    out.push_back(rust::String(l ? l->getName() : std::string()));
  }
  return out;
}
rust::Vec<rust::String> marker_category_all_source_nets(const OdbDb& h, rust::Str name) {
  rust::Vec<rust::String> out;
  odb::dbMarkerCategory* c = top_marker_category(h, name);
  if (!c) return out;
  for (odb::dbMarker* m : c->getAllMarkers()) {
    for (odb::dbObject* src : m->getSources()) {
      if (src->getObjectType() == odb::dbNetObj) {
        out.push_back(rust::String(static_cast<odb::dbNet*>(src)->getName()));
      }
    }
  }
  return out;
}
