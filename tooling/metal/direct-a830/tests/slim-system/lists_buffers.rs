// SPDX-License-Identifier: MIT
// Child of the staged engine_buffer_table test: a list of buffers that is the function's own or the argument,
// through the production AIR translation and the SPIR-V interpreter. After the case
// test_a_kept_pointer_reaches_an_array_the_function_made of yzddmr6/onepluspad-2pro-macos 133f2910.
use super::*;

const OWN: &str = "  %own = alloca [2 x ptr addrspace(1)], align 8
  %last = getelementptr [3 x ptr addrspace(1)], ptr %1, i64 0, i64 2
  %a = load ptr addrspace(1), ptr %last, align 8
  %b = load ptr addrspace(1), ptr %1, align 8
  store ptr addrspace(1) %a, ptr %own, align 8
  %own1 = getelementptr [2 x ptr addrspace(1)], ptr %own, i64 0, i64 1
  store ptr addrspace(1) %b, ptr %own1, align 8
  %k = load i32, ptr addrspace(1) %0, align 4
  %which = and i32 %k, 1
  %n = lshr i32 %k, 1
";
const READ: &str = "  %one = load ptr addrspace(1), ptr addrspace(8) %p, align 8
  %word = load i32, ptr addrspace(1) %one, align 4
  %out = getelementptr i32, ptr addrspace(1) %0, i64 1
  store i32 %word, ptr addrspace(1) %out, align 4
  %mark = getelementptr i32, ptr addrspace(1) %one, i64 2
  store i32 %k, ptr addrspace(1) %mark, align 4
";

/// Each index, and the argument's element it must read and write.
const EITHER: [(u32, u32); 5] = [(0, 2), (1, 0), (2, 0), (3, 1), (5, 2)];

fn check(name: &str, body: &str) {
    let bc = assemble_text(name, &kernel(name, &format!("{OWN}{body}{READ}"))).expect("llvm-as");
    for (what, p) in encodings() {
        let a = compile(&bc, name, &p).unwrap_or_else(|e| panic!("{what}: {e}"));
        link_and_validate(&a, &p).unwrap_or_else(|e| panic!("{what}: {e}"));
        let (plan, m) = typed_module(&bc, name, &p).expect("module");
        for (k, element) in EITHER {
            let res = Resources { buffers: buffers(k), push: push_bytes(&plan), spec: Default::default() };
            let out = run(&m, &Config::default(), res).unwrap_or_else(|e| panic!("{what} {k}: {e:?}"));
            assert_eq!(word(&out.buffers[0], 4), word(&element_bytes(element), 0), "{what} {k}");
            for other in 0..COUNT {
                let mut want = element_bytes(other);
                if other == element {
                    want[8..12].copy_from_slice(&k.to_le_bytes());
                }
                assert_eq!(out.buffers[1 + other as usize], want, "{what} {k}: buffer {other}");
            }
        }
    }
}

#[test]
fn a_kept_list_is_the_functions_own_or_the_arguments() {
    check(
        "lists",
        "  %lists = alloca [2 x ptr addrspace(8)], align 8
  %mine = addrspacecast ptr %own to ptr addrspace(8)
  %theirs = addrspacecast ptr %1 to ptr addrspace(8)
  store ptr addrspace(8) %mine, ptr %lists, align 8
  %l1 = getelementptr [2 x ptr addrspace(8)], ptr %lists, i32 0, i32 1
  store ptr addrspace(8) %theirs, ptr %l1, align 8
  %l = getelementptr [2 x ptr addrspace(8)], ptr %lists, i32 0, i32 %which
  %list = load ptr addrspace(8), ptr %l, align 8
  %p = getelementptr ptr addrspace(1), ptr addrspace(8) %list, i32 %n
",
    );
}

#[test]
fn a_chosen_list_is_the_functions_own_or_the_arguments() {
    check(
        "chosen",
        "  %odd = trunc i32 %k to i1
  %pick = select i1 %odd, ptr %1, ptr %own
  %list = addrspacecast ptr %pick to ptr addrspace(8)
  %p = getelementptr ptr addrspace(1), ptr addrspace(8) %list, i32 %n
",
    );
}
