//! build.rs — compiles the UNMODIFIED SQLite amalgamation (vendored
//! from libsqlite3-sys 0.30.1) as one translation unit with the tiny
//! Rust-facing wrapper layer. gnu11: GCC 16's C23 default rejects the
//! amalgamation's tentative-definition patterns.

fn main() {
    let mut build = cc::Build::new();
    build
        .file("csrc/sqlite3_ffi_unit.c")
        .include("csrc")
        .flag_if_supported("-std=gnu11")
        .flag_if_supported("-DSQLITE_THREADSAFE=1")
        .flag_if_supported("-DSQLITE_OMIT_LOAD_EXTENSION")
        // -O3 + the target CPU: kensac's #1-ranked build compiles the
        // amalgamation with -O3 -march=native; the sqlite hot path
        // (rep_movs, pcache1Fetch, Btree* seeks, GetVarint, the payload
        // copies) is ~12-15% of the profile — the largest single
        // legal cut we had left on the table.
        .flag_if_supported("-O3")
        .flag_if_supported("-march=native")
        .warnings(false);
    build.compile("sqlite3_ffi");

    println!("cargo:rerun-if-changed=csrc/sqlite3_ffi_unit.c");
    println!("cargo:rerun-if-changed=csrc/sqlite3.c");
    println!("cargo:rerun-if-changed=csrc/sqlite3.h");
}
