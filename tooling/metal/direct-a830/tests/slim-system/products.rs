// SPDX-License-Identifier: MIT
// Child of the staged engine_matmul2d test: products.metal, one product as the headers of macOS 26.2, 27.0 and
// 27.3 call it, through the production AIR translation and the SPIR-V interpreter.
use super::*;

const M: usize = 16;
const N: usize = 16;
const K: usize = 32;

fn built_for(version: &str) -> Vec<u8> {
    let name = format!("products.{version}.air");
    let at = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src/tests/slim_system").join(&name);
    std::fs::read(&at).unwrap_or_else(|e| panic!("{name}: {e}"))
}

fn floats(xs: &[f32]) -> Vec<u8> {
    le_bytes(xs, f32::to_le_bytes)
}

fn a_product((stem, widths): (&str, &[SubgroupSize]), version: &str) {
    let mut rng = Rng(27);
    // Magnitudes over many powers of two, so another order of the sums rounds otherwise.
    let mut some = |n: usize| -> Vec<f32> {
        (0..n)
            .map(|_| (rng.next() as i32 as f32) * 2f32.powi((rng.next() % 24) as i32 - 40))
            .collect()
    };
    let (a, b) = (some(M * K), some(K * N));
    let want: Vec<u32> = (0..M * N)
        .map(|at| (0..K).fold(0f32, |sum, k| a[at / N * K + k].mul_add(b[k * N + at % N], sum)).to_bits())
        .collect();
    let kernel = kernel(&built_for(version), "product", 0, stem);
    let out = kernel.run(widths, 32, &[floats(&vec![-1.0; M * N]), floats(&a), floats(&b)]);
    assert_eq!(words(&out[0]), want, "{} for macOS {version}", kernel.what);
    assert_eq!((&out[1], &out[2]), (&floats(&a), &floats(&b)), "inputs");
}

#[test]
fn built_for_26_2() {
    a_product(MOLTENVK, "26.2");
}

#[test]
fn built_for_27_0() {
    a_product(MOLTENVK, "27.0");
    a_product(LAVAPIPE, "27.0");
}

#[test]
fn built_for_27_3() {
    a_product(MOLTENVK, "27.3");
    a_product(LAVAPIPE, "27.3");
}

/// `matmul2d_cooperative_tensor_layout::linear` gives a thread other elements than the layout modeled.
#[test]
fn a_linear_layout_is_not_taken_for_the_automatic_one() {
    let p = profile(MOLTENVK.0, DevicePolicy::default()).expect("profile");
    let entry = EntryRef::Name("linear");
    let none = FunctionConstantValues::defaults();
    let e = compile_bitcode(&built_for("27.3"), entry, &none, &p, &LoweringInputs::new(), &mut meter(), SPIRV_WORDS)
        .err()
        .expect("translated");
    let Error::Unsupported(u) = &e else { panic!("{e}") };
    assert_eq!((&u.feature, &u.needs), (&Feature::Tensors, &Needs::NotImplemented), "{e}");
    assert!(u.symbol.as_ref().is_some_and(|s| s.to_string().contains("layout")), "{e}");
}
