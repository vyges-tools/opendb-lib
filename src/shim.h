// SPDX-License-Identifier: Apache-2.0
// Thin cxx-friendly shim over OpenDB. Opaque handle owns a dbDatabase + its Logger.
// Objects are addressed by name (cxx-friendly): no raw odb pointers cross the boundary.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "rust/cxx.h"
#include "odb/db.h"
#include "utl/Logger.h"

// Complete definition here (not a forward decl) so the generated cxx bridge —
// which instantiates std::unique_ptr<OdbDb> — sees a complete type.
struct OdbDb {
  utl::Logger logger;
  odb::dbDatabase* db;
  // The events forwarder (see install_log_forwarding), and whether this logger runs EVENTS-ONLY:
  // libodb's own stdout sink detached, so its diagnostics reach the events trail and nothing else.
  spdlog::sink_ptr forwarder;
  bool events_only = false;
  // The edit log (see edit_log_start): the block callbacks a timer listening to the block would
  // get. Type-erased so this header needs no callback class.
  mutable std::shared_ptr<void> edit_log;
  // The observer log (see observer_log_start): a second, independent recorder — a placer's own
  // callbacks on the block, which another tool's edit log restarting does not touch.
  mutable std::shared_ptr<void> observer_log;
  // GDS libraries made in this database (gds_read / gds_create_lib), indexed by the handle the
  // gds_* calls take. odb has no accessor from dbDatabase back to its dbGDSLib table.
  mutable std::vector<odb::dbGDSLib*> gds_libs;
  OdbDb() : db(odb::dbDatabase::create()) { db->setLogger(&logger); }
};

// ---- edit log ----------------------------------------------------------------
// Start recording the block's edit callbacks — the ones the reference's timer and parasitics
// estimator act on — one line each, in the order odb raises them:
//   inst_create|I|master  inst_destroy|I  swap_before|I|from|to|terms  swap_after|I|terms
//   net_create|N  net_destroy|N|pins  net_merge|N|removed
//   iterm_connect|I/P|N|pins  iterm_disconnect|I/P|N|pins  iterm_destroy|I/P|N
//   bterm_create|B  bterm_destroy|B  bterm_connect|B|N|pins  bterm_disconnect|B|N|pins
// where `pins` is the net's terminals at that moment (`I/P`, then ports), comma-separated, and
// `terms` the instance's terminals `T=net=pins` separated by `;`.
// Restarting clears the log. Throws without a block.
void edit_log_start(const OdbDb& db);
// The events since the last take (or start); the log keeps recording.
rust::Vec<rust::String> edit_log_take(const OdbDb& db);
// A second recorder of the same events, independent of the edit log: a placer listening to the
// block while another tool edits it (and starts and restarts its own edit log). Each net event
// also carries the net's id (`net_create|N|id`, `net_destroy|N|pins|id`): a rename raises no
// callback, the id survives it. Restarting it clears it. Throws without a block.
void observer_log_start(const OdbDb& db);
// The observer's events since the last take (or start); it keeps recording.
rust::Vec<rust::String> observer_log_take(const OdbDb& db);

// ---- open / read / write -----------------------------------------------------
std::unique_ptr<OdbDb> open_db(rust::Str path);   // throws -> Rust Result
void write_db(const OdbDb& db, rust::Str path);   // throws -> Rust Result
void write_def(const OdbDb& db, rust::Str path);
// A net's regular wiring as DEF text (what follows its connections), with or without its masks.
rust::String net_wire_def_text(const OdbDb& db, rust::Str net, bool colour);  // export the block to a DEF file (libodb v1; throws)
void read_def(const OdbDb& db, rust::Str def_path, rust::Str mode);  // import DEF / ApplyDEFTemplate (throws)

// ---- read / inspect ----------------------------------------------------------
rust::String block_name(const OdbDb& db);
std::size_t num_insts(const OdbDb& db);
std::size_t num_nets(const OdbDb& db);
std::size_t num_bterms(const OdbDb& db);
rust::String nth_inst_name(const OdbDb& db, std::size_t i);      // "" if out of range
rust::String first_master_name(const OdbDb& db);                 // any master, "" if none
rust::String find_master(const OdbDb& db, rust::Str substr);     // first master whose name contains substr
rust::String input_pin(const OdbDb& db, rust::Str inst);         // first input-signal pin name
rust::String output_pin(const OdbDb& db, rust::Str inst);        // first output-signal pin name
rust::String inst_master(const OdbDb& db, rust::Str inst);       // instance's master cell name ("" if none)
std::size_t num_iterms(const OdbDb& db, rust::Str inst);         // number of instance pins (iterms)
rust::String nth_iterm_name(const OdbDb& db, rust::Str inst, std::size_t i);  // i-th pin name ("" out of range)
rust::String net_of(const OdbDb& db, rust::Str inst, rust::Str pin);  // net on a pin, "" if none
int32_t inst_x(const OdbDb& db, rust::Str inst);   // instance origin x in DBU (0 if not found)
int32_t inst_y(const OdbDb& db, rust::Str inst);   // instance origin y in DBU (0 if not found)
rust::String nth_bterm_name(const OdbDb& db, std::size_t i);         // block port (bterm), "" if out of range
rust::String bterm_net(const OdbDb& db, rust::Str bterm);            // net on a port, "" if none
int32_t bterm_x(const OdbDb& db, rust::Str bterm);                   // port first-pin x in DBU (0 if none)
int32_t bterm_y(const OdbDb& db, rust::Str bterm);                   // port first-pin y in DBU (0 if none)

// ---- write / ECO primitives (the InsertECOBuffers building blocks) -----------
void create_net(const OdbDb& db, rust::Str name);                       // throws on dup/failure
void create_inst(const OdbDb& db, rust::Str master, rust::Str name);    // throws if master missing
void set_inst_location(const OdbDb& db, rust::Str inst, int32_t x, int32_t y);  // + PLACED
void set_inst_orient(const OdbDb& db, rust::Str inst, rust::Str orient);
// dbInst::setPlacementStatus: NONE/UNPLACED/SUGGESTED/PLACED/LOCKED/FIRM/COVER. Hand-written so
// the shipped binary (no gen-write) can fix a macro in place.
void set_inst_placement_status(const OdbDb& db, rust::Str inst, rust::Str status);
// dbTech::getUseMinSpacingObs() == ON: the LEF's USEMINSPACING OBS (the database's default when
// the LEF does not say) — whether an obstruction is spaced as if it had the layer's minimum width.
bool tech_use_min_spacing_obs(const OdbDb& db);        // R0/R90/MX/…
// `dbInst::setLocationOrient` — change the orient and keep the BOUNDING BOX's lower-left where it
// was. `setOrient` keeps the ORIGIN instead, which moves the box whenever the flip is about an axis
// through it; mirroring a placed cell in place (`optimize_mirroring`) needs this one.
void set_inst_location_orient(const OdbDb& db, rust::Str inst, rust::Str orient);
void bterm_set_io_type(const OdbDb& db, rust::Str bterm, rust::Str io_type);
void block_set_def_units(const OdbDb& db, int32_t units);
void read_lef(const OdbDb& db, rust::Str lef_path);  // first LEF makes the tech
void block_set_bus_delimiters(const OdbDb& db, rust::Str left, rust::Str right);
void add_track_pattern_x(const OdbDb& db, rust::Str layer, int32_t origin, int32_t count,
                         int32_t step);  // find-or-create the layer's dbTrackGrid
void add_track_pattern_y(const OdbDb& db, rust::Str layer, int32_t origin, int32_t count,
                         int32_t step);
// The same with a DEF track mask (`TRACKS ... MASK first_mask [SAMEMASK]`, odb's
// addGridPatternX/Y(origin, count, step, first_mask, samemask)); first_mask 0 is no mask.
void add_track_pattern_x_masked(const OdbDb& db, rust::Str layer, int32_t origin, int32_t count,
                                int32_t step, int32_t first_mask, bool samemask);
void add_track_pattern_y_masked(const OdbDb& db, rust::Str layer, int32_t origin, int32_t count,
                                int32_t step, int32_t first_mask, bool samemask);
void add_obstruction(const OdbDb& db, rust::Str layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2);  // routing/PDN obstruction rect on a layer (throws if layer missing)
void add_guide(const OdbDb& db, rust::Str net, rust::Str layer, rust::Str via_layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2, bool is_congested);  // global-route guide on a net (pass layer twice for a wire segment; throws if net/layer missing)
bool reverse_guides(const OdbDb& db, rust::Str net);  // ⛔ back into CREATION order -- saveGuides' last act
std::size_t clear_guides(const OdbDb& db);  // drop every net's guides; returns how many were removed

// ---- Global-routing congestion grid (dbGCellGrid). ONE per block. `setCapacity`/`setUsage` are
// GENERATED (gcell_set_capacity / gcell_set_usage); everything here needs a hand binding because
// the generator emits neither parameterised reads nor static factories.
void ensure_gcell_grid(const OdbDb& db);            // get-or-create, as grt does
bool has_gcell_grid(const OdbDb& db);
void gcell_reset_grid(const OdbDb& db);             // drops PATTERNS as well as congestion data
void gcell_reset_congestion_map(const OdbDb& db);   // keeps patterns, zeroes usage/capacity
void gcell_add_grid_pattern_x(const OdbDb& db, int32_t origin, int32_t count, int32_t step);
void gcell_add_grid_pattern_y(const OdbDb& db, int32_t origin, int32_t count, int32_t step);
rust::Vec<int32_t> gcell_grid_x(const OdbDb& db);
rust::Vec<int32_t> gcell_grid_y(const OdbDb& db);
rust::Vec<int32_t> gcell_grid_pattern_x(const OdbDb& db, std::size_t i);  // (origin, count, step)
rust::Vec<int32_t> gcell_grid_pattern_y(const OdbDb& db, std::size_t i);
uint32_t gcell_x_idx(const OdbDb& db, int32_t x);
uint32_t gcell_y_idx(const OdbDb& db, int32_t y);
float gcell_capacity(const OdbDb& db, rust::Str layer, uint32_t x, uint32_t y);
float gcell_usage(const OdbDb& db, rust::Str layer, uint32_t x, uint32_t y);
// Congestion maps FLATTENED TO ROWS: 4 doubles per gcell (x_idx, y_idx, usage, capacity).
rust::Vec<double> gcell_layer_congestion(const OdbDb& db, rust::Str layer);
rust::Vec<double> gcell_direction_congestion(const OdbDb& db, rust::Str direction);
std::size_t num_obstructions(const OdbDb& db);
std::size_t clear_obstructions(const OdbDb& db);   // destroy all obstructions, returns the count removed
rust::String bterm_direction(const OdbDb& db, rust::Str bterm);   // port direction: INPUT/OUTPUT/INOUT/…
uint64_t total_wire_length(const OdbDb& db);                      // sum of routed wire length over nets (DBU)
rust::Vec<int64_t> net_wire_lengths(const OdbDb& db);             // per net in getNets() order: dbWire::getLength (DBU), -1 = no wire

// ---- net traversal + connectivity graph (instrumentation core) ---------------
rust::String nth_net_name(const OdbDb& db, std::size_t i);        // i-th net name ("" out of range)
rust::String net_sigtype(const OdbDb& db, rust::Str net);         // SIGNAL/POWER/GROUND/CLOCK/… ("" if not found)
bool net_is_special(const OdbDb& db, rust::Str net);              // special (power/routing) net?
std::size_t num_net_iterms(const OdbDb& db, rust::Str net);       // instance pins on the net
rust::String nth_net_iterm(const OdbDb& db, rust::Str net, std::size_t i);  // i-th as "inst/pin" ("" out of range)
std::size_t num_net_bterms(const OdbDb& db, rust::Str net);       // block ports on the net
rust::String nth_net_bterm(const OdbDb& db, rust::Str net, std::size_t i);  // i-th port name ("" out of range)

// ---- 3D structural lint (check_3dblox) ---------------------------------------
// Runs odb's own 3D checker over the chiplet assembly: logical connectivity, floating chips,
// overlapping dies, unused internal_ext regions, connection-region overlap and mating-surface
// gap vs connection thickness, bump physical alignment, and alignment markers.
//
// Results are reported the way odb reports every other violation — as dbMarker objects, under a
// "3DBlox" category on the top chip with one sub-category per check — so they are read back
// through the ordinary marker accessors. Returns the total marker count (0 == clean).
//
// This ANNOTATES the in-memory database (it creates the marker categories); it does not modify
// the design. Nothing is persisted unless the caller writes the database out.
std::size_t check_3dblox(const OdbDb& db);

// Rebuild the derived 3D tables (dbUnfoldedChipInst / dbUnfoldedChipRegionInst /
// dbUnfoldedChipBumpInst) from the folded chip hierarchy.
//
// They are DERIVED and never serialised: _dbDatabase::operator>> calls this on read. Nothing
// rebuilds them when a dbChipInst moves or is reoriented, so every unfolded query answers from
// the placement before the move until this is called. No error, no warning, just stale geometry.
//
// MEASURED, because the obvious assumption is wrong: check_3dblox above rebuilds the model
// itself, so the LINTER is not affected. This is for callers that read the unfolded accessors
// (surface_z, effective_side, bump global positions) after a move.
// ---- 3D / chiplet construction -----------------------------------------------
// odb's dbChip* creation statics. Not generated: the signatures are heterogeneous (dbChipConn
// takes two std::vector<dbChipInst*> paths), so these follow the hand-written create_inst /
// create_net pattern. Everything is addressed by name; no odb pointer crosses the boundary.
// All throw on failure -> Rust Result.
//
// Without these the 3D surface is read-only in practice: a design could be inspected and its
// chips moved, but not brought into existence at all.
void chip_create(const OdbDb& db, rust::Str name, rust::Str tech, rust::Str chip_type);  // tech "" = default
void chip_block_create(const OdbDb& db, rust::Str chip, rust::Str name);
void chip_inst_create(const OdbDb& db, rust::Str parent_chip, rust::Str master_chip, rust::Str name);
void chip_region_create(const OdbDb& db, rust::Str chip, rust::Str name, rust::Str side, rust::Str layer);
void chip_region_set_box(const OdbDb& db, rust::Str chip, rust::Str region, int32_t x1, int32_t y1, int32_t x2, int32_t y2);
void chip_bump_create(const OdbDb& db, rust::Str chip, rust::Str region, rust::Str inst);
void chip_conn_create(const OdbDb& db, rust::Str name, rust::Str parent_chip,
                      rust::Str top_inst, rust::Str top_region,
                      rust::Str bottom_inst, rust::Str bottom_region, int32_t thickness);
void chip_net_create(const OdbDb& db, rust::Str chip, rust::Str name);
void chip_path_create(const OdbDb& db, rust::Str chip, rust::Str name);
std::unique_ptr<OdbDb> new_db();   // an empty database, for building rather than reading
void tech_from_lef(const OdbDb& db, rust::Str name, rust::Str lef_path);
void lib_from_lef(const OdbDb& db, rust::Str lib_name, rust::Str tech_name, rust::Str lef_path);
// lefin::createTechAndLib: a technology AND a library from one LEF, as a 3Dblox chiplet's tech LEF
// is read (one dbTech per process: a database holds several, found by name).
void tech_and_lib_from_lef(const OdbDb& db, rust::Str tech_name, rust::Str lib_name, rust::Str lef_path);
// dbDatabase::findTech != nullptr.
bool has_tech(const OdbDb& db, rust::Str name);
void bump_master_create(const OdbDb& db, rust::Str name, int32_t width, int32_t height);
/// `dbITerm::isOutputSignal(io=true)` — OUTPUT or INOUT, and not a supply pin.
bool iterm_is_output_signal(const OdbDb& db, rust::Str inst, rust::Str pin);
/// `dbBTerm::getFirstPinLocation` — centre of the first PLACED pin box; false if there is none.
bool bterm_first_pin_location(const OdbDb& db, rust::Str bterm, int32_t& x, int32_t& y);
/// Does the LEF state an antenna DIFFUSION area for this pin? (`dbMTerm::getDiffArea` non-empty)
bool mterm_has_diff_area(const OdbDb& db, rust::Str master, rust::Str term);
/// Does the LEF state an antenna GATE area for this pin? (default model present and non-empty)
bool mterm_has_gate_area(const OdbDb& db, rust::Str master, rust::Str term);
/// `ICeWall::makeFakeSite` — a PAD-class site in the found-or-created `FAKE_IO` library.
/// ⚠️ `width`/`height` are DATABASE UNITS; upstream's Tcl converts from microns before this.
void fake_site_create(const OdbDb& db, rust::Str name, int32_t width, int32_t height);
void tech_create(const OdbDb& db, rust::Str name);
int32_t dbu_per_micron(const OdbDb& db);
void set_dbu_per_micron(const OdbDb& db, int32_t dbu);
void chip_net_add_bump(const OdbDb& db, rust::Str chip, rust::Str net, rust::Str chip_inst, rust::Str region, std::size_t bump_index);
void alignment_marker_rule_create(const OdbDb& db, rust::Str master_a, rust::Str master_b, int32_t tolerance);
void set_top_chip(const OdbDb& db, rust::Str chip);

void construct_unfolded_model(const OdbDb& db);

// ---- resize / Vt-swap --------------------------------------------------------
// Replace an instance's library cell in place — the setup-repair move (upsize a critical
// driver), and equally the Vt-swap and downsize moves.
//
// Returns false when odb refuses the swap because the instance is bound to a block hierarchy.
// THROWS when the instance or master is unknown, and when the instance is marked don't-touch
// (odb raises there rather than returning false, and a don't-touch instance being silently
// resized is exactly the failure that flag exists to prevent).
//
// odb DOES check pin compatibility: the new master must have the same number of MTerms with
// exactly the same names (sorted pairwise strcmp), else it warns and returns false. So a swap
// cannot silently strand connections.
//
// It does NOT check LOGICAL equivalence — same pins does not mean same function. Picking a
// replacement that actually computes the same thing is the caller's problem.
//
// 🔒 Transactional: the swap is journaled, so it rolls back with the ECO journal below.
bool swap_master(const OdbDb& db, rust::Str inst, rust::Str master);

// ---- ECO journal: speculative edits with a real undo -------------------------
// odb records block edits (create/delete object, connect/disconnect, swap, field updates) into
// a journal, so a batch of ECO changes can be rolled back. This is what lets a timing-driven
// optimizer TRY a fix, re-time, and put the design back if it did not help.
//
// Sequence: eco_begin -> ...edits... -> eco_commit | eco_undo. Journals nest (odb keeps a
// stack), and undo/commit work whether or not eco_end was called first.
//
// Upstream's own note is worth heeding: the mechanism was built for replicating deltas from a
// "remote" database onto an unchanged "master". We use it for local speculate/rollback, which
// is within its semantics, but only edits the journal actually records can be undone.
void eco_begin(const OdbDb& db);   // start recording (throws if there is no top block)
void eco_end(const OdbDb& db);     // stop recording, push onto the ECO stack
void eco_commit(const OdbDb& db);  // keep the recorded changes
void eco_undo(const OdbDb& db);    // roll the recorded changes back
bool eco_empty(const OdbDb& db);   // true when the current ECO recorded nothing

// Capture libodb diagnostics instead of letting them hit stdout; end returns the captured text.
void log_capture_begin(const OdbDb& db);
rust::String log_capture_end(const OdbDb& db);

void place_bterm(const OdbDb& db, rust::Str bterm, rust::Str layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2);  // place a port pin box on a layer
void connect(const OdbDb& db, rust::Str inst, rust::Str pin, rust::Str net);    // iterm -> net
void disconnect(const OdbDb& db, rust::Str inst, rust::Str pin);               // iterm -> (none)
void bterm_connect(const OdbDb& db, rust::Str bterm, rust::Str net);           // bterm -> net

// ---- antenna inputs (odb substrate) ------------------------------------------
// The numerator and denominator of the antenna ratio, read off the ROUTED database — the
// substrate OpenROAD's `ant` uses, and the one where RepairAntennas can still act. (The
// GDS-substrate antenna check in vyges-drc is the same ratio computed post-stream.)
// Consumed by vyges-ant.
//
// Metal is grouped by routing layer because the charge model is per-layer and cumulative:
// a net legal on its own worst layer can still violate the cumulative ratio. Callers that
// only sum are computing something else and should say so.
//
// v0 bound, stated rather than discovered later: shapes are accumulated as raw rectangles,
// so overlapping metal on one layer is DOUBLE-COUNTED. Router output on a single layer
// rarely self-overlaps except at junctions, and the error is conservative (over-reports
// area, hence over-reports the ratio, hence never hides a violation) — but it is a real
// difference from a union-area computation, and correlation against `check_antennas` will
// show it. Fix by unioning per layer if it proves material.
std::size_t num_net_wire_layers(const OdbDb& db, rust::Str net);                 // routing layers this net has metal on
rust::String nth_net_wire_layer(const OdbDb& db, rust::Str net, std::size_t i);  // i-th such layer name ("" out of range)
int64_t net_wire_area_on_layer(const OdbDb& db, rust::Str net, rust::Str layer);       // metal area on that layer (DBU^2)
int64_t net_wire_perimeter_on_layer(const OdbDb& db, rust::Str net, rust::Str layer);  // metal perimeter (DBU); side area = perimeter * layer_thickness
int32_t layer_thickness(const OdbDb& db, rust::Str layer);                       // DBU, 0 if the LEF does not state one
double mterm_antenna_gate_area(const OdbDb& db, rust::Str master, rust::Str term);  // pin-model gate area (denominator); 0.0 if the pin has no model
double mterm_antenna_diff_area(const OdbDb& db, rust::Str master, rust::Str term);  // pin-model diffusion area; indexes the diff-ratio PWL below

// ---- antenna diff-ratio PWL --------------------------------------------------
// LEF states antenna limits two ways: plain ratios (ANTENNAAREARATIO), reachable through the
// generated `layerantenna_get_*` accessors, and DIFFUSION-DEPENDENT ratios
// (ANTENNADIFFAREARATIO), where the limit is a piecewise-linear function of the diffusion area
// connected to the net. sky130 states ONLY the latter — `dbTechLayerAntennaRule::isValid()` is
// false on every sky130 routing layer, and that predicate is exactly "does any plain ratio
// exceed zero" — so without these accessors there is nothing to check on sky130 at all.
//
// They return odb's `pwl_pair` (two parallel `std::vector<double>&`), which the schema
// generator skips because it is not a cxx-friendly scalar. Hence a hand shim.
//
// odb's own convention for the vectors, which callers must honour:
//   indices.size() == 0  -> the ratio is UNSET
//   indices.size() == 1  -> a single constant ratio, NOT a piecewise-linear curve
//
// `which` selects the curve: "par" | "car" | "psr" | "csr" | "area_diff_reduce" |
// "gate_plus_diff". An unrecognised value throws rather than returning zero, so a typo
// surfaces as an error instead of a silently empty rule that reads like "no limit".
// ---- routed-wire shape graph -------------------------------------------------
// The per-layer area accessors above answer "how much metal does this NET have on this layer",
// which is the wrong question for an antenna check: the charge a given gate collects comes only
// from the metal reachable FROM THAT GATE over layers at or below the one being deposited. Two
// gates on one net can sit on different branches and see very different metal until a higher
// layer joins them. Answering per gate needs the shapes plus their connectivity, not a sum.
//
// Returned flat so one call yields a whole net — a per-shape accessor would re-walk the wire on
// every query, which is quadratic on the nets that matter most (the big ones).
//
// Layout: 8 entries per shape, in wire order.
//   [0] layer number (odb dbTechLayer::getNumber), -1 if none
//   [1..4] x0, y0, x1, y1 in DBU
//   [5] 1 when the shape is a via (cut geometry), else 0
//   [6] via bottom layer number, -1 when not a via
//   [7] via top layer number, -1 when not a via
// Vias carry their two layer numbers because they are what makes the graph three-dimensional:
// without them every layer would look like a separate net.
rust::Vec<std::int64_t> net_wire_shapes(const OdbDb& db, rust::Str net);
rust::String layer_name_by_number(const OdbDb& db, std::int64_t number);  // "" if unknown

// Every routed box of a net, with vias DECOMPOSED onto the layers they occupy.
//
// `net_wire_shapes` above reports a via as one bounding box tagged with the pair it joins. That
// loses the thing that matters for an antenna check: a via is not a box in mid-air, it is a cut
// plus an enclosure on the layer below and another on the layer above. `dbShape::getViaBoxes`
// gives all three, and OpenROAD's wiresToPolygonSetMap files each on its OWN layer.
//
// This is load-bearing, not cosmetic. Standard-cell pins sit on the lowest routing layer (li1 on
// sky130) and a net routed on met1 and above has no li1 WIRE at all — its only li1 metal is the
// enclosure of the li1->met1 via. Without decomposition there is no geometry on the layer where
// pins live, so nothing can attach to them and nothing can be cut by them. Measured: a net whose
// terminals all reported "attached to nothing" until vias were decomposed.
//
// Layout: 7 entries per box — [layer number, x0, y0, x1, y1, is_routing_layer, came_from_via].
// `is_routing_layer` separates metal (ratios apply) from cut layers (their own ratios apply);
// `came_from_via` is kept for diagnosis, since via enclosures behave like wire but arrive
// differently.
rust::Vec<std::int64_t> net_wire_boxes(const OdbDb& db, rust::Str net);

// Where an instance pin sits, for anchoring a gate to the shape graph. Returns false when odb
// cannot place the pin, which the caller must treat as "cannot attribute", never as (0,0).
bool iterm_avg_xy(const OdbDb& db, rust::Str inst, rust::Str pin, std::int32_t& x, std::int32_t& y);

// The pin's actual metal, in placed coordinates: every ROUTING-layer box of every dbMPin of the
// terminal, with the instance's transform applied.
//
// A terminal's average point says where a pin roughly is; these say what it physically touches,
// which is what decides the conductor it joins. Matching a pin to routing by proximity instead
// merges conductors that are electrically separate — measured on a real block, it put a gate and
// its protection diode on one conductor and suppressed a real violation.
//
// Non-routing (cut) boxes are skipped: a pin joins the wire through metal, and OpenROAD's
// AntennaChecker::saveGates filters the same way.
//
// Layout: 5 entries per box — [layer number, x0, y0, x1, y1], DBU.
rust::Vec<std::int64_t> iterm_pin_boxes(const OdbDb& db, rust::Str inst, rust::Str pin);
rust::Vec<std::int32_t> iterm_shape_boxes(const OdbDb& db, rust::Str inst, rust::Str pin);

std::size_t layerantenna_num_diff_pwl(const OdbDb& db, rust::Str layer, rust::Str which);
double layerantenna_diff_pwl_index(const OdbDb& db, rust::Str layer, rust::Str which, std::size_t i);  // diffusion area at point i
double layerantenna_diff_pwl_ratio(const OdbDb& db, rust::Str layer, rust::Str which, std::size_t i);  // ratio limit at point i

// ---- floorplan writes (vyges-ifp) ------------------------------------------------------
// Hand-written, not generated: the generator emits scalar setters, while `setDieArea` takes a
// `Rect`, `setCoreArea` a `Polygon`, and `dbRow::create` is a static factory. Same reason the
// dbChip*::create surface is hand-written.
void block_set_die_area(const OdbDb& db, int32_t x1, int32_t y1, int32_t x2, int32_t y2);
// A NON-RECTANGULAR die, as a flat [x0, y0, x1, y1, ...] list of vertices — `ifp`'s polygon
// floorplan. `die_area_polygon` already reads one back; this is the write side, and there is
// no generated equivalent because `setDieArea` is overloaded on `odb::Polygon`.
// ⚠️ Fewer than 4 vertices, or an odd number of coordinates, throws rather than storing a
// degenerate outline — the caller's own validation (IFP-987/988) runs before this.
void block_set_die_area_polygon(const OdbDb& db, rust::Slice<const int32_t> xy);
void block_set_core_area(const OdbDb& db, int32_t x1, int32_t y1, int32_t x2, int32_t y2);
// Replace the core area with what the ROWS actually cover — upstream's
// `setCoreArea(computeCoreArea())`. Polygon-to-polygon, so nothing is lost to a bbox.
void block_set_core_area_from_rows(const OdbDb& db);
// Bounding box of `computeCoreArea()` WITHOUT storing it: [x_min, y_min, x_max, y_max], DBU.
// Empty when there are no rows.
rust::Vec<std::int32_t> block_compute_core_area(const OdbDb& db);

// Manufacturing grid in DBU; 0 when the tech does not declare one (the "no snap" case).
int32_t tech_manufacturing_grid(const OdbDb& db);

// Site width/height and hybrid-ness are already generated (`site_get_width` / `_height` /
// `site_is_hybrid`) — by name, exactly this shape. Do not add them here.

// `orient` is a dbOrientType spelling (R0, MX, MY, R180, ...); `direction` is HORIZONTAL or
// VERTICAL. Throws when the site is not found in any library.
void row_create(const OdbDb& db, rust::Str name, rust::Str site, int32_t x, int32_t y,
                rust::Str orient, rust::Str direction, int32_t num_sites, int32_t spacing);
// Site enumeration — `ifp` validates `-site`/`-additional_sites` against what the libraries
// actually define, and an engine cannot ask by name for a name it does not know.
std::size_t num_sites(const OdbDb& db);
rust::String nth_site_name(const OdbDb& db, std::size_t i);
std::size_t num_rows(const OdbDb& db);
std::size_t clear_rows(const OdbDb& db);  // upstream clears rows before rebuilding them

// A hybrid site's ROW PATTERN — the repeating sequence of (site, orientation) that tiles the
// core, where a plain site would repeat one height. Whether a pattern exists is already
// generated (`site_has_row_pattern`), but its CONTENTS cannot be: getRowPattern() returns a
// vector of structs, which the schema generator has no shape for. Hence these three, indexed
// like `nth_site_name` rather than returned as one vector, so the bridge stays scalar.
// A site with no pattern has length 0; an out-of-range index throws rather than returning "".
std::size_t site_row_pattern_len(const OdbDb& db, rust::Str site);
rust::String site_row_pattern_site(const OdbDb& db, rust::Str site, std::size_t i);
rust::String site_row_pattern_orient(const OdbDb& db, rust::Str site, std::size_t i);

// Row cutting around macros — `odb::cutRows` from odb/util.h, NOT reimplemented. Cutting rows to
// clear placed macros is odb's own algorithm on odb's own data; the engine's job is only to
// decide WHICH instances are blockages and to report the ones it skipped. `blockage_insts` names
// those instances; each is resolved to its bounding box here because a dbBox* cannot cross the
// bridge. An unknown instance name throws rather than silently cutting around nothing.
// ⚠️ **`min_row_height` is passed 0, and 0 is what upstream itself passes.** Both `cutRows` call
// sites in `ifp`'s `InitFloorplan.cc` use it, and the code it enables is gated
// `if (min_row_height > 0)` — so zero is the behaviour-preserving value, and passing it is what
// makes tracking this signature a re-pin rather than a change of behaviour.
//
// 🔑 What it enables is a TAPCELL concern: odb removing regions between two vertically stacked
// blockages too narrow to fit endcaps. Whether an engine should ask for that is a separate
// question from tracking the new signature, and answering it needs its own correlation run.
void block_cut_rows(const OdbDb& db, int32_t min_row_width, int32_t min_row_height,
                    rust::Slice<const rust::String> blockage_insts,
                    int32_t halo_x, int32_t halo_y);

// True when the technology has a single-site-width master — the condition under which upstream
// allows tapcells to leave one-site gaps.
bool has_one_site_master(const OdbDb& db);

// Row enumeration. `row_get_*` accessors are generated and address a row BY NAME, but nothing
// enumerates the names — and a floorplan's rows are not named predictably enough to guess.
rust::String nth_row_name(const OdbDb& db, std::size_t i);

// A site's class (CORE, PAD, ...). Rows on PAD sites sit outside the core and are not part of
// the region standard cells occupy, so `tap` has to be able to tell them apart.
rust::String site_get_class(const OdbDb& db, rust::Str site);

// A group's TYPE — PHYSICAL_CLUSTER, VOLTAGE_DOMAIN, POWER_DOMAIN or VISUAL_DEBUG.
//
// Hand-written for the same reason as `site_get_class` and `master_get_type`: the accessor
// returns a `dbGroupType`, and the schema generator has no shape for an enum class, so
// `dbGroup::getType` sits in the registry as `Unimpl`.
//
// ⛔ **`ifp` cannot do without it.** `updateVoltageDomain` acts on VOLTAGE_DOMAIN and
// POWER_DOMAIN groups only, and nothing else distinguishes them: every group has a name, and a
// physical cluster may carry a region too. Any proxy for "is this a domain" would be a guess that
// holds by coincidence on the designs that happen to be at hand — the failure mode this
// programme's divergence registers rank as the most dangerous, because it survives every gate
// until the one design where the coincidence stops.
rust::String group_get_type(const OdbDb& db, rust::Str group);

// Row cutting against the BLOCK'S OWN BLOCKAGES, which is the call `ifp` makes.
//
// `block_cut_rows` above cuts around named INSTANCES, because `tap` chooses its blockages from
// placed macros. `ifp` does not choose: `makeRows` ends by passing every `dbBlockage` in the
// block, unconditionally, and `cutRows` returns immediately when there are none. The two callers
// need the same odb algorithm over different inputs, and a `dbBox*` cannot cross the bridge, so
// the selection has to happen on this side either way.
//
// ⚠️ Measured 2026-09-01: without this call our `ifp` kept three rows upstream removes on
// `placement_blockage2`, and left `placement_blockage1`'s rows uncut where upstream splits them
// into `_1`/`_2` pieces. Neither showed up in any log line.
void block_cut_rows_at_blockages(const OdbDb& db, int32_t min_row_width, int32_t min_row_height,
                                 int32_t halo_x, int32_t halo_y);

// Create a PHYSICAL-ONLY instance — a cell that exists in the layout but not the netlist, which
// is what every tap, endcap and filler is. `create_inst` makes an ordinary netlist instance;
// using it for physical cells would put them in the hierarchy, where nothing should see them.
void create_physical_inst(const OdbDb& db, rust::Str master, rust::Str name);

// An instance's bounding box in placed coordinates: [x_min, y_min, x_max, y_max], empty when the
// instance is unknown. Not derivable from origin + master size, because orientation decides which
// way the master extends from its origin.
rust::Vec<int32_t> inst_bbox(const OdbDb& db, rust::Str inst);

// Master enumeration + LEF master type. `find_master` matches a name substring, which cannot
// answer "which cell is the bottom-left endcap?" -- that is a question about the master's TYPE
// (ENDCAP_LEF58_LEFTBOTTOMCORNER and friends), and nothing enumerated masters at all.
// The type STRING is returned so the matching stays in the engine, where the policy belongs.
// LEF58 cell-edge geometry and the technology's cell-edge spacing table, for `dpl`'s
// `checkEdgeSpacing` (`PlacementDRC` + `Network::addMaster`). Hand-written: `dbMaster::getEdgeTypes`
// and `dbTech::getCellEdgeSpacingTable` are dbSet iterators of objects the generator has no shape
// for. Returned FLAT, in the database's own order, so the engine transcribes the rest:
//   master_placement_boundary      [x_min, y_min, x_max, y_max]  (`getPlacementBoundary`)
//   master_edge_type_names         one edge-type name per `dbMasterEdgeType`
//   master_edge_type_params        5 per edge: dir (TOP=0 RIGHT=1 LEFT=2 BOTTOM=3), cell_row,
//                                  half_row, range_begin, range_end (-1 = unset)
//   tech_cell_edge_spacing_types   2 per rule: first, second edge type
//   tech_cell_edge_spacing_params  3 per rule: spacing, is_exact, is_except_abutted
// Unknown master: empty vectors.
rust::Vec<int32_t> master_placement_boundary(const OdbDb& db, rust::Str master);
rust::Vec<rust::String> master_edge_type_names(const OdbDb& db, rust::Str master);
rust::Vec<int32_t> master_edge_type_params(const OdbDb& db, rust::Str master);
rust::Vec<rust::String> tech_cell_edge_spacing_types(const OdbDb& db);
rust::Vec<int32_t> tech_cell_edge_spacing_params(const OdbDb& db);
std::size_t num_masters(const OdbDb& db);
rust::String nth_master_name(const OdbDb& db, std::size_t i);
rust::String master_get_type(const OdbDb& db, rust::Str master);

// Row geometry BY INDEX. ⚠️ ROW NAMES ARE NOT UNIQUE. `cut_rows` splits a row into pieces that
// can collide with another family's names, and a design read from DEF may simply repeat them --
// 699 rows over 692 distinct names in one upstream test case. Every generated `row_get_*`
// accessor resolves by name and therefore returns the FIRST match, silently reading one row's
// geometry for another and losing the rest. Anything that walks all rows must use these.
rust::Vec<int32_t> nth_row_bbox(const OdbDb& db, std::size_t i);   // [x_min,y_min,x_max,y_max]
rust::String nth_row_site(const OdbDb& db, std::size_t i);
rust::String nth_row_orient(const OdbDb& db, std::size_t i);
rust::String nth_row_direction(const OdbDb& db, std::size_t i);

// Destroy one instance by name. The primitive, not a bulk "delete everything matching" -- which
// cells to remove is engine policy, and a shim that took a pattern would put that policy here.
// Throws when the instance does not exist, so a typo cannot read as "nothing to remove".
void destroy_inst(const OdbDb& db, rust::Str inst);

// ---- density fill (vyges-fin) -------------------------------------------------
// Every shape of every PLACED instance, flattened to 5 i64 each
// (layer_number, x_min, y_min, x_max, y_max), in placed coordinates.
//
// This is what stops fill landing on top of the design: a standard cell's pins and internal metal
// are non-fill area, and nothing else in the bridge exposes them. Flat because one call per shape
// would cross the boundary millions of times on a real block.
rust::Vec<int64_t> inst_shapes(const OdbDb& db);

// Routing/PDN obstruction rectangles, 5 i64 each (layer_number, x_min, y_min, x_max, y_max).
// `num_obstructions` counts them; this is the geometry.
// Obstructions a pin placement clears (not system-reserved, not fill, not slot) — see shim.cc.
rust::Vec<int64_t> pin_obstruction_boxes(const OdbDb& db);
rust::Vec<int64_t> obstruction_boxes(const OdbDb& db);
// The same obstructions with their DEF spacing rules and kind flags; bpin boxes likewise -- see shim.cc.
rust::Vec<int64_t> obstruction_shapes_with_rules(const OdbDb& db);
rust::Vec<int64_t> bpin_shapes_with_rules(const OdbDb& db);
// Every special-net via, decomposed onto its layers -- see shim.cc.
rust::Vec<int64_t> special_via_boxes(const OdbDb& db);
/// Only `+ FILLS` obstructions — see the note in shim.cc.
rust::Vec<int64_t> fill_obstruction_boxes(const OdbDb& db);

// Placement blockage rectangles, 4 i32 each (x_min, y_min, x_max, y_max).
// A blockage is resolvable by index in the generated surface, but its box arrives through a
// dbBox*, which the schema cannot express -- and there is no count either, so nothing about the
// geometry is reachable without this.
rust::Vec<int32_t> blockage_boxes(const OdbDb& db);

// Create a PLACEMENT blockage over a rectangle, optionally associated with an instance and
// optionally soft.
//
// 🔑 Why this is a hand shim: the binding generator emits by-name accessors for instance methods,
// but `dbBlockage::create` is a STATIC FACTORY, and the generator emits none of those. Same reason
// `dbRow::create` and `dbFill::create` are hand-written here.
//
// `inst` may be empty for a blockage not tied to an instance; a non-empty name that does not
// resolve is an error rather than a silently unassociated blockage.
void blockage_create(const OdbDb& db, int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                     rust::Str inst, bool soft);
std::size_t num_blockages(const OdbDb& db);
// Destroy the blockage at `idx` in the block's blockage set.
//
// ⛔ NOT TRANSACTIONAL. The ECO journal rolls back the NETLIST, not the GEOMETRY: a blockage
// created inside beginEco/undoEco SURVIVES the rollback, and so do fills, rows, obstructions and
// special wires. Measured rather than assumed -- see tests/transactional.rs, which performs each
// edit inside an ECO, undoes it, and asserts whether it came back.
//
// So an engine that writes geometry and wants transaction semantics has to undo it itself, which
// is what this exists for.
//
// Indices shift as blockages are destroyed, so a caller removing several must work backwards.
void blockage_destroy(const OdbDb& db, std::size_t idx);

// Create a fill rectangle. `mask` 0 means "no mask" (single-mask layers).
void fill_create(const OdbDb& db, bool needs_opc, uint32_t mask, rust::Str layer,
                 int32_t x1, int32_t y1, int32_t x2, int32_t y2);
std::size_t num_fills(const OdbDb& db);
std::size_t clear_fills(const OdbDb& db);   // returns the count removed
rust::Vec<int64_t> fill_records(const OdbDb& db);

// Layer enumeration + routing direction. `layer_get_*` accessors are generated and address a
// layer by name, but nothing enumerated them, and the DIRECTION (which decides how fill shapes
// are oriented and where line-end spacing applies) has no generated accessor at all.
std::size_t num_layers(const OdbDb& db);
rust::String nth_layer_name(const OdbDb& db, std::size_t i);
rust::String layer_direction(const OdbDb& db, rust::Str layer);   // HORIZONTAL/VERTICAL/NONE

// Every SPECIAL-wire box, vias decomposed onto the layers they occupy: 5 i64 each
// (layer_number, x_min, y_min, x_max, y_max).
//
// Special wires are the power grid — rails and straps — and they are a separate collection from
// routed signal wires. Density fill that misses them fills straight over the PDN.
rust::Vec<int64_t> swire_boxes(const OdbDb& db);
// The mask of each box swire_boxes returns, box for box (0 none): a wire's dbSBox layer mask; a
// via's boxes its bottom, cut or top layer mask by the layer the box is on. Hand-written.
rust::Vec<int32_t> swire_box_masks(const OdbDb& db);
// The net of each box swire_boxes returns, box for box. Hand-written.
rust::Vec<rust::String> swire_box_nets(const OdbDb& db);

// The WIRE (non-via) boxes of every SPECIAL net, 6 i64 each: (layer_number, x_min, y_min, x_max,
// y_max, wire_shape_type) — the last is `dbWireShapeType::Value`, named by `wire_shape_type_name`.
//
// Not `swire_boxes`: that one serves density fill, so it decomposes vias onto their layers, keeps
// every shape type and does not ask whether the net is special. Detailed placement's
// `Grid::markBlocked` asks all three the other way — `net->isSpecial()`, `!sbox->isVia()`, and
// `DRCFILL` skipped — and a caller cannot recover that selection from the fill-oriented list.
rust::Vec<int64_t> special_wire_boxes(const OdbDb& db);
rust::Vec<int64_t> special_sbox_records(const OdbDb& db);
rust::Vec<rust::String> special_sbox_record_nets(const OdbDb& db);
// Every placed instance's master pin and obstruction boxes on a layer, placed: (layer number,
// x0, y0, x1, y1, layer mask, is_obstruction) per record; and, record for record, the net of the
// instance terminal a pin box belongs to ("" for an obstruction or an unconnected pin).
rust::Vec<int64_t> inst_master_box_records(const OdbDb& db);
// Set each macro box's mask from the LEF's `RECT MASK n` (which upstream's reader drops), for
// masters already in the db: {boxes set, statements with no unset box to match}. Every LEF read
// through this library does it already; this is for a db read from .odb written elsewhere.
rust::Vec<uint64_t> lef_apply_macro_masks(const OdbDb& db, rust::Str lef_path);
rust::Vec<rust::String> inst_master_box_nets(const OdbDb& db);
void sbox_set_layer_mask(const OdbDb& db, rust::Str net, std::size_t swire_idx, std::size_t sbox_idx, uint32_t mask);
rust::Vec<int64_t> special_via_records(const OdbDb& db);
rust::Vec<rust::String> special_via_record_nets(const OdbDb& db);
void sbox_set_via_masks(const OdbDb& db, rust::Str net, std::size_t swire_idx, std::size_t sbox_idx, uint32_t bottom, uint32_t cut, uint32_t top);
rust::String wire_shape_type_name(int32_t value);   // e.g. "STRIPE", "DRCFILL"
// Every marker of a top-level marker category and its subcategories (getAllMarkers order); see shim.cc.
rust::Vec<int64_t> marker_category_all_records(const OdbDb& db, rust::Str name);
rust::Vec<rust::String> marker_category_all_layers(const OdbDb& db, rust::Str name);
rust::Vec<rust::String> marker_category_all_source_nets(const OdbDb& db, rust::Str name);

// Routing track coordinates for a layer — the positions pins and wires may legally sit on.
//
// These are the foundation of pin placement: every legal pin slot is a track. `getGridX` fills a
// std::vector by reference, which the schema generator cannot express, so nothing reached them.
// An empty result means the layer has no track grid, which is an answer, not an error.
rust::Vec<int32_t> track_grid_x(const OdbDb& db, rust::Str layer);
rust::Vec<int32_t> track_grid_y(const OdbDb& db, rust::Str layer);

// Track PATTERNS for a layer: 3 i32 each (origin, line_count, step), one triple per pattern.
//
// The expanded coordinates above answer "where are the tracks"; pin placement needs the pattern
// itself, because its slot arithmetic indexes tracks by number from the pattern's origin and a
// layer may carry several patterns with different pitches. `getGridPatternX` returns its three
// values through out-parameters, so the schema generator cannot express it.
rust::Vec<int32_t> track_patterns_x(const OdbDb& db, rust::Str layer);
rust::Vec<int32_t> track_patterns_y(const OdbDb& db, rust::Str layer);
// The DEF track mask of each pattern, in the order track_patterns_x/_y give them: two ints per
// pattern, the first track's mask (0: none) and SAMEMASK (0/1). Hand-written.
rust::Vec<int32_t> track_pattern_masks_x(const OdbDb& db, rust::Str layer);
rust::Vec<int32_t> track_pattern_masks_y(const OdbDb& db, rust::Str layer);

// A block port's CONSTRAINT REGION: 4 i32 (x0, y0, x1, y1), or empty when the port has none.
//
// This is how `set_io_pin_constraint -region` reaches an engine: the constraint is stored on the
// port in the database, not passed as a command argument, so it survives a write/read cycle and
// has to be read back rather than re-supplied.
//
// A **degenerate** rectangle — zero width or zero height — is an interval on one die edge, which
// is the common case. A rectangle with real area is a top-layer region instead. The distinction is
// the rectangle's own shape, so callers must check it rather than assume.
//
// `getConstraintRegion` returns `std::optional<Rect>`, which the schema generator has no shape for.
rust::Vec<int32_t> bterm_constraint_region(const OdbDb& db, rust::Str bterm);

// PIN GROUPS declared on the block: `set_io_pin_constraint -group` records a set of ports that
// must be placed on ADJACENT slots, optionally in the order given.
//
// Three accessors rather than one, because a group is a list of names plus a flag and
// `getBTermGroups()` returns a `std::vector` of a struct holding both — a shape the schema
// generator has nothing to say about.
std::size_t num_bterm_groups(const OdbDb& db);
rust::Vec<rust::String> nth_bterm_group(const OdbDb& db, std::size_t i);
bool nth_bterm_group_ordered(const OdbDb& db, std::size_t i);

// Regions where NO pin may be placed: `exclude_io_pin_region -region edge:lo-hi`, stored on the
// block. Four i32 per rectangle (x0, y0, x1, y1); a degenerate rectangle is an interval on an edge,
// exactly as a constraint region is.
//
// `getBlockedRegionsForPins()` returns `const std::vector<Rect>&` — a by-reference container, so
// the schema generator leaves it unimplemented.
rust::Vec<int32_t> blocked_regions_for_pins(const OdbDb& db);

// Every metal shape of every port whose placement is already FIXED: 5 i64 each
// (layer number, x0, y0, x1, y1).
//
// A fixed port is not ours to move, and the slots its metal covers are not ours to use either —
// `place_pin` puts a port at an explicit location, and a later pin landing on the same slot would
// short to it. Resolve layer numbers with `layer_name_by_number`.
rust::Vec<int64_t> fixed_bterm_shapes(const OdbDb& db);

// The TOP-LAYER pin grid, if the design defines one (`define_pin_shape_pattern`).
//
// Nine i32: x_step, y_step, pin_width, pin_height, keepout, then the region's enclosing rectangle
// (x0, y0, x1, y1). Empty when no grid is defined. The grid's layer is a separate accessor because
// it is a name, not a number.
//
// Pins on this grid are placed on a 2-D lattice INSIDE the die rather than on its boundary, so the
// grid is the whole geometry of that placement surface.
//
// `getBTermTopLayerGrid()` returns `std::optional<dbBTermTopLayerGrid>`, and its `region` is a
// Polygon — neither is a shape the schema generator can express.
rust::Vec<int32_t> bterm_top_layer_grid(const OdbDb& db);
rust::String bterm_top_layer_grid_layer(const OdbDb& db);
// Whether that region is a plain rectangle. A non-rectangular grid region is not handled by the
// reference either, so a caller must check rather than assume the enclosing rectangle is the truth.
bool bterm_top_layer_grid_is_rect(const OdbDb& db);

// The die outline as a POLYGON: x, y pairs, closed (the last point repeats the first).
//
// A rectangular die reports five points; anything more is a genuinely rectilinear outline, and the
// count is how the reference decides which placement path to take. Empty when the block has none.
//
// `getDieAreaPolygon()` returns a `Polygon` by value — not a shape the schema generator can express.
rust::Vec<int32_t> die_area_polygon(const OdbDb& db);

// A MASTER's own shapes, in master coordinates: 5 i32 each (layer number, x0, y0, x1, y1).
//
// Master coordinates, not placed ones, because a placer needs them for a cell it has not put
// anywhere yet — the whole point is to ask "would it fit there".
//
// Two collections, because the reference treats them differently: an obstruction on an
// OVERLAP-type layer defines the cell's true outline, while pin shapes take part in the per-layer
// clearance check and carry a net.
rust::Vec<int32_t> master_obstruction_boxes(const OdbDb& db, rust::Str master);
rust::Vec<int32_t> master_obstruction_rules(const OdbDb& db, rust::Str master);
rust::Vec<int32_t> master_pin_boxes(const OdbDb& db, rust::Str master);

// Pin rectangles of ONE terminal of a master, 5 i32 each (layer_number, x_min, y_min, x_max,
// y_max), in MASTER coordinates.
// `master_pin_boxes` merges every terminal's shapes together, which loses the question "do these
// two cells touch on the SAME pin" -- connection by abutment is exactly that question.
// Each terminal of a master as "name\tSIGTYPE" (POWER/GROUND/SIGNAL/…). Empty if not found.
rust::Vec<rust::String> master_mterms(const OdbDb& db, rust::Str master);
rust::Vec<int32_t> mterm_pin_boxes(const OdbDb& db, rust::Str master, rust::Str term);
rust::Vec<int32_t> mterm_pin_boxes_excluding_polygons(const OdbDb& db, rust::Str master,
                                                      rust::Str term);
rust::Vec<int32_t> iterm_pin_polygons(const OdbDb& db, rust::Str iterm);
void net_new_swire(const OdbDb& db, rust::Str net, bool fixed);
// Block-level bool properties (grt stamps kUseCugrProperty here). ⚠️ Tri-state: -1 = ABSENT,
// 0/1 = present and false/true -- absent and false are different facts.
int32_t block_bool_property(const OdbDb& db, rust::Str name);
rust::Vec<double> block_double_property(const OdbDb& db, rust::Str name);
// Block-level string and int properties (`set_global_sizing_config` stores gs_presize_mode and
// gs_max_iterations so): empty when absent.
rust::Vec<rust::String> block_string_property(const OdbDb& db, rust::Str name);
rust::Vec<int32_t> block_int_property(const OdbDb& db, rust::Str name);
bool db_has_hierarchy(const OdbDb& db);
rust::String make_new_inst_name_beside(const OdbDb& db, rust::Str owner, rust::Str base, rust::Str uniquify);
rust::String make_new_net_name_beside(const OdbDb& db, rust::Str owner, rust::Str base, rust::Str uniquify);
void create_inst_beside(const OdbDb& db, rust::Str master, rust::Str name, rust::Str owner);
bool connect_mod_net_of(const OdbDb& db, rust::Str inst, rust::Str pin, rust::Str from_inst, rust::Str from_pin);
rust::Vec<rust::String> buffer_to_inverters(const OdbDb& db, rust::Str inst, rust::Str in_pin, rust::Str out_pin,
                                            rust::Str inv_master, rust::Str inv_in, rust::Str inv_out);
bool destroy_pin_mod_net(const OdbDb& db, rust::Str inst, rust::Str pin);
bool same_owning_module(const OdbDb& db, rust::Str a, rust::Str b);
void hierarchical_connect(const OdbDb& db, rust::Str src_inst, rust::Str src_pin, rust::Str dst_inst, rust::Str dst_pin, rust::Str connection);
rust::Vec<rust::String> dump_hierarchy(const OdbDb& db);
// Hierarchy kept by the Verilog link (Verilog2db::makeDbModule / makeChildInsts); "" = top module.
void module_create(const OdbDb& db, rust::Str name);
void mod_inst_create(const OdbDb& db, rust::Str parent, rust::Str module, rust::Str name);
void create_inst_in_module(const OdbDb& db, rust::Str master, rust::Str name, rust::Str module);
void module_unreverse_lists(const OdbDb& db, rust::Str module);
// Property creation on "block" / "inst" / "module" owners (module instances by parent + local name).
void create_string_property(const OdbDb& db, rust::Str kind, rust::Str owner, rust::Str name, rust::Str value);
void create_int_property(const OdbDb& db, rust::Str kind, rust::Str owner, rust::Str name, int32_t value);
void create_mod_inst_string_property(const OdbDb& db, rust::Str parent, rust::Str name, rust::Str key, rust::Str value);
rust::Vec<rust::String> dump_modules(const OdbDb& db, bool ports, bool nets);
// Module nets (Verilog2db::constructModNet, -hier).
bool mod_net_find_or_create(const OdbDb& db, rust::Str module, rust::Str name);
void mod_net_connect(const OdbDb& db, rust::Str module, rust::Str net, rust::Str kind, rust::Str a, rust::Str b);
// Module ports / module-instance pins (Verilog2db::makeModBTerms / makeModITerms, -hier).
void mod_bterm_create(const OdbDb& db, rust::Str module, rust::Str name, rust::Str io);
void bus_port_create(const OdbDb& db, rust::Str module, rust::Str root, int32_t from, int32_t to);
void bus_port_set_member(const OdbDb& db, rust::Str module, rust::Str root, rust::Str member, bool last);
void module_reverse_mod_bterms(const OdbDb& db, rust::Str module);
void mod_iterm_create(const OdbDb& db, rust::Str parent, rust::Str modinst, rust::Str name);
void block_set_double_property(const OdbDb& db, rust::Str name, double value);
void block_set_bool_property(const OdbDb& db, rust::Str name, bool value);  // set-or-create
int32_t iterm_bool_property(const OdbDb& db, rust::Str iterm, rust::Str name);
int32_t mterm_bool_property(const OdbDb& db, rust::Str master, rust::Str term, rust::Str name);
rust::Vec<int32_t> polygon_bloat(rust::Slice<const int32_t> pts, int32_t margin);
rust::Vec<int32_t> cts_merge_blockages(const OdbDb& db, int32_t bloat_w, int32_t bloat_h);
rust::Vec<int32_t> rdl_preprocess(rust::Slice<const int32_t> source_rects,
                                  rust::Slice<const int32_t> dest_rects,
                                  int32_t min_dist);

// Pin rectangles of ONE MPin of one terminal, 5 i32 each, in MASTER coordinates.
//
// 🔑 `mterm_pin_boxes` flattens every MPin of the terminal together, which loses the grouping —
// and a rule that asks "which layer does THIS pin sit on" needs the group, because the answer is
// taken from the pin's FIRST box, not from the box being examined. A terminal with two MPins on
// different layers gives a different answer once flattened, silently.
rust::Vec<int32_t> mpin_boxes(const OdbDb& db, rust::Str master, rust::Str term, std::size_t idx);

// The instance's halo rectangle as (x_min, y_min, x_max, y_max, is_soft), or empty if it has none.
// ⚠️ The four values are DISTANCES per side, not a rectangle in the instance's coordinates.
rust::Vec<std::int64_t> inst_halo(const OdbDb& db, rust::Str inst);

// Delete a net. Its terminals are left disconnected.
void net_destroy(const OdbDb& db, rust::Str net);

// Append a special-wire box to a net, creating the wire container if the net has none.
// The container has no name, so finding-or-creating it and adding the box has to be one call.
// Special-wire box carrying an explicit SHAPE annotation ("FOLLOWPIN", "STRIPE", "RING", ...).
// The untyped `swire_add_box` below writes IOWIRE, which is what a wire with no particular role
// is; a power grid's wires all have one, and a DEF comparison sees the difference.
// LEF 5.5 SPACINGTABLE PARALLELRUNLENGTH lookup: the spacing required of a wire of this width
// running alongside something for this length. `pdn` bloats a shape by this to work out what it
// must be kept clear of. Returns 0 where the layer declares no such table.
// Create a generated via (LEF VIARULE GENERATE) with explicit cut geometry, or leave an existing
// one of that name alone. `rule` names the generate rule; an empty string leaves it unset.
// ⚠️ Cut SPACING here is edge-to-edge, which is what the database stores — not the centre-to-centre
// pitch a generator works in.
// The cut rectangle a VIARULE GENERATE declares for one of its layers, as {x0,y0,x1,y1}; empty
// where the rule declares none. ⚠️ `getRect` returns through a `Rect&` out-parameter, which the
// binding generator handles for scalars only — the same shape of gap as every other hand-written
// accessor here.
rust::Vec<int32_t> techvialayerrule_rect(const OdbDb& db, std::size_t gen_idx, std::size_t layer_idx);

void via_create_generated(const OdbDb& db, rust::Str name, rust::Str rule,
                          rust::Str bottom, rust::Str cut, rust::Str top,
                          int32_t cut_w, int32_t cut_h,
                          int32_t spacing_x, int32_t spacing_y,
                          int32_t bot_enc_x, int32_t bot_enc_y,
                          int32_t top_enc_x, int32_t top_enc_y,
                          int32_t rows, int32_t cols,
                          int32_t origin_x, int32_t origin_y);

// Place an existing via on a net's special wire at a point. A via is placed by its CENTRE, unlike
// a box, which is given its corners.
void swire_add_via(const OdbDb& db, rust::Str net, bool fixed, rust::Str via,
                   int32_t x, int32_t y, rust::Str shape);

int32_t layer_get_spacing_for(const OdbDb& db, rust::Str layer, int32_t width, int32_t length);
int32_t layer_find_v55_spacing(const OdbDb& db, rust::Str layer, int32_t width, int32_t prl);
int32_t layer_find_tw_spacing(const OdbDb& db, rust::Str layer, int32_t width1, int32_t width2, int32_t prl);
int64_t layer_min_area(const OdbDb& db, rust::Str layer);
rust::Vec<int32_t> tech_via_boxes(const OdbDb& db, rust::Str via);
rust::Vec<int32_t> bpin_layer_boxes(const OdbDb& db, rust::Str bterm, std::size_t pin);
// The DEF mask of each box bpin_layer_boxes returns, box for box (dbBox::getLayerMask, 0 none).
rust::Vec<int32_t> bpin_layer_box_masks(const OdbDb& db, rust::Str bterm, std::size_t pin);
rust::Vec<int32_t> region_boundaries(const OdbDb& db, rust::Str region);
rust::Vec<int64_t> net_swire_shapes(const OdbDb& db, rust::Str net);
rust::Vec<int64_t> net_swire_obstacles(const OdbDb& db, rust::Str net);
rust::String tech_via_layer(const OdbDb& db, rust::Str via, rust::Str which);
int64_t layer_get_area(const OdbDb& db, rust::Str layer);
rust::Vec<uint32_t> layer_v55_spacing_table(const OdbDb& db, rust::Str layer);
rust::Vec<int32_t> layer_two_widths_spacing_table(const OdbDb& db, rust::Str layer);
rust::String net_first_driver_term(const OdbDb& db, rust::Str net);
rust::Vec<int64_t> net_swire_expanded_boxes(const OdbDb& db, rust::Str net);
std::size_t num_v54_spacing_rules(const OdbDb& h, rust::Str layer);
// A LEF 5.4 spacing rule's END-OF-LINE clause (`dbTechLayerSpacingRule::getEol`): empty when it
// has none, else width, within, has-parallel-edge (0/1), parallel space, parallel within,
// two-edges (0/1). Hand-written.
rust::Vec<int32_t> v54_spacing_rule_eol(const OdbDb& db, rust::Str layer, std::size_t idx);
uint32_t v54_spacing_rule_adjacent_cuts(const OdbDb& h, rust::Str layer, std::size_t idx);
int32_t v54_spacing_rule_adjacent_spacing(const OdbDb& h, rust::Str layer, std::size_t idx);
bool v54_spacing_rule_adjacent_except_same_pgnet(const OdbDb& h, rust::Str layer, std::size_t idx);
bool net_has_wire(const OdbDb& h, rust::Str net);
bool techvia_has_string_property(const OdbDb& h, rust::Str via, rust::Str name);
uint32_t v54_spacing_rule_spacing(const OdbDb& h, rust::Str layer, std::size_t idx);
rust::Vec<uint32_t> v54_spacing_rule_range(const OdbDb& h, rust::Str layer, std::size_t idx);
std::size_t num_array_spacing_rules(const OdbDb& db, rust::Str layer);
rust::String array_spacing_rule_cut_class(const OdbDb& db, rust::Str layer, std::size_t idx);
bool array_spacing_rule_is_parallel_overlap(const OdbDb& db, rust::Str layer, std::size_t idx);
bool array_spacing_rule_is_long_array(const OdbDb& db, rust::Str layer, std::size_t idx);
int32_t array_spacing_rule_array_width(const OdbDb& db, rust::Str layer, std::size_t idx);
int32_t array_spacing_rule_cut_spacing(const OdbDb& db, rust::Str layer, std::size_t idx);
rust::Vec<int32_t> array_spacing_rule_cuts_spacing(const OdbDb& db, rust::Str layer, std::size_t idx);
std::size_t num_cut_spacing_table_rules(const OdbDb& db, rust::Str layer);
int32_t cut_spacing_table_max_spacing(const OdbDb& db, rust::Str layer, std::size_t idx, rust::Str cls);
int32_t cut_spacing_table_spacing(const OdbDb& db, rust::Str layer, std::size_t idx, rust::Str cls, bool side1, bool side2);
bool cut_spacing_table_is_center_and_edge(const OdbDb& db, rust::Str layer, std::size_t idx, rust::Str cls);
bool cut_spacing_table_is_center_to_center(const OdbDb& db, rust::Str layer, std::size_t idx, rust::Str cls);
void swire_add_box_shaped(const OdbDb& db, rust::Str net, bool fixed, rust::Str layer,
                          int32_t x1, int32_t y1, int32_t x2, int32_t y2, rust::Str shape);
// A DIAGONAL (octilinear) special wire — a 45-degree RDL route segment.
//
// ⛔ **A different `dbSBox::create` overload, not a rectangle.** The reference passes the segment's
// two RAW ENDPOINTS plus `dbSBox::OCTILINEAR` and the wire width; the bounding box it computes for
// the axis-aligned case is deliberately discarded on this branch, and no end-point correction is
// applied. See `RDLRouter::writeToDb`.
//
// ⚠️ Without this the caller has no way to express a diagonal at all, and dropping the piece
// leaves the straight wires either side of it not meeting — a disconnected net rather than a
// slightly shorter one.
void swire_add_box_octilinear(const OdbDb& db, rust::Str net, bool fixed, rust::Str layer,
                              int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                              int32_t width, rust::Str shape);
void swire_add_box(const OdbDb& db, rust::Str net, bool fixed, rust::Str layer,
                   int32_t x1, int32_t y1, int32_t x2, int32_t y2);

// Remove a net's ROUTED special wires, keeping any marked FIXED.
// Re-running a router should replace its own previous result and leave alone anything a person
// pinned in place.
std::size_t swire_clear_routed(const OdbDb& db, rust::Str net);

// The database's own object identifier for a terminal.
// Ordering rules in the reference tools break ties with it, and it reflects creation order, so it
// cannot be reconstructed from geometry or names.
uint32_t iterm_get_id(const OdbDb& db, rust::Str inst, rust::Str pin);
// A block terminal's database id (`dbBTerm::getId`) -- the timer orders pins by it (`PinIdLess`).
uint32_t bterm_get_id(const OdbDb& db, rust::Str bterm);

// The same, for an instance. Maps keyed by instance iterate in this order.
uint32_t inst_get_id(const OdbDb& db, rust::Str inst);
uint32_t net_get_id(const OdbDb& db, rust::Str net);
rust::Vec<std::int64_t> net_iterm_places(const OdbDb& db, rust::Str net);
// Every net's database id, in the block's net order (`getNets()`, as the block's net names list).
rust::Vec<uint32_t> block_net_ids(const OdbDb& db);
// Per instance named, in the order given: flags (1 = do-not-touch, 2 = fixed, 4 = no such
// instance), the number of terminals, then each terminal's id in its master's pin order
// (`dbMaster::getMTerms`). One lookup by name per instance, not one per terminal.
rust::Vec<uint32_t> insts_iterm_ids(const OdbDb& db, rust::Slice<const rust::String> insts);

// Create a block terminal on a net. Named separately from the net because they usually differ.
void bterm_create(const OdbDb& db, rust::Str net, rust::Str name);
// `dbNet::insertBufferBeforeLoads`, odb's own: a buffer of `master` placed before the given loads
// (instance pins `iterm_insts[k]/iterm_pins[k]` and ports `bterms`), named by odb's uniquifier from
// `buf_base` / `net_base` (empty: odb's default "net"), at (x, y) when `has_loc`. `net` empty:
// the net of the FIRST load in odb's set order (Resizer::insertBufferBeforeLoads(nullptr, …)).
// `uniquify`: ALWAYS, ALWAYS_WITH_UNDERSCORE, IF_NEEDED, IF_NEEDED_WITH_UNDERSCORE. Returns the
// new instance's name.
rust::String insert_buffer_before_loads(const OdbDb& db, rust::Str net,
                                        rust::Slice<const rust::String> iterm_insts,
                                        rust::Slice<const rust::String> iterm_pins,
                                        rust::Slice<const rust::String> bterms, rust::Str master,
                                        bool has_loc, int32_t x, int32_t y, rust::Str buf_base,
                                        rust::Str net_base, rust::Str uniquify,
                                        bool loads_on_diff_nets);

// `dbNet::insertBufferAfterDriver` / `dbNet::insertBufferBeforeLoad`, odb's own: a buffer of
// `master` on the net of one terminal — the instance pin `inst`/`pin`, or (inst empty) the port
// `pin` — after it as the net's driver, or before it as one load. Named as for
// insert_buffer_before_loads (`net_base` empty: odb's default "net"); at (x, y) when `has_loc`,
// else where odb puts it (at the terminal). Returns the new instance's name.
rust::String insert_buffer_after_driver(const OdbDb& db, rust::Str inst, rust::Str pin,
                                        rust::Str master, bool has_loc, int32_t x, int32_t y,
                                        rust::Str buf_base, rust::Str net_base,
                                        rust::Str uniquify);
rust::String insert_buffer_before_load(const OdbDb& db, rust::Str inst, rust::Str pin,
                                       rust::Str master, bool has_loc, int32_t x, int32_t y,
                                       rust::Str buf_base, rust::Str net_base,
                                       rust::Str uniquify);

// `Network::visitConnectedPins(pin)` from an instance pin, as dbNetwork answers it: the pin's
// module net (when it has one) walked through the hierarchy — iterms, bterms, moditerms, then down
// and up — else its flat net's iterms then bterms. Each pin tagged "I:inst/pin", "B:port" or
// "M:modinst/pin" (a hierarchical pin), in visit order.
rust::Vec<rust::String> visit_connected_pins(const OdbDb& db, rust::Str inst, rust::Str pin);

// The database half of a buffer removal (the resizer's `removeBuffer` after its checks): buffer
// `inst`'s input pin `in_pin` and output pin `out_pin` are disconnected, one of the two nets
// survives and takes the other's terminals (`dbNet::mergeNet`, odb's own, so the terminals keep
// odb's reconnection order), the instance is destroyed, and the survivor is renamed to the
// shallower net's name when it sits deeper in the hierarchy. The INPUT net survives unless the
// removal makes no feedthrough, the input net has no port and the output net has one. Module
// nets are merged alongside. With no net on the output pin, only the instance goes. Returns the
// survivor's name after the rename (empty when only the instance was destroyed).
rust::String remove_buffer(const OdbDb& db, rust::Str inst, rust::Str in_pin, rust::Str out_pin);
// Resizer::eliminateDeadLogic on the flat db; returns {instances removed, nets removed}.
rust::Vec<int64_t> eliminate_dead_logic(const OdbDb& db, bool clean_nets);

// odb's own name uniquifiers at the top scope (`dbBlock::makeNewInstName(nullptr, …)` /
// `makeNewNetName(nullptr, …)`): the block's instance / net counter advances as odb advances it, so
// names follow every earlier insertion. `uniquify` as for insert_buffer_before_loads.
rust::String make_new_inst_name(const OdbDb& db, rust::Str base, rust::Str uniquify);
rust::String make_new_net_name(const OdbDb& db, rust::Str base, rust::Str uniquify);

// `dbNet::canMergeNet`, odb's own: neither net is dont_touch, and no instance on `removed` is.
bool net_can_merge(const OdbDb& db, rust::Str survivor, rust::Str removed);

// The database half of the resizer's pin swap (`Resizer::swapPins`): instance `inst`'s pins
// `pin1` and `pin2` trade nets — pin1 disconnected and connected to pin2's flat net then module
// net, then pin2 to pin1's — in that order, which decides each net's terminal order. Returns false
// (nothing done) when either pin has no flat net.
bool swap_pins(const OdbDb& db, rust::Str inst, rust::Str pin1, rust::Str pin2);

// Add a pin shape to a block terminal, returning the new pin's index.
// Creating the pin and its box has to be one call: a dbBPin has no name, so there is no way to
// address the pin between the two steps. The index this returns is what the generated
// `bpin_*` accessors take.
std::size_t bterm_create_pin(const OdbDb& db, rust::Str bterm, rust::Str layer,
                             int32_t x1, int32_t y1, int32_t x2, int32_t y2);

// Remove a terminal's generator-owned pin geometry, keeping anything placed FIXED, and add one
// rectangle to it. Together these are how a power grid republishes a supply terminal.
void bterm_destroy(const OdbDb& db, rust::Str bterm);
std::size_t bterm_clear_unfixed_bpins(const OdbDb& db, rust::Str bterm);
bool bterm_add_pin_box(const OdbDb& db, rust::Str bterm, rust::Str layer,
                       int32_t x1, int32_t y1, int32_t x2, int32_t y2);

// A routing layer's TYPE (`ROUTING`, `CUT`, `OVERLAP`, …). The type is what marks an obstruction as
// an outline rather than metal, and it is not the layer's name.
rust::String layer_get_type(const OdbDb& db, rust::Str layer);

// ── LEF58 WIDTHTABLE ───────────────────────────────────────────────────────
// The widths a routing layer allows a wire on it to take, raw: the rule count, whether a rule is
// stated WRONGDIRECTION, and the table itself.
std::size_t num_width_table_rules(const OdbDb& db, rust::Str layer);
bool width_table_rule_is_wrong_direction(const OdbDb& db, rust::Str layer, std::size_t idx);
rust::Vec<int32_t> width_table_rule_widths(const OdbDb& db, rust::Str layer, std::size_t idx);

// Non-default rules, as `create_ndr` (odb.tcl) builds them and `computeTrackConsumption` (grt)
// reads them. Hand-written: `dbTechNonDefaultRule::create` and `dbTechLayerRule::create` are static
// factories, and `getLayerRules` fills a vector of objects the generator has no shape for.
//   ndr_create             `dbTechNonDefaultRule::create(block, name)`; false when one of that
//                          name already exists (ODB-1005), as the factory's NULL says.
//   ndr_layer_rule_set     `getLayerRule(layer)`, created when absent, then `setWidth` (what=0) or
//                          `setSpacing` (what=1). False when the rule or layer is unknown.
//   ndr_layer_rule_layers  one layer name per `getLayerRules` entry, in its order
//   ndr_layer_rule_params  2 per entry: width, spacing
//   ndr_add_use_via        `addUseVia(tech via)` (create_ndr -via, in order). False when the rule
//                          or the technology via is unknown.
//   ndr_use_vias           `getUseVias`: the via names, in order
//   ndr_use_via_rules      `getUseViaRules`: the via generate rule names, in order
//   ndr_layer_rule_wire_exts  one `getWireExtension` per `getLayerRules` entry
bool ndr_create(const OdbDb& db, rust::Str name);
bool ndr_layer_rule_set(const OdbDb& db, rust::Str ndr, rust::Str layer, int32_t what, int32_t value);
rust::Vec<rust::String> ndr_layer_rule_layers(const OdbDb& db, rust::Str ndr);
rust::Vec<int32_t> ndr_layer_rule_params(const OdbDb& db, rust::Str ndr);
bool ndr_add_use_via(const OdbDb& db, rust::Str ndr, rust::Str via);
rust::Vec<rust::String> ndr_use_vias(const OdbDb& db, rust::Str ndr);
rust::Vec<rust::String> ndr_use_via_rules(const OdbDb& db, rust::Str ndr);
rust::Vec<int32_t> ndr_layer_rule_wire_exts(const OdbDb& db, rust::Str ndr);

// How many access points the block's terminals carry: every instance terminal's preferred access
// points (`dbITerm::getPrefAccessPoints`) plus every block pin's (`dbBPin::getAccessPoints`). grt
// reads pin positions from them when present (`findPinAccessPointPositions`), and the antenna
// checker binds guides to them; an engine that does not model them must know when they exist.
// Hand-written: `dbAccessPoint` has no generated shape.
std::size_t block_access_point_count(const OdbDb& db);
rust::Vec<int32_t> iterm_pref_access_points(const OdbDb& db, rust::Str inst, rust::Str pin);
rust::Vec<int32_t> iterm_access_points(const OdbDb& db, rust::Str inst, rust::Str pin);
std::size_t iterm_access_point_count(const OdbDb& db, rust::Str inst, rust::Str pin);
rust::Vec<int32_t> bpin_access_points(const OdbDb& db, rust::Str bterm, std::size_t pin);
// A net's global-route guides, in stored order (`dbNet::getGuides`): each as
// "layer,via_layer,xl,yl,xh,yh,congested". Hand-written.
rust::Vec<rust::String> net_guides(const OdbDb& db, rust::Str net);
// A net's routed wire as the wire DECODER walks it, one record per op: first `T|<wire type>` (read
// after the first op, as the decoder reports it), then `<opcode>|fields` with opcodes numbered as
// the decoder's (0 path, 1 junction, 2 short, 3 virtual wire: `|layer`; 4 point `|x|y`; 5 point with
// extension `|x|y|ext`; 6 block via, 7 tech via: `|name|bottom layer|top layer`; 8 rect
// `|l|b|r|t`; 9 iterm, 10 bterm, 11 rule), ending `12`. Empty for a net without a wire.
rust::Vec<rust::String> net_wire_decode(const OdbDb& db, rust::Str net);
// The mask-colour state at each record of `net_wire_decode`, two ints per record, the same records
// in the same order (the `T|` header included, as 0 0): the metal colour (1..3, 0 none) and the
// via colour packed as bottom << 4 | cut << 2 | top (0 none) -- what dbWireDecoder::getColor and
// getViaColor answer at that op. The state is the decoder's: a colour holds until the stream sets
// another, and the encoder clears the metal colour after every via it adds. Hand-written.
rust::Vec<int32_t> net_wire_decode_masks(const OdbDb& db, rust::Str net);
// The mask of each box `net_wire_boxes` returns, one int per box in the same order (0 none): a
// wire segment or patch takes the metal colour in force at its op; a via's boxes take its via
// colour, the bottom, cut or top digit by the layer the box is on. Hand-written.
rust::Vec<int32_t> net_wire_box_masks(const OdbDb& db, rust::Str net);
// A layer's LEF58_TYPE ("NWELL", "PWELL", "DIFFUSION", ...; "NONE" when it has none).
rust::String layer_lef58_type(const OdbDb& db, rust::Str layer);
// Which rule families a layer carries, as "family=count" for each present (see shim.cc).
rust::Vec<rust::String> layer_string_properties(const OdbDb& db, rust::Str layer);
rust::Vec<rust::String> layer_rule_census(const OdbDb& db, rust::Str layer);
// Writing access points — what a pin-access analysis stores (`io::Writer::updateDbAccessPoints`):
// per master pin and unique-class index, every access point (`dbAccessPoint::create(block, mpin,
// idx)`: point relative to the class, layer, accesses, low/high cost type, single-cut tech vias,
// path segments); per instance terminal pin its preferred point; per block pin its points.
// (`dbMaster::clearPinAccess` and `dbInst::setPinAccessIdx` are generated setters, `gen-write`.) `accesses` bits: N 1, S 2, E 4, W 8, U 16, D 32 (the order the
// writer sets them). `segs`: x0 y0 x1 y1 begin_trunc end_trunc per segment. Hand-written.
int32_t mpin_add_access_point(const OdbDb& db, rust::Str master, rust::Str term, std::size_t pin, uint32_t pin_access_idx,
                              int32_t x, int32_t y, rust::Str layer, uint8_t accesses, int32_t low_type, int32_t high_type,
                              rust::Slice<const rust::String> vias, rust::Slice<const int32_t> segs);
void iterm_set_access_point(const OdbDb& db, rust::Str inst, rust::Str term, std::size_t pin, uint32_t pin_access_idx, int32_t ap);
void bpin_add_access_point(const OdbDb& db, rust::Str bterm, std::size_t pin, int32_t x, int32_t y, rust::Str layer, uint8_t accesses,
                           int32_t low_type, int32_t high_type, rust::Slice<const rust::String> vias, rust::Slice<const int32_t> segs);
// A net's routing replaced by paths from a flat op stream (a fixed-length record per op):
//   0 layer ndr        a new ROUTED path on layer names[layer]; ndr 1: with the net's rule for it
//   1 x y              a point
//   2 x y ext          a point with its extension
//   3 via              the tech via names[via]
//   4 via              the block via names[via]
//   5 xl yl xh yh      a rectangle about the last point (a patch)
//   6 c                the mask colour (1..3) of the shapes that follow (dbWireEncoder::setColor)
//   7                  no mask colour for the shapes that follow (clearColor)
//   8 b c t            the via mask colours (0..3 each: bottom metal, cut, top metal) of the vias
//                      that follow (setViaColor)
//   9                  no via mask colour for the vias that follow (clearViaColor)
void net_write_wire(const OdbDb& db, rust::Str net, rust::Slice<const int32_t> ops, rust::Slice<const rust::String> names);
// A via the router made, as a default block via (none when it exists): boxes as records
// (0 layer1 / 1 cut / 2 layer2, xl, yl, xh, yh), created in the order given.
void block_create_via(const OdbDb& db, rust::Str name, rust::Str layer1, rust::Str cut, rust::Str layer2, rust::Slice<const int32_t> boxes);
// The block's gcell grid set to one uniform pattern per axis (origin, count, step): created
// when absent, kept when identical, refused when different (libodb cannot remove one).
void block_set_gcell_grid(const OdbDb& db, int32_t x0, int32_t nx, int32_t sx, int32_t y0, int32_t ny, int32_t sy);
rust::Vec<int64_t> layer_min_enclosed_areas(const OdbDb& db, rust::Str layer);  // MINENCLOSEDAREA rules without a width
rust::Vec<rust::String> mincutrule_cut_class_cuts(const OdbDb& db, rust::Str layer, std::size_t idx);  // LEF58_MINIMUMCUT per-class counts, "class\tcount"
void block_reset_gcell_grid(const OdbDb& db, int32_t x0, int32_t nx, int32_t sx, int32_t y0, int32_t ny, int32_t sy);  // resetGrid + one pattern per axis
// Power intent: the list and struct fields the generator does not reach. Unknown object: empty.
// A record is a fixed number of strings, in the database's own order:
//   pwr_switch_records  3 per record; `field` is output | input | control | on_state | ack | port_map
//                       (output/input: port, supply net, ""; control: port, net, "";
//                        on_state: state, input supply port, expression; ack: port, net, expression;
//                        port_map: model port, lib cell terminal, "" -- by model port, as the map keeps it)
//   level_shifter_records  `field` elements | exclude_elements: 1 per record; instances: 2 (inst, port)
// An unknown `field` throws.
rust::Vec<rust::String> pwr_domain_elements(const OdbDb& db, rust::Str domain);
rust::String logic_port_direction(const OdbDb& db, rust::Str port);
rust::Vec<rust::String> pwr_switch_records(const OdbDb& db, rust::Str sw, rust::Str field);
rust::Vec<rust::String> level_shifter_records(const OdbDb& db, rust::Str ls, rust::Str field);
// Power intent: the creates and adders the generator does not emit (static factories and list
// appends), each ONE odb call addressed by name, so a UPF reader makes the same calls in the same
// order as the reference's. The field setters (`pwr_domain_set_voltage`, `isolation_set_*`,
// `level_shifter_set_*`, `pwr_switch_set_lib_cell`, ...) are generated.
//   upf_find            does the object exist? `kind`: power_domain | logic_port | power_switch |
//                       isolation | level_shifter | master (any library, in the database's order)
//   *_create            false where odb returns nullptr (the name is taken; a level shifter's
//                       domain is missing), exactly the reference's failure test
//   pwr_switch_add_port_map  dbPowerSwitch::addPortMap(model port, switch port): the switch port
//                       is a terminal of the mapped cell; odb's own errors (no cell, ODB-0153; no
//                       such terminal, ODB-0154) throw
// Every other call throws when its object is missing: the caller has already looked it up.
bool upf_find(const OdbDb& db, rust::Str kind, rust::Str name);
bool pwr_domain_create(const OdbDb& db, rust::Str name);
void pwr_domain_add_element(const OdbDb& db, rust::Str domain, rust::Str element);
void pwr_domain_add_power_switch(const OdbDb& db, rust::Str domain, rust::Str sw);
void pwr_domain_add_isolation(const OdbDb& db, rust::Str domain, rust::Str iso);
void pwr_domain_set_area(const OdbDb& db, rust::Str domain, int32_t x1, int32_t y1, int32_t x2, int32_t y2);
bool logic_port_create(const OdbDb& db, rust::Str name, rust::Str direction);
bool pwr_switch_create(const OdbDb& db, rust::Str name);
void pwr_switch_add_in_supply_port(const OdbDb& db, rust::Str sw, rust::Str port, rust::Str net);
void pwr_switch_add_control_port(const OdbDb& db, rust::Str sw, rust::Str port, rust::Str net);
void pwr_switch_add_acknowledge_port(const OdbDb& db, rust::Str sw, rust::Str port, rust::Str net, rust::Str expr);
void pwr_switch_add_on_state(const OdbDb& db, rust::Str sw, rust::Str state, rust::Str port, rust::Str expr);
void pwr_switch_add_port_map(const OdbDb& db, rust::Str sw, rust::Str model_port, rust::Str switch_port);
bool isolation_create(const OdbDb& db, rust::Str name);
void isolation_add_isolation_cell(const OdbDb& db, rust::Str iso, rust::Str cell);
bool level_shifter_create(const OdbDb& db, rust::Str name, rust::Str domain);
void level_shifter_add_element(const OdbDb& db, rust::Str ls, rust::Str element);
void level_shifter_add_exclude_element(const OdbDb& db, rust::Str ls, rust::Str element);
void level_shifter_add_instance(const OdbDb& db, rust::Str ls, rust::Str inst, rust::Str port);
// Power intent evaluation (eval_upf, before cell insertion): the reads and writes it makes, each
// ONE odb call or one table in the database's own order.
//   pwr_domain_area          dbPowerDomain::getArea: x1 y1 x2 y2, or empty when the area is unset
//   region_create            dbRegion::create; false where odb returns nullptr (the name is taken)
//   region_set_type          setRegionType: INCLUSIVE | EXCLUSIVE | SUGGESTED (else throws)
//   region_add_boundary      dbBox::create(region, ...); false where odb returns nullptr
//   group_create_in_region   dbGroup::create(region, name); false where the group name is taken
//   group_set_type           setType: PHYSICAL_CLUSTER | VOLTAGE_DOMAIN | POWER_DOMAIN | VISUAL_DEBUG
//   group_add_inst           dbGroup::addInst (moves the inst out of any group it is in; prepends)
//   net_try_create           dbNet::create; false where odb returns nullptr (the name is taken)
//   bterm_try_create         dbBTerm::create on the named net; false where odb returns nullptr
//   module_children_paths    getChildren of `module` ("" = the top module), in its order: 2 per
//                            child (hierarchical name, master module name)
//   inst_module_paths        every block instance in getInsts order: 2 per instance (name, path):
//                            path "" when it has no module, "." for the top module, else the
//                            hierarchical name of its module's dbModInst
rust::Vec<int32_t> pwr_domain_area(const OdbDb& db, rust::Str domain);
bool region_create(const OdbDb& db, rust::Str name);
void region_set_type(const OdbDb& db, rust::Str region, rust::Str type);
bool region_add_boundary(const OdbDb& db, rust::Str region, int32_t x1, int32_t y1, int32_t x2, int32_t y2);
bool group_create_in_region(const OdbDb& db, rust::Str region, rust::Str name);
void group_set_type(const OdbDb& db, rust::Str group, rust::Str type);
void group_add_inst(const OdbDb& db, rust::Str group, rust::Str inst);
bool net_try_create(const OdbDb& db, rust::Str name);
bool bterm_try_create(const OdbDb& db, rust::Str net, rust::Str name);
rust::Vec<rust::String> module_children_paths(const OdbDb& db, rust::Str module);
rust::Vec<rust::String> inst_module_paths(const OdbDb& db);
// Power intent evaluation, cell insertion: the netlist as it reads and edits it.
//   inst_iterm_info        an instance's iterms in getITerms order: 3 per iterm (mterm name, io
//                          type as dbIoType::getString, net or "" when unconnected)
//   net_iterm_pairs        a net's iterms in getITerms order: 2 per iterm (instance, mterm)
//   pwr_domain_isolations / pwr_domain_level_shifters   the domain's own lists, in its order
//   isolation_cell_masters getIsolationCells: each cell name looked up as a master ("" when none)
//   masters_in_lib_order   every master of every library, getLibs then getMasters order
//   master_mterm_io        a master's mterms in order: 2 per mterm (name, io type)
//   master_area            dbMaster::getArea: width * height in DBU^2
//   inst_try_create        dbInst::create; false where odb returns nullptr
// upf_find also takes `inst` and `net`.
rust::Vec<rust::String> inst_iterm_info(const OdbDb& db, rust::Str inst);
rust::Vec<rust::String> net_iterm_pairs(const OdbDb& db, rust::Str net);
rust::Vec<rust::String> pwr_domain_isolations(const OdbDb& db, rust::Str domain);
rust::Vec<rust::String> pwr_domain_level_shifters(const OdbDb& db, rust::Str domain);
rust::Vec<rust::String> isolation_cell_masters(const OdbDb& db, rust::Str iso);
rust::Vec<rust::String> masters_in_lib_order(const OdbDb& db);
rust::Vec<rust::String> master_mterm_io(const OdbDb& db, rust::Str master);
int64_t master_area(const OdbDb& db, rust::Str master);
bool inst_try_create(const OdbDb& db, rust::Str master, rust::Str name);
rust::Vec<int64_t> psm_tech_layers(const OdbDb& db);
rust::Vec<double> psm_solve_inputs(const OdbDb& db, rust::Str net);
rust::Vec<int64_t> psm_net(const OdbDb& db, rust::Str net);
rust::Vec<rust::String> psm_net_names(const OdbDb& db, rust::Str net);
rust::Vec<int64_t> psm_net_45(const OdbDb& db, rust::Str net);
rust::Vec<int64_t> psm_short_inputs(const OdbDb& db, rust::Str net);
rust::Vec<rust::String> psm_short_names(const OdbDb& db, rust::Str net);
void psm_write_error_file(const OdbDb& db, rust::Str net, rust::Slice<const int64_t> v,
                          rust::Slice<const rust::String> names, rust::Str path);
rust::Vec<rust::String> dft_scan_replace(const OdbDb& db, rust::Slice<const rust::String> masters,
                                         rust::Slice<const int64_t> classes,
                                         rust::Slice<const rust::String> to_masters,
                                         rust::Slice<const rust::String> port_maps);
void dft_write_scan_chains(const OdbDb& db, rust::Slice<const rust::String> rows);

// ---- GDS (odb gdsin / gdsout) ----------------------------------------------------------------
// OpenDB's own GDS model (dbGDSLib / dbGDSStructure / dbGDS* elements) and its reader and writer,
// unchanged: gds_read is GDSReader::read_gds, gds_write is GDSWriter::write_gds, and
// gds_create_lib is createEmptyGDSLib. A library handle is an index into OdbDb::gds_libs.
//
// A structure's elements cross the boundary in one flat encoding, used both ways (gds_elements
// returns it, gds_add consumes it), in the writer's element order: boundaries, boxes, paths,
// srefs, arefs, texts. Per element, in `ints`:
//   0 boundary: layer datatype npts x y ...
//   1 box:      layer datatype x0 y0 x1 y1
//   2 path:     layer datatype pathtype width npts x y ...
//   3 sref:     x y                                     (+ reals flipX mag angle, + strs name)
//   4 aref:     x y lrx lry ulx uly rows columns        (+ reals flipX mag angle, + strs name)
//   5 text:     layer datatype x y vpres hpres          (+ reals flipX mag angle, + strs text)
// then nprops followed by each property's attribute number, its value in `strs`.
std::size_t gds_read(const OdbDb& db, rust::Str path);
void gds_write(const OdbDb& db, std::size_t lib, rust::Str path);
std::size_t gds_create_lib(const OdbDb& db, rust::Str name);
rust::String gds_lib_name(const OdbDb& db, std::size_t lib);
// (user units per database unit, database units in metres)
rust::Vec<double> gds_lib_units(const OdbDb& db, std::size_t lib);
void gds_lib_set_units(const OdbDb& db, std::size_t lib, double uu_per_dbu, double dbu_per_meter);
// getGDSStructures order.
rust::Vec<rust::String> gds_structure_names(const OdbDb& db, std::size_t lib);
void gds_structure_create(const OdbDb& db, std::size_t lib, rust::Str name);
void gds_structure_destroy(const OdbDb& db, std::size_t lib, rust::Str name);
rust::Vec<int64_t> gds_elements(const OdbDb& db, std::size_t lib, rust::Str structure,
                                rust::Vec<double>& reals, rust::Vec<rust::String>& strs);
// Create the encoded elements in `structure`, in order. An sref/aref names a structure that
// must already exist in the library.
void gds_add(const OdbDb& db, std::size_t lib, rust::Str structure, rust::Slice<const int64_t> ints,
             rust::Slice<const double> reals, rust::Slice<const rust::String> strs);
