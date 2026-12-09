// SPDX-License-Identifier: Apache-2.0
//! A coloured net's wiring written to DEF: upstream's own writer, byte for byte.
//!
//! Our write_def is the pinned odb DEF writer with nothing after it. Up to the f11b4276 pin we
//! rewrote each coloured net's wiring (`fix_def_coloured_wiring`, OpenROAD #12271) because the
//! writer then lost masks; upstream fixed the writer (#12169, #12461) and the rewrite was retired at
//! the b6cfa691 pin (decision 2026-12-09) so our DEF matches upstream's exactly. These expectations
//! are upstream's output, and each rule they rest on is stated where it is used.
//!
//! The rules of upstream's regular-wiring writer (DEF 5.8 or later, our write_def's default):
//! - a net entry is `    - <name>`, its connections, ` + USE <type>` (always written, SIGNAL by
//!   default), then the wiring, then SOURCE / FIXEDBUMP / WEIGHT / PROPERTY, then ` ;`;
//! - a path starts `\n      + ROUTED <layer>` (the first, or a change of wire type), else
//!   `\n      NEW <layer>`; its point count starts again at zero;
//! - a point, via or patch counts one; when the count reaches a multiple of 8 the writer starts a
//!   new line with `\n    ` BEFORE writing that element;
//! - a path's first point is written in full and never with a mask; a later point writes ` MASK n`
//!   before it when it has a colour, EXCEPT right after the line break, where it writes `MASK n`
//!   with no leading space (so a wrapped coloured point reads `\n    MASK n ( ... )`);
//! - a later point repeats an unchanged coordinate as `*` (both, `( * * ext )`, only with an
//!   extension);
//! - a via is written ` [MASK tcb ]<name>`, and a patch ` [MASK n ]RECT ( dx1 dy1 dx2 dy2 ) `
//!   (note the trailing space): both keep their leading space after a line break, so a wrapped
//!   coloured via or patch reads `\n     MASK ...` (five spaces).
use vyges_opendb_lib as odb;

const LEF: &str = "test/fixtures/def_masks.lef";
const DEF: &str = "test/fixtures/def_masks.def";

/// The NETS section upstream writes for `def_masks.def` (as read by our read_def).
/// Net `d` is there for the line-break rules: its 8th point is coloured, its 16th element is a
/// coloured via, and on its second path the 8th element is a coloured patch.
const WANT_NETS: &str = "NETS 4 ;
    - a + USE SIGNAL
      + ROUTED M1 ( 50 50 ) MASK 1 ( 450 * ) MASK 1 ( 950 * ) MASK 121 V12
      NEW M2 ( 950 50 ) MASK 2 ( * 450 ) MASK 2 ( * 850 )
      NEW M1 ( 50 250 0 ) MASK 2 ( 950 * 0 )
      NEW M1 ( 1200 250 ) MASK 1 RECT ( -25 -25 25 25 )  ;
    - b + USE SIGNAL
      + ROUTED M1 ( 50 450 ) ( 950 * ) V12
      NEW M2 ( 950 450 ) ( * 850 ) + WEIGHT 2 ;
    - c + USE SIGNAL
      + ROUTED M2 ( 1450 50 ) MASK 1 ( * 950 ) + SOURCE USER ;
    - d + USE SIGNAL
      + ROUTED M1 ( 50 650 ) ( 150 * ) ( 250 * ) ( 350 * ) ( 450 * ) ( 550 * ) ( 650 * )
    MASK 2 ( 750 * ) ( 850 * ) ( 950 * ) ( 1050 * ) ( 1150 * ) ( 1250 * ) ( 1350 * ) ( 1450 * )
     MASK 121 V12
      NEW M2 ( 1450 650 ) ( * 750 ) ( * 850 ) ( * 950 ) ( * 1050 ) ( * 1150 ) ( * 1250 )
     MASK 1 RECT ( -25 -25 25 25 )  ;
END NETS";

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

/// The NETS section of a DEF, `NETS` through `END NETS`.
fn nets_section(text: &str) -> &str {
    let a = text.find("\nNETS ").expect("a NETS section") + 1;
    let b = text[a..].find("END NETS").expect("END NETS") + a + "END NETS".len();
    &text[a..b]
}

#[test]
fn coloured_wiring_is_written_as_upstream_writes_it() {
    let db = load(DEF);
    let out = tmp("exact");
    odb::write_def(&db, &out).unwrap();
    let text = std::fs::read_to_string(&out).unwrap();
    let _ = std::fs::remove_file(&out);
    assert_eq!(nets_section(&text), WANT_NETS, "whole DEF:\n{text}");
    // the line-break rules on their own, so a failure names the rule
    assert!(text.contains(" ( 650 * )\n    MASK 2 ( 750 * )"), "a wrapped coloured point: no space before MASK");
    assert!(text.contains(" ( 1450 * )\n     MASK 121 V12"), "a wrapped coloured via keeps its space");
    assert!(text.contains(" ( * 1250 )\n     MASK 1 RECT ( -25 -25 25 25 )  ;"), "a wrapped coloured patch keeps its space");
}

#[test]
fn a_coloured_net_round_trips_through_def_with_every_mask() {
    let db = load(DEF);
    let first = tmp("first");
    odb::write_def(&db, &first).unwrap();
    let text = std::fs::read_to_string(&first).unwrap();
    let back = load(&first);
    for net in ["a", "b", "c", "d"] {
        assert_eq!(masks(&back, net), masks(&db, net), "net {net}");
    }
    // a fixpoint: writing what was read back gives the same text
    let second = tmp("second");
    odb::write_def(&back, &second).unwrap();
    assert_eq!(std::fs::read_to_string(&second).unwrap(), text);
    let _ = std::fs::remove_file(first);
    let _ = std::fs::remove_file(second);
}
