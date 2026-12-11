// SPDX-License-Identifier: MIT
use metal2vulkan::device::{DeviceDescription, VkExtension, VkFeature};
use metal2vulkan::pipeline::{AccelerationStructureLevel, BindingSource, PipelineLayout, SlotClass};

#[repr(C)]
pub struct Slot {
    set: u32,
    binding: u32,
    slot: u32,
    kind: u32,
}

pub fn enable(desc: &mut DeviceDescription, slots: u32) {
    desc.extensions.extend([
        VkExtension::KhrRayQuery,
        VkExtension::KhrAccelerationStructure,
        VkExtension::KhrDeferredHostOperations,
    ]);
    desc.features
        .extend([VkFeature::RayQuery, VkFeature::AccelerationStructure]);
    desc.limits.max_per_stage_descriptor_acceleration_structures = slots;
    desc.limits.max_descriptor_set_acceleration_structures = slots;
}

pub fn slots(layout: &PipelineLayout, enabled: bool, limit: u32) -> Result<Vec<Slot>, String> {
    let mut result = Vec::new();
    for set in &layout.sets {
        for binding in &set.bindings {
            let BindingSource::AccelerationStructure { slot, level } = binding.source else {
                return Err("AIR kernel requires resources outside the direct compute ABI".into());
            };
            if !enabled {
                return Err("direct ray queries require the raytracing fuse".into());
            }
            if binding.count != 1 || slot.class != SlotClass::Buffer || slot.index >= limit {
                return Err(format!("AIR acceleration structure {slot:?} is outside the direct ABI"));
            }
            let kind = match level {
                AccelerationStructureLevel::Primitive => 1,
                AccelerationStructureLevel::Instance => 2,
                _ => return Err("unsupported AIR acceleration structure level".into()),
            };
            result.push(Slot { set: set.set, binding: binding.binding, slot: slot.index, kind });
        }
    }
    Ok(result)
}
