// SPDX-License-Identifier: Apache-2.0
//! A `MASK` in DEF regular wiring belongs to the ONE shape it precedes; a shape with none has no
//! mask, whatever the shape before it carried.
//!
//! ⛔ **This pins OUR reading, not the reference as shipped.** The pinned upstream DEF reader sets
//! the wire's colour state at each `MASK` and never takes it back (but for the metal colour after a
//! technology via), so a mask runs on into later points, patches, paths and vias that have none, on
//! other layers too. Our read_def puts each mask back on its own shape
//! (`fix_def_mask_carry` in src/shim.cc).
use vyges_opendb_lib as odb;

const LEF: &str = "test/fixtures/def_masks.lef";
const DEF: &str = "test/fixtures/def_masks_partial.def";
const NETS: [&str; 7] = ["point", "path", "patch", "via", "ext", "virtual", "ruled"];

fn load(def: &str) -> cxx::UniquePtr<odb::OdbDb> {
    let db = odb::new_db();
    odb::read_lef(&db, LEF).expect("read_lef");
    odb::read_def(&db, def, "default").expect("read_def");
    db
}

fn tmp(tag: &str) -> String {
    std::env::temp_dir().join(format!("vyges_odb_def_partial_{tag}_{}.def", std::process::id())).to_string_lossy().into_owned()
}

/// The wiring as written to DEF, on one line, so an expectation reads as the DEF does.
fn wiring(db: &odb::OdbDb, net: &str) -> String {
    odb::net_wire_def_text(db, net, true).unwrap().split_whitespace().collect::<Vec<_>>().join(" ")
}

#[test]
fn a_mask_stays_on_the_shape_it_precedes() {
    let db = load(DEF);
    let want = [
        // a point with none between two that have one; the same mask twice is two masks
        ("point", "+ ROUTED M1 ( 50 50 ) MASK 1 ( 450 * ) ( 950 * ) MASK 2 ( 1450 * ) MASK 2 ( 1850 * )"),
        // the next path, on another layer, and a patch after that
        ("path", "+ ROUTED M1 ( 50 250 ) MASK 1 ( 450 * ) NEW M2 ( 450 250 ) ( * 850 ) NEW M1 ( 1200 250 ) RECT ( -25 -25 25 25 )"),
        ("patch", "+ ROUTED M1 ( 50 450 ) MASK 2 RECT ( -25 -25 25 25 ) ( 450 * )"),
        ("via", "+ ROUTED M1 ( 50 650 ) MASK 1 ( 450 * ) MASK 121 V12 ( * 850 ) NEW M1 ( 850 650 ) ( 1250 * ) V12"),
        ("ext", "+ ROUTED M1 ( 50 1050 0 ) MASK 2 ( 450 * 0 ) ( 850 * 25 )"),
        ("virtual", "+ ROUTED M1 ( 50 1250 ) MASK 1 ( 450 * ) VIRTUAL ( 850 1250 ) ( 1250 * )"),
    ];
    // a net with a rule: the db repeats the rule every 16 points, and a TAPER path has none
    let points: String = (0..18).map(|i| format!("( {} * ) ", 100 + 50 * i)).collect();
    let ruled = format!("+ ROUTED M1 ( 50 1450 ) MASK 1 {points}MASK 2 ( 1500 * ) NEW M2 TAPER ( 1500 1450 ) ( * 1650 )");
    let want = want.into_iter().chain([("ruled", ruled.as_str())]).collect::<Vec<_>>();
    let wrong: Vec<String> = want.iter().filter(|(n, w)| wiring(&db, n) != *w).map(|(n, w)| format!("{n}\n  read {}\n  want {w}", wiring(&db, n))).collect();
    assert!(wrong.is_empty(), "{} of {} nets:\n{}", wrong.len(), want.len(), wrong.join("\n"));
}

#[test]
fn a_partly_coloured_design_round_trips() {
    let db = load(DEF);
    let (first, second) = (tmp("first"), tmp("second"));
    odb::write_def(&db, &first).unwrap();
    let back = load(&first);
    for n in NETS {
        assert_eq!(wiring(&back, n), wiring(&db, n), "net {n}");
        assert_eq!(odb::net_wire_decode_masks(&back, n).unwrap(), odb::net_wire_decode_masks(&db, n).unwrap(), "net {n}");
    }
    odb::write_def(&back, &second).unwrap();
    assert_eq!(std::fs::read_to_string(&second).unwrap(), std::fs::read_to_string(&first).unwrap());
    let _ = (std::fs::remove_file(first), std::fs::remove_file(second));
}

/// Putting the masks back writes the wire again; its geometry must be what the reader made. The
/// same DEF with every mask taken out is not rewritten, so it is the reader's own wire.
#[test]
fn the_geometry_is_the_readers_own() {
    let text = std::fs::read_to_string(DEF).unwrap();
    let mut words: Vec<&str> = text.split(' ').collect();
    while let Some(i) = words.iter().position(|w| *w == "MASK") {
        words.drain(i..i + 2);
    }
    let plain = tmp("plain");
    std::fs::write(&plain, words.join(" ")).unwrap();
    let (db, bare) = (load(DEF), load(&plain));
    let _ = std::fs::remove_file(&plain);
    for n in NETS {
        assert_eq!(odb::net_wire_def_text(&db, n, false).unwrap(), odb::net_wire_def_text(&bare, n, false).unwrap(), "net {n}");
        assert!(!odb::net_wire_def_text(&bare, n, true).unwrap().contains("MASK"), "net {n}");
    }
}
