// SPDX-License-Identifier: MIT
// Child of the staged engine_pointer_cells test: what constants.metal works out from its function constants, by
// default and specialized, through the production AIR translation and the SPIR-V interpreter.
use super::*;
use crate::library::{FunctionConstantValue, FunctionConstantValues};
use crate::metal::DataType;
use crate::pipeline::testing::typed_module_specialized;

const EXTRA: u32 = 77;

fn want(a: u32, b: u32, narrow: u16, tens: i32) -> Vec<u32> {
    let halved = |x: u32| (x as f32 * 0.5).to_bits();
    vec![
        a.max(b),
        a.abs_diff(b),
        a.clamp(1, 9),
        a.div_ceil(b.max(1)),
        (1.0 / b as f32).to_bits(),
        u32::from(narrow),
        tens as u32,
        ((1u64 << b) as f32).to_bits(),
        a.leading_zeros(),
        a / 2,
        a.rotate_left(b),
        (a * 3 + 1).max(b),
        (b * 3 + 1).max(a),
        halved(a),
        halved(b),
        u32::from((a, b) == (12, 5)),
        if b == 0 { 0 } else { a.div_ceil(b) },
        if a.max(b) > 10 { EXTRA } else { 0 },
    ]
}

fn worked_out(values: &FunctionConstantValues, want: &[u32]) {
    let at = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src/tests/slim_system/constants.air");
    let bc = std::fs::read(&at).expect("constants.air");
    for stem in PROFILES {
        let (plan, m) = typed_module_specialized(&bc, "worked_out", &p(stem), values).unwrap_or_else(|e| panic!("{stem}: {e}"));
        let bufs = [vec![0u32; THREADS as usize], vec![EXTRA; THREADS as usize]];
        let bufs = if want[17] == 0 { &bufs[..1] } else { &bufs[..] };
        let after = run_both(&m, &resources(&plan, bufs));
        assert_eq!(after[0][..want.len()], *want, "{stem}");
    }
}

fn given(a: u32, b: u32, f: f32) -> FunctionConstantValues {
    let uint = |x: u32| FunctionConstantValue::new(DataType::UInt, x.to_le_bytes().to_vec());
    let float = FunctionConstantValue::new(DataType::Float, f.to_le_bytes().to_vec());
    FunctionConstantValues::defaults().with_index(0, uint(a)).with_index(1, uint(b)).with_index(2, float)
}

#[test]
fn from_the_defaults() {
    worked_out(&FunctionConstantValues::defaults(), &want(12, 5, 0x34cd, 3));
}

#[test]
fn from_zeros() {
    worked_out(&given(0, 0, 0.0), &want(0, 0, 0, 0));
}

#[test]
fn from_given_values() {
    worked_out(&given(7, 3, -2.75), &want(7, 3, 0xc180, -28));
    worked_out(&given(1000, 24, 1e-7), &want(1000, 24, 0x0002, 0));
}
