// SPDX-License-Identifier: MIT

use std::ffi::{CStr, CString, c_char, c_void};
use std::panic::catch_unwind;
use std::slice;

use metal2vulkan::{
    Budget,
    device::{ApiVersion, Device, DeviceDescription, DevicePolicy, FormatProperties, VkFeature},
    library::{Function, FunctionStage, Library},
    metal::{DataType, PixelFormat, VertexFormat, vertex::vk_vertex_format},
    pipeline::{
        BindingSource, BufferForm, BufferKind, ColorAttachmentDescriptor, FunctionDescriptor,
        HandleClass, ImageAccess, ImageDim,
        PushField, PushLoc, RenderPipeline, RenderPipelineDescriptor, SamplerRef, SlotInterface,
        SpecKey, Stage, StageModule, StageSource, SyntheticBinding, VertexAttributeDescriptor,
        VertexBufferLayoutDescriptor, VertexDescriptor,
    },
    vk,
};

const UNUSED: u32 = u32::MAX;
const BUFFER: u32 = 0;
const BLOB: u32 = 1;
const TEXTURE: u32 = 2;
const SAMPLER: u32 = 3;
const COMBINED: u32 = 4;
const ARGUMENTS: u32 = 5;
const IMAGE_IDS: u32 = 6;
const SAMPLER_IDS: u32 = 7;
const IMAGE_HEAP: u32 = 8;
const SAMPLER_HEAP: u32 = 9;

#[repr(C)]
struct Options {
    samples: u32,
    color_formats: [u32; 8],
    depth_format: u32,
}
#[repr(C)]
struct Resource {
    set: u32,
    binding: u32,
    kind: u32,
    buffer: u32,
    texture: u32,
    sampler: u32,
    sampler_word: u32,
    heap_index: u32,
    min_lod: f32,
    max_lod: f32,
    lod_bias: f32,
    anisotropy: u32,
}
#[repr(C)]
struct Word {
    offset: u32,
    kind: u32,
    slot: u32,
    mask: u32,
}
#[repr(C)]
struct Spec {
    id: u32,
    size: u32,
    value: u64,
}
#[repr(C)]
struct AirStage {
    words: *const u32,
    word_count: usize,
    entry: *const c_char,
    resources: *const Resource,
    resource_count: usize,
    push: *const Word,
    push_count: usize,
    arguments: *const Word,
    argument_count: usize,
    spec: *const Spec,
    spec_count: usize,
    blob: *const u8,
    blob_bytes: usize,
    bindings: u32,
    writes: u32,
    heap_slots: u32,
    force_sample_shading: u32,
    attributes: [u32; 16],
}
type Consumer = unsafe extern "C" fn(*mut c_void, *const AirStage, *const AirStage) -> i32;

fn device() -> Result<Device, String> {
    let mut desc = DeviceDescription::new(ApiVersion::V1_2);
    desc.features.extend([
        VkFeature::IndependentBlend,
        VkFeature::RuntimeDescriptorArray,
        VkFeature::DescriptorBindingPartiallyBound,
        VkFeature::DescriptorBindingSampledImageUpdateAfterBind,
        VkFeature::ShaderSampledImageArrayNonUniformIndexing,
        // Vertex buffer state and bounds are supplied by the direct VFD caller.
        VkFeature::RobustBufferAccess,
        VkFeature::SampleRateShading,
        VkFeature::ShaderInt64,
        VkFeature::UniformBufferStandardLayout,
        VkFeature::VertexPipelineStoresAndAtomics,
        VkFeature::FragmentStoresAndAtomics,
    ]);
    let limits = &mut desc.limits;
    limits.max_bound_descriptor_sets = 2;
    let heap = metal2vulkan::bind::HANDLE_TABLE_CAPACITY;
    limits.max_descriptor_set_update_after_bind_samplers = heap;
    limits.max_descriptor_set_update_after_bind_sampled_images = heap;
    limits.max_per_stage_descriptor_update_after_bind_samplers = heap;
    limits.max_per_stage_descriptor_update_after_bind_sampled_images = heap;
    limits.max_descriptor_set_update_after_bind_storage_buffers = 68;
    limits.max_per_stage_descriptor_update_after_bind_storage_buffers = 34;
    limits.max_per_stage_update_after_bind_resources = heap;
    limits.max_per_stage_descriptor_storage_buffers = 32;
    limits.max_descriptor_set_storage_buffers = 64;
    limits.max_per_stage_descriptor_uniform_buffers = 32;
    limits.max_descriptor_set_uniform_buffers = 64;
    limits.max_per_stage_descriptor_samplers = 32;
    limits.max_descriptor_set_samplers = 64;
    limits.max_per_stage_descriptor_sampled_images = 32;
    limits.max_descriptor_set_sampled_images = 64;
    limits.max_per_stage_resources = 96;
    limits.max_push_constants_size = 128;
    limits.max_storage_buffer_range = u32::MAX;
    limits.max_uniform_buffer_range = 65536;
    limits.min_storage_buffer_offset_alignment = 4;
    limits.min_uniform_buffer_offset_alignment = 16;
    limits.max_vertex_input_attributes = 16;
    limits.max_vertex_input_bindings = 31;
    limits.max_vertex_input_attribute_offset = 2047;
    limits.max_vertex_input_binding_stride = 2048;
    limits.max_vertex_output_components = 124;
    limits.max_fragment_input_components = 124;
    limits.max_fragment_output_attachments = 8;
    limits.max_fragment_combined_output_resources = 96;
    limits.max_color_attachments = 8;
    limits.max_image_dimension_1d = 16384;
    limits.max_image_dimension_2d = 16384;
    limits.max_image_dimension_3d = 2048;
    limits.max_image_dimension_cube = 16384;
    limits.max_image_array_layers = 2048;
    // Gen8's signed five-bit constant texture offsets, as Turnip exposes them (the compute profile in
    // air/air.rs carries the same). Core Animation's fixed-function fragment shaders (fixed_frag_*)
    // sample with constant offsets; without these limits the translator refuses them.
    limits.min_texel_offset = -16;
    limits.max_texel_offset = 15;
    limits.min_texel_gather_offset = -32;
    limits.max_texel_gather_offset = 31;
    let samples = vk::SampleCountFlags::from_raw(1 | 2 | 4);
    limits.framebuffer_color_sample_counts = samples;
    limits.framebuffer_integer_color_sample_counts = samples;
    limits.framebuffer_depth_sample_counts = samples;
    limits.framebuffer_no_attachments_sample_counts = samples;

    use vk::Format as T;
    use vk::FormatFeatureFlags as F;
    let sampled = F::SAMPLED_IMAGE | F::SAMPLED_IMAGE_FILTER_LINEAR;
    let color = sampled | F::COLOR_ATTACHMENT | F::COLOR_ATTACHMENT_BLEND;
    for format in [
        T::A2R10G10B10_UNORM_PACK32,
        T::B10G11R11_UFLOAT_PACK32,
        T::E5B9G9R9_UFLOAT_PACK32,
        T::R8_SNORM,
        T::R8G8_SNORM,
        T::R8G8B8A8_SNORM,
        T::R16_UNORM,
        T::R16_SNORM,
        T::R16G16_UNORM,
        T::R16G16_SNORM,
        T::R16G16B16A16_UNORM,
        T::R16G16B16A16_SNORM,
        T::R8_SRGB,
        T::R8G8_SRGB,
        T::R5G6B5_UNORM_PACK16,
        T::R5G5B5A1_UNORM_PACK16,
        T::A4B4G4R4_UNORM_PACK16,
        T::A4R4G4B4_UNORM_PACK16,
        T::B4G4R4A4_UNORM_PACK16,
        T::B5G6R5_UNORM_PACK16,
        T::A1R5G5B5_UNORM_PACK16,
        T::B5G5R5A1_UNORM_PACK16,
        T::R4G4B4A4_UNORM_PACK16,
        T::R8_UNORM,
        T::R8G8_UNORM,
        T::R8G8B8A8_UNORM,
        T::R8G8B8A8_SRGB,
        T::B8G8R8A8_UNORM,
        T::B8G8R8A8_SRGB,
        T::A2B10G10R10_UNORM_PACK32,
        T::R16_SFLOAT,
        T::R16G16_SFLOAT,
        T::R16G16B16A16_SFLOAT,
        T::R32_SFLOAT,
        T::R32G32_SFLOAT,
        T::R32G32B32A32_SFLOAT,
    ] {
        desc.formats.formats.insert(
            format,
            FormatProperties::from_legacy(color, color, F::VERTEX_BUFFER),
        );
    }
    for format in [
        T::A2B10G10R10_UINT_PACK32,
        T::R8_UINT,
        T::R8_SINT,
        T::R8G8_UINT,
        T::R8G8_SINT,
        T::R16G16_UINT,
        T::R16G16_SINT,
        T::R16G16B16A16_UINT,
        T::R16G16B16A16_SINT,
        T::R8G8B8A8_UINT,
        T::R8G8B8A8_SINT,
        T::R16_UINT,
        T::R16_SINT,
        T::R32_UINT,
        T::R32G32_UINT,
        T::R32G32B32_UINT,
        T::R32G32B32A32_UINT,
        T::R32_SINT,
        T::R32G32_SINT,
        T::R32G32B32_SINT,
        T::R32G32B32A32_SINT,
    ] {
        let flags = F::SAMPLED_IMAGE | F::COLOR_ATTACHMENT;
        desc.formats.formats.insert(
            format,
            FormatProperties::from_legacy(flags, flags, F::VERTEX_BUFFER),
        );
    }
    // The translator reads the synthetic attribute types only. Real fetch
    // formats and Metal's normalized conversions are selected by the VFD caller.
    for &format in VertexFormat::ALL {
        if let Ok(format) = vk_vertex_format(format) {
            desc.formats
                .formats
                .entry(format)
                .or_insert_with(|| {
                    FormatProperties::from_legacy(F::empty(), F::empty(), F::empty())
                })
                .buffer |= vk::FormatFeatureFlags2::VERTEX_BUFFER;
        }
    }
    for format in [T::D16_UNORM, T::D24_UNORM_S8_UINT, T::D32_SFLOAT_S8_UINT, T::S8_UINT] {
        desc.formats.formats.insert(format, FormatProperties::from_legacy(
            F::empty(), F::SAMPLED_IMAGE | F::DEPTH_STENCIL_ATTACHMENT, F::empty()));
    }
    desc.formats.formats.insert(
        T::D32_SFLOAT,
        FormatProperties::from_legacy(
            F::empty(),
            F::SAMPLED_IMAGE | F::DEPTH_STENCIL_ATTACHMENT,
            F::empty(),
        ),
    );
    Device::new(desc, DevicePolicy::UNTRUSTED).map_err(|error| error.to_string())
}

fn library(bytes: &[u8]) -> Result<Library, String> {
    if bytes.starts_with(b"MTLB") {
        Library::from_metallib(bytes)
    } else {
        Library::from_air(bytes)
    }
    .map_err(|error| error.to_string())
}

// The backend's VFD consumes the shader's native values. The frontend
// independently configures buffer addresses, strides and conversion formats.
fn vertex_descriptor(function: &Function, budget: &Budget) -> Result<VertexDescriptor, String> {
    let properties = function
        .properties(budget)
        .map_err(|error| error.to_string())?;
    let mut layout = VertexDescriptor::new();
    for attribute in properties.vertex_attributes().unwrap_or_default() {
        let index = attribute.attribute_index();
        if index >= 16 {
            return Err(format!(
                "vertex attribute {index} exceeds the direct VFD range"
            ));
        }
        use DataType as D;
        use VertexFormat as V;
        let format = match attribute.attribute_type() {
            D::Float => V::Float,
            D::Float2 => V::Float2,
            D::Float3 => V::Float3,
            D::Float4 => V::Float4,
            D::Half => V::Half,
            D::Half2 => V::Half2,
            D::Half3 => V::Half3,
            D::Half4 => V::Half4,
            D::UInt => V::UInt,
            D::UInt2 => V::UInt2,
            D::UInt3 => V::UInt3,
            D::UInt4 => V::UInt4,
            D::Int => V::Int,
            D::Int2 => V::Int2,
            D::Int3 => V::Int3,
            D::Int4 => V::Int4,
            D::Char => V::Char,
            D::Char2 => V::Char2,
            D::Char3 => V::Char3,
            D::Char4 => V::Char4,
            D::UChar => V::UChar,
            D::UChar2 => V::UChar2,
            D::UChar3 => V::UChar3,
            D::UChar4 => V::UChar4,
            D::Short => V::Short,
            D::Short2 => V::Short2,
            D::Short3 => V::Short3,
            D::Short4 => V::Short4,
            D::UShort => V::UShort,
            D::UShort2 => V::UShort2,
            D::UShort3 => V::UShort3,
            D::UShort4 => V::UShort4,
            ty => return Err(format!("unsupported vertex attribute type {ty:?}")),
        };
        layout
            .layouts
            .insert(index, VertexBufferLayoutDescriptor::new(Some(16)));
        layout
            .attributes
            .insert(index, VertexAttributeDescriptor::new(format, 0, index));
    }
    Ok(layout)
}

// Representation shared with the C++ adapter to the direct sampler packer.
fn immutable_sampler(sampler: vk::SamplerDesc) -> Result<u32, String> {
    use vk::{BorderColor as B, Filter as F, SamplerAddressMode as A};
    let filter = |value| match value {
        F::NEAREST => Ok(0),
        F::LINEAR => Ok(1),
        _ => Err("unsupported constexpr filter"),
    };
    let address = |value| match value {
        A::REPEAT => Ok(0),
        A::CLAMP_TO_EDGE => Ok(1),
        A::MIRRORED_REPEAT => Ok(2),
        A::CLAMP_TO_BORDER => Ok(3),
        _ => Err("unsupported constexpr address mode"),
    };
    let border = match sampler.border_color {
        B::FLOAT_TRANSPARENT_BLACK | B::INT_TRANSPARENT_BLACK => 0,
        B::FLOAT_OPAQUE_BLACK | B::INT_OPAQUE_BLACK => 1,
        B::FLOAT_OPAQUE_WHITE | B::INT_OPAQUE_WHITE => 3,
        _ => return Err("unsupported constexpr border color".into()),
    };
    if sampler.ycbcr.is_some()
        || sampler.border_components.is_some()
        || sampler.reduction != vk::SamplerReductionMode::WEIGHTED_AVERAGE
    {
        return Err("constexpr sampler requires state outside the descriptor ABI".into());
    }
    let mip = if sampler.max_lod == 0.0 {
        0
    } else if sampler.mipmap_mode == vk::SamplerMipmapMode::LINEAR {
        2
    } else {
        1
    };
    let compare = sampler.compare.map_or(0, |value| value.as_raw() as u32);
    Ok(filter(sampler.min_filter)?
        | filter(sampler.mag_filter)? << 1
        | mip << 2
        | address(sampler.address_mode_u)? << 4
        | address(sampler.address_mode_v)? << 6
        | address(sampler.address_mode_w)? << 8
        | border << 10
        | compare << 12)
}

struct Translation<'a> {
    stage: &'a StageModule,
    entry: CString,
    resources: Vec<Resource>,
    push: Vec<Word>,
    arguments: Vec<Word>,
    spec: Vec<Spec>,
    bindings: u32,
    writes: u32,
    heap_slots: u32,
    force_sample_shading: u32,
    attributes: [u32; 16],
}

impl<'a> Translation<'a> {
    fn new(
        pipeline: &'a RenderPipeline,
        stage: &'a StageModule,
        metal_stage: Stage,
        samples: u32,
    ) -> Result<Self, String> {
        let mut result = Self {
            stage,
            entry: CString::new(stage.entry_point.as_str()).map_err(|error| error.to_string())?,
            resources: Vec::new(),
            push: Vec::new(),
            arguments: Vec::new(),
            spec: Vec::new(),
            bindings: 0,
            writes: 0,
            heap_slots: 0,
            force_sample_shading: u32::from(
                metal_stage == Stage::Fragment && pipeline.graphics.sample_shading,
            ),
            attributes: [UNUSED; 16],
        };
        if metal_stage == Stage::Vertex {
            // The synthetic descriptor puts each Metal attribute in its own
            // buffer slot. The linker numbers fixed-function locations densely.
            for attribute in &pipeline.vertex_input.attributes {
                let binding = pipeline
                    .vertex_input
                    .bindings
                    .iter()
                    .find(|b| b.binding == attribute.binding)
                    .ok_or("graphics attribute has no fixed-function binding")?;
                let location = result
                    .attributes
                    .get_mut(attribute.location as usize)
                    .ok_or("graphics attribute location exceeds the VFD range")?;
                *location = binding.buffer_index;
            }
        }
        for (slot, info) in &pipeline.interface.slots {
            if slot.stage != metal_stage {
                continue;
            }
            if let SlotInterface::Buffer(buffer) = info {
                if slot.index >= 31
                    || !matches!(buffer.kind, BufferKind::Buffer | BufferKind::VisibleFunctionTable
                        | BufferKind::IntersectionFunctionTable)
                    || !matches!(buffer.form, BufferForm::Descriptor(_))
                {
                    return Err(format!(
                        "buffer slot {slot:?} requires an unsupported binding form"
                    ));
                }
                result.bindings |= 1 << slot.index;
                if buffer.access.write {
                    result.writes |= 1 << slot.index;
                }
            }
        }
        for set in &pipeline.layout.sets {
            for binding in &set.bindings {
                if !binding.stages.contains(stage.stage.into()) {
                    continue;
                }
                if binding.count != 1 && !matches!(binding.source, BindingSource::Heap(_)) {
                    return Err(
                        "descriptor arrays require a different graphics binding layout".into(),
                    );
                }
                let mut resource = Resource {
                    set: set.set,
                    binding: binding.binding,
                    kind: UNUSED,
                    buffer: UNUSED,
                    texture: UNUSED,
                    sampler: UNUSED,
                    sampler_word: 0,
                    heap_index: UNUSED,
                    min_lod: 0.0,
                    max_lod: 0.0,
                    lod_bias: 0.0,
                    anisotropy: 1,
                };
                let mut sampler = None;
                match binding.source {
                    BindingSource::Synthetic { binding: SyntheticBinding::HandleTable, .. } =>
                        resource.kind = IMAGE_IDS,
                    BindingSource::Synthetic { binding: SyntheticBinding::SamplerTable, .. } =>
                        resource.kind = SAMPLER_IDS,
                    BindingSource::Heap(HandleClass::Image(image))
                        if image.dim == ImageDim::D2 && image.access == ImageAccess::Sampled
                            && !image.depth_compare && !image.arrayed && !image.multisampled =>
                        resource.kind = IMAGE_HEAP,
                    BindingSource::Heap(HandleClass::Sampler { compare: false, .. }) =>
                        resource.kind = SAMPLER_HEAP,
                    BindingSource::Buffer(slot) => {
                        resource.kind = BUFFER;
                        resource.buffer = slot.index;
                    }
                    BindingSource::Synthetic {
                        binding: SyntheticBinding::ConstantBlob,
                        ..
                    } => resource.kind = BLOB,
                    BindingSource::Synthetic {
                        binding: SyntheticBinding::ArgumentTable,
                        ..
                    } => resource.kind = ARGUMENTS,
                    BindingSource::Texture(slot)
                    | BindingSource::SeparateTexture { texture: slot, .. }
                        if binding.ty == vk::DescriptorType::SAMPLED_IMAGE =>
                    {
                        resource.kind = TEXTURE;
                        resource.texture = slot.index;
                    }
                    BindingSource::CombinedTextureSampler {
                        texture,
                        sampler: sampler_use,
                    } => {
                        resource.kind = COMBINED;
                        resource.texture = texture.index;
                        sampler = Some(sampler_use.sampler);
                    }
                    BindingSource::HeapSampler { sampler: sampler_use, .. }
                    | BindingSource::SeparateSampler {
                        sampler: sampler_use,
                        ..
                    } => {
                        resource.kind = SAMPLER;
                        sampler = Some(sampler_use.sampler);
                    }
                    BindingSource::Sampler(slot) => {
                        resource.kind = SAMPLER;
                        sampler = Some(SamplerRef::Slot(slot.index));
                    }
                    other => return Err(format!("unsupported graphics resource {other:?}")),
                }
                if let Some(sampler) = sampler {
                    if let Some(state) = binding.immutable_sampler {
                        resource.sampler_word = immutable_sampler(state)?;
                        resource.min_lod = state.min_lod;
                        resource.max_lod = state.max_lod;
                        resource.lod_bias = state.mip_lod_bias;
                        resource.anisotropy = state.max_anisotropy.unwrap_or(1.0) as u32;
                    } else if let SamplerRef::Slot(index) = sampler {
                        if index >= 16 {
                            return Err(format!(
                                "sampler slot {index} exceeds the direct heap range"
                            ));
                        }
                        resource.sampler = index;
                    } else {
                        return Err("missing immutable sampler state".into());
                    }
                }
                if resource.texture != UNUSED && resource.texture >= 16 {
                    return Err(format!(
                        "texture slot {} exceeds the direct heap range",
                        resource.texture
                    ));
                }
                let count = match resource.kind {
                    COMBINED => 2,
                    TEXTURE | SAMPLER | IMAGE_HEAP | SAMPLER_HEAP => 1,
                    _ => 0,
                };
                if count != 0 {
                    resource.heap_index = result.heap_slots;
                    result.heap_slots += count;
                }
                result.resources.push(resource);
            }
        }
        for placement in pipeline
            .interface
            .push
            .iter()
            .filter(|p| p.stage == metal_stage)
        {
            for field in &placement.fields {
                let (kind, slot, mask) = match field.field {
                    PushField::SlotBindOffset(_) => (0, 0, u32::MAX),
                    PushField::BaseVertexInstance => (1, 0, u32::MAX),
                    PushField::TextureLevels(slot) => (2, slot.index, u32::MAX),
                    PushField::Specialized(SpecKey::SamplerState { slot, fields }) => {
                        (3, slot.index, fields)
                    }
                    PushField::Specialized(SpecKey::OutOfBoundsAlpha(slot)) => {
                        (4, slot.index, u32::MAX)
                    }
                    PushField::Specialized(SpecKey::TextureSwizzle(slot)) => {
                        (5, slot.index, u32::MAX)
                    }
                    PushField::Specialized(SpecKey::TexelFormat(slot)) => (6, slot.index, u32::MAX),
                    other => return Err(format!("unsupported graphics push field {other:?}")),
                };
                let (target, offset) = match field.loc {
                    PushLoc::Push { offset } => (&mut result.push, offset),
                    PushLoc::ArgumentTable { offset } => (&mut result.arguments, offset),
                    _ => return Err("unknown graphics push placement".into()),
                };
                target.push(Word {
                    offset,
                    kind,
                    slot,
                    mask,
                });
            }
        }
        for spec in &stage.specialization.constants {
            let value = match spec.key {
                SpecKey::SampleCount => u64::from(samples),
                SpecKey::RangeAtBindOffset(_) | SpecKey::Presence(_) => 1,
                _ => spec.default,
            };
            result.spec.push(Spec {
                id: spec.id,
                size: spec.size,
                value,
            });
        }
        Ok(result)
    }

    fn view(&self) -> AirStage {
        let blob = self.stage.constant_blob.as_deref().unwrap_or_default();
        AirStage {
            words: self.stage.spirv.as_ptr(),
            word_count: self.stage.spirv.len(),
            entry: self.entry.as_ptr(),
            resources: self.resources.as_ptr(),
            resource_count: self.resources.len(),
            push: self.push.as_ptr(),
            push_count: self.push.len(),
            arguments: self.arguments.as_ptr(),
            argument_count: self.arguments.len(),
            spec: self.spec.as_ptr(),
            spec_count: self.spec.len(),
            blob: blob.as_ptr(),
            blob_bytes: blob.len(),
            bindings: self.bindings,
            writes: self.writes,
            heap_slots: self.heap_slots,
            force_sample_shading: self.force_sample_shading,
            attributes: self.attributes,
        }
    }
}

fn translate(
    vs: &[u8],
    fs: &[u8],
    vertex: &str,
    fragment: &str,
    options: &Options,
    consume: impl FnOnce(&AirStage, &AirStage) -> i32,
) -> Result<i32, String> {
    let budget = Budget::standard();
    let vs = library(vs)?
        .function(vertex)
        .map_err(|error| error.to_string())?;
    let fs = library(fs)?
        .function(fragment)
        .map_err(|error| error.to_string())?;
    if vs.info().stage != FunctionStage::Vertex || fs.info().stage != FunctionStage::Fragment {
        return Err("expected a vertex entry and a fragment entry".into());
    }
    let attributes = vertex_descriptor(&vs, &budget)?;
    let mut descriptor =
        RenderPipelineDescriptor::new(StageSource::Function(FunctionDescriptor::new(vs)));
    descriptor.fragment = Some(StageSource::Function(FunctionDescriptor::new(fs)));
    if !attributes.attributes.is_empty() {
        descriptor.vertex_descriptor = Some(attributes);
    }
    for (index, &format) in options.color_formats.iter().enumerate() {
        if format != 0 {
            let format = PixelFormat::try_from(format)
                .map_err(|_| format!("unknown color format {format}"))?;
            descriptor.color_attachments[index] = Some(ColorAttachmentDescriptor::new(format));
        }
    }
    if options.depth_format != 0 {
        descriptor.depth_format = Some(
            PixelFormat::try_from(options.depth_format)
                .map_err(|_| format!("unknown depth format {}", options.depth_format))?,
        );
    }
    descriptor.raster_sample_count = options.samples;
    let pipeline = device()?
        .compile_render_pipeline(&descriptor, &budget)
        .map_err(|error| error.to_string())?;
    let [vs, fs] = pipeline.stages.as_slice() else {
        return Err("graphics pipeline requires a shader stage outside VS/FS".into());
    };
    let vs = Translation::new(&pipeline, vs, Stage::Vertex, options.samples)?;
    let fs = Translation::new(&pipeline, fs, Stage::Fragment, options.samples)?;
    Ok(consume(&vs.view(), &fs.view()))
}

#[unsafe(no_mangle)]
unsafe extern "C" fn gfx_translate_air(
    vs: *const u8,
    vs_len: usize,
    fs: *const u8,
    fs_len: usize,
    vertex: *const c_char,
    fragment: *const c_char,
    options: *const Options,
    consume: Consumer,
    context: *mut c_void,
    error: *mut c_char,
    capacity: usize,
) -> i32 {
    let result = catch_unwind(|| {
        let vertex = unsafe { CStr::from_ptr(vertex) }
            .to_str()
            .map_err(|error| error.to_string())?;
        let fragment = unsafe { CStr::from_ptr(fragment) }
            .to_str()
            .map_err(|error| error.to_string())?;
        let vs = unsafe { slice::from_raw_parts(vs, vs_len) };
        let fs = unsafe { slice::from_raw_parts(fs, fs_len) };
        translate(
            vs,
            fs,
            vertex,
            fragment,
            unsafe { &*options },
            |vs, fs| unsafe { consume(context, vs, fs) },
        )
    });
    let message = match result {
        Ok(Ok(code)) => return code,
        Ok(Err(error)) => error,
        Err(_) => "AIR graphics translator panicked".into(),
    };
    if capacity != 0 {
        let length = message.len().min(capacity - 1);
        unsafe {
            std::ptr::copy_nonoverlapping(message.as_ptr(), error.cast(), length);
            *error.add(length) = 0;
        }
    }
    -1
}
