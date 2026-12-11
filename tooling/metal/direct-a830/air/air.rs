// SPDX-License-Identifier: MIT

use metal2vulkan::Budget;
use metal2vulkan::device::{ApiVersion, Device, DeviceDescription, DevicePolicy, VkFeature};
use metal2vulkan::library::Library;
use metal2vulkan::pipeline::{
    Axis, BufferForm, BufferKind, ComputePipelineDescriptor, FunctionDescriptor, PushField,
    PushLoc, SlotClass, SlotInterface, SpecKey, StageSource,
};
use std::ffi::{CStr, c_char};
use std::slice;
use std::time::{Duration, Instant};

const METAL_BUFFER_SLOTS: u32 = 31;

#[repr(C)]
pub struct Spec {
    id: u32,
    value: u32,
}

type Consume = unsafe extern "C" fn(
    ctx: *mut std::ffi::c_void,
    words: *const u32,
    count: usize,
    entry: *const c_char,
    bindings: u32,
    writes: u32,
    root_offset: u32,
    specs: *const Spec,
    spec_count: usize,
) -> i32;

fn translate(
    bytes: &[u8],
    entry: &str,
    local: &[u32; 3],
    consume: impl FnOnce(&[u32], &CStr, u32, u32, u32, &[Spec]) -> i32,
) -> Result<i32, String> {
    let mut desc = DeviceDescription::new(ApiVersion::V1_2);
    desc.features
        .extend([VkFeature::BufferDeviceAddress, VkFeature::ShaderInt64]);
    // The direct compute ABI exposes physical buffers and no descriptor sets.
    desc.limits.max_compute_work_group_size = [1024, 1024, 64];
    desc.limits.max_compute_work_group_count = [65535; 3];
    desc.limits.max_compute_work_group_invocations = 1024;
    desc.limits.max_compute_shared_memory_size = 32 * 1024;
    desc.limits.max_push_constants_size = 128;
    desc.limits.max_bound_descriptor_sets = 1;
    desc.subgroup.size = 64;
    desc.subgroup.supported_stages = metal2vulkan::vk::ShaderStageFlags::COMPUTE;
    desc.subgroup.supported_operations = metal2vulkan::vk::SubgroupFeatureFlags::BASIC
        | metal2vulkan::vk::SubgroupFeatureFlags::BALLOT
        | metal2vulkan::vk::SubgroupFeatureFlags::SHUFFLE;
    if local.contains(&0)
        || local
            .iter()
            .zip(desc.limits.max_compute_work_group_size)
            .any(|(&axis, limit)| axis > limit)
        || local.iter().map(|&axis| u64::from(axis)).product::<u64>()
            > u64::from(desc.limits.max_compute_work_group_invocations)
    {
        return Err("invalid A830 threadgroup dimensions".into());
    }

    let device = Device::new(desc, DevicePolicy::UNTRUSTED).map_err(|e| e.to_string())?;
    let library = if bytes.starts_with(b"MTLB") {
        Library::from_metallib(bytes)
    } else {
        Library::from_air(bytes)
    }
    .map_err(|e| e.to_string())?;
    let function = library.function(entry).map_err(|e| e.to_string())?;
    let descriptor =
        ComputePipelineDescriptor::new(StageSource::Function(FunctionDescriptor::new(function)));
    let budget = Budget::with_deadline(Instant::now().checked_add(Duration::from_secs(20)));
    let pipeline = device
        .compile_compute_pipeline(&descriptor, &budget)
        .map_err(|e| e.to_string())?;
    if pipeline
        .layout
        .sets
        .iter()
        .any(|set| !set.bindings.is_empty())
        || !pipeline.interface.threadgroup.is_empty()
        || pipeline.interface.needs_handle_translation
        || pipeline.interface.reaches_command_buffers
        || pipeline.stage.constant_blob.is_some()
    {
        return Err("AIR kernel requires resources outside the direct compute ABI".into());
    }

    let mut bindings = 0u32;
    let mut writes = 0u32;
    for (slot, interface) in &pipeline.interface.slots {
        match interface {
            SlotInterface::Buffer(buffer)
                if slot.class == SlotClass::Buffer
                    && slot.index < METAL_BUFFER_SLOTS
                    && buffer.form == BufferForm::Psb
                    && buffer.kind == BufferKind::Buffer =>
            {
                bindings |= 1 << slot.index;
                if buffer.access.write {
                    writes |= 1 << slot.index;
                }
            }
            _ => {
                return Err(format!(
                    "AIR resource {slot:?} is outside the direct buffer ABI"
                ));
            }
        }
    }

    let mut root_offset = u32::MAX;
    for push in &pipeline.interface.push {
        for field in &push.fields {
            if let (PushField::RootTableAddress, PushLoc::Push { offset }) =
                (field.field, field.loc)
            {
                root_offset = offset;
            }
        }
    }

    let specs: Vec<_> = pipeline
        .stage
        .specialization
        .constants
        .iter()
        .filter_map(|spec| {
            let value = match spec.key {
                SpecKey::LocalSize(Axis::X) => local[0],
                SpecKey::LocalSize(Axis::Y) => local[1],
                SpecKey::LocalSize(Axis::Z) => local[2],
                SpecKey::FlatLocalSize => local.iter().product(),
                SpecKey::MultiRegion => 0,
                SpecKey::Presence(slot)
                    if slot.class == SlotClass::Buffer && slot.index < METAL_BUFFER_SLOTS =>
                {
                    u32::from(bindings & (1 << slot.index) != 0)
                }
                _ => return None,
            };
            Some(Spec { id: spec.id, value })
        })
        .collect();
    let entry =
        std::ffi::CString::new(pipeline.stage.entry_point.as_str()).map_err(|e| e.to_string())?;
    Ok(consume(
        &pipeline.stage.spirv,
        &entry,
        bindings,
        writes,
        root_offset,
        &specs,
    ))
}

// The C++ caller keeps the input and error buffers alive until this returns.
// Translated words and specialization values are borrowed during the callback only.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn piano_direct_translate_air(
    input: *const u8,
    bytes: usize,
    entry: *const c_char,
    local: *const [u32; 3],
    consume: Consume,
    context: *mut std::ffi::c_void,
    error: *mut u8,
    capacity: usize,
) -> i32 {
    let result = std::panic::catch_unwind(|| {
        let input = unsafe { slice::from_raw_parts(input, bytes) };
        let entry = unsafe { CStr::from_ptr(entry) }
            .to_str()
            .map_err(|e| e.to_string())?;
        translate(
            input,
            entry,
            unsafe { &*local },
            |words, entry, bindings, writes, root_offset, specs| unsafe {
                consume(
                    context,
                    words.as_ptr(),
                    words.len(),
                    entry.as_ptr(),
                    bindings,
                    writes,
                    root_offset,
                    specs.as_ptr(),
                    specs.len(),
                )
            },
        )
    });
    let failure = match result {
        Ok(Ok(status)) => return status,
        Ok(Err(message)) => message,
        Err(_) => "AIR translator panicked".into(),
    };
    if capacity != 0 {
        let output = unsafe { slice::from_raw_parts_mut(error, capacity) };
        let size = failure.len().min(capacity - 1);
        output[..size].copy_from_slice(&failure.as_bytes()[..size]);
        output[size] = 0;
    }
    -1
}
