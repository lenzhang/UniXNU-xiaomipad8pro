// SPDX-License-Identifier: MIT
// Child of the staged engine_simd_matrix_forms test: products.metal through the production AIR
// translation and the SPIR-V interpreter, against products computed here cell by cell.
use super::*;
use crate::lower::arith::legal::{f16_to_f64, f64_to_f16};
use crate::pipeline::testing::{compile_kept, link_and_validate};
use crate::spv::Op;

const STRICT: [&str; 2] = ["strict27.air", "strict28.air"];
const FAST: [&str; 2] = ["fast27.air", "fast28.air"];

fn fixture(name: &str) -> Vec<u8> {
    std::fs::read(dir().join(name)).unwrap_or_else(|e| panic!("{name}: {e}"))
}

/// The tiers of `tiers` and the emulated one that a threadgroup with an incomplete wave takes.
fn all_tiers() -> Vec<(&'static str, DeviceProfile, Tier, SubgroupSize)> {
    let mut all = tiers().to_vec();
    let emulating = profile("lavapipe", DevicePolicy::default()).expect("profile");
    for size in [SubgroupSize::W8, SubgroupSize::W32] {
        all.push(("lavapipe", emulating.clone(), Tier::Emulated, size));
    }
    all
}

/// What a run leaves in its last buffer, and whether its lanes exchanged through a subgroup.
type Answers = Vec<(bool, Vec<u8>)>;

/// Run `kernel` over `threads` threads on every tier and in both scheduling orders. Every other
/// buffer is unchanged.
fn run_kernel(air: &str, kernel: &str, threads: u32, buffers: &[Vec<u8>]) -> Answers {
    let bc = fixture(air);
    let mut answers = vec![];
    for (stem, p, tier, subgroup) in all_tiers() {
        // The subgroup tiers take whole waves only.
        let wave = if tier == Tier::Emulated { 1 } else { subgroup.lanes() };
        let (plan, module) = typed_module(&bc, kernel, &p).unwrap_or_else(|e| panic!("{kernel} {stem}: {e}"));
        assert_eq!(plan.simd.1, tier, "{kernel} {stem}");
        if threads % wave != 0 && threads != 32 {
            continue;
        }
        let c = Case {
            buffers: buffers.iter().enumerate().map(|(i, b)| (i as u32, b.clone(), vec![])).collect(),
            ..Case::default()
        };
        let mut bound = resources(&c, &plan);
        bound.spec.insert(SpecKey::LocalSize(Axis::X), u64::from(threads));
        bound.spec.insert(SpecKey::FlatLocalSize, u64::from(threads));
        for order in [Order::Forward, Order::Reverse] {
            let what = format!("{air} {kernel} {stem} {order:?}");
            let cfg = Config { workgroups: [1, 1, 1], subgroup, order, ..Config::default() };
            let mut out = run(&module, &cfg, bound.clone()).unwrap_or_else(|e| panic!("{what}: {e:?}")).buffers;
            out.truncate(buffers.len());
            let last = out.pop().expect("a result buffer");
            assert_eq!(out, buffers[..buffers.len() - 1], "{what}: inputs");
            answers.push((tier != Tier::Emulated, last));
        }
    }
    assert!(!answers.is_empty(), "{kernel}: no run");
    answers
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum T {
    F32,
    F16,
    Bf16,
}

fn round(t: T, x: f32) -> f32 {
    match t {
        T::F32 => x,
        T::F16 => f16_to_f64(f64_to_f16(f64::from(x))) as f32,
        T::Bf16 => {
            let bits = x.to_bits();
            f32::from_bits((bits + 0x7fff + (bits >> 16 & 1)) & 0xffff_0000)
        }
    }
}

fn bytes(t: T, cells: &[f32]) -> Vec<u8> {
    cells
        .iter()
        .flat_map(|x| match t {
            T::F32 => x.to_le_bytes().to_vec(),
            T::F16 => f64_to_f16(f64::from(*x)).to_le_bytes().to_vec(),
            T::Bf16 => ((x.to_bits() >> 16) as u16).to_le_bytes().to_vec(),
        })
        .collect()
}

type M = [[f32; 8]; 8];

fn matrix(f: impl Fn(usize, usize) -> f32) -> M {
    std::array::from_fn(|r| std::array::from_fn(|c| f(r, c)))
}

fn flat(m: &M) -> Vec<f32> {
    m.iter().flatten().copied().collect()
}

/// `c + a·b` with a fused step in `f32` for each inner index, rounded to `step`, and the result
/// rounded to `last`. The indices increase, or are in row `r` index `r ^ n` in step `n` with
/// `exchanged`: the order a subgroup's exchanges bring them, for products that may be reordered.
fn product(a: &M, b: &M, c: &M, step: T, last: T, exchanged: bool) -> M {
    matrix(|r, col| {
        let sum = (0..8).fold(c[r][col], |sum, n| {
            let k = if exchanged { r ^ n } else { n };
            round(step, a[r][k].mul_add(b[k][col], sum))
        });
        round(last, sum)
    })
}

/// Values whose sums round: signs, and exponents over eight binades.
fn noise(seed: u32, t: T) -> M {
    let mut x = seed.wrapping_mul(0x9e37_79b9) | 1;
    let mut next = || {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        let m = 1. + (x >> 9) as f32 / (1 << 23) as f32;
        let v = m * f32::powi(2., (x & 7) as i32 - 4);
        round(t, if x & 8 != 0 { -v } else { v })
    };
    let cells: [f32; 64] = std::array::from_fn(|_| next());
    matrix(|r, c| cells[8 * r + c])
}

/// Every answer is `want` of whether it came through a subgroup.
fn same(what: &str, answers: &Answers, want: impl Fn(bool) -> Vec<u8>) {
    let want = [false, true].map(want);
    for (subgroup, got) in answers {
        let want = &want[usize::from(*subgroup)];
        assert_eq!(got.len(), want.len(), "{what}");
        if let Some(i) = got.iter().zip(want).position(|(x, y)| x != y) {
            panic!("{what}, subgroup {subgroup}: byte {i} is {:#x}, not {:#x}", got[i], want[i]);
        }
    }
}

fn product_of(air: &str, kernel: &str, a: Vec<u8>, b: Vec<u8>, c: Vec<u8>, out: usize) -> Answers {
    run_kernel(air, kernel, 32, &[a, b, c, vec![0xa5; out]])
}

#[test]
fn every_term_once() {
    // Row r of A has one 1, in column r ^ s: eight products show each of the 512 terms alone, and
    // B's cells say where a term came from.
    let b = matrix(|r, c| (1 + 8 * r + c) as f32);
    let zero = matrix(|_, _| 0.);
    for air in STRICT.into_iter().chain(FAST) {
        for s in 0..8 {
            let a = matrix(|r, c| if c == r ^ s { 1. } else { 0. });
            let want = matrix(|r, c| b[r ^ s][c]);
            for kernel in ["mac_f32", "mac_authored", "mac_local"] {
                let cells = [&a, &b, &zero].map(|m| bytes(T::F32, &flat(m)));
                let [x, y, z] = cells;
                same(&format!("{air} {kernel} {s}"), &product_of(air, kernel, x, y, z, 256), |_| bytes(T::F32, &flat(&want)));
            }
        }
    }
}

#[test]
fn every_type_rounds_where_it_must() {
    use T::*;
    for (kernel, ta, tb, tc, tr) in [
        ("mac_f32", F32, F32, F32, F32),
        ("mac_f16", F16, F16, F16, F16),
        ("mac_bf16", Bf16, Bf16, Bf16, Bf16),
        ("mac_f16_f32", F16, F16, F32, F32),
        ("mac_bf16_f32", Bf16, Bf16, F32, F32),
        ("mac_f32_f16", F32, F16, F32, F32),
    ] {
        let step = if kernel == "mac_f16" { F16 } else { F32 };
        let mut moved = 0;
        for seed in 1..5 {
            let (a, b, c) = (noise(seed, ta), noise(seed + 100, tb), noise(seed + 200, tc));
            let size = if tr == F32 { 256 } else { 128 };
            let sums = [false, true].map(|exchanged| product(&a, &b, &c, step, tr, exchanged));
            for (air, fast) in STRICT.map(|a| (a, false)).into_iter().chain(FAST.map(|a| (a, true))) {
                let got = product_of(air, kernel, bytes(ta, &flat(&a)), bytes(tb, &flat(&b)), bytes(tc, &flat(&c)), size);
                same(&format!("{air} {kernel} seed {seed}"), &got, |sub| bytes(tr, &flat(&sums[usize::from(fast && sub)])));
            }
            moved += flat(&sums[0]).iter().zip(flat(&sums[1])).filter(|(x, y)| **x != *y).count();
        }
        // The two orders must be told apart, or the comparison shows nothing about order. One
        // rounding to eight bits at the end hides nearly all of it.
        eprintln!("{kernel}: {moved} of 256 cells depend on the order");
        assert!(kernel == "mac_bf16" || moved > 0, "{kernel}");
    }
}

#[test]
fn strict_products_keep_their_order() {
    // Each row holds big and -big around small terms. In increasing k the first five small ones are
    // lost and the last survives. Any other place of the pair gives another sum.
    let big = f32::powi(2., 30);
    let a = matrix(|_, k| [big, 1., 1., 1., 1., 1., -big, 1.][k]);
    let b = matrix(|_, _| 1.);
    let c = matrix(|_, _| 0.);
    for air in STRICT {
        let [x, y, z] = [&a, &b, &c].map(|m| bytes(T::F32, &flat(m)));
        same(air, &product_of(air, "mac_f32", x, y, z, 256), |_| bytes(T::F32, &[1.; 64]));
    }
    // One fused step: (1 + e)(1 - e) - 1 is -e^2, and separately rounded 0.
    let e = f32::EPSILON;
    let a = matrix(|r, k| if r == k { 1. + e } else { 0. });
    let b = matrix(|_, _| 1. - e);
    let c = matrix(|_, _| -1.);
    for air in STRICT.into_iter().chain(FAST) {
        let [x, y, z] = [&a, &b, &c].map(|m| bytes(T::F32, &flat(m)));
        same(air, &product_of(air, "mac_f32", x, y, z, 256), |_| bytes(T::F32, &[-e * e; 64]));
    }
}

#[test]
fn bfloat_ties_go_to_even() {
    // 1 + 2^-8 and 1 + 3 * 2^-8 lie between two bfloats. The sum is exact in either order.
    let a = matrix(|r, k| match k {
        0 => 1.,
        5 => if r % 2 == 0 { 1. } else { 3. },
        _ => 0.,
    });
    let b = matrix(|k, _| if k == 0 { 1. } else { f32::powi(2., -8) });
    let c = matrix(|_, _| 0.);
    let want = matrix(|r, _| if r % 2 == 0 { 1. } else { 1. + f32::powi(2., -6) });
    for air in STRICT.into_iter().chain(FAST) {
        let [x, y, z] = [&a, &b, &c].map(|m| bytes(T::Bf16, &flat(m)));
        same(air, &product_of(air, "mac_bf16", x, y, z, 128), |_| bytes(T::Bf16, &flat(&want)));
    }
}

/// `plane[(y + oy) * stride + x + ox] = m[y][x]`, or its transpose, over `plane`.
fn place(plane: &mut [f32], m: &M, stride: usize, (ox, oy): (usize, usize), turn: bool) {
    for r in 0..8 {
        for c in 0..8 {
            let (y, x) = if turn { (c, r) } else { (r, c) };
            plane[(y + oy) * stride + x + ox] = m[r][c];
        }
    }
}

const GUARD: f32 = 12345.;

#[test]
fn simdgroups_strides_offsets_and_guards() {
    for (air, fast) in STRICT.map(|a| (a, false)).into_iter().chain(FAST.map(|a| (a, true))) {
        let mut planes = [vec![GUARD; 352], vec![GUARD; 352], vec![GUARD; 128]];
        let mut wants = [false, true].map(|_| vec![GUARD; 352]);
        let empty = bytes(T::F32, &wants[0]);
        for g in 0..2 {
            let [a, b, c] = [1, 2, 3].map(|i| noise(i + 10 * g as u32, T::F32));
            place(&mut planes[0][176 * g..], &a, 11, (2, 1), false);
            place(&mut planes[1][176 * g..], &b, 13, (3, 1), true);
            place(&mut planes[2][64 * g..], &c, 8, (0, 0), false);
            for (sub, want) in [false, true].into_iter().zip(&mut wants) {
                place(&mut want[176 * g..], &product(&a, &b, &c, T::F32, T::F32, fast && sub), 12, (1, 2), false);
            }
        }
        let [a, b, c] = planes.map(|p| bytes(T::F32, &p));
        same(air, &run_kernel(air, "mac_padded", 64, &[a, b, c, empty]), |sub| bytes(T::F32, &wants[usize::from(sub)]));
    }
}

#[test]
fn orientation_at_run_time() {
    for (air, fast) in STRICT.map(|a| (a, false)).into_iter().chain(FAST.map(|a| (a, true))) {
        for flags in 0..8 {
            let turn = [1, 2, 4].map(|bit| flags & bit != 0);
            let [a, b, c] = [7, 8, 9].map(|i| noise(i, T::F32));
            let mut planes = [vec![GUARD; 176], vec![GUARD; 176], vec![GUARD; 64]];
            planes[0][0] = if turn[0] { -1. } else { 1. };
            planes[1][0] = if turn[1] { -1. } else { 1. };
            planes[0][1] = if turn[2] { -1. } else { 1. };
            // The origin turns with the matrix's columns and rows, so it stays in place in memory.
            place(&mut planes[0], &a, 11, (2, 1), turn[0]);
            place(&mut planes[1], &b, 13, (3, 1), turn[1]);
            place(&mut planes[2], &c, 8, (0, 0), false);
            let [x, y, z] = planes.map(|p| bytes(T::F32, &p));
            let got = run_kernel(air, "mac_turned", 32, &[x, y, z, bytes(T::F32, &[GUARD; 176])]);
            same(&format!("{air} {flags}"), &got, |sub| {
                let mut want = vec![GUARD; 176];
                place(&mut want, &product(&a, &b, &c, T::F32, T::F32, fast && sub), 12, (1, 2), turn[2]);
                bytes(T::F32, &want)
            });
        }
    }
}

#[test]
fn made_filled_and_local_matrices() {
    let [a, b, c] = [21, 22, 23].map(|i| noise(i, T::F32));
    for (air, fast) in STRICT.map(|a| (a, false)).into_iter().chain(FAST.map(|a| (a, true))) {
        let sum = |b: &M, c: &M, exchanged| bytes(T::F32, &flat(&product(&a, b, c, T::F32, T::F32, exchanged)));
        let [x, y, z] = [&a, &b, &c].map(|m| bytes(T::F32, &flat(m)));
        for kernel in ["mac_authored", "mac_local"] {
            same(air, &product_of(air, kernel, x.clone(), y.clone(), z.clone(), 256), |sub| sum(&b, &c, fast && sub));
        }
        let diagonal = matrix(|r, col| if r == col { b[0][0] } else { 0. });
        let filled = matrix(|_, _| c[0][0]);
        same(air, &product_of(air, "mac_scaled", x, y, z, 256), |sub| sum(&diagonal, &filled, fast && sub));
    }
}

#[test]
fn chained_products() {
    let quads = |seed: u32| [0, 1, 2, 3].map(|k: u32| noise(seed + k, T::F32));
    let (a, b, c) = (quads(31), quads(41), noise(51, T::F32));
    let mut wide = vec![0.; 256];
    for (k, m) in a.iter().enumerate() {
        place(&mut wide, m, 32, (8 * k, 0), false);
    }
    let tall: Vec<f32> = b.iter().flat_map(flat).collect();
    for (air, fast) in STRICT.map(|a| (a, false)).into_iter().chain(FAST.map(|a| (a, true))) {
        let got = product_of(air, "mac_chain", bytes(T::F32, &wide), bytes(T::F32, &tall), bytes(T::F32, &flat(&c)), 256);
        same(air, &got, |sub| {
            let want = (0..4).fold(c, |s, k| product(&a[k], &b[k], &s, T::F32, T::F32, fast && sub));
            bytes(T::F32, &flat(&want))
        });
    }
}

fn cell(lane: usize) -> (usize, usize) {
    ((lane >> 1 & 3) | (lane >> 4) << 2, (lane >> 3 & 1) << 2 | (lane & 1) << 1)
}

#[test]
fn threads_that_do_not_take_part_are_zero() {
    let owner = |r: usize, c: usize| (r & 4) << 2 | (c & 4) << 1 | (r & 3) << 1 | (c >> 1 & 1);
    // An infinity that meets a zero is a NaN, so it matters which cell is the zero one.
    let mut a = noise(61, T::F32);
    a[1][2] = f32::INFINITY;
    let (b, c) = (noise(62, T::F32), noise(63, T::F32));
    for (air, fast) in STRICT.map(|a| (a, false)).into_iter().chain(FAST.map(|a| (a, true))) {
        for mask in [0x0000_ffffu32, 0xffff_0000, 0x5555_5555, 0xaaaa_aaaa, 0xdead_beef, 0x0000_0001, 0xffff_ffff] {
            let live = |m: &M| matrix(|r, c| if mask >> owner(r, c) & 1 != 0 { m[r][c] } else { 0. });
            let all = [false, true].map(|sub| product(&live(&a), &live(&b), &c, T::F32, T::F32, fast && sub));
            let mut seeds = flat(&c);
            seeds.push(f32::from_bits(mask));
            let got = product_of(air, "mac_live", bytes(T::F32, &flat(&a)), bytes(T::F32, &flat(&b)), bytes(T::F32, &seeds), 256);
            let cells = got.iter().flat_map(|(sub, got)| got.chunks_exact(4).enumerate().map(move |(i, x)| (*sub, i, x)));
            for (sub, i, x) in cells {
                let x = u32::from_le_bytes(x.try_into().unwrap());
                let (r, col) = cell(i / 2);
                let want = if mask >> (i / 2) & 1 != 0 { all[usize::from(sub)][r][col + i % 2] } else { f32::from_bits(0xa5a5_a5a5) };
                assert!(x == want.to_bits() || (want.is_nan() && f32::from_bits(x).is_nan()), "{air} {mask:#x} lane {} is {x:#x}, not {want}", i / 2);
            }
        }
    }
}

/// The partners at every distance are the hardware's lanes, in threadgroups that lack threads too:
/// each thread that exists names itself and gets its partner's name, or zero for an absent one.
#[test]
fn lanes_of_incomplete_threadgroups() {
    let distances = [1, 8, 9, 2, 4, 6, 16, 18, 20, 22];
    for threads in [7u32, 19, 32, 40, 45, 64, 100, 128] {
        let got = run_kernel("strict28.air", "lanes", threads, &[vec![0xff; 48 * threads as usize]]);
        for (_, got) in got {
            let words: Vec<u32> = got.chunks_exact(4).map(|w| u32::from_le_bytes(w.try_into().unwrap())).collect();
            for i in 0..threads {
                let mine = &words[12 * i as usize..][..12];
                assert_eq!(mine[0], 0x100 | i, "{threads}: thread {i}");
                for (n, d) in distances.into_iter().enumerate() {
                    let partner = i ^ d;
                    let want = if partner < threads { 0x100 | partner } else { 0 };
                    assert_eq!(mine[1 + n], want, "{threads}: thread {i} at distance {d}");
                }
            }
        }
    }
}

fn count(air: &str, kernel: &str, p: &DeviceProfile) -> BTreeMap<u32, usize> {
    let (artifact, _, _) = compile_kept(&fixture(air), kernel, p).expect("compile");
    let (_, words) = link_and_validate(&artifact, p).expect("link and validate");
    let mut ops = BTreeMap::new();
    let mut rest = &words[5..];
    while !rest.is_empty() {
        *ops.entry(rest[0] & 0xffff).or_default() += 1;
        rest = &rest[(rest[0] >> 16) as usize..];
    }
    ops
}

/// A product reads its cells from ten constant distances and never names a lane.
#[test]
fn products_exchange_at_constant_distances() {
    for (stem, p, _, _) in tiers() {
        for air in STRICT.into_iter().chain(FAST) {
            let ops = count(air, "mac_f32", &p);
            let of = |op: Op| ops.get(&(op as u32)).copied().unwrap_or(0);
            let seen = [Op::GroupNonUniformShuffle, Op::GroupNonUniformShuffleXor, Op::Select].map(of);
            eprintln!("{stem} {air}: shuffles, exchanges, selects {seen:?}");
            // The rows in order: two, four and eight cells of A, with fast math in B's order. Without
            // it four and eight of A, and two, four and eight for each of B's two columns.
            let selects = if air.starts_with("fast") { 2 + 4 + 8 } else { 4 + 8 + 2 * (2 + 4 + 8) };
            assert_eq!(seen, [0, 20, selects], "{stem} {air}");
        }
    }
}
