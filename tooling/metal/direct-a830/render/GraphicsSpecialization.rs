// SPDX-License-Identifier: MIT
// Included in the graphics AIR module of the unified crate. The graphics
// compiler's callback ABI stays the same as in its standalone host harness.

use metal2vulkan::error::{Error, RuntimeInput};
use metal2vulkan::library::{FunctionConstantValue, FunctionConstantValues};
use std::cell::RefCell;

#[repr(C)]
struct RenderFunctionConstant {
    index: u32,
    metal_data_type: u32,
    bytes: *const u8,
    length: usize,
    name: *const u8,
    name_length: usize,
}

struct StageInputs {
    constants: FunctionConstantValues,
    links: metal2vulkan::pipeline::LinkedFunctions,
    preloaded: Vec<metal2vulkan::library::DynamicLibrary>,
}

thread_local! {
    static SPECIALIZATION: RefCell<Option<[StageInputs; 2]>> =
        const { RefCell::new(None) };
}

// The C++ compile and its translator callback execute on the same thread.
#[unsafe(no_mangle)]
unsafe extern "C" fn piano_render_gfx_specialize(
    vertex: *const RenderFunctionConstant,
    vertex_count: usize,
    fragment: *const RenderFunctionConstant,
    fragment_count: usize,
    vertex_links: *const crate::compute::AirLink,
    vertex_link_count: usize,
    fragment_links: *const crate::compute::AirLink,
    fragment_link_count: usize,
) -> bool {
    let _ = SPECIALIZATION.take();
    // These records have the same wire layout as the compute AIR constants.
    fn values(
        constants: *const RenderFunctionConstant,
        count: usize,
    ) -> Result<FunctionConstantValues, ()> {
        let mut result = FunctionConstantValues::defaults();
        if count != 0 {
            for c in unsafe { slice::from_raw_parts(constants, count) } {
                let ty = DataType::try_from(c.metal_data_type).map_err(|_| ())?;
                let bytes = unsafe { slice::from_raw_parts(c.bytes, c.length) };
                let value = FunctionConstantValue::new(ty, bytes);
                if c.name_length == 0 {
                    result.by_index.insert(c.index, value);
                } else {
                    let name = unsafe { slice::from_raw_parts(c.name, c.name_length) };
                    result.by_name.insert(std::str::from_utf8(name).map_err(|_| ())?.into(), value);
                }
            }
        }
        Ok(result)
    }

    catch_unwind(|| {
        let stage = |constants, count, links, len| {
            let (links, preloaded) = unsafe { crate::compute::air_links(links, len) }.map_err(|_| ())?;
            Ok::<_, ()>(StageInputs { constants: values(constants, count)?, links, preloaded })
        };
        let vertex = stage(vertex, vertex_count, vertex_links, vertex_link_count)?;
        let fragment = stage(fragment, fragment_count, fragment_links, fragment_link_count)?;
        SPECIALIZATION.set(Some([vertex, fragment]));
        Ok::<(), ()>(())
    }).is_ok_and(|result| result.is_ok())
}

#[unsafe(no_mangle)]
extern "C" fn piano_render_gfx_clear_specialization() {
    let _ = SPECIALIZATION.take();
}

/// Sets the constant at `index`, when `stage` declares it and its caller left it unset, to zero
/// (false for a bool). False when the stage has no such constant.
fn zero_unset_constant(stage: &mut StageSource, index: u32) -> Result<bool, String> {
    let StageSource::Function(function) = stage else { return Ok(false) };
    let Some(constant) = function.function.info().constants.iter()
        .find(|c| c.index == Some(index)).cloned() else { return Ok(false) };
    if function.constants.by_name.contains_key(&constant.name) || function.constants.by_index.contains_key(&index) {
        return Ok(false);
    }
    let Some(ty) = constant.ty else {
        return Err(format!("function constant {} has no known type", constant.name));
    };
    let bytes = constant_bytes(ty.as_raw());
    if bytes == 0 {
        return Err(format!("function constant {} of type {} takes no value", constant.name, ty.as_raw()));
    }
    function.constants.by_index.insert(index, FunctionConstantValue::new(ty, vec![0u8; bytes]));
    Ok(true)
}

/// Packed bytes of a function constant's `MTLDataType`: each scalar family numbers its 1- to 4-lane types consecutively.
pub(super) fn constant_bytes(raw: u32) -> usize {
    let (first, scalar) = match raw {
        3..=6 => (3, 4),
        16..=19 => (16, 2),
        29..=32 => (29, 4),
        33..=36 => (33, 4),
        37..=40 => (37, 2),
        41..=44 => (41, 2),
        45..=48 => (45, 1),
        49..=52 => (49, 1),
        53..=56 => (53, 1),
        81..=84 => (81, 8),
        85..=88 => (85, 8),
        121..=124 => (121, 2),
        _ => return 0,
    };
    (raw - first + 1) as usize * scalar
}

#[unsafe(no_mangle)]
unsafe extern "C" fn gfx_translate_stage_air(
    bytes: *const u8,
    length: usize,
    entry: *const c_char,
    stage: u32,
    constants: *const super::compute::FunctionConstant,
    constant_count: usize,
    consume: unsafe extern "C" fn(*mut c_void, *const AirStage) -> i32,
    context: *mut c_void,
    error: *mut c_char,
    capacity: usize,
) -> i32 {
    let result = catch_unwind(|| {
        let entry = unsafe { CStr::from_ptr(entry) }
            .to_str()
            .map_err(|error| error.to_string())?;
        let bytes = unsafe { slice::from_raw_parts(bytes, length) };
        let constants = unsafe { super::compute::constant_values(constants, constant_count) }?;
        translate_stage(bytes, entry, stage, constants, |stage| unsafe { consume(context, stage) })
    });
    finish_translation(result, error, capacity)
}

fn translate_with_constants(
    vs: &[u8],
    fs: Option<(&[u8], &str)>,
    vertex: &str,
    options: &Options,
    specialization: [StageInputs; 2],
    consume: impl FnOnce(&AirStage, Option<&AirStage>) -> i32,
) -> Result<i32, String> {
    let budget = Budget::standard();
    let vs_bytes = vs;
    let vs = library(vs)?.function(vertex).map_err(|e| e.to_string())?;
    if vs.info().stage != FunctionStage::Vertex {
        return Err("expected a vertex entry".into());
    }
    let attributes = vertex_descriptor(&vs, &budget)?;
    let [vertex_inputs, fragment_inputs] = specialization;
    let stage = |function, input: StageInputs| {
        let mut descriptor = FunctionDescriptor::new(function).with_linked(input.links);
        descriptor.constants = input.constants;
        crate::compute::set_libraries(&mut descriptor, input.preloaded);
        descriptor
    };
    let vertex = stage(vs, vertex_inputs);
    let mut descriptor = RenderPipelineDescriptor::new(StageSource::Function(vertex));
    if let Some((fs_bytes, fragment)) = fs {
        let fs_fn = library(fs_bytes)?.function(fragment).map_err(|e| e.to_string())?;
        if fs_fn.info().stage != FunctionStage::Fragment {
            return Err("expected a vertex entry and a fragment entry".into());
        }
        descriptor.fragment = Some(StageSource::Function(stage(fs_fn, fragment_inputs)));
    }
    if !attributes.attributes.is_empty() {
        descriptor.vertex_descriptor = Some(attributes);
    }
    for (index, &format) in options.color_formats.iter().enumerate() {
        if format != 0 {
            descriptor.color_attachments[index] = Some(ColorAttachmentDescriptor::new(
                PixelFormat::try_from(format).map_err(|_| format!("unknown color format {format}"))?,
            ));
        }
    }
    // The pass programs a separate A830 S8 plane. This VS/FS translator
    // needs the depth aspect to type the shader export. Fixed-function
    // stencil is owned by the pass and is independent of that export.
    let shader_depth = match options.depth_format {
        260 => 252,
        253 => 0,
        format => format,
    };
    if shader_depth != 0 {
        descriptor.depth_format = Some(
            PixelFormat::try_from(shader_depth)
                .map_err(|_| format!("unknown depth format {shader_depth}"))?,
        );
    }
    descriptor.raster_sample_count = options.samples;
    // Above 1 the pipeline is a multiview pipeline: link checks the feature and the view limit.
    descriptor.max_vertex_amplification_count = options.amplification_max.max(1);
    // Metal accepts a function whose code reads a constant the caller left unset (Core Animation's
    // generic fixed_frag_lph_cpf, spec Xgc, reads constants only its other specializations set);
    // the translator needs a value for that read (NeedsInput FunctionConstant). Each refusal names
    // one constant: it is set to zero (the value such a read yields) in the fragment stage, or in
    // the vertex stage once the fragment has it, and the pipeline compiled again. Every other
    // unset constant stays undefined, so is_function_constant_defined and the defaults it selects
    // keep their meaning.
    let declared = |stage: &StageSource| match stage {
        StageSource::Function(function) => function.function.info().constants.len(),
        _ => 0,
    };
    let limit = declared(&descriptor.vertex) + descriptor.fragment.as_ref().map_or(0, declared);
    let mut zeroed = 0;
    let pipeline = loop {
        match device()?.compile_render_pipeline(&descriptor, &budget) {
            Err(Error::NeedsInput(RuntimeInput::FunctionConstant { index })) if zeroed < limit => {
                let zeroed_fs = match descriptor.fragment.as_mut() {
                    Some(fragment) => zero_unset_constant(fragment, index)?,
                    None => false,
                };
                if !zeroed_fs && !zero_unset_constant(&mut descriptor.vertex, index)? {
                    return Err(format!("needs function constant {index}, which neither stage leaves unset"));
                }
                zeroed += 1;
            }
            other => break other.map_err(|e| e.to_string())?,
        }
    };
    match (fs.is_some(), pipeline.stages.as_slice()) {
        (true, [vs, fs]) => {
            let vs = vertex_translation(&pipeline, vs, vs_bytes, options.samples, options.amplification_count.max(1))?;
            let fs = Translation::new(&pipeline, fs, Stage::Fragment, options.samples, options.amplification_count.max(1))?;
            Ok(consume(&vs.view(), Some(&fs.view())))
        }
        (false, [vs]) => {
            let vs = vertex_translation(&pipeline, vs, vs_bytes, options.samples, options.amplification_count.max(1))?;
            Ok(consume(&vs.view(), None))
        }
        _ => Err("direct render requires linked VS/FS stages".into()),
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_render_translate_air(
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
    let Some(specialization) = SPECIALIZATION.take() else {
        return unsafe {
            gfx_translate_air(vs, vs_len, fs, fs_len, vertex, fragment, options,
                              consume, context, error, capacity)
        };
    };
    let result = catch_unwind(|| {
        if vs.is_null() || vs_len == 0 || vertex.is_null() {
            return Err("graphics vertex stage requires AIR bytes and an entry name".into());
        }
        let vertex = unsafe { CStr::from_ptr(vertex) }.to_str().map_err(|e| e.to_string())?;
        let fragment_name = if fragment.is_null() {
            ""
        } else {
            unsafe { CStr::from_ptr(fragment) }.to_str().map_err(|e| e.to_string())?
        };
        let fs_opt = match (fs.is_null() || fs_len == 0, fragment_name.is_empty()) {
            (true, true) => None,
            (false, false) => Some((unsafe { slice::from_raw_parts(fs, fs_len) }, fragment_name)),
            _ => return Err("fragment stage requires both AIR bytes and an entry name".into()),
        };
        translate_with_constants(
            unsafe { slice::from_raw_parts(vs, vs_len) },
            fs_opt,
            vertex,
            unsafe { &*options },
            specialization,
            |vs, fs| unsafe { consume(context, vs, fs.map_or(std::ptr::null(), |s| s as *const _)) },
        )
    });
    let message = match result {
        Ok(Ok(code)) => return code,
        Ok(Err(message)) => message,
        Err(_) => "specialized AIR graphics translation panicked".into(),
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
