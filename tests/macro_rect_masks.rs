// SPDX-License-Identifier: Apache-2.0
//! A macro's `RECT MASK n` reads back on its box (`dbBox::getLayerMask`), and the cell metal of
//! placed instances comes out placed, with its mask and net.
//!
//! ⛔ **This pins OUR fix, not the reference as shipped.** The rule as written (LEF 5.8): a PIN
//! PORT or OBS rectangle may name the mask of a multi-patterned layer it is drawn on. The pinned
//! upstream LEF reader parses the number and drops it, so every cell box reads back as mask 0.
//! Our LEF read sets it afterwards (`fix_macro_rect_masks` in src/shim.cc). Carried, not
//! upstreamed (colour support is out of upstream's scope); the -vyges OpenROAD build carries the
//! same fix, so that build is the reference this field is scored against.
use vyges_opendb_lib as odb;

const LEF: &str = "test/fixtures/macro_masks.lef";
const DEF: &str = "test/fixtures/macro_masks.def";

fn load() -> cxx::UniquePtr<odb::OdbDb> {
    let db = odb::new_db();
    odb::read_lef(&db, LEF).expect("read_lef");
    odb::read_def(&db, DEF, "default").expect("read_def");
    db
}

/// (x0, y0, x1, y1, mask, obstruction, net) per M1 record, sorted.
fn cell_metal(db: &odb::OdbDb) -> Vec<(i64, i64, i64, i64, i64, bool, String)> {
    let r = odb::inst_master_box_records(db).unwrap();
    let n = odb::inst_master_box_nets(db).unwrap();
    assert_eq!(r.len(), 7 * n.len(), "one net per record");
    let mut v: Vec<_> = r.as_chunks::<7>().0.iter().zip(n).map(|(c, net)| (c[1], c[2], c[3], c[4], c[5], c[6] != 0, net)).collect();
    v.sort();
    v
}

#[test]
fn a_macro_rect_mask_reads_back_on_its_box_placed_by_the_instance() {
    let db = load();
    let s = String::new;
    let n = || "n".to_string();
    assert_eq!(cell_metal(&db), vec![
        // u1 at (300, 0) N: the cell's coordinates shifted
        (400, 25, 500, 75, 2, false, n()),
        (400, 125, 500, 175, 0, false, n()),
        (400, 825, 500, 875, 1, false, s()),     // pin END (a keyword as a name), unconnected
        (500, 25, 600, 75, 1, false, n()),
        (550, 325, 650, 375, 1, true, s()),
        (550, 525, 650, 575, 0, true, s()),
        // u2 at (1000, 0) FN: mirrored about the cell's vertical axis, x' = 1000 + 400 - x
        (1050, 325, 1150, 375, 1, true, s()),
        (1050, 525, 1150, 575, 0, true, s()),
        (1100, 25, 1200, 75, 1, false, n()),
        (1200, 25, 1300, 75, 2, false, n()),
        (1200, 125, 1300, 175, 0, false, n()),
        (1200, 825, 1300, 875, 1, false, s()),
    ]);
}

/// The mask is part of the box: it survives a write and read of the .odb, and applying the LEF
/// again sets nothing (every RECT MASK box already has its mask), while a LEF whose rectangle
/// matches no box is counted, not guessed onto another box.
#[test]
fn the_mask_survives_the_odb_and_a_second_apply_sets_nothing() {
    let db = load();
    let path = std::env::temp_dir().join(format!("vyges_odb_macro_masks_{}.odb", std::process::id()));
    odb::write_db(&db, path.to_str().unwrap()).unwrap();
    let back = odb::open_db(path.to_str().unwrap()).unwrap();
    let _ = std::fs::remove_file(&path);
    assert_eq!(cell_metal(&back), cell_metal(&db));
    assert_eq!(odb::lef_apply_macro_masks(&back, LEF).unwrap(), vec![0, 4]);
    let other = std::env::temp_dir().join(format!("vyges_odb_macro_masks_{}.lef", std::process::id()));
    std::fs::write(&other, "MACRO CM\n  OBS\n    LAYER M1 ;\n      RECT MASK 2 0.25 0.525 0.35 0.576 ;\n  END\nEND CM\n").unwrap();
    assert_eq!(odb::lef_apply_macro_masks(&back, other.to_str().unwrap()).unwrap(), vec![0, 1]);
    std::fs::write(&other, "MACRO CM\n  OBS\n    LAYER M1 ;\n      RECT MASK 2 0.25 0.525 0.35 0.575 ;\n  END\nEND CM\n").unwrap();
    assert_eq!(odb::lef_apply_macro_masks(&back, other.to_str().unwrap()).unwrap(), vec![1, 0], "the uncoloured obstruction takes it");
    let _ = std::fs::remove_file(&other);
    assert!(cell_metal(&back).contains(&(550, 525, 650, 575, 2, true, String::new())));
}
