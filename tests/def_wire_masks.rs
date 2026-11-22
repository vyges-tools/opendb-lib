// SPDX-License-Identifier: Apache-2.0
//! A coloured net's wiring round-trips through DEF with every mask (OpenROAD #12271).
//!
//! ⛔ **This pins OUR fix, not the reference as shipped.** The rule as written (DEF 5.8 regular
//! wiring): after a path's first point, each point, via and patch may carry the mask of the shape
//! it adds: `[MASK n] ( x y [ext] )`, `[MASK tcb] via`, `[MASK n] RECT ( ... )`. The pinned upstream
//! writer emits a coloured patch as `RECT MASK <raw byte>`, which read_def rejects, drops every
//! other point mask and every mask on a point with an extension. Our write_def writes the wiring of
//! each coloured net again from the db (`fix_def_coloured_wiring` in src/shim.cc); uncoloured nets
//! keep upstream's text. Delete this ⛔ when upstream writes these itself: the expectations stay.
use vyges_opendb_lib as odb;

const LEF: &str = "test/fixtures/def_masks.lef";
const DEF: &str = "test/fixtures/def_masks.def";

fn load(def: &str) -> cxx::UniquePtr<odb::OdbDb> {
    let db = odb::new_db();
    odb::read_lef(&db, LEF).expect("read_lef");
    odb::read_def(&db, def, "default").expect("read_def");
    db
}

fn tmp(tag: &str) -> String {
    std::env::temp_dir().join(format!("vyges_odb_def_masks_{tag}_{}.def", std::process::id())).to_string_lossy().into_owned()
}

fn masks(db: &odb::OdbDb, net: &str) -> (Vec<String>, Vec<i32>) {
    (odb::net_wire_decode(db, net).unwrap(), odb::net_wire_decode_masks(db, net).unwrap())
}

#[test]
fn a_coloured_net_round_trips_through_def_with_every_mask() {
    let db = load(DEF);
    let first = tmp("first");
    odb::write_def(&db, &first).unwrap();
    let text = std::fs::read_to_string(&first).unwrap();
    assert!(!text.contains("RECT MASK"), "the patch mask goes before RECT:\n{text}");
    assert!(text.contains("MASK 1 RECT ( -25 -25 25 25 )"), "{text}");
    assert!(text.contains("MASK 1 ( 450 * ) MASK 1 ( 950 * )"), "both point masks, spaced:\n{text}");
    assert!(text.contains("MASK 2 ( 950 * 0 )"), "a point with an extension keeps its mask:\n{text}");
    assert!(text.contains("( 950 450 ) ( * 850 ) + WEIGHT 2"), "an uncoloured net keeps upstream's text:\n{text}");
    assert!(text.contains(" + SOURCE USER"), "a coloured net keeps its trailing properties:\n{text}");

    let back = load(&first);
    for net in ["a", "b", "c"] {
        assert_eq!(masks(&back, net), masks(&db, net), "net {net}");
    }
    // a fixpoint: writing what was read back gives the same text
    let second = tmp("second");
    odb::write_def(&back, &second).unwrap();
    assert_eq!(std::fs::read_to_string(&second).unwrap(), text);
    let _ = std::fs::remove_file(first);
    let _ = std::fs::remove_file(second);
}

/// The wiring writer prints exactly what upstream prints for a net with no colour, so only the
/// colours differ where it replaces upstream's text: every net of a routed design, uncoloured,
/// compared with the DEF upstream wrote.
#[test]
fn the_wiring_writer_matches_upstream_on_uncoloured_nets() {
    let db = odb::open_db("test/fixtures/counter.odb").expect("read");
    let out = tmp("counter");
    odb::write_def(&db, &out).unwrap();
    let text = std::fs::read_to_string(&out).unwrap();
    let _ = std::fs::remove_file(&out);
    let mut checked = 0;
    for i in 0..odb::num_block_get_nets(&db) {
        let net = odb::nth_block_get_nets(&db, i);
        let w = odb::net_wire_def_text(&db, &net, false).unwrap();
        if w.is_empty() {
            continue;
        }
        assert!(text.contains(&format!("    - {net}")), "{net}");
        assert!(text.contains(&w), "net {net}: ours\n{w}\nnot in upstream's DEF");
        checked += 1;
    }
    assert!(checked > 20, "only {checked} routed nets compared");
}
