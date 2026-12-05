// SPDX-License-Identifier: Apache-2.0
//! `vyges-opendb-lib` — low-level FFI to OpenROAD's OpenDB (`libodb`).
//!
//! Read + write-path surface over a standalone libodb (no tcl/swig/engines), proven on
//! linux/x86_64, linux/arm64, and macOS/Apple Silicon. Objects are addressed by name so
//! no raw odb pointers cross the FFI boundary. The write primitives are the building
//! blocks for the ECO applier (`InsertECOBuffers`). The safe, ergonomic wrappers live in
//! the sibling crate `vyges-opendb`.

/// The OpenROAD commit this crate's `libodb` is built from.
///
/// 🔑 **One definition for the whole programme.** It comes from `openroad-pin.yaml` via `build.rs`,
/// is re-exported by `vyges-opendb`, and every engine reports it rather than carrying a SHA of its
/// own. A re-pin is then one file plus a rebuild.
///
/// ⚠️ **This says what the BINARY was built against — it cannot tell you the binary is current.**
/// A stale build reports its own stale pin perfectly happily. That is what it is for: a harness
/// compares this against the oracle image it is about to run and refuses on a mismatch. On
/// 2026-08-23 two engines ran a whole gate against the previous pin's oracle, and only one of them
/// happened to fail loudly.
pub const OPENROAD_PIN: &str = env!("VYGES_OPENROAD_PIN");

// Unix-only: libodb is not built on non-unix targets (see build.rs). On Windows this crate
// compiles to an empty stub so a `--features odb` build still succeeds across the dist matrix.
#[cfg(unix)]
#[cxx::bridge]
mod ffi {
    unsafe extern "C++" {
        include!("shim.h");

        /// Opaque handle owning a `dbDatabase` + its `utl::Logger`.
        type OdbDb;

        // open / read / write
        fn open_db(path: &str) -> Result<UniquePtr<OdbDb>>;
        fn write_db(db: &OdbDb, path: &str) -> Result<()>;
        fn write_def(db: &OdbDb, path: &str) -> Result<()>;
        fn net_wire_def_text(db: &OdbDb, net: &str, colour: bool) -> Result<String>;
        fn bterm_set_io_type(db: &OdbDb, bterm: &str, io_type: &str) -> Result<()>;
        fn block_set_def_units(db: &OdbDb, units: i32) -> Result<()>;
        fn read_lef(db: &OdbDb, lef_path: &str) -> Result<()>;
        fn block_set_bus_delimiters(db: &OdbDb, left: &str, right: &str) -> Result<()>;
        fn read_def(db: &OdbDb, def_path: &str, mode: &str) -> Result<()>;

        // read / inspect
        fn block_name(db: &OdbDb) -> String;
        fn num_insts(db: &OdbDb) -> usize;
        fn num_nets(db: &OdbDb) -> usize;
        fn num_bterms(db: &OdbDb) -> usize;
        fn nth_inst_name(db: &OdbDb, i: usize) -> String;
        fn first_master_name(db: &OdbDb) -> String;
        fn find_master(db: &OdbDb, substr: &str) -> String;
        fn input_pin(db: &OdbDb, inst: &str) -> String;
        fn output_pin(db: &OdbDb, inst: &str) -> String;
        fn inst_master(db: &OdbDb, inst: &str) -> String;
        fn num_iterms(db: &OdbDb, inst: &str) -> usize;
        fn nth_iterm_name(db: &OdbDb, inst: &str, i: usize) -> String;
        fn net_of(db: &OdbDb, inst: &str, pin: &str) -> String;
        fn inst_x(db: &OdbDb, inst: &str) -> i32;
        fn inst_y(db: &OdbDb, inst: &str) -> i32;
        fn nth_bterm_name(db: &OdbDb, i: usize) -> String;
        fn bterm_net(db: &OdbDb, bterm: &str) -> String;
        fn bterm_x(db: &OdbDb, bterm: &str) -> i32;
        fn bterm_y(db: &OdbDb, bterm: &str) -> i32;

        // write / ECO primitives
        fn create_net(db: &OdbDb, name: &str) -> Result<()>;
        fn create_inst(db: &OdbDb, master: &str, name: &str) -> Result<()>;
        fn set_inst_location(db: &OdbDb, inst: &str, x: i32, y: i32) -> Result<()>;
        fn set_inst_orient(db: &OdbDb, inst: &str, orient: &str) -> Result<()>;
        fn set_inst_location_orient(db: &OdbDb, inst: &str, orient: &str) -> Result<()>;
        fn set_inst_placement_status(db: &OdbDb, inst: &str, status: &str) -> Result<()>;
        fn tech_use_min_spacing_obs(db: &OdbDb) -> bool;
        fn add_track_pattern_x(db: &OdbDb, layer: &str, origin: i32, count: i32, step: i32) -> Result<()>;
        fn add_track_pattern_y(db: &OdbDb, layer: &str, origin: i32, count: i32, step: i32) -> Result<()>;
        fn add_track_pattern_x_masked(db: &OdbDb, layer: &str, origin: i32, count: i32, step: i32, first_mask: i32, samemask: bool) -> Result<()>;
        fn add_track_pattern_y_masked(db: &OdbDb, layer: &str, origin: i32, count: i32, step: i32, first_mask: i32, samemask: bool) -> Result<()>;
        fn add_obstruction(db: &OdbDb, layer: &str, x1: i32, y1: i32, x2: i32, y2: i32) -> Result<()>;
        fn add_guide(db: &OdbDb, net: &str, layer: &str, via_layer: &str, x1: i32, y1: i32, x2: i32, y2: i32, is_congested: bool) -> Result<()>;
        fn reverse_guides(db: &OdbDb, net: &str) -> Result<bool>;
        fn clear_guides(db: &OdbDb) -> usize;
        fn ensure_gcell_grid(db: &OdbDb) -> Result<()>;
        fn has_gcell_grid(db: &OdbDb) -> bool;
        fn gcell_reset_grid(db: &OdbDb) -> Result<()>;
        fn gcell_reset_congestion_map(db: &OdbDb) -> Result<()>;
        fn gcell_add_grid_pattern_x(db: &OdbDb, origin: i32, count: i32, step: i32) -> Result<()>;
        fn gcell_add_grid_pattern_y(db: &OdbDb, origin: i32, count: i32, step: i32) -> Result<()>;
        fn gcell_grid_x(db: &OdbDb) -> Result<Vec<i32>>;
        fn gcell_grid_y(db: &OdbDb) -> Result<Vec<i32>>;
        fn gcell_grid_pattern_x(db: &OdbDb, i: usize) -> Result<Vec<i32>>;
        fn gcell_grid_pattern_y(db: &OdbDb, i: usize) -> Result<Vec<i32>>;
        fn gcell_x_idx(db: &OdbDb, x: i32) -> Result<u32>;
        fn gcell_y_idx(db: &OdbDb, y: i32) -> Result<u32>;
        fn gcell_capacity(db: &OdbDb, layer: &str, x: u32, y: u32) -> Result<f32>;
        fn gcell_usage(db: &OdbDb, layer: &str, x: u32, y: u32) -> Result<f32>;
        fn gcell_layer_congestion(db: &OdbDb, layer: &str) -> Result<Vec<f64>>;
        fn gcell_direction_congestion(db: &OdbDb, direction: &str) -> Result<Vec<f64>>;
        fn block_bool_property(db: &OdbDb, name: &str) -> Result<i32>;
        fn block_double_property(db: &OdbDb, name: &str) -> Result<Vec<f64>>;
        fn block_string_property(db: &OdbDb, name: &str) -> Result<Vec<String>>;
        fn block_int_property(db: &OdbDb, name: &str) -> Result<Vec<i32>>;
        fn db_has_hierarchy(db: &OdbDb) -> bool;
        fn make_new_inst_name_beside(db: &OdbDb, owner: &str, base: &str, uniquify: &str) -> Result<String>;
        fn make_new_net_name_beside(db: &OdbDb, owner: &str, base: &str, uniquify: &str) -> Result<String>;
        fn create_inst_beside(db: &OdbDb, master: &str, name: &str, owner: &str) -> Result<()>;
        fn connect_mod_net_of(db: &OdbDb, inst: &str, pin: &str, from_inst: &str, from_pin: &str) -> Result<bool>;
        fn buffer_to_inverters(db: &OdbDb, inst: &str, in_pin: &str, out_pin: &str, inv_master: &str, inv_in: &str, inv_out: &str) -> Result<Vec<String>>;
        fn destroy_pin_mod_net(db: &OdbDb, inst: &str, pin: &str) -> Result<bool>;
        fn same_owning_module(db: &OdbDb, a: &str, b: &str) -> Result<bool>;
        fn hierarchical_connect(db: &OdbDb, src_inst: &str, src_pin: &str, dst_inst: &str, dst_pin: &str, connection: &str) -> Result<()>;
        fn dump_hierarchy(db: &OdbDb) -> Result<Vec<String>>;
        fn module_create(db: &OdbDb, name: &str) -> Result<()>;
        fn mod_inst_create(db: &OdbDb, parent: &str, module: &str, name: &str) -> Result<()>;
        fn create_inst_in_module(db: &OdbDb, master: &str, name: &str, module: &str) -> Result<()>;
        fn module_unreverse_lists(db: &OdbDb, module: &str) -> Result<()>;
        fn create_string_property(db: &OdbDb, kind: &str, owner: &str, name: &str, value: &str) -> Result<()>;
        fn create_int_property(db: &OdbDb, kind: &str, owner: &str, name: &str, value: i32) -> Result<()>;
        fn create_mod_inst_string_property(db: &OdbDb, parent: &str, name: &str, key: &str, value: &str) -> Result<()>;
        fn dump_modules(db: &OdbDb, ports: bool, nets: bool) -> Result<Vec<String>>;
        fn mod_net_find_or_create(db: &OdbDb, module: &str, name: &str) -> Result<bool>;
        fn mod_net_connect(db: &OdbDb, module: &str, net: &str, kind: &str, a: &str, b: &str) -> Result<()>;
        fn mod_bterm_create(db: &OdbDb, module: &str, name: &str, io: &str) -> Result<()>;
        fn bus_port_create(db: &OdbDb, module: &str, root: &str, from: i32, to: i32) -> Result<()>;
        fn bus_port_set_member(db: &OdbDb, module: &str, root: &str, member: &str, last: bool) -> Result<()>;
        fn module_reverse_mod_bterms(db: &OdbDb, module: &str) -> Result<()>;
        fn mod_iterm_create(db: &OdbDb, parent: &str, modinst: &str, name: &str) -> Result<()>;
        fn block_set_double_property(db: &OdbDb, name: &str, value: f64) -> Result<()>;
        fn block_set_bool_property(db: &OdbDb, name: &str, value: bool) -> Result<()>;
        fn num_obstructions(db: &OdbDb) -> usize;
        fn clear_obstructions(db: &OdbDb) -> usize;
        fn bterm_direction(db: &OdbDb, bterm: &str) -> String;
        fn total_wire_length(db: &OdbDb) -> u64;
        fn net_wire_lengths(db: &OdbDb) -> Vec<i64>;
        fn nth_net_name(db: &OdbDb, i: usize) -> String;
        fn net_sigtype(db: &OdbDb, net: &str) -> String;
        fn net_is_special(db: &OdbDb, net: &str) -> bool;
        fn num_net_iterms(db: &OdbDb, net: &str) -> usize;
        fn nth_net_iterm(db: &OdbDb, net: &str, i: usize) -> String;
        fn num_net_bterms(db: &OdbDb, net: &str) -> usize;
        fn nth_net_bterm(db: &OdbDb, net: &str, i: usize) -> String;
        fn place_bterm(db: &OdbDb, bterm: &str, layer: &str, x1: i32, y1: i32, x2: i32, y2: i32) -> Result<()>;
        fn connect(db: &OdbDb, inst: &str, pin: &str, net: &str) -> Result<()>;
        fn disconnect(db: &OdbDb, inst: &str, pin: &str) -> Result<()>;
        fn bterm_connect(db: &OdbDb, bterm: &str, net: &str) -> Result<()>;

        // floorplan writes (vyges-ifp). Hand-written rather than generated: setDieArea takes a
        // Rect, setCoreArea a Polygon, and dbRow::create is a static factory.
        fn block_set_die_area(db: &OdbDb, x1: i32, y1: i32, x2: i32, y2: i32) -> Result<()>;
        // A non-rectangular die, as a flat [x, y, ...] list -- see shim.h.
        fn block_set_die_area_polygon(db: &OdbDb, xy: &[i32]) -> Result<()>;
        fn block_set_core_area(db: &OdbDb, x1: i32, y1: i32, x2: i32, y2: i32) -> Result<()>;
        fn block_set_core_area_from_rows(db: &OdbDb) -> Result<()>;
        fn block_compute_core_area(db: &OdbDb) -> Result<Vec<i32>>;
        fn tech_manufacturing_grid(db: &OdbDb) -> Result<i32>;
        #[allow(clippy::too_many_arguments)]
        fn row_create(db: &OdbDb, name: &str, site: &str, x: i32, y: i32, orient: &str,
                      direction: &str, num_sites: i32, spacing: i32) -> Result<()>;
        fn num_sites(db: &OdbDb) -> Result<usize>;
        fn nth_site_name(db: &OdbDb, i: usize) -> Result<String>;
        fn num_rows(db: &OdbDb) -> Result<usize>;
        fn clear_rows(db: &OdbDb) -> Result<usize>;
        // A hybrid site's row pattern. `site_has_row_pattern` is generated; its contents cannot
        // be, so these three are hand-written — see shim.h.
        fn site_row_pattern_len(db: &OdbDb, site: &str) -> Result<usize>;
        fn site_row_pattern_site(db: &OdbDb, site: &str, i: usize) -> Result<String>;
        fn site_row_pattern_orient(db: &OdbDb, site: &str, i: usize) -> Result<String>;
        // Row cutting around macros (vyges-tap). odb's OWN algorithm from odb/util.h -- the
        // engine chooses the blockages, odb does the cutting. See shim.h.
        fn block_cut_rows(db: &OdbDb, min_row_width: i32, min_row_height: i32,
                          blockage_insts: &[String],
                          halo_x: i32, halo_y: i32) -> Result<()>;
        fn has_one_site_master(db: &OdbDb) -> bool;
        // Row enumeration + site class: the row_get_* accessors are generated but address a row
        // by NAME, and nothing enumerates them. See shim.h.
        fn nth_row_name(db: &OdbDb, i: usize) -> Result<String>;
        fn site_get_class(db: &OdbDb, site: &str) -> Result<String>;
        // A group's type, and row cutting against the block's own blockages -- both needed by
        // `ifp`'s `makeRows`, and both hand-written. See shim.h.
        fn group_get_type(db: &OdbDb, group: &str) -> Result<String>;
        fn block_cut_rows_at_blockages(db: &OdbDb, min_row_width: i32, min_row_height: i32,
                                       halo_x: i32, halo_y: i32) -> Result<()>;
        // Physical-only instance creation (taps, endcaps, fillers) -- see shim.h.
        fn create_physical_inst(db: &OdbDb, master: &str, name: &str) -> Result<()>;
        fn inst_bbox(db: &OdbDb, inst: &str) -> Result<Vec<i32>>;
        fn master_placement_boundary(db: &OdbDb, master: &str) -> Result<Vec<i32>>;
        fn master_edge_type_names(db: &OdbDb, master: &str) -> Result<Vec<String>>;
        // Power intent: list and struct fields the generator does not reach -- see shim.h.
        fn pwr_domain_elements(db: &OdbDb, domain: &str) -> Result<Vec<String>>;
        fn logic_port_direction(db: &OdbDb, port: &str) -> Result<String>;
        fn pwr_switch_records(db: &OdbDb, sw: &str, field: &str) -> Result<Vec<String>>;
        fn level_shifter_records(db: &OdbDb, ls: &str, field: &str) -> Result<Vec<String>>;
        // Power intent: creates and adders, one odb call each -- see shim.h.
        fn upf_find(db: &OdbDb, kind: &str, name: &str) -> Result<bool>;
        fn pwr_domain_create(db: &OdbDb, name: &str) -> Result<bool>;
        fn pwr_domain_add_element(db: &OdbDb, domain: &str, element: &str) -> Result<()>;
        fn pwr_domain_add_power_switch(db: &OdbDb, domain: &str, sw: &str) -> Result<()>;
        fn pwr_domain_add_isolation(db: &OdbDb, domain: &str, iso: &str) -> Result<()>;
        fn pwr_domain_set_area(db: &OdbDb, domain: &str, x1: i32, y1: i32, x2: i32, y2: i32) -> Result<()>;
        fn logic_port_create(db: &OdbDb, name: &str, direction: &str) -> Result<bool>;
        fn pwr_switch_create(db: &OdbDb, name: &str) -> Result<bool>;
        fn pwr_switch_add_in_supply_port(db: &OdbDb, sw: &str, port: &str, net: &str) -> Result<()>;
        fn pwr_switch_add_control_port(db: &OdbDb, sw: &str, port: &str, net: &str) -> Result<()>;
        fn pwr_switch_add_acknowledge_port(db: &OdbDb, sw: &str, port: &str, net: &str, expr: &str) -> Result<()>;
        fn pwr_switch_add_on_state(db: &OdbDb, sw: &str, state: &str, port: &str, expr: &str) -> Result<()>;
        fn pwr_switch_add_port_map(db: &OdbDb, sw: &str, model_port: &str, switch_port: &str) -> Result<()>;
        fn isolation_create(db: &OdbDb, name: &str) -> Result<bool>;
        fn isolation_add_isolation_cell(db: &OdbDb, iso: &str, cell: &str) -> Result<()>;
        fn level_shifter_create(db: &OdbDb, name: &str, domain: &str) -> Result<bool>;
        fn level_shifter_add_element(db: &OdbDb, ls: &str, element: &str) -> Result<()>;
        fn level_shifter_add_exclude_element(db: &OdbDb, ls: &str, element: &str) -> Result<()>;
        fn level_shifter_add_instance(db: &OdbDb, ls: &str, inst: &str, port: &str) -> Result<()>;
        // Power intent evaluation: its reads and writes, one odb call or table each -- see shim.h.
        fn pwr_domain_area(db: &OdbDb, domain: &str) -> Result<Vec<i32>>;
        fn region_create(db: &OdbDb, name: &str) -> Result<bool>;
        fn region_set_type(db: &OdbDb, region: &str, kind: &str) -> Result<()>;
        fn region_add_boundary(db: &OdbDb, region: &str, x1: i32, y1: i32, x2: i32, y2: i32) -> Result<bool>;
        fn group_create_in_region(db: &OdbDb, region: &str, name: &str) -> Result<bool>;
        fn group_set_type(db: &OdbDb, group: &str, kind: &str) -> Result<()>;
        fn group_add_inst(db: &OdbDb, group: &str, inst: &str) -> Result<()>;
        fn net_try_create(db: &OdbDb, name: &str) -> Result<bool>;
        fn bterm_try_create(db: &OdbDb, net: &str, name: &str) -> Result<bool>;
        fn module_children_paths(db: &OdbDb, module: &str) -> Result<Vec<String>>;
        fn inst_module_paths(db: &OdbDb) -> Result<Vec<String>>;
        // Power intent evaluation, cell insertion: the netlist as it reads and edits it -- see shim.h.
        fn inst_iterm_info(db: &OdbDb, inst: &str) -> Result<Vec<String>>;
        fn net_iterm_pairs(db: &OdbDb, net: &str) -> Result<Vec<String>>;
        fn pwr_domain_isolations(db: &OdbDb, domain: &str) -> Result<Vec<String>>;
        fn pwr_domain_level_shifters(db: &OdbDb, domain: &str) -> Result<Vec<String>>;
        fn isolation_cell_masters(db: &OdbDb, iso: &str) -> Result<Vec<String>>;
        fn masters_in_lib_order(db: &OdbDb) -> Result<Vec<String>>;
        fn master_mterm_io(db: &OdbDb, master: &str) -> Result<Vec<String>>;
        fn master_area(db: &OdbDb, master: &str) -> Result<i64>;
        fn inst_try_create(db: &OdbDb, master: &str, name: &str) -> Result<bool>;
        fn master_edge_type_params(db: &OdbDb, master: &str) -> Result<Vec<i32>>;
        fn tech_cell_edge_spacing_types(db: &OdbDb) -> Result<Vec<String>>;
        fn tech_cell_edge_spacing_params(db: &OdbDb) -> Result<Vec<i32>>;
        // Non-default rules: create, set a layer's width/spacing, read the layer rules -- see shim.h.
        fn ndr_create(db: &OdbDb, name: &str) -> Result<bool>;
        fn ndr_layer_rule_set(db: &OdbDb, ndr: &str, layer: &str, what: i32, value: i32) -> Result<bool>;
        fn ndr_layer_rule_layers(db: &OdbDb, ndr: &str) -> Result<Vec<String>>;
        fn ndr_layer_rule_params(db: &OdbDb, ndr: &str) -> Result<Vec<i32>>;
        fn ndr_add_use_via(db: &OdbDb, ndr: &str, via: &str) -> Result<bool>;
        fn ndr_use_vias(db: &OdbDb, ndr: &str) -> Result<Vec<String>>;
        fn ndr_use_via_rules(db: &OdbDb, ndr: &str) -> Result<Vec<String>>;
        fn ndr_layer_rule_wire_exts(db: &OdbDb, ndr: &str) -> Result<Vec<i32>>;
        // Access points on the block's terminals, counted -- see shim.h.
        fn block_access_point_count(db: &OdbDb) -> Result<usize>;
        fn iterm_pref_access_points(db: &OdbDb, inst: &str, pin: &str) -> Result<Vec<i32>>;
        fn iterm_access_points(db: &OdbDb, inst: &str, pin: &str) -> Result<Vec<i32>>;
        fn iterm_access_point_count(db: &OdbDb, inst: &str, pin: &str) -> Result<usize>;
        fn bpin_access_points(db: &OdbDb, bterm: &str, pin: usize) -> Result<Vec<i32>>;
        fn net_guides(db: &OdbDb, net: &str) -> Result<Vec<String>>;
        fn net_wire_decode(db: &OdbDb, net: &str) -> Result<Vec<String>>;
        // Mask colour on a routed wire, aligned with net_wire_decode / net_wire_boxes -- see shim.h.
        fn net_wire_decode_masks(db: &OdbDb, net: &str) -> Result<Vec<i32>>;
        fn net_wire_box_masks(db: &OdbDb, net: &str) -> Result<Vec<i32>>;
        fn layer_lef58_type(db: &OdbDb, layer: &str) -> String;
        // A layer's string properties as "name\tvalue" -- see shim.cc.
        fn layer_string_properties(db: &OdbDb, layer: &str) -> Vec<String>;
        fn layer_rule_census(db: &OdbDb, layer: &str) -> Vec<String>;
        // Writing access points -- see shim.h.
        fn mpin_add_access_point(db: &OdbDb, master: &str, term: &str, pin: usize, pin_access_idx: u32, x: i32, y: i32, layer: &str, accesses: u8, low_type: i32, high_type: i32, vias: &[String], segs: &[i32]) -> Result<i32>;
        fn iterm_set_access_point(db: &OdbDb, inst: &str, term: &str, pin: usize, pin_access_idx: u32, ap: i32) -> Result<()>;
        fn bpin_add_access_point(db: &OdbDb, bterm: &str, pin: usize, x: i32, y: i32, layer: &str, accesses: u8, low_type: i32, high_type: i32, vias: &[String], segs: &[i32]) -> Result<()>;
        fn net_write_wire(db: &OdbDb, net: &str, ops: &[i32], names: &[String]) -> Result<()>;
        fn block_create_via(db: &OdbDb, name: &str, layer1: &str, cut: &str, layer2: &str, boxes: &[i32]) -> Result<()>;
        fn block_set_gcell_grid(db: &OdbDb, x0: i32, nx: i32, sx: i32, y0: i32, ny: i32, sy: i32) -> Result<()>;
        fn block_reset_gcell_grid(db: &OdbDb, x0: i32, nx: i32, sx: i32, y0: i32, ny: i32, sy: i32) -> Result<()>;
        fn layer_min_enclosed_areas(db: &OdbDb, layer: &str) -> Vec<i64>;
        // A LEF58_MINIMUMCUT rule's per-cut-class counts as "class\tcount" -- see shim.cc.
        fn mincutrule_cut_class_cuts(db: &OdbDb, layer: &str, idx: usize) -> Vec<String>;
        // Master enumeration + LEF master type -- see shim.h.
        fn num_masters(db: &OdbDb) -> Result<usize>;
        fn nth_master_name(db: &OdbDb, i: usize) -> Result<String>;
        fn master_get_type(db: &OdbDb, master: &str) -> Result<String>;
        // Row geometry BY INDEX -- row names are NOT unique, so the generated by-name accessors
        // silently return the first match. See shim.h.
        fn nth_row_bbox(db: &OdbDb, i: usize) -> Result<Vec<i32>>;
        fn nth_row_site(db: &OdbDb, i: usize) -> Result<String>;
        fn nth_row_orient(db: &OdbDb, i: usize) -> Result<String>;
        fn nth_row_direction(db: &OdbDb, i: usize) -> Result<String>;
        fn destroy_inst(db: &OdbDb, inst: &str) -> Result<()>;
        // density fill (vyges-fin) -- see shim.h
        fn inst_shapes(db: &OdbDb) -> Result<Vec<i64>>;
        /// The obstructions a pin placement clears — see shim.h.
        fn pin_obstruction_boxes(db: &OdbDb) -> Result<Vec<i64>>;
        fn obstruction_boxes(db: &OdbDb) -> Result<Vec<i64>>;
        /// Obstructions and fixed bpin boxes with their DEF spacing rules — see shim.cc.
        fn obstruction_shapes_with_rules(db: &OdbDb) -> Result<Vec<i64>>;
        fn bpin_shapes_with_rules(db: &OdbDb) -> Result<Vec<i64>>;
        /// Special-net via metal, per layer — see shim.cc.
        fn special_via_boxes(db: &OdbDb) -> Result<Vec<i64>>;
        fn fill_obstruction_boxes(db: &OdbDb) -> Result<Vec<i64>>;
        fn blockage_boxes(db: &OdbDb) -> Result<Vec<i32>>;
        fn swire_boxes(db: &OdbDb) -> Result<Vec<i64>>;
        fn swire_box_masks(db: &OdbDb) -> Result<Vec<i32>>;
        fn swire_box_nets(db: &OdbDb) -> Result<Vec<String>>;
        fn special_wire_boxes(db: &OdbDb) -> Result<Vec<i64>>;
        fn special_sbox_records(db: &OdbDb) -> Result<Vec<i64>>;
        fn special_sbox_record_nets(db: &OdbDb) -> Result<Vec<String>>;
        fn inst_master_box_records(db: &OdbDb) -> Result<Vec<i64>>;
        fn inst_master_box_nets(db: &OdbDb) -> Result<Vec<String>>;
        fn lef_apply_macro_masks(db: &OdbDb, lef_path: &str) -> Result<Vec<u64>>;
        fn sbox_set_layer_mask(db: &OdbDb, net: &str, swire_idx: usize, sbox_idx: usize, mask: u32) -> Result<()>;
        fn special_via_records(db: &OdbDb) -> Result<Vec<i64>>;
        fn special_via_record_nets(db: &OdbDb) -> Result<Vec<String>>;
        fn sbox_set_via_masks(db: &OdbDb, net: &str, swire_idx: usize, sbox_idx: usize, bottom: u32, cut: u32, top: u32) -> Result<()>;
        fn wire_shape_type_name(value: i32) -> Result<String>;
        /// A top-level marker category with its subcategories, in getAllMarkers order (see shim.cc).
        fn marker_category_all_records(db: &OdbDb, name: &str) -> Result<Vec<i64>>;
        fn marker_category_all_layers(db: &OdbDb, name: &str) -> Result<Vec<String>>;
        fn marker_category_all_source_nets(db: &OdbDb, name: &str) -> Result<Vec<String>>;
        #[allow(clippy::too_many_arguments)]
        fn blockage_create(db: &OdbDb, x1: i32, y1: i32, x2: i32, y2: i32,
                           inst: &str, soft: bool) -> Result<()>;
        fn num_blockages(db: &OdbDb) -> Result<usize>;
        fn blockage_destroy(db: &OdbDb, idx: usize) -> Result<()>;
        #[allow(clippy::too_many_arguments)]
        fn fill_create(db: &OdbDb, needs_opc: bool, mask: u32, layer: &str,
                       x1: i32, y1: i32, x2: i32, y2: i32) -> Result<()>;
        fn num_fills(db: &OdbDb) -> Result<usize>;
        fn clear_fills(db: &OdbDb) -> Result<usize>;
        /// Every fill as flat (layer number, mask, x0, y0, x1, y1) — see shim.cc.
        fn fill_records(db: &OdbDb) -> Result<Vec<i64>>;
        fn num_layers(db: &OdbDb) -> Result<usize>;
        fn nth_layer_name(db: &OdbDb, i: usize) -> Result<String>;
        fn layer_direction(db: &OdbDb, layer: &str) -> Result<String>;
        // Routing track coordinates (vyges-ppl) -- see shim.h.
        fn track_grid_x(db: &OdbDb, layer: &str) -> Result<Vec<i32>>;
        fn track_grid_y(db: &OdbDb, layer: &str) -> Result<Vec<i32>>;
        fn bterm_constraint_region(db: &OdbDb, bterm: &str) -> Result<Vec<i32>>;
        fn blocked_regions_for_pins(db: &OdbDb) -> Result<Vec<i32>>;
        fn die_area_polygon(db: &OdbDb) -> Result<Vec<i32>>;
        fn master_obstruction_boxes(db: &OdbDb, master: &str) -> Result<Vec<i32>>;
        fn master_obstruction_rules(db: &OdbDb, master: &str) -> Result<Vec<i32>>;
        fn master_pin_boxes(db: &OdbDb, master: &str) -> Result<Vec<i32>>;
        fn master_mterms(db: &OdbDb, master: &str) -> Result<Vec<String>>;
        fn mterm_pin_boxes(db: &OdbDb, master: &str, term: &str) -> Result<Vec<i32>>;
        fn mterm_pin_boxes_excluding_polygons(
            db: &OdbDb,
            master: &str,
            term: &str,
        ) -> Result<Vec<i32>>;
        fn iterm_pin_polygons(db: &OdbDb, iterm: &str) -> Result<Vec<i32>>;
        fn net_new_swire(db: &OdbDb, net: &str, fixed: bool) -> Result<()>;
        fn iterm_bool_property(db: &OdbDb, iterm: &str, name: &str) -> Result<i32>;
        fn mterm_bool_property(db: &OdbDb, master: &str, term: &str, name: &str) -> Result<i32>;
        fn polygon_bloat(pts: &[i32], margin: i32) -> Result<Vec<i32>>;
        /// The clock-tree blockage merge: placed blocks (with hard halos) and hard blockages,
        /// bloated then shrunk by the margins; `[max dx, max dy, (x0, y0, x1, y1)...]`.
        fn cts_merge_blockages(db: &OdbDb, bloat_w: i32, bloat_h: i32) -> Vec<i32>;
        fn rdl_preprocess(source_rects: &[i32], dest_rects: &[i32], min_dist: i32) -> Result<Vec<i32>>;
        fn mpin_boxes(db: &OdbDb, master: &str, term: &str, idx: usize) -> Result<Vec<i32>>;
        fn inst_halo(db: &OdbDb, inst: &str) -> Result<Vec<i64>>;
        fn net_destroy(db: &OdbDb, net: &str) -> Result<()>;
        fn iterm_get_id(db: &OdbDb, inst: &str, pin: &str) -> Result<u32>;
        fn bterm_get_id(db: &OdbDb, bterm: &str) -> Result<u32>;
        fn inst_get_id(db: &OdbDb, inst: &str) -> Result<u32>;
        /// The net's id; an error when the block has no net of that name.
        fn net_get_id(db: &OdbDb, net: &str) -> Result<u32>;
        /// Per instance terminal of `net`, in `getITerms` order, four values: its id, its average
        /// XY (else its instance's origin) as x then y, and 1 when its instance is placed. Empty
        /// when there is no such net. One lookup by name for the whole net.
        fn net_iterm_places(db: &OdbDb, net: &str) -> Vec<i64>;
        /// Every net's id, in the block's net order.
        fn block_net_ids(db: &OdbDb) -> Vec<u32>;
        /// Per instance named, in the order given: flags (1 do-not-touch, 2 fixed, 4 no such
        /// instance), the terminal count, then each terminal's id in its master's pin order.
        fn insts_iterm_ids(db: &OdbDb, insts: &[String]) -> Vec<u32>;
        fn techvialayerrule_rect(db: &OdbDb, gen_idx: usize, layer_idx: usize) -> Result<Vec<i32>>;
        fn via_create_generated(db: &OdbDb, name: &str, rule: &str, bottom: &str, cut: &str,
                                top: &str, cut_w: i32, cut_h: i32, spacing_x: i32, spacing_y: i32,
                                bot_enc_x: i32, bot_enc_y: i32, top_enc_x: i32, top_enc_y: i32,
                                rows: i32, cols: i32, origin_x: i32, origin_y: i32) -> Result<()>;
        fn swire_add_via(db: &OdbDb, net: &str, fixed: bool, via: &str, x: i32, y: i32,
                         shape: &str) -> Result<()>;
        fn layer_get_spacing_for(db: &OdbDb, layer: &str, width: i32, length: i32) -> Result<i32>;
        fn layer_find_v55_spacing(db: &OdbDb, layer: &str, width: i32, prl: i32) -> Result<i32>;
        fn layer_find_tw_spacing(db: &OdbDb, layer: &str, width1: i32, width2: i32, prl: i32) -> Result<i32>;
        fn layer_min_area(db: &OdbDb, layer: &str) -> Result<i64>;
        fn tech_via_boxes(db: &OdbDb, via: &str) -> Result<Vec<i32>>;
        fn bpin_layer_boxes(db: &OdbDb, bterm: &str, pin: usize) -> Result<Vec<i32>>;
        fn bpin_layer_box_masks(db: &OdbDb, bterm: &str, pin: usize) -> Result<Vec<i32>>;
        fn region_boundaries(db: &OdbDb, region: &str) -> Result<Vec<i32>>;
        fn net_swire_shapes(db: &OdbDb, net: &str) -> Result<Vec<i64>>;
        fn net_swire_obstacles(db: &OdbDb, net: &str) -> Result<Vec<i64>>;
        fn tech_via_layer(db: &OdbDb, via: &str, which: &str) -> Result<String>;
        fn layer_get_area(db: &OdbDb, layer: &str) -> Result<i64>;
        fn layer_v55_spacing_table(db: &OdbDb, layer: &str) -> Result<Vec<u32>>;
        // A layer's TWOWIDTHS spacing table, flattened -- see shim.cc.
        fn layer_two_widths_spacing_table(db: &OdbDb, layer: &str) -> Result<Vec<i32>>;
        fn net_first_driver_term(db: &OdbDb, net: &str) -> Result<String>;
        fn net_swire_expanded_boxes(db: &OdbDb, net: &str) -> Result<Vec<i64>>;
        fn num_v54_spacing_rules(db: &OdbDb, layer: &str) -> Result<usize>;
        fn v54_spacing_rule_eol(db: &OdbDb, layer: &str, idx: usize) -> Result<Vec<i32>>;
        fn v54_spacing_rule_adjacent_cuts(db: &OdbDb, layer: &str, idx: usize) -> Result<u32>;
        fn v54_spacing_rule_adjacent_spacing(db: &OdbDb, layer: &str, idx: usize) -> Result<i32>;
        fn v54_spacing_rule_adjacent_except_same_pgnet(
            db: &OdbDb,
            layer: &str,
            idx: usize,
        ) -> Result<bool>;
        fn net_has_wire(db: &OdbDb, net: &str) -> bool;
        fn techvia_has_string_property(db: &OdbDb, via: &str, name: &str) -> bool;
        fn v54_spacing_rule_spacing(db: &OdbDb, layer: &str, idx: usize) -> u32;
        fn v54_spacing_rule_range(db: &OdbDb, layer: &str, idx: usize) -> Vec<u32>;
        fn num_array_spacing_rules(db: &OdbDb, layer: &str) -> Result<usize>;
        fn array_spacing_rule_cut_class(db: &OdbDb, layer: &str, idx: usize) -> Result<String>;
        fn array_spacing_rule_is_parallel_overlap(db: &OdbDb, layer: &str, idx: usize) -> Result<bool>;
        fn array_spacing_rule_is_long_array(db: &OdbDb, layer: &str, idx: usize) -> Result<bool>;
        fn array_spacing_rule_array_width(db: &OdbDb, layer: &str, idx: usize) -> Result<i32>;
        fn array_spacing_rule_cut_spacing(db: &OdbDb, layer: &str, idx: usize) -> Result<i32>;
        fn array_spacing_rule_cuts_spacing(db: &OdbDb, layer: &str, idx: usize) -> Result<Vec<i32>>;
        fn num_cut_spacing_table_rules(db: &OdbDb, layer: &str) -> Result<usize>;
        fn cut_spacing_table_max_spacing(db: &OdbDb, layer: &str, idx: usize, cls: &str) -> Result<i32>;
        fn cut_spacing_table_spacing(db: &OdbDb, layer: &str, idx: usize, cls: &str, side1: bool, side2: bool) -> Result<i32>;
        fn cut_spacing_table_is_center_and_edge(db: &OdbDb, layer: &str, idx: usize, cls: &str) -> Result<bool>;
        fn cut_spacing_table_is_center_to_center(db: &OdbDb, layer: &str, idx: usize, cls: &str) -> Result<bool>;
        fn num_width_table_rules(db: &OdbDb, layer: &str) -> Result<usize>;
        fn width_table_rule_is_wrong_direction(db: &OdbDb, layer: &str, idx: usize) -> Result<bool>;
        fn width_table_rule_widths(db: &OdbDb, layer: &str, idx: usize) -> Result<Vec<i32>>;
        fn swire_add_box_shaped(db: &OdbDb, net: &str, fixed: bool, layer: &str,
                                x1: i32, y1: i32, x2: i32, y2: i32, shape: &str) -> Result<()>;
        // A diagonal (octilinear) special wire -- endpoints plus a width, see shim.h.
        #[allow(clippy::too_many_arguments)]
        fn swire_add_box_octilinear(db: &OdbDb, net: &str, fixed: bool, layer: &str,
                                    x1: i32, y1: i32, x2: i32, y2: i32,
                                    width: i32, shape: &str) -> Result<()>;
        fn swire_add_box(db: &OdbDb, net: &str, fixed: bool, layer: &str,
                         x1: i32, y1: i32, x2: i32, y2: i32) -> Result<()>;
        fn swire_clear_routed(db: &OdbDb, net: &str) -> Result<usize>;
        fn bterm_create(db: &OdbDb, net: &str, name: &str) -> Result<()>;
        /// `dbNet::insertBufferBeforeLoads` (odb's own) — see shim.h. Returns the new instance.
        #[allow(clippy::too_many_arguments)]
        fn insert_buffer_before_loads(db: &OdbDb, net: &str, iterm_insts: &[String], iterm_pins: &[String], bterms: &[String], master: &str, has_loc: bool, x: i32, y: i32, buf_base: &str, net_base: &str, uniquify: &str, loads_on_diff_nets: bool) -> Result<String>;
        /// `dbNet::insertBufferAfterDriver` (odb's own) — see shim.h. Returns the new instance.
        #[allow(clippy::too_many_arguments)]
        fn insert_buffer_after_driver(db: &OdbDb, inst: &str, pin: &str, master: &str, has_loc: bool, x: i32, y: i32, buf_base: &str, net_base: &str, uniquify: &str) -> Result<String>;
        /// `dbNet::insertBufferBeforeLoad` (odb's own) — see shim.h. Returns the new instance.
        #[allow(clippy::too_many_arguments)]
        fn insert_buffer_before_load(db: &OdbDb, inst: &str, pin: &str, master: &str, has_loc: bool, x: i32, y: i32, buf_base: &str, net_base: &str, uniquify: &str) -> Result<String>;
        /// `Network::visitConnectedPins(pin)` through the hierarchy — see shim.h.
        fn visit_connected_pins(db: &OdbDb, inst: &str, pin: &str) -> Result<Vec<String>>;
        /// The database half of a buffer removal (net merge, instance destroy) — see shim.h.
        fn remove_buffer(db: &OdbDb, inst: &str, in_pin: &str, out_pin: &str) -> Result<String>;
        /// `Resizer::eliminateDeadLogic(clean_nets)` on the flat db — see shim.h. {insts, nets} removed.
        fn eliminate_dead_logic(db: &OdbDb, clean_nets: bool) -> Result<Vec<i64>>;
        /// `dbNet::canMergeNet` (odb's own) — see shim.h.
        fn net_can_merge(db: &OdbDb, survivor: &str, removed: &str) -> Result<bool>;
        /// odb's own name uniquifiers at the top scope — see shim.h.
        fn make_new_inst_name(db: &OdbDb, base: &str, uniquify: &str) -> Result<String>;
        fn make_new_net_name(db: &OdbDb, base: &str, uniquify: &str) -> Result<String>;
        /// The database half of a pin swap — see shim.h.
        fn swap_pins(db: &OdbDb, inst: &str, pin1: &str, pin2: &str) -> Result<bool>;
        /// Record the block's edit callbacks (see shim.h); restarting clears the log.
        fn edit_log_start(db: &OdbDb) -> Result<()>;
        /// The recorded edit callbacks since the last take.
        fn edit_log_take(db: &OdbDb) -> Vec<String>;
        /// A second, independent recorder of the same callbacks (see shim.h).
        fn observer_log_start(db: &OdbDb) -> Result<()>;
        /// The observer's recorded callbacks since the last take.
        fn observer_log_take(db: &OdbDb) -> Vec<String>;
        fn bterm_create_pin(db: &OdbDb, bterm: &str, layer: &str,
                            x1: i32, y1: i32, x2: i32, y2: i32) -> Result<usize>;
        fn bterm_destroy(db: &OdbDb, bterm: &str) -> Result<()>;
        fn bterm_clear_unfixed_bpins(db: &OdbDb, bterm: &str) -> Result<usize>;
        fn bterm_add_pin_box(db: &OdbDb, bterm: &str, layer: &str,
                             x1: i32, y1: i32, x2: i32, y2: i32) -> Result<bool>;
        fn layer_get_type(db: &OdbDb, layer: &str) -> Result<String>;
        fn bterm_top_layer_grid(db: &OdbDb) -> Result<Vec<i32>>;
        fn bterm_top_layer_grid_layer(db: &OdbDb) -> Result<String>;
        fn bterm_top_layer_grid_is_rect(db: &OdbDb) -> Result<bool>;
        fn fixed_bterm_shapes(db: &OdbDb) -> Result<Vec<i64>>;
        fn num_bterm_groups(db: &OdbDb) -> Result<usize>;
        fn nth_bterm_group(db: &OdbDb, i: usize) -> Result<Vec<String>>;
        fn nth_bterm_group_ordered(db: &OdbDb, i: usize) -> Result<bool>;
        fn track_patterns_x(db: &OdbDb, layer: &str) -> Result<Vec<i32>>;
        fn track_patterns_y(db: &OdbDb, layer: &str) -> Result<Vec<i32>>;
        fn track_pattern_masks_x(db: &OdbDb, layer: &str) -> Result<Vec<i32>>;
        fn track_pattern_masks_y(db: &OdbDb, layer: &str) -> Result<Vec<i32>>;

        // antenna inputs (odb substrate) — numerator per routing layer, denominator per pin.
        // Consumed by vyges-ant; see shim.h for the v0 double-counting bound.
        fn num_net_wire_layers(db: &OdbDb, net: &str) -> usize;
        fn nth_net_wire_layer(db: &OdbDb, net: &str, i: usize) -> String;
        fn net_wire_area_on_layer(db: &OdbDb, net: &str, layer: &str) -> i64;
        fn net_wire_perimeter_on_layer(db: &OdbDb, net: &str, layer: &str) -> i64;
        fn layer_thickness(db: &OdbDb, layer: &str) -> i32;
        fn mterm_antenna_gate_area(db: &OdbDb, master: &str, term: &str) -> f64;
        fn mterm_antenna_diff_area(db: &OdbDb, master: &str, term: &str) -> f64;

        // Routed-wire shape graph: 8 i64 per shape (layer, x0,y0,x1,y1, is_via, via_bot,
        // via_top). Flat so one call yields a whole net — per-shape accessors would re-walk
        // the wire per query, which is quadratic on the big nets that matter most. Needed
        // because the antenna ratio is per GATE: the charge a gate collects comes only from
        // the metal reachable from it, not from the net's total on a layer.
        fn net_wire_shapes(db: &OdbDb, net: &str) -> Vec<i64>;
        fn layer_name_by_number(db: &OdbDb, number: i64) -> String;
        /// Every routed box with vias DECOMPOSED onto the layers they occupy: 7 i64 each
        /// (layer, x0, y0, x1, y1, is_routing_layer, came_from_via). A via is a cut plus an
        /// enclosure above and below, and on a net routed at met1 and up the via enclosure is
        /// the ONLY metal on li1 — where the standard-cell pins are.
        fn net_wire_boxes(db: &OdbDb, net: &str) -> Vec<i64>;
        /// The power-grid engine's tech table, flat (layout at the shim in shim.cc).
        fn psm_tech_layers(db: &OdbDb) -> Result<Vec<i64>>;
        /// The power-grid solve's database inputs, flat (layout at the shim in shim.cc).
        fn psm_solve_inputs(db: &OdbDb, net: &str) -> Result<Vec<f64>>;
        /// One supply net's swires, iterms and bpins in the database's own order, flat (layout
        /// at the shim in shim.cc).
        fn psm_net(db: &OdbDb, net: &str) -> Result<Vec<i64>>;
        /// Every iterm name then every bterm name of a net, in `psm_net`'s order.
        fn psm_net_names(db: &OdbDb, net: &str) -> Result<Vec<String>>;
        /// A supply net's octilinear swire points and non-decomposed pin polygons, in `psm_net`'s
        /// order (layout at the shim in shim.cc).
        fn psm_net_45(db: &OdbDb, net: &str) -> Result<Vec<i64>>;
        /// Everything the power-grid short check walks besides the net itself: the other nets,
        /// the instances with their masters, block obstructions and fill (layout at the shim).
        fn psm_short_inputs(db: &OdbDb, net: &str) -> Result<Vec<i64>>;
        /// The names `psm_short_inputs` indexes, in its order.
        fn psm_short_names(db: &OdbDb, net: &str) -> Result<Vec<String>>;
        /// The power-grid check's markers for one net, recorded as the check records them, then
        /// the net's marker group written as a TR report (layout at the shim).
        fn psm_write_error_file(db: &OdbDb, net: &str, v: &[i64], names: &[String], path: &str) -> Result<()>;
        /// Scan replacement's instance walk (layout at the shim, `dft_scan_replace`): the
        /// events in order, as "kind\tinstance\tmaster".
        fn dft_scan_replace(db: &OdbDb, masters: &[String], classes: &[i64], to_masters: &[String], port_maps: &[String]) -> Result<Vec<String>>;
        /// The scan chains `execute_dft_plan` records (layout at the shim, `dft_write_scan_chains`).
        fn dft_write_scan_chains(db: &OdbDb, rows: &[String]) -> Result<()>;

        /// OpenDB's GDS model and its own reader/writer (odb `gdsin` / `gdsout`), unchanged.
        /// `gds_read` is `GDSReader::read_gds`, `gds_write` is `GDSWriter::write_gds`,
        /// `gds_create_lib` is `createEmptyGDSLib`; a library is addressed by the index these
        /// return. Elements cross in one flat encoding both ways — see shim.h.
        fn gds_read(db: &OdbDb, path: &str) -> Result<usize>;
        fn gds_write(db: &OdbDb, lib: usize, path: &str) -> Result<()>;
        fn gds_create_lib(db: &OdbDb, name: &str) -> Result<usize>;
        fn gds_lib_name(db: &OdbDb, lib: usize) -> Result<String>;
        fn gds_lib_units(db: &OdbDb, lib: usize) -> Result<Vec<f64>>;
        fn gds_lib_set_units(db: &OdbDb, lib: usize, uu_per_dbu: f64, dbu_per_meter: f64) -> Result<()>;
        fn gds_structure_names(db: &OdbDb, lib: usize) -> Result<Vec<String>>;
        fn gds_structure_create(db: &OdbDb, lib: usize, name: &str) -> Result<()>;
        fn gds_structure_destroy(db: &OdbDb, lib: usize, name: &str) -> Result<()>;
        fn gds_elements(db: &OdbDb, lib: usize, structure: &str, reals: &mut Vec<f64>, strs: &mut Vec<String>) -> Result<Vec<i64>>;
        fn gds_add(db: &OdbDb, lib: usize, structure: &str, ints: &[i64], reals: &[f64], strs: &[String]) -> Result<()>;
        fn iterm_avg_xy(db: &OdbDb, inst: &str, pin: &str, x: &mut i32, y: &mut i32) -> bool;
        /// The pin's own ROUTING-layer boxes in placed coordinates: 5 i64 each
        /// (layer, x0, y0, x1, y1). What the pin physically touches, rather than where it
        /// roughly is — proximity merges conductors that are electrically separate.
        fn iterm_pin_boxes(db: &OdbDb, inst: &str, pin: &str) -> Vec<i64>;
        /// The non-via shapes of an instance terminal as `dbITermShapeItr` yields them, placed:
        /// `x0, y0, x1, y1` each.
        fn iterm_shape_boxes(db: &OdbDb, inst: &str, pin: &str) -> Vec<i32>;

        // Diffusion-dependent (PWL) antenna limits — the form sky130 actually states. `which`
        // is "par"|"car"|"psr"|"csr"|"area_diff_reduce"|"gate_plus_diff"; an unknown value
        // throws rather than reading as "no limit". indices.len()==0 means unset, ==1 means a
        // single constant ratio rather than a curve.
        fn layerantenna_num_diff_pwl(db: &OdbDb, layer: &str, which: &str) -> Result<usize>;
        fn layerantenna_diff_pwl_index(db: &OdbDb, layer: &str, which: &str, i: usize) -> Result<f64>;
        fn layerantenna_diff_pwl_ratio(db: &OdbDb, layer: &str, which: &str, i: usize) -> Result<f64>;

        /// 3D structural lint. Files violations as dbMarker objects under a "3DBlox" category
        /// on the top chip and returns the total count (0 == clean). Errors if there is no
        /// top chip. Annotates the in-memory database; does not modify the design.
        fn check_3dblox(db: &OdbDb) -> Result<usize>;

        /// Rebuild the derived 3D tables (`dbUnfoldedChipInst` / region / bump) from the folded
        /// chip hierarchy.
        ///
        /// These are DERIVED and never serialised — the reader builds them on open, and nothing
        /// rebuilds them when a `dbChipInst` moves, so the unfolded accessors keep answering
        /// from the previous placement until this is called. `check_3dblox` rebuilds the model
        /// itself and is NOT affected; this is for callers reading the unfolded geometry
        /// directly. Errors if there is no top chip.
        /// 3D / chiplet construction — odb's `dbChip*` creation statics, hand-bound because
        /// their signatures are heterogeneous. Without these the 3D surface is read-only in
        /// practice: a design can be inspected and its chips moved, but not created.
        /// `tech` empty selects the database's default; naming one is what lets dies from
        /// different processes coexist.
        fn chip_create(db: &OdbDb, name: &str, tech: &str, chip_type: &str) -> Result<()>;
        fn chip_block_create(db: &OdbDb, chip: &str, name: &str) -> Result<()>;
        fn chip_inst_create(db: &OdbDb, parent_chip: &str, master_chip: &str, name: &str) -> Result<()>;
        fn chip_region_create(db: &OdbDb, chip: &str, name: &str, side: &str, layer: &str) -> Result<()>;
        fn chip_region_set_box(db: &OdbDb, chip: &str, region: &str, x1: i32, y1: i32, x2: i32, y2: i32) -> Result<()>;
        fn chip_bump_create(db: &OdbDb, chip: &str, region: &str, inst: &str) -> Result<()>;
        fn chip_conn_create(db: &OdbDb, name: &str, parent_chip: &str, top_inst: &str, top_region: &str, bottom_inst: &str, bottom_region: &str, thickness: i32) -> Result<()>;
        fn chip_net_create(db: &OdbDb, chip: &str, name: &str) -> Result<()>;
        fn chip_path_create(db: &OdbDb, chip: &str, name: &str) -> Result<()>;

        /// Root the assembly. The unfolded builder starts from the top chip and walks its chip
        /// insts, so with it left pointing elsewhere every unfolded table reads empty.
        /// Associate a bump instance with a logical 3D net, and declare an alignment-marker
        /// rule between two masters. Both exist because the checks that consume them are inert
        /// without them: logical connectivity compares the nets of aligned bump pairs, and the
        /// alignment-marker check returns immediately when no rule is defined.
        /// Database precision. A 3Dblox header declares the precision its (micron) coordinates
        /// are written at; reading one has to reconcile that with the database's own.
        /// An empty database — the starting point when a design is being built rather than read.
        fn new_db() -> UniquePtr<OdbDb>;
        /// A technology carrying only a precision. odb refuses to create a DIE chip without one.
        /// Build a named technology from a LEF file. `lefin` has been compiled into this
        /// library all along; a per-chip tech read from a chiplet's own `APR_tech_file` is what
        /// the 3D model exists to express.
        fn tech_from_lef(db: &OdbDb, name: &str, lef_path: &str) -> Result<()>;
        /// Read the cell MACROs from a LEF into a named library. `createTech` reads LAYERs and
        /// stops; a bump map names cell types, and those masters come from the `LEF_file` a
        /// .3dbv already points at. Idempotent on the library name.
        fn lib_from_lef(db: &OdbDb, lib_name: &str, tech_name: &str, lef_path: &str) -> Result<()>;
        fn tech_and_lib_from_lef(db: &OdbDb, tech_name: &str, lib_name: &str, lef_path: &str) -> Result<()>;
        fn has_tech(db: &OdbDb, name: &str) -> bool;
        /// A placeholder bump master, for a cell type no LEF on hand defines. Pass 0 x 0 unless
        /// you know the real geometry: odb reads a bump position from the instance bbox CENTRE
        /// while a bump map records its ORIGIN, so any other size moves the bump by half the
        /// master on a round trip.
        fn bump_master_create(db: &OdbDb, name: &str, width: i32, height: i32) -> Result<()>;
        /// `dbITerm::isOutputSignal(io=true)` — OUTPUT or INOUT, and not a supply pin.
        fn iterm_is_output_signal(db: &OdbDb, inst: &str, pin: &str) -> bool;
        /// `dbBTerm::getFirstPinLocation` — centre of the first PLACED pin box.
        fn bterm_first_pin_location(db: &OdbDb, bterm: &str, x: &mut i32, y: &mut i32) -> bool;
        /// Does the LEF state an antenna DIFFUSION area for this pin?
        fn mterm_has_diff_area(db: &OdbDb, master: &str, term: &str) -> bool;
        /// Does the LEF state an antenna GATE area for this pin?
        fn mterm_has_gate_area(db: &OdbDb, master: &str, term: &str) -> bool;
        /// `ICeWall::makeFakeSite` — a PAD-class site in the `FAKE_IO` library, for a ring
        /// whose LEF defines no IO site. **Width and height are DATABASE UNITS**; upstream's Tcl
        /// converts from microns before the C++ sees them, so the caller converts here too.
        fn fake_site_create(db: &OdbDb, name: &str, width: i32, height: i32) -> Result<()>;
        fn tech_create(db: &OdbDb, name: &str) -> Result<()>;
        fn dbu_per_micron(db: &OdbDb) -> i32;
        fn set_dbu_per_micron(db: &OdbDb, dbu: i32);

        fn chip_net_add_bump(db: &OdbDb, chip: &str, net: &str, chip_inst: &str, region: &str, bump_index: usize) -> Result<()>;
        fn alignment_marker_rule_create(db: &OdbDb, master_a: &str, master_b: &str, tolerance: i32) -> Result<()>;

        fn set_top_chip(db: &OdbDb, chip: &str) -> Result<()>;

        fn construct_unfolded_model(db: &OdbDb) -> Result<()>;

        /// Capture libodb diagnostics rather than letting them reach its default stdout sink,
        /// so callers whose stdout is machine-readable stay parseable. End returns the captured text.
        /// Replace an instance's library cell in place (resize / Vt-swap). `false` if odb
        /// refuses (hierarchy-bound); errors on unknown inst/master or a don't-touch instance.
        fn swap_master(db: &OdbDb, inst: &str, master: &str) -> Result<bool>;

        /// ECO journal — speculative edits with a real rollback. Sequence:
        /// `eco_begin` -> edits -> `eco_commit` | `eco_undo`.
        fn eco_begin(db: &OdbDb) -> Result<()>;
        fn eco_end(db: &OdbDb) -> Result<()>;
        fn eco_commit(db: &OdbDb) -> Result<()>;
        fn eco_undo(db: &OdbDb) -> Result<()>;
        fn eco_empty(db: &OdbDb) -> Result<bool>;

        fn log_capture_begin(db: &OdbDb);
        fn log_capture_end(db: &OdbDb) -> String;
    }

    // The C++ side (libodb's utl::Logger via a spdlog callback sink) calls this on every log
    // message, so odb's native diagnostics can be centralized through the same events path as
    // the Rust surface. See `set_log_sink` — the actual emitter is installed by the opendb crate
    // (which owns vyges-events), keeping this low-level crate free of that dependency.
    extern "Rust" {
        fn odb_forward_log(level: i32, message: &str);
        /// Whether an events sink is installed — a database created after it logs EVENTS-ONLY.
        fn odb_log_sink_installed() -> bool;
    }
}

/// The installed forwarder for libodb log messages (level, formatted "[INFO ODB-0127] …" text).
/// `None` until the engine calls [`set_log_sink`]; unset = libodb logs go only to its own stdout.
/// Set = a database created afterwards logs only here (see [`set_log_sink`]).
#[cfg(unix)]
static LOG_SINK: std::sync::OnceLock<fn(i32, &str)> = std::sync::OnceLock::new();

/// Install the sink that receives libodb's native log messages (the opendb crate points this at a
/// `vyges-events` emitter). Idempotent — only the first call wins.
///
/// ⛔ Call it BEFORE creating a database: a database created afterwards logs EVENTS-ONLY (libodb's
/// stdout sink detached, so stdout stays machine-readable); one created before keeps writing to
/// stdout as well.
#[cfg(unix)]
pub fn set_log_sink(f: fn(i32, &str)) {
    let _ = LOG_SINK.set(f);
}

/// Called from C++ when a database is created: an installed sink means events-only logging.
#[cfg(unix)]
fn odb_log_sink_installed() -> bool {
    LOG_SINK.get().is_some()
}

/// Called from C++ per libodb log message; forwards to the installed sink (no-op if unset), and
/// records warnings and errors for [`take_diagnostics`].
#[cfg(unix)]
fn odb_forward_log(level: i32, message: &str) {
    if level >= SPDLOG_WARN {
        if let Ok(mut d) = DIAGNOSTICS.lock() {
            if d.len() == DIAGNOSTICS_CAP {
                d.pop_front();
            }
            d.push_back((level, message.to_string()));
        }
    }
    if let Some(f) = LOG_SINK.get() {
        f(level, message);
    }
}

/// spdlog's `warn` level; `err` and `critical` are above it.
#[cfg(unix)]
const SPDLOG_WARN: i32 = 3;
#[cfg(unix)]
const DIAGNOSTICS_CAP: usize = 4096;

/// The warnings and errors libodb has logged since the last [`take_diagnostics`] /
/// [`clear_diagnostics`], oldest first, as (spdlog level, formatted "[WARNING ODB-0092] …" text).
///
/// ⛔ **Why this exists.** `utl::Logger::error` logs the message and then throws an exception whose
/// text is ONLY the code (`ODB-0421`), so a caller that reports the exception reports a bare code.
/// Worse, the readers log the actual input mistakes as WARNINGS prefixed `error:` (`ODB-0092 error:
/// unknown library cell referenced …`) and only then fail with a generic error (`ODB-0421 DEF parser
/// returns an error!`). The cause is in the log, never in the exception. Recording is independent of
/// where the log goes (stdout, events, nowhere); a capture (`log_capture_begin`) detaches the
/// forwarder, so what is logged inside one is in the captured text instead.
#[cfg(unix)]
static DIAGNOSTICS: std::sync::Mutex<std::collections::VecDeque<(i32, String)>> =
    std::sync::Mutex::new(std::collections::VecDeque::new());

/// Drain the recorded warnings and errors (see [`DIAGNOSTICS`]).
#[cfg(unix)]
pub fn take_diagnostics() -> Vec<(i32, String)> {
    DIAGNOSTICS.lock().map(|mut d| d.drain(..).collect()).unwrap_or_default()
}

/// Forget the recorded warnings and errors — at the start of an operation, so an earlier one's
/// warnings are never reported as the cause of a later failure.
#[cfg(unix)]
pub fn clear_diagnostics() {
    if let Ok(mut d) = DIAGNOSTICS.lock() {
        d.clear();
    }
}

// Second cxx bridge: machine-generated read accessors (scripts/generate-bindings.py). Kept in a
// separate module + bridge so the generator wholly owns it and never edits this hand-written file.
#[cfg(unix)]
mod generated_bridge;
#[cfg(unix)]
pub use generated_bridge::*;

// Third bridge: the generated setter surface, gated behind `gen-write` (L2/write governance).
#[cfg(all(unix, feature = "gen-write"))]
mod generated_write_bridge;
#[cfg(all(unix, feature = "gen-write"))]
pub use generated_write_bridge::*;

#[cfg(unix)]
pub use ffi::{
    add_guide, add_obstruction, block_bool_property, block_double_property, block_string_property, block_int_property, db_has_hierarchy, make_new_inst_name_beside, make_new_net_name_beside, create_inst_beside, connect_mod_net_of, buffer_to_inverters, destroy_pin_mod_net, same_owning_module, hierarchical_connect, dump_hierarchy, block_set_bool_property, module_create, mod_inst_create, create_inst_in_module, module_unreverse_lists, create_string_property, create_int_property, create_mod_inst_string_property, dump_modules, mod_bterm_create, bus_port_create, bus_port_set_member, module_reverse_mod_bterms, mod_iterm_create, mod_net_find_or_create, mod_net_connect, block_set_double_property,
    block_compute_core_area,
    ensure_gcell_grid, has_gcell_grid, gcell_reset_grid, gcell_reset_congestion_map,
    gcell_add_grid_pattern_x, gcell_add_grid_pattern_y, gcell_grid_x, gcell_grid_y,
    gcell_grid_pattern_x, gcell_grid_pattern_y, gcell_x_idx, gcell_y_idx,
    gcell_capacity, gcell_usage, gcell_layer_congestion, gcell_direction_congestion, block_name, block_set_core_area,
    block_set_core_area_from_rows, block_set_die_area, block_set_die_area_polygon, bterm_direction, bterm_net, bterm_x, bterm_y, check_3dblox, clear_guides, reverse_guides,
    eco_begin, eco_commit, eco_empty, eco_end, eco_undo,
    clear_obstructions, construct_unfolded_model,
    chip_block_create, chip_bump_create, chip_conn_create, chip_create, chip_inst_create,
    chip_net_create, chip_net_add_bump, chip_path_create, chip_region_create,
    chip_region_set_box, alignment_marker_rule_create, set_top_chip,
    bump_master_create, dbu_per_micron, fake_site_create, iterm_is_output_signal, bterm_first_pin_location, mterm_has_diff_area, mterm_has_gate_area, set_dbu_per_micron, lib_from_lef, tech_and_lib_from_lef, has_tech, new_db, tech_create,
    tech_from_lef,
    bterm_connect, connect, create_inst, create_net, disconnect, find_master, first_master_name, input_pin,
    inst_master, inst_x, inst_y, log_capture_begin, log_capture_end, net_of, nth_bterm_name, nth_inst_name, nth_iterm_name, num_bterms,
    num_insts, num_iterms, num_nets, num_obstructions, open_db, output_pin, place_bterm,
    swap_master, insert_buffer_before_loads, insert_buffer_after_driver, insert_buffer_before_load,
    visit_connected_pins, remove_buffer, eliminate_dead_logic, net_can_merge, swap_pins, make_new_inst_name, make_new_net_name,
    edit_log_start, edit_log_take, observer_log_start, observer_log_take,
    net_is_special, net_sigtype, nth_net_bterm, nth_net_iterm, nth_net_name, num_net_bterms,
    add_track_pattern_x, add_track_pattern_y, add_track_pattern_x_masked, add_track_pattern_y_masked,
    block_set_bus_delimiters, block_set_def_units, bterm_set_io_type, read_lef,
    num_net_iterms, read_def, set_inst_location, set_inst_orient, set_inst_location_orient, set_inst_placement_status, tech_use_min_spacing_obs, total_wire_length, net_wire_lengths, write_db,
    write_def, net_wire_def_text, OdbDb,
    clear_rows, nth_site_name, num_rows, num_sites, row_create, tech_manufacturing_grid,
    site_row_pattern_len, site_row_pattern_orient, site_row_pattern_site,
    block_cut_rows, block_cut_rows_at_blockages, group_get_type, has_one_site_master, nth_row_name, site_get_class, create_physical_inst, inst_bbox, master_placement_boundary, master_edge_type_names, master_edge_type_params, pwr_domain_elements, logic_port_direction, pwr_switch_records, level_shifter_records, upf_find, pwr_domain_create, pwr_domain_add_element, pwr_domain_add_power_switch, pwr_domain_add_isolation, pwr_domain_set_area, logic_port_create, pwr_switch_create, pwr_switch_add_in_supply_port, pwr_switch_add_control_port, pwr_switch_add_acknowledge_port, pwr_switch_add_on_state, pwr_switch_add_port_map, isolation_create, isolation_add_isolation_cell, level_shifter_create, level_shifter_add_element, level_shifter_add_exclude_element, level_shifter_add_instance, pwr_domain_area, region_create, region_set_type, region_add_boundary, group_create_in_region, group_set_type, group_add_inst, net_try_create, bterm_try_create, module_children_paths, inst_module_paths, inst_iterm_info, net_iterm_pairs, pwr_domain_isolations, pwr_domain_level_shifters, isolation_cell_masters, masters_in_lib_order, master_mterm_io, master_area, inst_try_create, tech_cell_edge_spacing_types, tech_cell_edge_spacing_params, ndr_create, ndr_layer_rule_set, ndr_layer_rule_layers, ndr_layer_rule_params, ndr_add_use_via, ndr_use_vias, ndr_use_via_rules, ndr_layer_rule_wire_exts, block_access_point_count, iterm_pref_access_points, iterm_access_points, iterm_access_point_count, bpin_access_points, net_guides, net_wire_decode, net_wire_decode_masks, net_wire_box_masks, layer_lef58_type, layer_string_properties, layer_rule_census, mpin_add_access_point, iterm_set_access_point, bpin_add_access_point, net_write_wire, block_create_via, block_set_gcell_grid, block_reset_gcell_grid, layer_min_enclosed_areas, mincutrule_cut_class_cuts, num_masters, nth_master_name, master_get_type,
    nth_row_bbox, nth_row_site, nth_row_orient, nth_row_direction, destroy_inst,
    inst_shapes, pin_obstruction_boxes, obstruction_boxes, fill_obstruction_boxes, blockage_boxes, swire_boxes, swire_box_masks, swire_box_nets, special_wire_boxes, special_sbox_records, special_sbox_record_nets, inst_master_box_records, inst_master_box_nets, lef_apply_macro_masks, sbox_set_layer_mask, special_via_records, special_via_record_nets, sbox_set_via_masks, wire_shape_type_name, marker_category_all_records, marker_category_all_layers, marker_category_all_source_nets, blockage_create, num_blockages, blockage_destroy,
    fill_create, num_fills, clear_fills, fill_records,
    num_layers, nth_layer_name, layer_direction, track_grid_x, track_grid_y,
    track_patterns_x, track_patterns_y, track_pattern_masks_x, track_pattern_masks_y, bterm_constraint_region,
    num_bterm_groups, nth_bterm_group, nth_bterm_group_ordered,
    blocked_regions_for_pins, fixed_bterm_shapes, obstruction_shapes_with_rules, bpin_shapes_with_rules, special_via_boxes,
    bterm_top_layer_grid, bterm_top_layer_grid_layer, bterm_top_layer_grid_is_rect,
    die_area_polygon, master_obstruction_boxes, master_obstruction_rules, master_pin_boxes, master_mterms, mterm_pin_boxes,
    mterm_pin_boxes_excluding_polygons, iterm_pin_polygons, net_new_swire, iterm_bool_property, mterm_bool_property, polygon_bloat, cts_merge_blockages, rdl_preprocess, mpin_boxes, inst_halo,
    net_destroy, iterm_get_id, bterm_get_id, inst_get_id, net_get_id, net_iterm_places, block_net_ids, insts_iterm_ids, layer_find_v55_spacing, layer_find_tw_spacing, layer_get_area, layer_v55_spacing_table, layer_two_widths_spacing_table, net_first_driver_term, net_swire_expanded_boxes, v54_spacing_rule_spacing, v54_spacing_rule_range, techvia_has_string_property, net_has_wire, layer_get_spacing_for, layer_min_area, tech_via_boxes, tech_via_layer, bpin_layer_boxes, bpin_layer_box_masks, region_boundaries, net_swire_shapes, net_swire_obstacles, num_v54_spacing_rules, v54_spacing_rule_eol, v54_spacing_rule_adjacent_cuts, v54_spacing_rule_adjacent_spacing, v54_spacing_rule_adjacent_except_same_pgnet, num_array_spacing_rules, array_spacing_rule_cut_class, array_spacing_rule_is_parallel_overlap, array_spacing_rule_is_long_array, array_spacing_rule_array_width, array_spacing_rule_cut_spacing, array_spacing_rule_cuts_spacing, num_cut_spacing_table_rules, cut_spacing_table_max_spacing, cut_spacing_table_spacing, cut_spacing_table_is_center_and_edge, cut_spacing_table_is_center_to_center, num_width_table_rules, width_table_rule_is_wrong_direction, width_table_rule_widths, techvialayerrule_rect, via_create_generated, swire_add_via, swire_add_box, swire_add_box_shaped, swire_add_box_octilinear, swire_clear_routed, bterm_create, bterm_create_pin, bterm_clear_unfixed_bpins, bterm_add_pin_box, bterm_destroy, layer_get_type,
    layer_thickness, mterm_antenna_gate_area, net_wire_area_on_layer, net_wire_perimeter_on_layer,
    nth_net_wire_layer, num_net_wire_layers,
    mterm_antenna_diff_area, layerantenna_diff_pwl_index, layerantenna_diff_pwl_ratio,
    layerantenna_num_diff_pwl,
    iterm_avg_xy, iterm_pin_boxes, iterm_shape_boxes, layer_name_by_number, net_wire_boxes, net_wire_shapes,
    gds_read, gds_write, gds_create_lib, gds_lib_name, gds_lib_units, gds_lib_set_units, gds_structure_names,
    gds_structure_create, gds_structure_destroy, gds_elements, gds_add,
    psm_tech_layers, psm_solve_inputs, psm_net, psm_net_names, psm_net_45, psm_short_inputs, psm_short_names, psm_write_error_file, dft_scan_replace, dft_write_scan_chains,
};
