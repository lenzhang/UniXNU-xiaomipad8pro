// SPDX-License-Identifier: MIT
// Child of the staged engine_handles test: pointers to arrays of textures that a function keeps, picks or makes,
// through the production AIR translation and the SPIR-V interpreter. The first two are the cases of
// yzddmr6/onepluspad-2pro-macos 133f2910, test_pointers_from_private_memory_reach_an_array and
// test_a_kept_pointer_reaches_an_array_the_function_made, on the harness of this file's parent.
use super::*;

const WIDTHS: [u32; 3] = [5, 9, 13];

fn check(name: &str, read: &str, runs: &[(u32, u32)]) {
    let bc = assemble(name, &array_width(name, 3, read)).expect("llvm-as");
    check_array_width(&bc, name, &WIDTHS, runs);
}

/// The function's own list: the argument's last image and its first.
const OWN: &str = "  %own = alloca [2 x ptr addrspace(1)], align 8
  %last = getelementptr [3 x ptr addrspace(1)], ptr %ts, i64 0, i64 2
  %a = load ptr addrspace(1), ptr %last, align 8
  %b = load ptr addrspace(1), ptr %ts, align 8
  store ptr addrspace(1) %a, ptr %own, align 8
  %own1 = getelementptr [2 x ptr addrspace(1)], ptr %own, i64 0, i64 1
  store ptr addrspace(1) %b, ptr %own1, align 8
  %odd = trunc i32 %k to i1
  %n = lshr i32 %k, 1
";

/// Index 0 and 2 are in the function's list, 1, 3 and 5 in the argument's.
const EITHER: [(u32, u32); 5] = [(0, 13), (1, 5), (2, 5), (3, 9), (5, 13)];

#[test]
fn pointers_kept_in_private_memory_reach_the_argument() {
    check(
        "kept",
        "  %kept = alloca [3 x { ptr, i32 }], align 8
  %second = getelementptr [3 x ptr addrspace(1)], ptr %ts, i64 0, i64 1
  %third = getelementptr [3 x ptr addrspace(1)], ptr %ts, i64 0, i64 2
  %k1 = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 1, i32 0
  %k2 = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 2, i32 0
  store ptr %ts, ptr %k2, align 8
  store ptr %second, ptr %k1, align 8
  store ptr %third, ptr %kept, align 8
  %at = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 %k, i32 0
  %place = load ptr, ptr %at, align 8
  %h = load ptr addrspace(1), ptr %place, align 8
  br label %use",
        &[(0, 13), (1, 9), (2, 5)],
    );
}

/// The field beside a kept pointer, read at an index of the thread's.
#[test]
fn a_kept_pointer_and_the_field_beside_it() {
    check(
        "beside",
        "  %kept = alloca [3 x { ptr, i32 }], align 8
  %third = getelementptr [3 x ptr addrspace(1)], ptr %ts, i64 0, i64 2
  %k1 = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 1, i32 0
  %k2 = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 2, i32 0
  store ptr %third, ptr %kept, align 8
  store ptr %ts, ptr %k1, align 8
  store ptr %ts, ptr %k2, align 8
  %n0 = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 0, i32 1
  %n1 = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 1, i32 1
  %n2 = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 2, i32 1
  store i32 0, ptr %n0, align 8
  store i32 1, ptr %n1, align 8
  store i32 0, ptr %n2, align 8
  %at = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 %k, i32 0
  %list = load ptr, ptr %at, align 8
  %nat = getelementptr [3 x { ptr, i32 }], ptr %kept, i32 0, i32 %k, i32 1
  %n = load i32, ptr %nat, align 8
  %place = getelementptr ptr addrspace(1), ptr %list, i32 %n
  %h = load ptr addrspace(1), ptr %place, align 8
  br label %use",
        &[(0, 13), (1, 9), (2, 5)],
    );
}

#[test]
fn a_kept_list_is_the_functions_own_or_the_arguments() {
    check(
        "lists",
        &format!(
            "{OWN}  %lists = alloca [2 x ptr addrspace(8)], align 8
  %mine = addrspacecast ptr %own to ptr addrspace(8)
  %theirs = addrspacecast ptr %ts to ptr addrspace(8)
  store ptr addrspace(8) %mine, ptr %lists, align 8
  %l1 = getelementptr [2 x ptr addrspace(8)], ptr %lists, i32 0, i32 1
  store ptr addrspace(8) %theirs, ptr %l1, align 8
  %which = and i32 %k, 1
  %l = getelementptr [2 x ptr addrspace(8)], ptr %lists, i32 0, i32 %which
  %list = load ptr addrspace(8), ptr %l, align 8
  %p = getelementptr ptr addrspace(1), ptr addrspace(8) %list, i32 %n
  %h = load ptr addrspace(1), ptr addrspace(8) %p, align 8
  br label %use"
        ),
        &EITHER,
    );
}

#[test]
fn a_chosen_list_is_the_functions_own_or_the_arguments() {
    check(
        "chosen",
        &format!(
            "{OWN}  %list = select i1 %odd, ptr %ts, ptr %own
  %p = getelementptr ptr addrspace(1), ptr %list, i32 %n
  %h = load ptr addrspace(1), ptr %p, align 8
  br label %use"
        ),
        &EITHER,
    );
}

#[test]
fn a_merged_list_is_the_functions_own_or_the_arguments() {
    check(
        "merged",
        &format!(
            "{OWN}  br i1 %odd, label %there, label %here
there:
  br label %here
here:
  %list = phi ptr [ %own, %entry ], [ %ts, %there ]
  %p = getelementptr ptr addrspace(1), ptr %list, i32 %n
  %h = load ptr addrspace(1), ptr %p, align 8
  br label %use"
        ),
        &EITHER,
    );
}

/// The same function without its own list keeps the argument where it is.
#[test]
fn a_table_alone_is_not_copied() {
    let read = "  %h = load ptr addrspace(1), ptr %e, align 8\n  br label %use";
    let bc = assemble("alone", &array_width("alone", 3, read)).expect("llvm-as");
    let a = ok(&bc, "alone", &m3());
    assert_eq!(uses(&a, "access.cell.store"), 0);
    check_array_width(&bc, "alone", &WIDTHS, &[(0, 5), (1, 9), (2, 13)]);
}
