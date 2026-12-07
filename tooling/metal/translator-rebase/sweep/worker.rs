//! Compile and link every vertex, fragment and kernel export in one library, using the NAM
//! runtime's exact profile from the bundled ICD. The driver runs under the Mac host peer.

use std::fs;
use std::io::{self, Write};
use std::path::Path;
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

use metal2vulkan::Budget;
use metal2vulkan::device::Device;
use metal2vulkan::error::{Error, InternalKind};
use metal2vulkan::library::{FunctionStage, Library};
use metal2vulkan::pipeline::{FunctionDescriptor, LoweringInputs};
use metal2vulkan_runtime::{DeviceOptions, Instance};
use serde_json::{Value, json};

fn emit(value: Value) {
    let mut stdout = io::stdout().lock();
    writeln!(stdout, "{value}").unwrap();
    stdout.flush().unwrap();
}

fn failure(error: Error) -> Value {
    let detail = error.to_string();
    match error {
        Error::Unsupported(u) => {
            let feature = format!("{:?}", u.feature);
            let cause = u.cause.map(|cause| format!("{cause:?}"));
            let symbol = u.symbol.as_ref().map(ToString::to_string);
            json!({"outcome":"unsupported","feature":feature,"cause":cause,
                   "needs":format!("{:?}", u.needs),"symbol":symbol,"detail":detail})
        }
        Error::NeedsInput(input) => {
            let input = format!("{input:?}");
            let kind = input.split([' ', '(', '{']).next().unwrap();
            json!({"outcome":"needs_input","cause":kind,"detail":detail})
        }
        Error::InvalidInput(e) => json!({"outcome":"invalid_input","cause":format!("{:?}", e.kind),
                                         "detail":detail}),
        Error::InvalidDescriptor(e) => {
            let kind = format!("{e:?}");
            let kind = kind.split([' ', '(', '{']).next().unwrap();
            json!({"outcome":"invalid_descriptor","cause":kind,"detail":detail})
        }
        Error::Internal(e) => {
            let outcome = if e.kind == InternalKind::Panic {
                "panic"
            } else {
                "internal"
            };
            json!({"outcome":outcome,"cause":format!("{:?}", e.kind),"detail":detail})
        }
        Error::LimitExceeded(l) => {
            let limit = format!("{l:?}");
            let kind = limit.split([' ', '(', '{']).next().unwrap();
            json!({"outcome":"limit","cause":kind,"detail":detail})
        }
        Error::Budget(_) => json!({"outcome":"deadline","detail":detail}),
        _ => json!({"outcome":"other","detail":detail}),
    }
}

fn validate(device: &Device, words: &[u32], validator: &Path) -> Value {
    let bytes: Vec<u8> = words.iter().flat_map(|word| word.to_le_bytes()).collect();
    let plan = device.profile().spirv_validation();
    for target in plan.target_envs {
        let mut child = Command::new(validator)
            .args(["--target-env", target])
            .args(&plan.relaxations)
            .arg("-")
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .expect("start spirv-val");
        let written = child.stdin.take().unwrap().write_all(&bytes);
        let output = child.wait_with_output().expect("wait for spirv-val");
        if !output.status.success() {
            return json!({"outcome":"spirv_val","cause":target,
                          "detail":String::from_utf8_lossy(&output.stderr)});
        }
        written.expect("write SPIR-V");
    }
    json!({"outcome":"pass","words":words.len()})
}

fn main() {
    let mut args = std::env::args().skip(1);
    let icd = args.next().expect("ICD");
    let validator = args.next().expect("spirv-val");
    let input = args.next().expect("metallib or --profile");
    let start_index: Option<u32> = args.next().map(|index| index.parse().unwrap());
    // Same instance and device creation used by NativeMetalBridge.rs. The runner supplies the
    // A830 host shim. Compilation itself uses only the queried Vulkan description.
    let instance =
        unsafe { Instance::without_presentation(Some(Path::new(&icd)), &[], &[]) }.unwrap();
    let physicals = instance.physical_devices().unwrap();
    assert_eq!(physicals.len(), 1);
    let physical = &physicals[0];
    let (_, raw) = instance.raw();
    let properties = unsafe { raw.get_physical_device_properties(physical.raw()) };
    let runtime = metal2vulkan_runtime::Device::new(physical, DeviceOptions::default()).unwrap();
    let device = runtime.translator();
    let fingerprint: String = device
        .profile_fingerprint()
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect();
    if input == "--profile" {
        let name = unsafe { std::ffi::CStr::from_ptr(properties.device_name.as_ptr()) };
        let validation = device.profile().spirv_validation();
        emit(
            json!({"profile":fingerprint,"device":name.to_string_lossy(),
                    "vendor_id":properties.vendor_id,"device_id":properties.device_id,
                    "api_version":properties.api_version,"driver_version":properties.driver_version,
                    "targets":validation.target_envs,"relaxations":validation.relaxations}),
        );
        return;
    }

    let start = Instant::now();
    let input = fs::read(input).expect("read metallib");
    let library = match Library::parse(&input) {
        Ok(library) => library,
        Err(error) => {
            emit(json!({"phase":"library","result":failure(error),
                        "parse_us":start.elapsed().as_micros()}));
            return;
        }
    };
    emit(json!({"phase":"library","exports":library.len(),"parse_us":start.elapsed().as_micros()}));
    for (index, info) in (0..).zip(library.functions()) {
        if start_index.is_some_and(|start_index| index < start_index) {
            continue;
        }
        let stage = format!("{:?}", info.stage);
        if !matches!(
            info.stage,
            FunctionStage::Vertex | FunctionStage::Fragment | FunctionStage::Kernel
        ) {
            emit(json!({"phase":"excluded","index":index,"stage":stage,"name":info.name}));
            continue;
        }
        emit(json!({"phase":"start","index":index,"stage":stage,"name":info.name}));
        let start = Instant::now();
        let budget = Budget::with_deadline(Some(start + Duration::from_secs(20)));
        let compiled = library.function_at(index).and_then(|function| {
            let descriptor = FunctionDescriptor::new(function);
            let inputs = LoweringInputs::default();
            let compiled = device.compile_function(&descriptor, &inputs, &budget)?;
            device.profile().link_standalone(&compiled)
        });
        let compile_us = start.elapsed().as_micros();
        let result = match compiled {
            Ok(module) => validate(device, &module.words, Path::new(&validator)),
            Err(error) => failure(error),
        };
        emit(
            json!({"phase":"finish","index":index,"stage":stage,"name":info.name,
                    "compile_us":compile_us,"total_us":start.elapsed().as_micros(),"result":result}),
        );
    }
}
