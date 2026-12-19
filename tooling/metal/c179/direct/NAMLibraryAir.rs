// SPDX-License-Identifier: MIT
// Included in the Direct AIR archive for the NAM object layer.
mod nam_library_air {
    use metal2vulkan::Budget;
    use metal2vulkan::error::{DescriptorError, Error, RuntimeInput};
    use metal2vulkan::library::{
        DynamicLibrary, Function, FunctionConstantValue, FunctionStage, Library,
    };
    use metal2vulkan::metal::{
        AttributeFormat, BindingAccess, BindingType, IndexType, PatchType, StepFunction,
        VertexFormat, VertexStepFunction,
    };
    use metal2vulkan::pipeline::{
        ComputePipelineDescriptor, FunctionDescriptor, RenderPipelineDescriptor,
        StageInputAttributeDescriptor, StageInputDescriptor, StageInputLayoutDescriptor,
        StageSource, VertexAttributeDescriptor, VertexBufferLayoutDescriptor, VertexDescriptor,
    };
    use metal2vulkan::reflection::SlotWrite;
    use std::ffi::{CStr, c_char, c_void};
    use std::fmt::Write as _;
    use std::slice;
    use std::sync::Mutex;
    use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

    static CONTAINERS_HASHED: AtomicU64 = AtomicU64::new(0);
    static CONTAINER_BYTES_HASHED: AtomicU64 = AtomicU64::new(0);

    // The object that owns one parsed library's AIR bytes. key_seed stores the
    // serialized Direct shader-key SHA-256 mid-state for this library's bytes,
    // computed once on first use and shared by every later key of the site.
    pub(super) struct AirLibrary {
        library: Library,
        key_seed: Mutex<Option<Box<[u8]>>>,
    }

    // C side that fills the serialized seed: (context, out, capacity, written) -> ok.
    pub(super) type KeySeedCompute = extern "C" fn(*mut c_void, *mut u8, usize, *mut usize) -> bool;

    // Generous fixed stack buffer for the serialized seed: identity fields,
    // build tag, source pointer/length and the SHA-256 context. The C side
    // refuses anything larger, which leaves the key path hashing as before.
    const KEY_SEED_CAPACITY: usize = 512;

    #[repr(C)]
    pub(super) struct AttrSpec {
        attribute_index: u32,
        format: u32,
        offset: u32,
        buffer_index: u32,
    }

    #[repr(C)]
    pub(super) struct LayoutSpec {
        buffer_index: u32,
        stride: u64,
        step_function: u32,
        step_rate: u32,
    }

    mod reflection_json {
        use metal2vulkan::reflection::{
            ArrayType, Binding, PointerType, StructType, TextureReferenceType,
        };
        use std::fmt::Write;

        pub(super) fn string(out: &mut String, s: &str) {
            out.push('"');
            for c in s.chars() {
                match c {
                    '"' => out.push_str("\\\""),
                    '\\' => out.push_str("\\\\"),
                    c if (c as u32) < 0x20 => {
                        let _ = write!(out, "\\u{:04x}", c as u32);
                    }
                    c => out.push(c),
                }
            }
            out.push('"');
        }

        fn structure(out: &mut String, s: &StructType) {
            out.push_str("{\"members\":[");
            for (i, m) in s.members().iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push_str("{\"name\":");
                string(out, m.name());
                let _ = write!(
                    out,
                    ",\"offset\":{},\"dataType\":{},\"argumentIndex\":{}",
                    m.offset(),
                    m.data_type().as_raw(),
                    m.argument_index()
                );
                if let Some(t) = m.struct_type() {
                    out.push_str(",\"struct\":");
                    structure(out, t);
                }
                if let Some(t) = m.array_type() {
                    out.push_str(",\"array\":");
                    array(out, t);
                }
                if let Some(t) = m.pointer_type() {
                    out.push_str(",\"pointer\":");
                    pointer(out, t);
                }
                if let Some(t) = m.texture_reference_type() {
                    out.push_str(",\"texture\":");
                    texture_reference(out, t);
                }
                out.push('}');
            }
            out.push_str("]}");
        }

        fn array(out: &mut String, a: &ArrayType) {
            let _ = write!(
                out,
                "{{\"elementType\":{},\"length\":{},\"stride\":{},\"argumentIndexStride\":{}",
                a.element_type().as_raw(),
                a.array_length(),
                a.stride(),
                a.argument_index_stride()
            );
            if let Some(t) = a.element_struct_type() {
                out.push_str(",\"struct\":");
                structure(out, t);
            }
            if let Some(t) = a.element_array_type() {
                out.push_str(",\"array\":");
                array(out, t);
            }
            if let Some(t) = a.element_pointer_type() {
                out.push_str(",\"pointer\":");
                pointer(out, t);
            }
            if let Some(t) = a.element_texture_reference_type() {
                out.push_str(",\"texture\":");
                texture_reference(out, t);
            }
            out.push('}');
        }

        fn pointer(out: &mut String, p: &PointerType) {
            let _ = write!(
                out,
                "{{\"elementType\":{},\"access\":{},\"alignment\":{},\"size\":{},\"argumentBuffer\":{}",
                p.element_type().as_raw(),
                p.access().as_raw(),
                p.alignment(),
                p.data_size(),
                p.element_is_argument_buffer()
            );
            if let Some(t) = p.element_struct_type() {
                out.push_str(",\"struct\":");
                structure(out, t);
            }
            if let Some(t) = p.element_array_type() {
                out.push_str(",\"array\":");
                array(out, t);
            }
            out.push('}');
        }

        fn texture_reference(out: &mut String, t: &TextureReferenceType) {
            let _ = write!(
                out,
                "{{\"dataType\":{},\"textureType\":{},\"access\":{},\"depth\":{}}}",
                t.texture_data_type().as_raw(),
                t.texture_type().as_raw(),
                t.access().as_raw(),
                t.is_depth_texture()
            );
        }

        fn binding(out: &mut String, b: &Binding) {
            out.push_str("{\"name\":");
            string(out, b.name());
            let _ = write!(
                out,
                ",\"type\":{},\"access\":{},\"index\":{},\"used\":{},\"argument\":{}",
                b.binding_type().as_raw(),
                b.access().as_raw(),
                b.index(),
                b.is_used(),
                b.is_argument()
            );
            if let Some(buffer) = b.buffer() {
                let _ = write!(
                    out,
                    ",\"buffer\":{{\"alignment\":{},\"size\":{},\"dataType\":{}",
                    buffer.buffer_alignment(),
                    buffer.buffer_data_size(),
                    buffer.buffer_data_type().as_raw()
                );
                if let Some(t) = buffer.buffer_struct_type() {
                    out.push_str(",\"struct\":");
                    structure(out, t);
                }
                if let Some(t) = buffer.buffer_pointer_type() {
                    out.push_str(",\"pointer\":");
                    pointer(out, t);
                }
                out.push('}');
            }
            if let Some(t) = b.threadgroup() {
                let _ = write!(
                    out,
                    ",\"threadgroup\":{{\"alignment\":{},\"size\":{}}}",
                    t.threadgroup_memory_alignment(),
                    t.threadgroup_memory_data_size()
                );
            }
            if let Some(t) = b.texture() {
                let _ = write!(
                    out,
                    ",\"texture\":{{\"textureType\":{},\"dataType\":{},\"depth\":{},\"arrayLength\":{}}}",
                    t.texture_type().as_raw(),
                    t.texture_data_type().as_raw(),
                    t.is_depth_texture(),
                    t.array_length()
                );
            }
            out.push('}');
        }

        pub(super) fn stage(out: &mut String, name: &str, bindings: &[Binding]) {
            let _ = write!(out, "\"{name}\":[");
            for (i, b) in bindings.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                binding(out, b);
            }
            out.push(']');
        }

        pub(super) fn attributes(
            out: &mut String,
            key: &str,
            attrs: Option<&[metal2vulkan::reflection::Attribute]>,
        ) {
            let _ = write!(out, "\"{key}\":");
            let Some(attrs) = attrs else {
                out.push_str("null");
                return;
            };
            out.push('[');
            for (i, a) in attrs.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push_str("{\"name\":");
                string(out, a.name());
                let _ = write!(
                    out,
                    ",\"attributeIndex\":{},\"attributeType\":{},\"active\":{},\"patchData\":{},\"patchControlPointData\":{}}}",
                    a.attribute_index(),
                    a.attribute_type().as_raw(),
                    a.is_active(),
                    a.is_patch_data(),
                    a.is_patch_control_point_data()
                );
            }
            out.push(']');
        }

        pub(super) fn function_constants(
            out: &mut String,
            constants: &std::collections::BTreeMap<
                String,
                metal2vulkan::reflection::FunctionConstant,
            >,
        ) {
            out.push_str("\"functionConstants\":[");
            for (i, c) in constants.values().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push_str("{\"name\":");
                string(out, c.name());
                let _ = write!(
                    out,
                    ",\"type\":{},\"index\":{},\"required\":{}}}",
                    c.data_type().as_raw(),
                    c.index(),
                    c.is_required()
                );
            }
            out.push(']');
        }
    }

    fn constant_bytes(raw: u32) -> usize {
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

    unsafe fn resolve_function(
        library: *const AirLibrary,
        bytes: *const u8,
        length: usize,
        entry: *const c_char,
    ) -> Option<Function> {
        if entry.is_null() {
            return None;
        }
        let entry = unsafe { CStr::from_ptr(entry) }.to_str().ok()?;
        let lib = if !library.is_null() {
            unsafe { &*library }.library.clone()
        } else {
            if bytes.is_null() || length == 0 || length > isize::MAX as usize {
                return None;
            }
            Library::parse(unsafe { slice::from_raw_parts(bytes, length) }).ok()?
        };
        lib.function(entry).ok()
    }

    unsafe fn stage_descriptor(
        library: *const AirLibrary,
        bytes: *const u8,
        length: usize,
        entry: *const c_char,
        constants: *const crate::compute::FunctionConstant,
        constant_count: usize,
        linked: *const crate::compute::AirLink,
        linked_count: usize,
    ) -> Option<FunctionDescriptor> {
        let function = unsafe { resolve_function(library, bytes, length, entry) }?;
        let values = unsafe { crate::compute::constant_values(constants, constant_count) }.ok()?;
        let (links, preloaded) = unsafe { crate::compute::air_links(linked, linked_count) }.ok()?;
        let mut descriptor = FunctionDescriptor::new(function).with_linked(links);
        descriptor.constants = values;
        crate::compute::set_libraries(&mut descriptor, preloaded);
        Some(descriptor)
    }

    fn declared_constant_limit(stage: &StageSource) -> usize {
        match stage {
            StageSource::Function(fd) => {
                let info_len = fd.function.info().constants.len();
                if info_len != 0 {
                    info_len
                } else {
                    fd.function
                        .function_constants_dictionary()
                        .map_or(0, |d| d.len())
                }
            }
            _ => 0,
        }
    }

    fn zero_unset_stage_constant(stage: &mut StageSource, index: u32) -> bool {
        let StageSource::Function(function) = stage else {
            return false;
        };
        if let Some(constant) = function
            .function
            .info()
            .constants
            .iter()
            .find(|c| c.index == Some(index))
            .cloned()
        {
            if function.constants.by_name.contains_key(&constant.name)
                || function.constants.by_index.contains_key(&index)
            {
                return false;
            }
            if let Some(ty) = constant.ty {
                let bytes = constant_bytes(ty.as_raw() as u32);
                if bytes != 0 {
                    function
                        .constants
                        .by_index
                        .insert(index, FunctionConstantValue::new(ty, vec![0u8; bytes]));
                    return true;
                }
            }
        }
        let Ok(declared) = function.function.function_constants_dictionary() else {
            return false;
        };
        for (name, constant) in declared {
            if constant.index() != index {
                continue;
            }
            if function.constants.by_name.contains_key(&name)
                || function.constants.by_index.contains_key(&index)
            {
                return false;
            }
            let ty = constant.data_type();
            let bytes = constant_bytes(ty.as_raw() as u32);
            if bytes == 0 {
                return false;
            }
            function
                .constants
                .by_index
                .insert(index, FunctionConstantValue::new(ty, vec![0u8; bytes]));
            return true;
        }
        false
    }

    pub(super) unsafe fn library_create(bytes: *const u8, length: usize) -> *mut AirLibrary {
        if bytes.is_null() || length == 0 || length > isize::MAX as usize {
            return std::ptr::null_mut();
        }
        std::panic::catch_unwind(|| {
            let bytes = unsafe { slice::from_raw_parts(bytes, length) };
            let library = Library::parse(bytes).ok()?;
            CONTAINERS_HASHED.fetch_add(1, Relaxed);
            CONTAINER_BYTES_HASHED.fetch_add(length as u64, Relaxed);
            Some(Box::into_raw(Box::new(AirLibrary {
                library,
                key_seed: Mutex::new(None),
            })))
        })
        .ok()
        .flatten()
        .unwrap_or(std::ptr::null_mut())
    }

    pub(super) unsafe fn library_destroy(library: *mut AirLibrary) {
        drop(unsafe { Box::from_raw(library) });
    }

    pub(super) unsafe fn library_key_seed(
        library: *const AirLibrary,
        compute: Option<KeySeedCompute>,
        context: *mut c_void,
    ) -> *const u8 {
        if library.is_null() || compute.is_none() {
            return std::ptr::null();
        }
        let owner: &AirLibrary = unsafe { &*library };
        let mut seed = owner
            .key_seed
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if seed.is_none() {
            let mut buffer = [0u8; KEY_SEED_CAPACITY];
            let mut written = 0usize;
            let ok = compute.unwrap()(context, buffer.as_mut_ptr(), buffer.len(), &mut written);
            if ok && written != 0 && written <= buffer.len() {
                *seed = Some(buffer[..written].to_vec().into_boxed_slice());
            }
        }
        match seed.as_ref() {
            Some(bytes) => bytes.as_ptr(),
            None => std::ptr::null(),
        }
    }

    pub(super) fn library_hash(library: &AirLibrary) -> *const u8 {
        library.library.content_hash().as_ptr()
    }

    pub(super) fn library_bytes(library: &AirLibrary) -> *const u8 {
        library.library.bytes().as_ptr()
    }

    pub(super) fn library_functions(
        library: &AirLibrary,
        context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
    ) {
        for function in library.library.functions() {
            let stage = match function.stage {
                FunctionStage::Vertex => 1,
                FunctionStage::Fragment => 2,
                FunctionStage::Kernel => 3,
                FunctionStage::Visible => 5,
                FunctionStage::Intersection => 6,
                _ => continue,
            };
            visit(context, function.name.as_ptr(), function.name.len(), stage);
        }
    }

    pub(super) unsafe fn constant_indices(
        library: &AirLibrary,
        entry: *const c_char,
        context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
    ) -> bool {
        if entry.is_null() {
            return false;
        }
        std::panic::catch_unwind(|| {
            let entry = unsafe { CStr::from_ptr(entry) }.to_str().ok()?;
            let index = library
                .library
                .functions()
                .position(|function| function.name == entry)?;
            let function = library.library.function_at(index as u32).ok()?;
            for constant in function.info().constants {
                if let Some(index) = constant.index {
                    visit(context, constant.name.as_ptr(), constant.name.len(), index);
                }
            }
            Some(())
        })
        .ok()
        .flatten()
        .is_some()
    }

    pub(super) fn dynamic_library(
        library: &AirLibrary,
        validate: bool,
        context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize),
    ) -> bool {
        std::panic::catch_unwind(|| {
            let dynamic = if validate {
                DynamicLibrary::new(library.library.clone(), &Budget::standard())
            } else {
                DynamicLibrary::loaded(library.library.clone())
            }
            .ok()?;
            let name = dynamic.install_name();
            visit(context, name.as_ptr(), name.len());
            Some(())
        })
        .ok()
        .flatten()
        .is_some()
    }

    pub(super) fn hash_stats(containers: &mut u64, bytes: &mut u64) {
        *containers = CONTAINERS_HASHED.load(Relaxed);
        *bytes = CONTAINER_BYTES_HASHED.load(Relaxed);
    }

    pub(super) unsafe fn function_reflection(
        library: *const AirLibrary,
        bytes: *const u8,
        length: usize,
        entry: *const c_char,
        context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize),
    ) -> bool {
        std::panic::catch_unwind(|| {
            let function = unsafe { resolve_function(library, bytes, length, entry) }?;
            let reflection = function.reflection(&Budget::standard()).ok()??;
            let mut json = String::from("{");
            reflection_json::stage(&mut json, "bindings", reflection.bindings());
            if let Some(annotation) = reflection.user_annotation() {
                json.push_str(",\"userAnnotation\":");
                reflection_json::string(&mut json, annotation);
            }
            json.push('}');
            visit(context, json.as_ptr(), json.len());
            Some(())
        })
        .ok()
        .flatten()
        .is_some()
    }

    pub(super) unsafe fn function_properties(
        library: *const AirLibrary,
        bytes: *const u8,
        length: usize,
        entry: *const c_char,
        specialized: bool,
        constants: *const crate::compute::FunctionConstant,
        constant_count: usize,
        context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize),
    ) -> bool {
        use std::fmt::Write;
        std::panic::catch_unwind(|| {
            let budget = Budget::standard();
            let (props, cdict) = if !specialized {
                let function = unsafe { resolve_function(library, bytes, length, entry) }?;
                let props = function.properties(&budget).ok()?;
                let cdict = function.function_constants_dictionary().ok()?;
                (props, cdict)
            } else {
                let fd = unsafe {
                    stage_descriptor(
                        library,
                        bytes,
                        length,
                        entry,
                        constants,
                        constant_count,
                        std::ptr::null(),
                        0,
                    )
                }?;
                let mut stage = StageSource::Function(fd);
                let limit = declared_constant_limit(&stage);
                let mut zeroed = 0usize;
                let props = loop {
                    let StageSource::Function(ref cur) = stage else {
                        return None;
                    };
                    match cur.function.specialized_properties(&cur.constants, &budget) {
                        Ok(p) => break p,
                        Err(Error::NeedsInput(RuntimeInput::FunctionConstant { index }))
                            if zeroed < limit && zero_unset_stage_constant(&mut stage, index) =>
                        {
                            zeroed += 1;
                        }
                        Err(_) => return None,
                    }
                };
                (props, std::collections::BTreeMap::new())
            };
            let patch_type: u32 = match props.patch_type() {
                PatchType::None => 0,
                PatchType::Triangle => 1,
                PatchType::Quad => 2,
                _ => 0,
            };
            let patch_count: i64 = props
                .patch_control_point_count()
                .map_or(-1, i64::from);
            let mut json = String::from("{");
            let _ = write!(
                json,
                "\"patchType\":{patch_type},\"patchControlPointCount\":{patch_count},"
            );
            reflection_json::attributes(&mut json, "vertexAttributes", props.vertex_attributes());
            json.push(',');
            reflection_json::attributes(
                &mut json,
                "stageInputAttributes",
                props.stage_input_attributes(),
            );
            json.push(',');
            reflection_json::function_constants(&mut json, &cdict);
            json.push('}');
            visit(context, json.as_ptr(), json.len());
            Some(())
        })
        .ok()
        .flatten()
        .is_some()
    }

    pub(super) unsafe fn stage_reflection(
        library: *const AirLibrary,
        bytes: *const u8,
        length: usize,
        entry: *const c_char,
        constants: *const crate::compute::FunctionConstant,
        constant_count: usize,
        context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize),
    ) -> bool {
        std::panic::catch_unwind(|| {
            let fd = unsafe {
                stage_descriptor(
                    library,
                    bytes,
                    length,
                    entry,
                    constants,
                    constant_count,
                    std::ptr::null(),
                    0,
                )
            }?;
            let raw_fn = fd.function.clone();
            let mut descriptor = ComputePipelineDescriptor::new(StageSource::Function(fd));
            let budget = Budget::standard();
            let limit = declared_constant_limit(&descriptor.kernel);
            let mut zeroed = 0usize;
            let bindings = loop {
                match descriptor.reflection(&budget) {
                    Ok(reflected) => break reflected.bindings().to_vec(),
                    Err(Error::NeedsInput(RuntimeInput::FunctionConstant { index }))
                        if zeroed < limit
                            && zero_unset_stage_constant(&mut descriptor.kernel, index) =>
                    {
                        zeroed += 1;
                    }
                    Err(Error::NeedsInput(
                        RuntimeInput::LinkedFunction { .. }
                        | RuntimeInput::DynamicSymbol { .. }
                        | RuntimeInput::DynamicLibrary { .. },
                    )) => {
                        let reflected = raw_fn.reflection(&budget).ok()??;
                        break reflected.bindings().to_vec();
                    }
                    Err(_) => return None,
                }
            };
            let mut json = String::from("{");
            reflection_json::stage(&mut json, "bindings", &bindings);
            json.push('}');
            visit(context, json.as_ptr(), json.len());
            Some(())
        })
        .ok()
        .flatten()
        .is_some()
    }

    pub(super) unsafe fn compute_pipeline_reflection(
        library: *const AirLibrary,
        bytes: *const u8,
        length: usize,
        entry: *const c_char,
        constants: *const crate::compute::FunctionConstant,
        constant_count: usize,
        linked: *const crate::compute::AirLink,
        linked_count: usize,
        max_call_stack_depth: u32,
        stage_attrs: *const AttrSpec,
        stage_attr_count: usize,
        stage_layouts: *const LayoutSpec,
        stage_layout_count: usize,
        index_type: u32,
        index_buffer_index: u32,
        context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize),
    ) -> bool {
        std::panic::catch_unwind(|| {
            let fd = unsafe {
                stage_descriptor(
                    library,
                    bytes,
                    length,
                    entry,
                    constants,
                    constant_count,
                    linked,
                    linked_count,
                )
            }?;
            let mut descriptor = ComputePipelineDescriptor::new(StageSource::Function(fd));
            descriptor.max_call_stack_depth = max_call_stack_depth.max(1);
            if stage_attr_count != 0 || stage_layout_count != 0 {
                let mut sid = StageInputDescriptor::new();
                sid.index_type = IndexType::try_from(index_type).ok()?;
                sid.index_buffer_index = index_buffer_index;
                if stage_attr_count != 0 && !stage_attrs.is_null() {
                    for a in unsafe { slice::from_raw_parts(stage_attrs, stage_attr_count) } {
                        let fmt = AttributeFormat::try_from(a.format).ok()?;
                        sid.attributes.insert(
                            a.attribute_index,
                            StageInputAttributeDescriptor::new(fmt, a.offset, a.buffer_index),
                        );
                    }
                }
                if stage_layout_count != 0 && !stage_layouts.is_null() {
                    for l in unsafe { slice::from_raw_parts(stage_layouts, stage_layout_count) } {
                        let stride = if l.stride == u64::MAX {
                            None
                        } else {
                            Some(u32::try_from(l.stride).ok()?)
                        };
                        let mut ld = StageInputLayoutDescriptor::new(stride);
                        ld.step_function = StepFunction::try_from(l.step_function).ok()?;
                        ld.step_rate = l.step_rate;
                        sid.layouts.insert(l.buffer_index, ld);
                    }
                }
                descriptor.stage_input = Some(sid);
            }
            let budget = Budget::standard();
            let limit = declared_constant_limit(&descriptor.kernel);
            let mut zeroed = 0usize;
            let reflected = loop {
                match descriptor.reflection(&budget) {
                    Ok(r) => break r,
                    Err(Error::NeedsInput(RuntimeInput::FunctionConstant { index }))
                        if zeroed < limit
                            && zero_unset_stage_constant(&mut descriptor.kernel, index) =>
                    {
                        zeroed += 1;
                    }
                    Err(_) => return None,
                }
            };
            let mut json = String::from("{");
            reflection_json::stage(&mut json, "bindings", reflected.bindings());
            json.push('}');
            visit(context, json.as_ptr(), json.len());
            Some(())
        })
        .ok()
        .flatten()
        .is_some()
    }

    // A stage's bindings as its arguments state them without a type description: the name, the
    // kind, the index, the access and the use of each one. The buffer, texture and threadgroup
    // kinds carry no type here (dataType 0 is MTLDataTypeNone, sizes 0).
    fn fallback_stage(out: &mut String, name: &str, slots: &[SlotWrite]) {
        let _ = write!(out, "\"{name}\":[");
        let mut first = true;
        for b in slots {
            let (Some(kind), Some(index)) = (b.binding_type, b.index) else {
                continue;
            };
            if !first {
                out.push(',');
            }
            first = false;
            out.push_str("{\"name\":");
            reflection_json::string(out, &b.name);
            let _ = write!(
                out,
                ",\"type\":{},\"access\":{},\"index\":{},\"used\":{},\"argument\":true",
                kind.as_raw(),
                b.access.unwrap_or(BindingAccess::ReadOnly).as_raw(),
                index,
                b.used
            );
            match kind {
                BindingType::Buffer => {
                    out.push_str(",\"buffer\":{\"alignment\":0,\"size\":0,\"dataType\":0}")
                }
                BindingType::ThreadgroupMemory => {
                    out.push_str(",\"threadgroup\":{\"alignment\":0,\"size\":0}")
                }
                BindingType::Texture => {
                    let _ = write!(out,
                        ",\"texture\":{{\"textureType\":0,\"dataType\":0,\"depth\":false,\"arrayLength\":{}}}",
                        b.count.unwrap_or(1));
                }
                _ => {}
            }
            out.push('}');
        }
        out.push(']');
    }

    fn write_cause(cause: *mut c_char, capacity: usize, text: &str) {
        if capacity == 0 || cause.is_null() {
            return;
        }
        // Keep whole characters: the text is logged and shown, never parsed.
        let mut end = text.len().min(capacity - 1);
        while end > 0 && !text.is_char_boundary(end) {
            end -= 1;
        }
        unsafe {
            std::ptr::copy_nonoverlapping(text.as_ptr(), cause.cast(), end);
            *cause.add(end) = 0;
        }
    }

    // The reflection JSON of the pipeline, and what kept it from being the exact answer (None
    // when it is). Every library or descriptor problem names itself in the Err: the pipeline is
    // then not reflected.
    unsafe fn render_pipeline_json(
        vs_library: *const AirLibrary,
        vs_bytes: *const u8,
        vs_length: usize,
        vs_entry: *const c_char,
        vs_constants: *const crate::compute::FunctionConstant,
        vs_constant_count: usize,
        vs_linked: *const crate::compute::AirLink,
        vs_linked_count: usize,
        vs_max_depth: u32,
        fs_library: *const AirLibrary,
        fs_bytes: *const u8,
        fs_length: usize,
        fs_entry: *const c_char,
        fs_constants: *const crate::compute::FunctionConstant,
        fs_constant_count: usize,
        fs_linked: *const crate::compute::AirLink,
        fs_linked_count: usize,
        fs_max_depth: u32,
        vertex_attrs: *const AttrSpec,
        vertex_attr_count: usize,
        vertex_layouts: *const LayoutSpec,
        vertex_layout_count: usize,
    ) -> Result<(String, Option<String>), String> {
        if vs_entry.is_null() {
            return Err("missing vertex entry".into());
        }
        let entry_name = |entry: *const c_char| unsafe { CStr::from_ptr(entry) }.to_string_lossy();
        let vs = unsafe { stage_descriptor(
            vs_library,
            vs_bytes,
            vs_length,
            vs_entry,
            vs_constants,
            vs_constant_count,
            vs_linked,
            vs_linked_count,
        ) }
        .ok_or_else(|| format!("entry {} is not in its library or its constants do not apply", entry_name(vs_entry)))?;
        let mut descriptor = RenderPipelineDescriptor::new(StageSource::Function(vs));
        descriptor.max_vertex_call_stack_depth = vs_max_depth.max(1);
        descriptor.max_fragment_call_stack_depth = fs_max_depth.max(1);
        if !fs_entry.is_null() {
            let fs = unsafe { stage_descriptor(
                fs_library,
                fs_bytes,
                fs_length,
                fs_entry,
                fs_constants,
                fs_constant_count,
                fs_linked,
                fs_linked_count,
            ) }
            .ok_or_else(|| format!("entry {} is not in its library or its constants do not apply", entry_name(fs_entry)))?;
            descriptor.fragment = Some(StageSource::Function(fs));
        }
        if vertex_attr_count != 0 || vertex_layout_count != 0 {
            let mut vd = VertexDescriptor::new();
            if vertex_attr_count != 0 && !vertex_attrs.is_null() {
                for a in unsafe { slice::from_raw_parts(vertex_attrs, vertex_attr_count) } {
                    let fmt = VertexFormat::try_from(a.format)
                        .map_err(|_| format!("vertex attribute {} has an unknown format {}", a.attribute_index, a.format))?;
                    vd.attributes.insert(
                        a.attribute_index,
                        VertexAttributeDescriptor::new(fmt, a.offset, a.buffer_index),
                    );
                }
            }
            if vertex_layout_count != 0 && !vertex_layouts.is_null() {
                for l in unsafe { slice::from_raw_parts(vertex_layouts, vertex_layout_count) } {
                    let stride = if l.stride == u64::MAX {
                        None
                    } else {
                        Some(u32::try_from(l.stride).map_err(|_| {
                            format!("vertex buffer {} has a stride beyond 32 bits", l.buffer_index)
                        })?)
                    };
                    let mut ld = VertexBufferLayoutDescriptor::new(stride);
                    ld.step_function = VertexStepFunction::try_from(l.step_function).map_err(|_| {
                        format!("vertex buffer {} has an unknown step function {}", l.buffer_index, l.step_function)
                    })?;
                    ld.step_rate = l.step_rate;
                    vd.layouts.insert(l.buffer_index, ld);
                }
            }
            descriptor.vertex_descriptor = Some(vd);
        }
        let budget = Budget::standard();
        let limit = declared_constant_limit(&descriptor.vertex)
            + descriptor.fragment.as_ref().map_or(0, declared_constant_limit);
        let mut zeroed = 0usize;
        let mut layout_note = None;
        let reflected = loop {
            match descriptor.reflection(&budget) {
                Ok(r) => break Ok(r),
                Err(error @ Error::InvalidDescriptor(DescriptorError::VertexLayout { .. }))
                    if descriptor.vertex_descriptor.is_some() =>
                {
                    descriptor.vertex_descriptor = None;
                    layout_note = Some(format!("{error:?} (answered without vertex descriptor buffers)"));
                }
                Err(Error::NeedsInput(RuntimeInput::FunctionConstant { index })) if zeroed < limit => {
                    let zeroed_fs = descriptor
                        .fragment
                        .as_mut()
                        .is_some_and(|fs| zero_unset_stage_constant(fs, index));
                    if !zeroed_fs && !zero_unset_stage_constant(&mut descriptor.vertex, index) {
                        break Err(format!("function constant {index} has no value"));
                    }
                    zeroed += 1;
                }
                Err(error) => break Err(format!("{error:?}")),
            }
        };
        let mut json = String::from("{");
        let degraded = match reflected {
            Ok(reflected) => {
                reflection_json::stage(&mut json, "vertex", reflected.vertex_bindings());
                json.push(',');
                reflection_json::stage(&mut json, "fragment", reflected.fragment_bindings());
                layout_note
            }
            // Slot metadata is available for some arguments whose complete
            // type descriptions the reflector cannot represent.
            Err(refused) => match descriptor.slot_writes(&budget) {
                Ok(writes) => {
                    fallback_stage(&mut json, "vertex", writes.vertex_slots());
                    json.push(',');
                    fallback_stage(&mut json, "fragment", writes.fragment_slots());
                    Some(format!("{refused} (answered without type descriptions)"))
                }
                Err(error) => return Err(format!("{refused}; {error:?}")),
            },
        };
        json.push('}');
        Ok((json, degraded))
    }

    /// Report exact or partial stage bindings as JSON. The cause describes a
    /// partial or unavailable reflection. False means no JSON was produced.
    pub(super) unsafe fn render_pipeline_reflection(
        vs_library: *const AirLibrary,
        vs_bytes: *const u8,
        vs_length: usize,
        vs_entry: *const c_char,
        vs_constants: *const crate::compute::FunctionConstant,
        vs_constant_count: usize,
        vs_linked: *const crate::compute::AirLink,
        vs_linked_count: usize,
        vs_max_depth: u32,
        fs_library: *const AirLibrary,
        fs_bytes: *const u8,
        fs_length: usize,
        fs_entry: *const c_char,
        fs_constants: *const crate::compute::FunctionConstant,
        fs_constant_count: usize,
        fs_linked: *const crate::compute::AirLink,
        fs_linked_count: usize,
        fs_max_depth: u32,
        vertex_attrs: *const AttrSpec,
        vertex_attr_count: usize,
        vertex_layouts: *const LayoutSpec,
        vertex_layout_count: usize,
        context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize),
        cause: *mut c_char,
        cause_capacity: usize,
    ) -> bool {
        if cause_capacity != 0 && !cause.is_null() {
            unsafe { *cause = 0 };
        }
        let outcome = std::panic::catch_unwind(|| unsafe {
            render_pipeline_json(
                vs_library,
                vs_bytes,
                vs_length,
                vs_entry,
                vs_constants,
                vs_constant_count,
                vs_linked,
                vs_linked_count,
                vs_max_depth,
                fs_library,
                fs_bytes,
                fs_length,
                fs_entry,
                fs_constants,
                fs_constant_count,
                fs_linked,
                fs_linked_count,
                fs_max_depth,
                vertex_attrs,
                vertex_attr_count,
                vertex_layouts,
                vertex_layout_count,
            )
        });
        match outcome {
            Ok(Ok((json, degraded))) => {
                if let Some(text) = degraded {
                    write_cause(cause, cause_capacity, &text);
                }
                visit(context, json.as_ptr(), json.len());
                true
            }
            Ok(Err(text)) => {
                write_cause(cause, cause_capacity, &text);
                false
            }
            Err(_) => {
                write_cause(cause, cause_capacity, "the AIR reflection panicked");
                false
            }
        }
    }
}

// Exported at crate root so they share the crate-root codegen unit with
// piano_air_functions and are always pulled into libpiano_a830_direct.dylib.
#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_library_create(
    bytes: *const u8,
    length: usize,
) -> *mut nam_library_air::AirLibrary {
    unsafe { nam_library_air::library_create(bytes, length) }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_library_destroy(library: *mut nam_library_air::AirLibrary) {
    unsafe { nam_library_air::library_destroy(library) }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_library_key_seed(
    library: *const nam_library_air::AirLibrary,
    compute: Option<nam_library_air::KeySeedCompute>,
    context: *mut c_void,
) -> *const u8 {
    unsafe { nam_library_air::library_key_seed(library, compute, context) }
}

#[unsafe(no_mangle)]
extern "C" fn piano_nam_air_library_hash(library: &nam_library_air::AirLibrary) -> *const u8 {
    nam_library_air::library_hash(library)
}

#[unsafe(no_mangle)]
extern "C" fn piano_nam_air_library_bytes(library: &nam_library_air::AirLibrary) -> *const u8 {
    nam_library_air::library_bytes(library)
}

#[unsafe(no_mangle)]
extern "C" fn piano_nam_air_library_functions(
    library: &nam_library_air::AirLibrary,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
) {
    nam_library_air::library_functions(library, context, visit)
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_constant_indices(
    library: &nam_library_air::AirLibrary,
    entry: *const c_char,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
) -> bool {
    unsafe { nam_library_air::constant_indices(library, entry, context, visit) }
}

#[unsafe(no_mangle)]
extern "C" fn piano_nam_air_dynamic_library(
    library: &nam_library_air::AirLibrary,
    validate: bool,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize),
) -> bool {
    nam_library_air::dynamic_library(library, validate, context, visit)
}

#[unsafe(no_mangle)]
extern "C" fn piano_nam_air_hash_stats(containers: &mut u64, bytes: &mut u64) {
    nam_library_air::hash_stats(containers, bytes)
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_function_reflection(
    library: *const nam_library_air::AirLibrary,
    bytes: *const u8,
    length: usize,
    entry: *const c_char,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize),
) -> bool {
    unsafe { nam_library_air::function_reflection(library, bytes, length, entry, context, visit) }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_function_properties(
    library: *const nam_library_air::AirLibrary,
    bytes: *const u8,
    length: usize,
    entry: *const c_char,
    specialized: bool,
    constants: *const compute::FunctionConstant,
    constant_count: usize,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize),
) -> bool {
    unsafe {
        nam_library_air::function_properties(
            library,
            bytes,
            length,
            entry,
            specialized,
            constants,
            constant_count,
            context,
            visit,
        )
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_stage_reflection(
    library: *const nam_library_air::AirLibrary,
    bytes: *const u8,
    length: usize,
    entry: *const c_char,
    constants: *const compute::FunctionConstant,
    constant_count: usize,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize),
) -> bool {
    unsafe {
        nam_library_air::stage_reflection(
            library,
            bytes,
            length,
            entry,
            constants,
            constant_count,
            context,
            visit,
        )
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_compute_pipeline_reflection(
    library: *const nam_library_air::AirLibrary,
    bytes: *const u8,
    length: usize,
    entry: *const c_char,
    constants: *const compute::FunctionConstant,
    constant_count: usize,
    linked: *const compute::AirLink,
    linked_count: usize,
    max_call_stack_depth: u32,
    stage_attrs: *const nam_library_air::AttrSpec,
    stage_attr_count: usize,
    stage_layouts: *const nam_library_air::LayoutSpec,
    stage_layout_count: usize,
    index_type: u32,
    index_buffer_index: u32,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize),
) -> bool {
    unsafe {
        nam_library_air::compute_pipeline_reflection(
            library,
            bytes,
            length,
            entry,
            constants,
            constant_count,
            linked,
            linked_count,
            max_call_stack_depth,
            stage_attrs,
            stage_attr_count,
            stage_layouts,
            stage_layout_count,
            index_type,
            index_buffer_index,
            context,
            visit,
        )
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn piano_nam_air_render_pipeline_reflection(
    vs_library: *const nam_library_air::AirLibrary,
    vs_bytes: *const u8,
    vs_length: usize,
    vs_entry: *const c_char,
    vs_constants: *const compute::FunctionConstant,
    vs_constant_count: usize,
    vs_linked: *const compute::AirLink,
    vs_linked_count: usize,
    vs_max_depth: u32,
    fs_library: *const nam_library_air::AirLibrary,
    fs_bytes: *const u8,
    fs_length: usize,
    fs_entry: *const c_char,
    fs_constants: *const compute::FunctionConstant,
    fs_constant_count: usize,
    fs_linked: *const compute::AirLink,
    fs_linked_count: usize,
    fs_max_depth: u32,
    vertex_attrs: *const nam_library_air::AttrSpec,
    vertex_attr_count: usize,
    vertex_layouts: *const nam_library_air::LayoutSpec,
    vertex_layout_count: usize,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize),
    cause: *mut c_char,
    cause_capacity: usize,
) -> bool {
    unsafe {
        nam_library_air::render_pipeline_reflection(
            vs_library,
            vs_bytes,
            vs_length,
            vs_entry,
            vs_constants,
            vs_constant_count,
            vs_linked,
            vs_linked_count,
            vs_max_depth,
            fs_library,
            fs_bytes,
            fs_length,
            fs_entry,
            fs_constants,
            fs_constant_count,
            fs_linked,
            fs_linked_count,
            fs_max_depth,
            vertex_attrs,
            vertex_attr_count,
            vertex_layouts,
            vertex_layout_count,
            context,
            visit,
            cause,
            cause_capacity,
        )
    }
}
