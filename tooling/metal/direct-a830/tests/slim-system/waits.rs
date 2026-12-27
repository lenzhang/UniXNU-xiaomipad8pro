// SPDX-License-Identifier: MIT
// Child of the staged engine_pointer_cells test: waits.metal, a wait on an atomic object, through the production
// AIR translation and the SPIR-V interpreter.
use super::*;
use crate::spirv::interp::{InterpError, TrapKind};

fn waits(stem: &str, held: u32) -> Result<Vec<Vec<u32>>, InterpError> {
    let at = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src/tests/slim_system/waits.air");
    let bc = std::fs::read(&at).expect("waits.air");
    let (plan, m) = typed_module(&bc, "waits", &p(stem)).unwrap_or_else(|e| panic!("{stem}: {e}"));
    let x: Vec<u32> = (0..THREADS).map(|t| if t == 5 { held } else { t + 100 }).collect();
    let res = resources(&plan, &[vec![0; THREADS as usize], x]);
    let cfg = Config {
        subgroup: SubgroupSize::W32,
        step_limit: 100_000,
        ..Config::default()
    };
    run(&m, &cfg, res).map(|out| out.buffers.iter().map(|b| words(b)).collect())
}

#[test]
fn a_wait_answers_the_value_that_ended_it() {
    for stem in PROFILES {
        let after = waits(stem, 3).unwrap_or_else(|e| panic!("{stem}: {e}"));
        assert_eq!(after[0], after[1], "{stem}");
        assert_eq!((after[1][5], after[1][6]), (3, 106), "{stem}");
    }
}

#[test]
fn a_wait_lasts_while_the_value_does() {
    for stem in PROFILES {
        match waits(stem, 7) {
            Err(InterpError::Trap(t)) => assert!(matches!(t.kind, TrapKind::StepLimit(_)), "{stem}: {t:?}"),
            other => panic!("{stem}: {other:?}"),
        }
    }
}
