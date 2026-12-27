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
        if c.kernel.contains("mma") || c.kernel == "pairs" {
            assert_eq!(plan.simd.1, tier);
        }
        let mut bindings = resources(c, &plan);
        let threads = match c.kernel.as_str() {
            "bias" | "reductions" => (expected.len() / 16) as u64,
            "rect_mma" => 64,
            _ => 32,
        };
        bindings.spec.insert(SpecKey::LocalSize(Axis::X), threads);
        bindings.spec.insert(SpecKey::FlatLocalSize, threads);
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
            if c.kernel == "rounding" {
                for (i, (got, want)) in actual
                    .chunks_exact(4)
                    .zip(expected.chunks_exact(4))
                    .enumerate()
                {
                    let is_nan = |v: &[u8]| f32::from_le_bytes(v.try_into().unwrap()).is_nan();
                    assert!(
                        got == want || (is_nan(got) && is_nan(want)),
                        "{label}: float {i}: {got:?} != {want:?}"
                    );
                }
            } else if let Some(i) = actual.iter().zip(expected).position(|(a, b)| a != b) {
                panic!(
                    "{label}: byte {i} got {} expected {}",
                    actual[i], expected[i]
                );
            }
        }
        eprintln!(
            "{} {stem} both orders, {} bytes exact",
            c.name,
            expected.len()
        );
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

fn f32s(values: impl IntoIterator<Item = f32>) -> Vec<u8> {
    values.into_iter().flat_map(f32::to_le_bytes).collect()
}

fn buffers(air: &str, kernel: &str, name: &str, input: Vec<u8>, expected: Vec<u8>) {
    let case = Case {
        name: name.into(),
        kernel: kernel.into(),
        buffers: vec![(0, input, vec![]), (1, vec![0xa5; expected.len()], vec![])],
        ..Case::default()
    };
    replay(&fixture(air), &case, &expected);
}

#[test]
fn lane_pairs() {
    // Enumerate 4x4 quadrants, then rows and neighbours inside each.
    let mut cells = Vec::new();
    for top in [0, 4] {
        for left in [0, 4] {
            for r in top..top + 4 {
                for c in left..left + 4 {
                    cells.push(((1 + r) * 11 + 2 + c) as f32);
                }
            }
        }
    }
    buffers(
        "probes.air",
        "pairs",
        "padded pairs",
        f32s((0..100).map(|i| i as f32)),
        f32s(cells),
    );
}

#[test]
fn shifted_window() {
    buffers(
        "windows.air",
        "window",
        "negative intermediate GEP",
        f32s((1..=36).map(|i| i as f32)),
        f32s((0..32).map(|i| (1 + i + i % 2) as f32)),
    );
}

#[test]
fn mixed_precision() {
    // Eight minimum-normal half increments survive in a float accumulator.
    // Narrowing either the intermediate or final sum to half loses them all.
    let factors = [0x0400u16; 64]
        .into_iter()
        .chain([0x3c00; 64])
        .flat_map(u16::to_le_bytes)
        .collect();
    let c = Case {
        kernel: "ab_f16_f32_mma".into(),
        name: "small increments".into(),
        members: vec![(factors, vec![]), (f32s([1.; 64]), vec![])],
        ..Case::default()
    };
    replay(&fixture("forms.air"), &c, &f32s([1. + 8. / 16384.; 64]));
}

#[test]
fn final_bounds() {
    // Use the actual argument-buffer block. A final read just beyond the
    // resident member returns zero. A short output diverts one write.
    for (src, dst) in [(64, 64), (63, 64), (64, 63)] {
        let input = f32s((1..=src).map(|i| i as f32));
        let mut expected = vec![0xa5; 64 * 4];
        expected.extend(f32s(
            (1..=dst).map(|i| if i <= src { i as f32 } else { 0.0 }),
        ));
        let c = Case {
            kernel: "ab_f32_load_dyn".into(),
            name: format!("contained {src} to {dst}"),
            members: vec![(input, vec![]), (vec![0xa5; expected.len()], vec![])],
            immediate: Some(vec![0; 12]),
            ..Case::default()
        };
        replay(&fixture("forms.air"), &c, &expected);
    }
}

#[test]
fn padded_convolution() {
    let plane: Vec<_> = (0..32).map(|i| (i * 7 % 23) as f32 - 9.).collect();
    let weights = [1., -3., 5., -2., 0.5, 4.];
    // Scatter each source into its valid destinations, independently of
    // the kernel's gather from a signed window origin.
    let mut dst = [0f32; 32];
    for (i, &v) in plane.iter().enumerate() {
        for (k, &w) in weights.iter().enumerate() {
            let y = i / 8 + 1 - k / 3;
            let x = i % 8 + 2 - k % 3;
            if y < 4 && x < 8 {
                dst[8 * y + x] += w * v;
            }
        }
    }
    buffers(
        "probes.air",
        "padded",
        "asymmetric 2x3",
        f32s(plane.into_iter().chain(weights)),
        f32s(dst),
    );
}

#[test]
fn shuffle_argmax() {
    for winners in [[0, 0], [31, 31], [7, 23]] {
        let mut input = [-90i32; 32];
        for pos in winners {
            input[pos] = -1;
        }
        let max = input.iter().max().unwrap();
        let winner = input.iter().position(|x| x == max).unwrap();
        let edges = (0u32..32).flat_map(|i| [i.saturating_sub(1), if i == 31 { i } else { i + 1 }]);
        let want = edges
            .chain([winner as u32])
            .flat_map(u32::to_le_bytes)
            .collect();
        buffers(
            "probes.air",
            "maxima",
            &format!("argmax {winners:?}"),
            input.into_iter().flat_map(i32::to_le_bytes).collect(),
            want,
        );
    }
}

#[test]
fn private_complex() {
    let x: Vec<_> = (0..39)
        .map(|i| [(i * 5 % 11 + 1) as f32, (i * 3 % 13 + 1) as f32])
        .collect();
    let answer = (0..32).flat_map(|t| {
        let p = (t + x[t][0] as usize) % 4;
        let [a, b] = x[t + p];
        let [c, d] = x[35 + p];
        [a * c - b * d, a * d + b * c]
    });
    buffers(
        "probes.air",
        "products",
        "complex via private uint2",
        f32s(x.iter().flatten().copied()),
        f32s(answer),
    );
}

#[test]
fn fused_and_separate() {
    let eps = f32::EPSILON;
    let (b, c) = (1. - eps, -1.);
    let mut x = [1. + eps; 32];
    x[1] = f32::NAN;
    x[2] = f32::INFINITY;
    x[3] = f32::NEG_INFINITY;
    assert_eq!(x[0].mul_add(b, c), -eps * eps);
    assert_eq!(x[0] * b + c, 0.);
    buffers(
        "probes.air",
        "rounding",
        "fused / separate",
        f32s(x.into_iter().chain([b, c])),
        f32s(x.into_iter().flat_map(|a| [a.mul_add(b, c), a * b + c])),
    );
}

#[test]
fn w223_bias_windows() {
    // One half4 per invocation. Use unique exactly representable biases.
    // Each detector uses the same affected network with a different signal.
    for (name, n, seed) in [
        ("face", 128, 0),
        ("animals", 128, 19),
        ("human", 128, 41),
        ("objectness", 8, 73),
        ("instance mask", 16, 99),
    ] {
        let codes = (0..n).map(|i| ((i + seed) % 128) as u16);
        let input = codes
            .clone()
            .flat_map(|v| (0x3c00 + 8 * v).to_le_bytes())
            .collect();
        let answer = f32s(codes.map(|v| 1.0 + f32::from(v) / 128.));
        buffers("windows.air", "bias", name, input, answer);
    }
}

// The interpreter has no Sin/Exp/Pow or combined-sampler implementation.
// Check the real linked instructions, keeping scalar controls separate.
fn glsl(air: &str, kernel: &str) -> Vec<u32> {
    use crate::pipeline::testing::{compile, link_and_validate};
    let bc = fixture(air);
    let profile = &tiers()[0].1;
    let artifact = compile(&bc, kernel, profile).expect("compile");
    let (_, words) = link_and_validate(&artifact, profile).expect("link and validate");
    let mut ops = Vec::new();
    // Track the actual centre calculation. Counting Floor alone would
    // also accept floor(x) / width, which still samples the texel edge.
    let mut halves = std::collections::BTreeSet::new();
    let mut floors = std::collections::BTreeSet::new();
    let mut centred = false;
    let mut rest = &words[5..];
    while !rest.is_empty() {
        let count = (rest[0] >> 16) as usize;
        assert!(count > 0);
        use crate::spv::Op;
        let op = rest[0] & 0xffff;
        let inst = &rest[..count];
        if op == Op::ExtInst as u32 {
            ops.push(inst[4]);
            if inst[4] == 8 {
                floors.insert(inst[2]);
            }
        }
        if (op == Op::Constant as u32 && inst[3] == 0.5f32.to_bits())
            || (op == Op::ConstantComposite as u32
                && inst[3..].iter().all(|id| halves.contains(id)))
        {
            halves.insert(inst[2]);
        }
        if op == Op::FAdd as u32 {
            centred |= (floors.contains(&inst[3]) && halves.contains(&inst[4]))
                || (floors.contains(&inst[4]) && halves.contains(&inst[3]));
        }
        rest = &rest[count..];
    }
    if kernel == "matting" {
        assert!(centred, "floor(coord) + 0.5 missing");
    }
    eprintln!("{air} {kernel} GLSL.std.450 {ops:?}");
    ops
}

#[test]
fn w223_person_segmentation() {
    // Learned matting, 2016-wide view. A texel carries its column index.
    // Model a low reciprocal, and require the emitted nearest sample to
    // include Floor (GLSL.std.450 8) as the 0077 texel-centre path does.
    assert!(glsl("probes.air", "matting").contains(&8));
    let width = 2016f32;
    let reciprocal = f32::from_bits(width.recip().to_bits() - 1);
    let mut shifted = 0;
    for x in 66..98 {
        let sample = |v: f32| ((v * reciprocal) * width).floor() as usize;
        shifted += usize::from(sample(x as f32) != x);
        assert_eq!(sample(x as f32 + 0.5), x);
    }
    assert!(shifted > 0, "whole-pixel mutant must shift a column");
}

#[test]
fn precise_and_fast_functions() {
    for air in ["probes.air", "fast.air"] {
        let ops = glsl(air, "functions");
        // Precise mode takes the module's routines: no Sin, Pow, Exp, Exp2 or
        // Log2. Fast mode takes Sin and lowers the power through Log2 and Exp2.
        if air == "probes.air" {
            assert!([13, 26, 27, 29, 30].iter().all(|op| !ops.contains(op)));
        } else {
            assert!([13, 29, 30].iter().all(|op| ops.contains(op)) && !ops.contains(&26));
        }
        // Exactly representable inputs where contraction cannot change
        // either answer. Only precise mode gets the cancellation test.
        buffers(
            air,
            "rounding",
            air,
            f32s((1..=32).map(|i| i as f32).chain([0.5, 1.])),
            f32s((1..=32).flat_map(|i| [i as f32 / 2. + 1.; 2])),
        );
    }
    for (x, y, want) in [(3f32, 1., 3.), (3., 2., 9.), (2., 3., 8.)] {
        assert_eq!(x.powf(y), want);
    }
    assert_eq!(4. * 3f32.powf(1.), 12.);
}

#[test]
fn runtime_transpose() {
    let bytes = |xs: Vec<u16>| xs.into_iter().flat_map(u16::to_le_bytes).collect();
    for (stride, ox) in [(13usize, 2usize), (16, 5)] {
        for flags in 0..4 {
            let mut src: Vec<u16> = (0..10 * stride)
                .map(|i| (0x3800 + i as u16) | if i % 3 == 0 { 0x8000 } else { 0 })
                .collect();
            src[0] = if flags & 1 != 0 { 0xbc00 } else { 0x3c00 };
            src[1] = if flags & 2 != 0 { 0xbc00 } else { 0x3c00 };
            src[2] = stride as u16;
            src[3] = ox as u16;
            let mut dst = vec![0xa5a5; 192];
            for r in 0..8 {
                for c in 0..8 {
                    let (y, x) = if flags & 1 != 0 { (c, r) } else { (r, c) };
                    let v = src[(1 + y) * stride + ox + x];
                    dst[128 + 8 * r + c] = v;
                    let (y, x) = if flags & 2 != 0 { (c, r) } else { (r, c) };
                    dst[(3 + y) * 11 + 1 + x] = v;
                }
            }
            for air in ["modern.air", "legacy.air"] {
                buffers(
                    air,
                    "transpose_tile",
                    &format!("{air} stride {stride} flags {flags}"),
                    bytes(src.clone()),
                    bytes(dst.clone()),
                );
            }
        }
    }
}

#[test]
fn dawn_f16_f32() {
    let bc = fixture("dawn.air");
    let vectors = String::from_utf8(fixture("dawn.tsv")).unwrap();
    let mut ids = std::collections::BTreeSet::new();
    for row in vectors.lines() {
        let mut fields = row.split('\t');
        let name = fields.next().unwrap();
        let kernel = fields.next().unwrap();
        assert!(ids.insert(name));
        let mut data = fields.map(unhex);
        let input = data.next().unwrap();
        let initial = data.next().unwrap();
        let expected = data.next().unwrap();
        assert_eq!(
            (input.len(), initial.len(), expected.len()),
            (256, 256, 256)
        );
        let mut c = Case {
            name: name.into(),
            kernel: kernel.into(),
            ..Case::default()
        };
        if kernel.starts_with("ab_") {
            c.members = vec![(input, vec![]), (initial, vec![])];
        } else {
            c.buffers = vec![(0, input, vec![]), (1, initial, vec![])];
        }
        replay(&bc, &c, &expected);
    }
    assert_eq!(ids.len(), 16);
}

#[test]
fn two_rectangular_products() {
    let mut input = Vec::new();
    let mut expected = Vec::new();
    for g in 0..2 {
        let a = |r, k| ((r * 7 + k * 3 + g * 11) % 17) as f32 - 8.;
        let b = |k, c| ((k * 5 + c * 2 + g) % 13) as f32 - 6.;
        for i in 0..128 {
            let (r, k) = (i / 16, i % 16);
            input.push(if r < 5 && k < 13 { a(r, k) } else { 0. });
        }
        for i in 0..128 {
            let (k, c) = (i / 8, i % 8);
            input.push(if k < 13 && c < 7 { b(k, c) } else { 0. });
        }
        for r in 0..8 {
            for c in 0..8 {
                expected.push(if r < 5 && c < 7 {
                    (0..13).map(|k| a(r, k) * b(k, c)).sum::<f32>()
                } else {
                    0.
                });
            }
        }
    }
    buffers(
        "probes.air",
        "rect_mma",
        "5x13x7",
        f32s(input),
        f32s(expected),
    );
}

#[test]
fn signed_reductions() {
    for n in [45, 64] {
        // The second group has only 13 active lanes for n=45. All its values
        // are negative, so a zero contribution to max would be observable.
        let x: Vec<i32> = (0..n).map(|i| if i < 32 { i + 5 } else { -i }).collect();
        let mut want = Vec::new();
        for group in x.chunks(32) {
            let lo = *group.iter().min().unwrap();
            let hi = *group.iter().max().unwrap();
            let sum = group.iter().sum();
            for i in 0..group.len() {
                want.extend([lo, hi, sum, group[..i].iter().sum()]);
            }
        }
        let bytes = |v: Vec<i32>| v.into_iter().flat_map(i32::to_le_bytes).collect();
        buffers(
            "probes.air",
            "reductions",
            &format!("signed {n}"),
            bytes(x),
            bytes(want),
        );
    }
}
