// SPDX-License-Identifier: GPL-2.0-or-later
// Included in the scratch translator's engine_stitched module by test-stitch-dag-host.sh.

#[test]
fn bridge_and_apple_compiler_metallibs_compute_the_stitching_graphs() {
    let caller = llvm_assemble(&engine_dir().join("stitched_caller.ll")).expect("assemble caller");
    for variable in ["NAM_DAG_BRIDGE_METALLIB", "NAM_DAG_APPLE_METALLIB"] {
        let path = std::env::var_os(variable).expect(variable);
        let bytes = std::fs::read(path).expect(variable);
        let library = Library::from_metallib(&bytes).expect(variable);
        for ((kernel, name), expected) in KERNELS.iter().zip(["fused", "fused4"]).zip([20.0, 25.0])
        {
            let function = library
                .function(name)
                .unwrap_or_else(|e| panic!("{variable}: {e}"));
            assert_eq!(
                function.info().stage,
                FunctionStage::Visible,
                "{variable}: {name}"
            );
            assert_eq!(
                word(
                    &caller,
                    kernel,
                    (name, function.bitcode()),
                    [2.0, 3.0, 4.0, 5.0]
                ),
                expected,
                "{variable}: {name}",
            );
        }
    }
}
