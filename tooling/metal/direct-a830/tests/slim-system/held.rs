// SPDX-License-Identifier: MIT
// Child of the staged engine_pointer_cells test: tables of tables in constant memory (tables.metal and
// written AIR) through the production AIR translation and the SPIR-V interpreter.
use super::*;
use crate::library::{FunctionConstantValue, FunctionConstantValues};
use crate::metal::DataType;
use crate::pipeline::compile::LinkedSource;
use crate::pipeline::testing::{typed_module_linked, typed_module_specialized};

const LINE: [u32; 2] = [5, 6];
const SQUARE: [u32; 4] = [11, 12, 13, 14];

fn fixture(name: &str) -> Vec<u8> {
    let at = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src/tests/slim_system").join(name);
    std::fs::read(&at).unwrap_or_else(|e| panic!("{name}: {e}"))
}

/// The first buffer after `name` ran over `bufs`, the same on every profile; the others are unchanged.
fn answer(bc: &[u8], name: &str, bufs: &[Vec<u32>]) -> Vec<u32> {
    let mut first: Option<Vec<u32>> = None;
    for stem in PROFILES {
        let a = compile(bc, name, &p(stem)).unwrap_or_else(|e| panic!("{name} {stem}: {e}"));
        link_and_validate(&a, &p(stem)).unwrap_or_else(|e| panic!("{name} {stem}: {e}"));
        let (plan, m) = typed_module(bc, name, &p(stem)).expect("module");
        let got = ran(&plan, &m, bufs);
        assert_eq!(*first.get_or_insert_with(|| got.clone()), got, "{name} {stem}");
    }
    first.expect("a profile")
}

/// The first of `bufs` after `m` ran over them; the others are unchanged.
fn ran(plan: &Plan, m: &TypedModule, bufs: &[Vec<u32>]) -> Vec<u32> {
    let after = run_both(m, &resources(plan, bufs));
    assert_eq!(after[1..bufs.len()], bufs[1..], "inputs");
    after[0].clone()
}

/// Shape `i`'s points.
fn points(i: u32) -> &'static [u32] {
    [&LINE[..], &SQUARE[1..], &[]][i as usize]
}

fn threes() -> Vec<u32> {
    (0..THREADS).map(|t| t * 7 % 3).collect()
}

#[test]
fn a_table_of_tables() {
    let bc = fixture("tables.air");
    let input = threes();
    let want: Vec<u32> = input
        .iter()
        .map(|&d| {
            let shapes: &[u32] = [&[0, 1][..], &[1], &[2]][d as usize];
            shapes.iter().flat_map(|&s| points(s)).fold(0, |sum, p| sum * 3 + p)
        })
        .collect();
    assert_eq!(answer(&bc, "nested", &[vec![0; THREADS as usize], input]), want);
}

#[test]
fn a_held_null_is_null() {
    let bc = fixture("tables.air");
    let input = threes();
    let want: Vec<u32> = (0..THREADS)
        .zip(&input)
        .map(|(t, &s)| points(s).get(t as usize & 1).copied().unwrap_or(99))
        .collect();
    assert_eq!(answer(&bc, "nullable", &[vec![0; THREADS as usize], input]), want);
}

#[test]
fn a_held_pointer_meets_an_address_in_a_loop() {
    let bc = fixture("tables.air");
    let input = threes();
    let want: Vec<u32> = input
        .iter()
        .map(|&n| {
            let (mut p, mut sum) = (&SQUARE[..], 0u32);
            for i in 0..=n {
                sum = sum * 5 + p[i as usize & 1];
                p = points(i & 1);
            }
            sum
        })
        .collect();
    assert_eq!(answer(&bc, "walked", &[vec![0; THREADS as usize], input]), want);
}

#[test]
fn a_held_pointer_or_a_buffer() {
    let bc = fixture("tables.air");
    let input = threes();
    let want: Vec<u32> = (0..THREADS)
        .zip(&input)
        .map(|(t, &s)| if s == 0 { input[3 + (t as usize & 1)] } else { points(s & 1)[t as usize & 1] })
        .collect();
    assert_eq!(answer(&bc, "either", &[vec![0; THREADS as usize], input.clone()]), want);
}

/// `threes`, and two more for the threads that look ahead.
fn ahead() -> Vec<u32> {
    (0..THREADS + 2).map(|t| t * 7 % 3).collect()
}

#[test]
fn rows_copied_into_thread_memory() {
    let bc = fixture("tables.air");
    let input = ahead();
    let shape = |i: u32| (points(i & 1), [2, 3][i as usize & 1]);
    let want: Vec<u32> = (0..THREADS as usize)
        .map(|t| {
            let mine = [shape(input[t]), shape(input[t + 1])];
            mine[t & 1].0[(t >> 1) & 1] * 8 + mine[input[t + 2] as usize & 1].1
        })
        .collect();
    assert_eq!(answer(&bc, "copied", &[vec![0; THREADS as usize], input]), want);
}

#[test]
fn a_threads_own_list_of_held_pointers() {
    let bc = fixture("tables.air");
    let input = ahead();
    let lists = [&LINE[..], &SQUARE[..]];
    let want: Vec<u32> = (0..THREADS as usize)
        .map(|t| {
            let mut mine = [lists[input[t] as usize & 1], &SQUARE[2..], &LINE[..]];
            if input[t] > 1 {
                mine[input[t + 1] as usize] = lists[1];
            }
            mine[t % 3][input[t + 2] as usize & 1]
        })
        .collect();
    assert_eq!(answer(&bc, "listed", &[vec![0; THREADS as usize], input]), want);
}

/// A row named by a function constant: each value is its own shader, and without one there is none.
#[test]
fn a_table_row_a_function_constant_names() {
    let bc = fixture("tables.air");
    for stem in PROFILES {
        assert!(matches!(compile(&bc, "chosen", &p(stem)), Err(Error::NeedsInput(_))), "{stem}: no value");
        for (row, shape) in [(0u32, 0), (1, 1)] {
            let value = FunctionConstantValue::new(DataType::UInt, row.to_le_bytes().to_vec());
            let which = FunctionConstantValues::defaults().with_index(0, value);
            let (plan, m) = typed_module_specialized(&bc, "chosen", &p(stem), &which).expect("module");
            let want: Vec<u32> = (0..THREADS).map(|t| points(shape)[t as usize & 1]).collect();
            assert_eq!(ran(&plan, &m, &[vec![0; THREADS as usize]]), want, "{stem} row {row}");
        }
    }
}

/// A linked function reads its own module's tables.
#[test]
fn a_linked_function_reads_a_table_of_tables() {
    let (bc, functions) = (fixture("caller.air"), fixture("tables.air"));
    let none = FunctionConstantValues::defaults();
    let linked = [LinkedSource::new("first", &functions, &none)];
    let input: Vec<u32> = (0..THREADS).map(|t| t & 1).collect();
    let want: Vec<u32> = input.iter().map(|&s| points(s)[0]).collect();
    for stem in PROFILES {
        let (plan, m) = typed_module_linked(&bc, "calls_first", &p(stem), &linked).expect("module");
        assert_eq!(ran(&plan, &m, &[vec![0; THREADS as usize], input.clone()]), want, "{stem}");
    }
}

/// Shapes that name their points, one of which names the next. The case of yzddmr6/onepluspad-2pro-macos
/// 1266c4ef, `test_in_a_constant_table`, with its aggregate load written as two loads.
#[test]
fn a_table_that_names_itself() {
    let types = "%shape = type { i32, ptr addrspace(2), ptr addrspace(2) }
@line = internal addrspace(2) constant [2 x i32] [i32 5, i32 6]
@square = internal addrspace(2) constant [4 x i32] [i32 11, i32 12, i32 13, i32 14]
@shapes = internal addrspace(2) constant [3 x %shape] [
%shape { i32 2, ptr addrspace(2) @line, ptr addrspace(2) getelementptr ([3 x %shape], ptr addrspace(2) @shapes, i64 0, i64 1) },
%shape { i32 3, ptr addrspace(2) getelementptr ([4 x i32], ptr addrspace(2) @square, i64 0, i64 1), ptr addrspace(2) null }, %shape zeroinitializer]";
    let text = kernel(
        "itself",
        2,
        types,
        r#"entry:
  %at = zext i32 %t to i64
  %in = getelementptr i32, ptr addrspace(1) %b1, i64 %at
  %i = load i32, ptr addrspace(1) %in, align 4
  %s = getelementptr [3 x %shape], ptr addrspace(2) @shapes, i32 0, i32 %i
  %nextAt = getelementptr %shape, ptr addrspace(2) %s, i32 0, i32 2
  %next = load ptr addrspace(2), ptr addrspace(2) %nextAt, align 8
  %last = icmp eq ptr addrspace(2) %next, null
  %u = select i1 %last, ptr addrspace(2) %s, ptr addrspace(2) %next
  %pointsAt = getelementptr %shape, ptr addrspace(2) %u, i32 0, i32 1
  %points = load ptr addrspace(2), ptr addrspace(2) %pointsAt, align 8
  %none = icmp eq ptr addrspace(2) %points, null
  br i1 %none, label %store, label %read
read:
  %odd = and i32 %t, 1
  %p = getelementptr i32, ptr addrspace(2) %points, i32 %odd
  %v = load i32, ptr addrspace(2) %p, align 4
  br label %store
store:
  %r = phi i32 [ 0, %entry ], [ %v, %read ]
  %out = getelementptr i32, ptr addrspace(1) %b0, i64 %at
  store i32 %r, ptr addrspace(1) %out, align 4
  ret void
"#,
    );
    let bc = assemble("itself", &text).expect("llvm-as");
    let input = threes();
    // The first names the second, which names none; the third holds nothing.
    let want: Vec<u32> =
        (0..THREADS).zip(&input).map(|(t, &s)| if s == 2 { 0 } else { points(1)[t as usize & 1] }).collect();
    assert_eq!(answer(&bc, "itself", &[vec![0; THREADS as usize], input]), want);
}

/// The bytes of a held pointer are no Metal address, so a read of them as data is refused, as a table of
/// functions is.
#[test]
fn a_held_address_is_not_data() {
    let held = "@line = internal addrspace(2) constant [2 x i32] [i32 5, i32 6]
@lines = internal addrspace(2) constant [2 x { i64, ptr addrspace(2) }] [{ i64, ptr addrspace(2) } { i64 7, ptr addrspace(2) @line }, { i64, ptr addrspace(2) } { i64 8, ptr addrspace(2) @line }]";
    let read = |field: u32| {
        kernel(
            "data",
            1,
            held,
            &format!(
                "  %i = and i32 %t, 1
  %p = getelementptr [2 x {{ i64, ptr addrspace(2) }}], ptr addrspace(2) @lines, i32 0, i32 %i, i32 {field}
  %v = load i32, ptr addrspace(2) %p, align 8
  %at = zext i32 %t to i64
  %out = getelementptr i32, ptr addrspace(1) %b0, i64 %at
  store i32 %v, ptr addrspace(1) %out, align 4
  ret void
"
            ),
        )
    };
    let functions = kernel(
        "functions",
        1,
        "declare void @callee()\n@table = internal addrspace(2) constant [1 x ptr] [ptr @callee]",
        "  %f = load ptr, ptr addrspace(2) @table, align 8
  %none = icmp eq ptr %f, null
  %v = zext i1 %none to i32
  store i32 %v, ptr addrspace(1) %b0, align 4
  ret void
",
    );
    let beside = assemble("beside", &read(0)).expect("llvm-as");
    let want: Vec<u32> = (0..THREADS).map(|t| 7 + (t & 1)).collect();
    assert_eq!(answer(&beside, "data", &[vec![0; THREADS as usize]]), want);
    for (name, text) in [("data", read(1)), ("functions", functions)] {
        let bc = assemble(name, &text).expect("llvm-as");
        let err = compile(&bc, name, &p("moltenvk-m3")).err().unwrap_or_else(|| panic!("{name} compiled"));
        assert!(matches!(err, Error::Unsupported(_)), "{name}: {err}");
    }
}
