// SPDX-License-Identifier: MIT
// Child of the staged engine_simd_matrix_forms test: every case of cases.py through the production
// AIR translation and the SPIR-V interpreter, word by word.
use super::*;

struct Row {
    name: String,
    library: String,
    kernel: String,
    local: [u32; 3],
    groups: [u32; 3],
    threadgroup: u32,
    before: BTreeMap<u32, Vec<u8>>,
    after: BTreeMap<u32, Vec<u8>>,
}

fn rows(prefixes: &[&str]) -> Vec<Row> {
    let text = std::fs::read_to_string(dir().join("ml-cases.txt")).expect("cases");
    let mut all: Vec<Row> = Vec::new();
    let three = |s: &str| -> [u32; 3] {
        let v: Vec<u32> = s.split(',').map(|n| n.parse().expect("size")).collect();
        [v[0], v[1], v[2]]
    };
    for line in text.lines() {
        let f: Vec<&str> = line.split(' ').collect();
        match f[0] {
            "case" => all.push(Row {
                name: f[1].into(),
                library: f[2].into(),
                kernel: f[3].into(),
                local: three(f[4]),
                groups: three(f[5]),
                threadgroup: f[6].parse().expect("bytes"),
                before: BTreeMap::new(),
                after: BTreeMap::new(),
            }),
            "in" => drop(all.last_mut().expect("case").before.insert(f[1].parse().expect("slot"), unhex(f[2]))),
            "want" => drop(all.last_mut().expect("case").after.insert(f[1].parse().expect("slot"), unhex(f[2]))),
            _ => {}
        }
    }
    all.retain(|r| prefixes.iter().any(|p| r.name.starts_with(p)));
    assert!(!all.is_empty(), "{prefixes:?}");
    all
}

/// The two ways the Direct engine runs a threadgroup: on whole 64-lane waves, or emulated; and the
/// 32-lane subgroup as a control. Both libraries, strict and fast.
fn check(prefixes: &[&str]) {
    let emulating = profile("lavapipe", DevicePolicy::default()).expect("profile");
    let mut all = tiers().to_vec();
    all.push(("emulated", emulating, Tier::Emulated, SubgroupSize::W32));
    let (mut runs, mut words, mut bad) = (0u32, 0usize, Vec::new());
    for maths in ["strict", "fast"] {
        for r in rows(prefixes) {
            let bc = std::fs::read(dir().join(format!("{maths}-{}.air", r.library))).expect("library");
            let threads = r.local.iter().product::<u32>();
            for (stem, p, _, subgroup) in &all {
                let what = format!("{maths} {} {stem}", r.name);
                if *stem != "emulated" && threads != 1 && threads % subgroup.lanes() != 0 {
                    continue;
                }
                let (plan, module) = match typed_module(&bc, &r.kernel, p) {
                    Ok(made) => made,
                    Err(e) => {
                        bad.push(format!("{what}: {e}"));
                        continue;
                    }
                };
                let c = Case {
                    buffers: r.before.iter().map(|(i, b)| (*i, b.clone(), vec![])).collect(),
                    ..Case::default()
                };
                let mut bound = resources(&c, &plan);
                for (axis, n) in [Axis::X, Axis::Y, Axis::Z].into_iter().zip(r.local) {
                    bound.spec.insert(SpecKey::LocalSize(axis), u64::from(n));
                }
                bound.spec.insert(SpecKey::FlatLocalSize, u64::from(threads));
                bound.spec.insert(SpecKey::TgLength(0), u64::from(r.threadgroup.next_multiple_of(16)));
                for order in [Order::Forward, Order::Reverse] {
                    let cfg = Config { workgroups: r.groups, subgroup: *subgroup, order, ..Config::default() };
                    runs += 1;
                    let out = match run(&module, &cfg, bound.clone()) {
                        Ok(done) => done.buffers,
                        Err(e) => {
                            bad.push(format!("{what} {order:?}: {e:?}"));
                            break;
                        }
                    };
                    for (at, (slot, before)) in r.before.iter().enumerate() {
                        let want = r.after.get(slot).unwrap_or(before);
                        let differ: Vec<usize> = (0..want.len() / 4).filter(|w| want[4 * w..4 * w + 4] != out[at][4 * w..4 * w + 4]).collect();
                        words += want.len() / 4;
                        if let Some(w) = differ.first() {
                            let word = |b: &[u8]| u32::from_le_bytes([b[4 * w], b[4 * w + 1], b[4 * w + 2], b[4 * w + 3]]);
                            bad.push(format!("{what} {order:?}: {} words of buffer {slot}, word {w} is {:08x}, not {:08x}", differ.len(), word(&out[at]), word(want)));
                        }
                    }
                }
            }
        }
    }
    eprintln!("{prefixes:?}: {runs} runs, {words} words, {} bad", bad.len());
    assert!(bad.is_empty(), "{}", bad.join("\n"));
}

#[test]
fn integers_of_other_widths() {
    check(&["i5_", "i6_", "i24_", "i40_"]);
}

#[test]
fn quantized_products_of_six_bits() {
    check(&["quantized_"]);
}

#[test]
fn products_in_private_tiles() {
    check(&["product_", "complex_product"]);
}

#[test]
fn padded_convolutions() {
    check(&["convolve."]);
}

#[test]
fn padded_convolutions_through_threadgroup_memory() {
    // 30 of the 150: the interpreter needs minutes for them all. backend.c has every one.
    check(&["convolve_blocked.00", "convolve_blocked.05", "convolve_blocked.10"]);
}

#[test]
fn pointers_that_start_before_the_buffer() {
    check(&["before_"]);
}

#[test]
fn private_variables_by_another_type() {
    check(&["ints_to_floats", "lanes_"]);
}

#[test]
fn reductions_to_an_index() {
    check(&["arg_", "past_the_end"]);
}

#[test]
fn quads_barriers_alignment() {
    // Not scatter_add: its atomics look their address up in the engine's table of buffers, which backend.c has.
    check(&["quads", "barriers", "aligned"]);
}
