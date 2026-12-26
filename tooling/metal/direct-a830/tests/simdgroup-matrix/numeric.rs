// SPDX-License-Identifier: MIT
// Child of the staged engine_simd_matrix_forms test, sharing its production
// compilation, root-table, push-constant and interpreter setup.
use super::*;

fn fixture(name: &str) -> Vec<u8> {
    std::fs::read(dir().join(name)).unwrap()
}

fn replay(bc: &[u8], c: &Case, expected: &[u8]) {
    for (stem, profile, tier, subgroup) in tiers() {
        let (plan, module) = typed_module(bc, &c.kernel, &profile)
            .unwrap_or_else(|e| panic!("{} {stem}: {e:?}", c.name));
        if c.kernel.contains("mma") {
            assert_eq!(plan.simd.1, tier);
        }
        let bindings = resources(c, &plan);
        for order in [Order::Forward, Order::Reverse] {
            let cfg = Config {
                workgroups: [1, 1, 1],
                subgroup,
                order,
                ..Config::default()
            };
            let label = format!("{} {stem} {order:?}", c.name);
            let out = run(&module, &cfg, bindings.clone())
                .unwrap_or_else(|e| panic!("{label}: {e:?}"))
                .buffers;
            let dest = if c.members.is_empty() {
                assert_eq!(out[0], c.buffers[0].1, "{label}: input");
                1
            } else {
                // Argument table, root table, sink and status precede members.
                assert!(out[3].iter().all(|b| *b == 0), "{label}: residency miss");
                if c.members.len() > 1 {
                    assert_eq!(out[4], c.members[0].0, "{label}: input member");
                }
                3 + c.members.len()
            };
            let actual = &out[dest];
            assert_eq!(actual.len(), expected.len(), "{label}: output size");
            if let Some(i) = actual.iter().zip(expected).position(|(a, b)| a != b) {
                panic!("{label}: byte {i} got {} expected {}", actual[i], expected[i]);
            }
        }
        eprintln!("{} {stem} both orders, {} bytes exact", c.name, expected.len());
    }
}

#[test]
fn scalar_forms() {
    let bc = fixture("forms.air");
    let answers = String::from_utf8(fixture("oracle.txt")).unwrap();
    let mut answers: BTreeMap<_, _> = answers
        .lines()
        .map(|s| {
            let (name, hex) = s.split_once(' ').unwrap();
            (name, unhex(hex))
        })
        .collect();
    let forms = cases();
    assert_eq!(forms.len(), 12);
    for c in forms {
        let answer = answers.remove(c.name.as_str()).expect("scalar result");
        let stored = if c.members.is_empty() {
            &c.buffers[1].2
        } else {
            &c.members.last().unwrap().1
        };
        assert_eq!(&answer, stored, "{}: scalar vs saved reference", c.name);
        replay(&bc, &c, &answer);
    }
    assert!(answers.is_empty());
}
