// SPDX-License-Identifier: MIT
// Host stand-ins around the production tile exports of tile-functions-installed.patch.
//
// The stand-ins keep the signatures the production blocks call and record what reached them; the
// rules they refuse by are the runtime's, each with its source: a pass's tile fields
// (metal2vulkan-runtime/src/tile_pass.rs) and a tile dispatch (render/tile_dispatch.rs). No
// translation, compilation or GPU execution happens here: the interpreter leg is
// test-tile-translator-host.sh.
use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;

#[derive(Debug, PartialEq, Eq)]
pub struct Error(pub String);

pub struct CompileDevice;
static COMPILE_DEVICE: CompileDevice = CompileDevice;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PipelineOption(pub u64);
impl PipelineOption {
    pub const BINDING_INFO: PipelineOption = PipelineOption(1 << 9);
    pub fn from_raw(value: u64) -> PipelineOption { PipelineOption(value) }
}
impl std::ops::BitOr for PipelineOption {
    type Output = PipelineOption;
    fn bitor(self, other: PipelineOption) -> PipelineOption { PipelineOption(self.0 | other.0) }
}

pub struct BinaryArchive;
#[derive(Default)]
pub struct PipelineOptions {
    pub options: PipelineOption,
    pub binary_archives: Vec<BinaryArchive>,
    pub label: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum StageSource { Function(FunctionDescriptor) }

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DynamicLibraries { pub preloaded: Vec<()>, pub loaded: Vec<()> }
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct LinkedFunctions {
    pub functions: Vec<usize>,
    pub private_functions: Vec<usize>,
    pub binary_functions: Vec<usize>,
}
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FunctionDescriptor { pub id: usize, pub libraries: DynamicLibraries, pub linked: LinkedFunctions }

#[derive(Clone, Copy)]
pub struct Function { pub id: usize, pub foreign: bool }
static DEVICE: Device = Device;
impl Function {
    pub fn device(&self) -> &'static Device { &DEVICE }
    pub fn descriptor(&self) -> FunctionDescriptor { FunctionDescriptor { id: self.id, ..FunctionDescriptor::default() } }
}
impl Default for FunctionDescriptor {
    fn default() -> FunctionDescriptor {
        FunctionDescriptor { id: 0, libraries: DynamicLibraries::default(), linked: LinkedFunctions::default() }
    }
}

// metal2vulkan::metal's enumerations the production descriptor conversion goes through.
mod metal2vulkan {
    pub mod metal {
        #[derive(Clone, Copy, Debug, PartialEq, Eq)]
        pub enum PixelFormat { R32Float, RGBA8Unorm, RGBA16Float }
        impl TryFrom<u32> for PixelFormat {
            type Error = ();
            fn try_from(value: u32) -> Result<PixelFormat, ()> {
                Ok(match value { 55 => PixelFormat::R32Float, 70 => PixelFormat::RGBA8Unorm, 125 => PixelFormat::RGBA16Float, _ => return Err(()) })
            }
        }
        #[derive(Clone, Copy, Debug, PartialEq, Eq)]
        pub enum Mutability { Default, Immutable }
        impl TryFrom<u32> for Mutability {
            type Error = ();
            fn try_from(value: u32) -> Result<Mutability, ()> {
                Ok(match value { 0 => Mutability::Default, 1 => Mutability::Immutable, _ => return Err(()) })
            }
        }
    }
}
use metal2vulkan::metal::{PixelFormat, Mutability};

/// The runtime's TileRenderPipelineDescriptor (metal2vulkan/src/pipeline/descriptor.rs), by field.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TileRenderPipelineDescriptor {
    pub tile: StageSource,
    pub color_attachment_formats: [Option<PixelFormat>; 8],
    pub raster_sample_count: u32,
    pub threadgroup_size_matches_tile_size: bool,
    pub max_total_threads_per_threadgroup: Option<u32>,
    pub max_call_stack_depth: u32,
    pub required_threads_per_threadgroup: Option<[u32; 3]>,
    pub support_adding_binary_functions: bool,
    pub buffers: std::collections::BTreeMap<u32, Mutability>,
}
impl TileRenderPipelineDescriptor {
    pub fn new(tile: StageSource) -> TileRenderPipelineDescriptor {
        TileRenderPipelineDescriptor {
            tile,
            color_attachment_formats: [None; 8],
            raster_sample_count: 1,
            threadgroup_size_matches_tile_size: false,
            max_total_threads_per_threadgroup: None,
            max_call_stack_depth: 1,
            required_threads_per_threadgroup: None,
            support_adding_binary_functions: false,
            buffers: std::collections::BTreeMap::new(),
        }
    }
}

pub struct Binding { pub name: &'static str }
pub struct RenderPipelineReflection { pub tile: Vec<Binding> }
impl RenderPipelineReflection {
    pub fn tile_bindings(&self) -> &[Binding] { &self.tile }
}
mod reflection_json {
    use super::Binding;
    use std::fmt::Write;
    pub(super) fn stage(out: &mut String, name: &str, bindings: &[Binding]) {
        let _ = write!(out, "\"{name}\":[");
        for (i, binding) in bindings.iter().enumerate() {
            if i > 0 { out.push(','); }
            out.push_str(&format!("{{\"access\":2,\"name\":\"{}\",\"type\":0}}", binding.name));
        }
        out.push(']');
    }
}

// @PRODUCTION_TILE_EXPORTS@

// ---- the handles and the runtime's shapes the production blocks name ----
pub struct Device;
pub struct CommandBuffer;
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct Size { pub width: u64, pub height: u64, pub depth: u64 }
impl Size { pub fn new(width: u64, height: u64, depth: u64) -> Size { Size { width, height, depth } } }
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct Region { pub origin: [u64; 3], pub size: [u64; 3] }
impl Region { pub fn new_3d(x: u64, y: u64, z: u64, width: u64, height: u64, depth: u64) -> Region { Region { origin: [x, y, z], size: [width, height, depth] } } }
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct LoadAction(pub u64);
impl LoadAction { pub fn from_raw(value: u64) -> Result<LoadAction, Error> { Ok(LoadAction(value)) } }
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct StoreAction(pub u64);
impl StoreAction { pub fn from_raw(value: u64) -> Result<StoreAction, Error> { Ok(StoreAction(value)) } }
#[derive(Clone, Copy, Debug, PartialEq)] pub struct ClearColor(pub [f64; 4]);
impl ClearColor { pub fn new(r: f64, g: f64, b: f64, a: f64) -> ClearColor { ClearColor([r, g, b, a]) } }
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct MultisampleDepthResolveFilter(pub u64);
impl MultisampleDepthResolveFilter { pub fn from_raw(value: u64) -> Result<Self, Error> { Ok(Self(value)) } }
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct MultisampleStencilResolveFilter(pub u64);
impl MultisampleStencilResolveFilter { pub fn from_raw(value: u64) -> Result<Self, Error> { Ok(Self(value)) } }
#[derive(Clone, Debug, PartialEq)]
pub struct Attachment {
    pub texture: Option<Texture>,
    pub resolve_texture: Option<Texture>,
    pub resolve_level: u64,
    pub resolve_slice: u64,
    pub resolve_depth_plane: u64,
    pub depth_resolve_filter: MultisampleDepthResolveFilter,
    pub stencil_resolve_filter: MultisampleStencilResolveFilter,
    pub level: u64,
    pub slice: u64,
    pub depth_plane: u64,
    pub load_action: LoadAction,
    pub store_action: StoreAction,
    pub clear_color: ClearColor,
    pub clear_depth: f64,
    pub clear_stencil: u32,
}
/// The runtime's RenderPassDescriptor (render_pass.rs): `tile_width` and its three fellows are the pass's.
#[derive(Clone, Debug, PartialEq)]
pub struct RenderPassDescriptor {
    pub color_attachments: [Attachment; 8],
    pub depth_attachment: Attachment,
    pub stencil_attachment: Attachment,
    pub render_target_width: u64,
    pub render_target_height: u64,
    pub render_target_array_length: u64,
    pub default_raster_sample_count: u64,
    pub tile_width: u64,
    pub tile_height: u64,
    pub imageblock_sample_length: u64,
    pub threadgroup_memory_length: u64,
    pub visibility_result_buffer: Option<Buffer>,
}
impl Default for Attachment {
    fn default() -> Attachment {
        Attachment {
            texture: None, resolve_texture: None, resolve_level: 0, resolve_slice: 0, resolve_depth_plane: 0,
            depth_resolve_filter: MultisampleDepthResolveFilter(0), stencil_resolve_filter: MultisampleStencilResolveFilter(0),
            level: 0, slice: 0, depth_plane: 0, load_action: LoadAction(0), store_action: StoreAction(1),
            clear_color: ClearColor([0.0; 4]), clear_depth: 0.0, clear_stencil: 0,
        }
    }
}
impl Default for RenderPassDescriptor {
    fn default() -> RenderPassDescriptor {
        RenderPassDescriptor {
            color_attachments: Default::default(),
            depth_attachment: Attachment::default(),
            stencil_attachment: Attachment::default(),
            render_target_width: 0, render_target_height: 0, render_target_array_length: 0, default_raster_sample_count: 0,
            tile_width: 0, tile_height: 0, imageblock_sample_length: 0, threadgroup_memory_length: 0,
            visibility_result_buffer: None,
        }
    }
}

impl RenderPassDescriptor {
    pub fn new() -> RenderPassDescriptor { RenderPassDescriptor::default() }
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct Buffer { pub tag: usize }
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct Texture { pub tag: usize }
#[derive(Clone, Copy, Debug, PartialEq, Eq)] pub struct SamplerState { pub tag: usize }
pub struct NmbDevice(Device);
pub struct NmbCommandBuffer(CommandBuffer);
pub struct NmbBuffer(Buffer);
pub struct NmbTexture(Texture);
pub struct NmbSampler(SamplerState);
pub struct NmbBinaryArchive(BinaryArchive);
pub struct NmbDynamicLibrary;
pub struct NmbFunction(Function, ());
impl NmbFunction {
    pub fn descriptor(&self) -> FunctionDescriptor { self.0.descriptor() }
}
pub struct NmbRenderPipeline(RenderPipelineState);
pub struct NmbReflection(std::ffi::CString);
#[repr(C)]
pub struct NmbFunctionArray { pub functions: *const *mut NmbFunction, pub count: u64 }
#[repr(C)]
pub struct NmbPipelineOptions { pub flags: u64, pub archives: *const *mut NmbBinaryArchive, pub archive_count: usize }
#[repr(C)]
pub struct NmbPassAttachment {
    pub texture: *mut NmbTexture,
    pub level: u64,
    pub slice: u64,
    pub depth_plane: u64,
    pub load: u64,
    pub store: u64,
    pub clear: [f64; 4],
    pub resolve_texture: *mut NmbTexture,
    pub resolve_level: u64,
    pub resolve_slice: u64,
    pub resolve_depth_plane: u64,
    pub resolve_filter: u64,
}
#[repr(C)]
pub struct NmbRenderPassDescriptor {
    pub colors: [NmbPassAttachment; 8],
    pub depth: NmbPassAttachment,
    pub stencil: NmbPassAttachment,
    pub width: u64,
    pub height: u64,
    pub array_length: u64,
    pub samples: u64,
    pub visibility: *const NmbBuffer,
}
pub enum NmbEncoder { Compute(ComputeCommandEncoder), Render(RenderCommandEncoder) }
pub struct ComputeCommandEncoder;
pub struct RenderPipelineState { pub max_threads: u32, pub sample_length: u64 }

// ---- the production bridge's own helpers, as the extracted blocks call them ----
thread_local! { static LAST: std::cell::RefCell<String> = const { std::cell::RefCell::new(String::new()) }; }
fn set_error(why: String) { LAST.with(|last| *last.borrow_mut() = why); }
fn guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T {
    match body() { Ok(value) => value, Err(why) => { set_error(why); fallback } }
}
fn boxed<T>(value: T) -> *mut T { Box::into_raw(Box::new(value)) }
fn get<'a, T>(handle: *const T) -> Result<&'a T, String> { unsafe { handle.as_ref() }.ok_or_else(|| "null handle".to_string()) }
fn get_mut<'a, T>(handle: *mut T) -> Result<&'a mut T, String> { unsafe { handle.as_mut() }.ok_or_else(|| "null handle".to_string()) }
fn release<T>(handle: *mut T) { if !handle.is_null() { drop(unsafe { Box::from_raw(handle) }); } }
fn optional<'a, T>(handle: *const T) -> Result<Option<&'a T>, String> { if handle.is_null() { Ok(None) } else { get(handle).map(Some) } }
fn e<E: std::fmt::Debug>(what: &'static str) -> impl FnOnce(E) -> String { move |error| format!("{what}: {error:?}") }
fn raw<T: TryFrom<u32>>(value: u64, what: &str) -> Result<T, String> where T::Error: std::fmt::Debug {
    u32::try_from(value).ok().and_then(|v| T::try_from(v).ok()).ok_or_else(|| format!("{what} {value} is not a Metal value"))
}
fn optional_format(value: u64) -> Result<Option<PixelFormat>, String> { if value == 0 { Ok(None) } else { raw::<PixelFormat>(value, "pixel format").map(Some) } }
fn triple(v: *const u64) -> Result<[u64; 3], String> {
    if v.is_null() { return Err("null origin or size".into()); }
    let v = unsafe { std::slice::from_raw_parts(v, 3) };
    Ok([v[0], v[1], v[2]])
}
fn region(r: *const u64) -> Result<Region, String> {
    if r.is_null() { return Err("null region".into()); }
    let r = unsafe { std::slice::from_raw_parts(r, 6) };
    Ok(Region::new_3d(r[0], r[1], r[2], r[3], r[4], r[5]))
}
const COMPUTE: u32 = 0;
const VERTEX: u32 = 1;
const FRAGMENT: u32 = 2;
const OBJECT: u32 = 3;
const MESH: u32 = 4;
fn bad_stage(stage: u32) -> String { format!("stage {stage} does not fit this encoder") }
unsafe fn pipeline_options(options: *const NmbPipelineOptions) -> Result<PipelineOptions, String> {
    let mut resolved = PipelineOptions::default();
    if let Some(options) = unsafe { options.as_ref() } {
        resolved.options = PipelineOption::from_raw(options.flags);
    }
    Ok(resolved)
}
fn dynamic_count(libraries: *const *mut NmbDynamicLibrary, count: u64) -> Result<usize, String> {
    if count == 0 { return Ok(0); }
    if libraries.is_null() { return Err("null dynamic libraries".into()); }
    Ok(usize::try_from(count).map_err(|e| format!("dynamic library count: {e}"))?)
}
fn preload_libraries(out: &mut DynamicLibraries, libraries: *const *mut NmbDynamicLibrary, count: u64) -> Result<(), String> {
    out.preloaded = vec![(); dynamic_count(libraries, count)?];
    Ok(())
}
fn linked_list(functions: *const *mut NmbFunction, count: u64, libraries: &mut DynamicLibraries) -> Result<Vec<usize>, String> {
    if count == 0 { return Ok(Vec::new()); }
    if functions.is_null() { return Err("null linked functions".into()); }
    let handles = unsafe { std::slice::from_raw_parts(functions, usize::try_from(count).map_err(|e| format!("linked function count: {e}"))?) };
    libraries.loaded = vec![(); handles.len()];
    handles.iter().map(|&function| Ok(get(function)?.0.id)).collect()
}
fn reflection_handle(json: String) -> Result<*mut NmbReflection, String> {
    Ok(boxed(NmbReflection(std::ffi::CString::new(json).map_err(|_| "a NUL in the reflection".to_string())?)))
}
fn compute<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut ComputeCommandEncoder, String> {
    match get_mut(encoder)? { NmbEncoder::Compute(c) => Ok(c), _ => Err("not a compute encoder".into()) }
}
fn render<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut RenderCommandEncoder, String> {
    match get_mut(encoder)? { NmbEncoder::Render(r) => Ok(r), _ => Err("not a render encoder".into()) }
}

// ---- what reached the stand-in runtime ----
#[derive(Clone, Debug, PartialEq)]
pub enum Call {
    TilePipeline(TileRenderPipelineDescriptor, u64, String, bool),
    TileMemory { length: u64, offset: u64, index: u32 },
    Dispatch { threads: Size, region: Option<Region> },
    Bind { kind: u64, tag: usize, value: u64, index: u32 },
}
static CALLS: Mutex<Vec<Call>> = Mutex::new(Vec::new());
static LAST_PASS: Mutex<Option<RenderPassDescriptor>> = Mutex::new(None);
static REFUSAL: Mutex<Option<String>> = Mutex::new(None);
static SAMPLE_LENGTH: AtomicU64 = AtomicU64::new(16);

/// The tile fields of a pass, refused as `tile_pass.rs` refuses them where the runtime makes the encoder.
fn tile_pass(tile: [u64; 2], sample_length: u64, threadgroup: u64, samples: u64) -> Result<[u64; 2], Error> {
    if ![1, 2, 4].contains(&samples) {
        if tile != [0, 0] || sample_length != 0 || threadgroup != 0 {
            return Err(Error("NotImplemented(TileAtSampleCount): a pass at a sample count Apple's GPUs lack".into()));
        }
        return Ok([32, 32]);
    }
    let set = match tile {
        [0, 0] => None,
        [16, 16] | [32, 16] | [32, 32] => Some(tile),
        _ => return Err(Error(format!("Invalid tile dimensions ({}, {})", tile[0], tile[1]))),
    };
    if samples == 4 && set == Some([32, 32]) {
        return Err(Error("Invalid: a 32x32 tile at 4 samples, which Metal's validation stops".into()));
    }
    let per_sample = sample_length.div_ceil(8) * 8;
    if per_sample > 64 { return Err(Error(format!("Per sample storage ({per_sample}) cannot be greater than (64)"))); }
    if threadgroup > 32768 { return Err(Error("Requested threadgroup memory length exceeds amount supported by device (32768)".into())); }
    let [w, h] = set.unwrap_or([16, 16]);
    if per_sample * w * h * samples + threadgroup > 32768 { return Err(Error("Total allocated tile memory cannot be greater than (32768)".into())); }
    Ok(match (set, samples) { (Some(t), _) => t, (None, 4) => [32, 16], (None, _) => [32, 32] })
}

pub struct RenderCommandEncoder { tile: [u64; 2], tile_state: bool }
impl RenderCommandEncoder {
    fn bind(&mut self, kind: u64, tag: Option<usize>, value: u64, index: u32) -> Result<(), Error> {
        CALLS.lock().unwrap().push(Call::Bind { kind, tag: tag.unwrap_or(usize::MAX), value, index });
        Ok(())
    }
}
// The tile table's method family, recorded; the other stages' families exist with the production signatures and record nothing.
impl RenderCommandEncoder {
    pub fn set_tile_buffer(&mut self, buffer: Option<&Buffer>, offset: u64, index: u32) -> Result<(), Error> { self.bind(1, buffer.map(|b| b.tag), offset, index) }
    pub fn set_tile_buffer_offset(&mut self, offset: u64, index: u32) -> Result<(), Error> { self.bind(1, None, offset, index) }
    pub fn set_tile_bytes(&mut self, bytes: &[u8], index: u32) -> Result<(), Error> { self.bind(2, None, bytes.len() as u64, index) }
    pub fn set_tile_texture(&mut self, texture: Option<&Texture>, index: u32) -> Result<(), Error> { self.bind(3, texture.map(|t| t.tag), 0, index) }
    pub fn set_tile_sampler_state(&mut self, sampler: Option<&SamplerState>, index: u32) -> Result<(), Error> { self.bind(4, sampler.map(|s| s.tag), 0, index) }
    pub fn set_vertex_buffer(&mut self, _: Option<&Buffer>, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_fragment_buffer(&mut self, _: Option<&Buffer>, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_object_buffer(&mut self, _: Option<&Buffer>, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_mesh_buffer(&mut self, _: Option<&Buffer>, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_vertex_buffer_offset(&mut self, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_fragment_buffer_offset(&mut self, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_object_buffer_offset(&mut self, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_mesh_buffer_offset(&mut self, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_vertex_bytes(&mut self, _: &[u8], _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_fragment_bytes(&mut self, _: &[u8], _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_object_bytes(&mut self, _: &[u8], _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_mesh_bytes(&mut self, _: &[u8], _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_vertex_texture(&mut self, _: Option<&Texture>, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_fragment_texture(&mut self, _: Option<&Texture>, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_object_texture(&mut self, _: Option<&Texture>, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_mesh_texture(&mut self, _: Option<&Texture>, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_vertex_sampler_state(&mut self, _: Option<&SamplerState>, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_fragment_sampler_state(&mut self, _: Option<&SamplerState>, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_object_sampler_state(&mut self, _: Option<&SamplerState>, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_mesh_sampler_state(&mut self, _: Option<&SamplerState>, _: u32) -> Result<(), Error> { Ok(()) }
}
impl Device {
    pub fn compile_device(&self) -> &CompileDevice { &COMPILE_DEVICE }
    fn make_tile(&self, d: &TileRenderPipelineDescriptor, o: &PipelineOptions, reflect: bool) -> Result<(RenderPipelineState, Option<RenderPipelineReflection>), Error> {
        CALLS.lock().unwrap().push(Call::TilePipeline(d.clone(), o.options.0, o.label.clone().unwrap_or_default(), reflect));
        if let Some(why) = REFUSAL.lock().unwrap().clone() { return Err(Error(why)); }
        // compile_tile_pipeline: the compile layer stages one sample a pixel, so a multisampled tile state is not made.
        if d.raster_sample_count != 1 { return Err(Error("Unsupported(TileShading, NotImplemented): a multisampled tile pipeline".into())); }
        let state = RenderPipelineState { max_threads: d.max_total_threads_per_threadgroup.unwrap_or(1024), sample_length: SAMPLE_LENGTH.load(Ordering::SeqCst) };
        Ok((state, reflect.then(|| RenderPipelineReflection { tile: vec![Binding { name: "tileBuffer" }, Binding { name: "tileTexture" }] })))
    }
    pub fn new_tile_render_pipeline_state(&self, d: &TileRenderPipelineDescriptor, o: &PipelineOptions) -> Result<RenderPipelineState, Error> {
        self.make_tile(d, o, false).map(|(state, _)| state)
    }
    pub fn new_tile_render_pipeline_state_with_reflection(&self, d: &TileRenderPipelineDescriptor, o: &PipelineOptions) -> Result<(RenderPipelineState, Option<RenderPipelineReflection>), Error> {
        self.make_tile(d, o, o.options.0 & PipelineOption::BINDING_INFO.0 != 0)
    }
}
impl CommandBuffer {
    pub fn render_command_encoder(&self, pass: &RenderPassDescriptor) -> Result<RenderCommandEncoder, Error> {
        let tile = tile_pass([pass.tile_width, pass.tile_height], pass.imageblock_sample_length, pass.threadgroup_memory_length, pass.default_raster_sample_count)?;
        *LAST_PASS.lock().unwrap() = Some(pass.clone());
        Ok(RenderCommandEncoder { tile, tile_state: false })
    }
}
impl RenderCommandEncoder {
    /// `setThreadgroupMemoryLength:offset:atIndex:` (render/tile_memory.rs): recorded; the binder places the argument.
    pub fn set_threadgroup_memory_length(&mut self, length: u64, offset: u64, index: u32) -> Result<(), Error> {
        CALLS.lock().unwrap().push(Call::TileMemory { length, offset, index });
        Ok(())
    }
    /// `dispatchThreadsPerTile:` (render/tile_dispatch.rs): refused where Metal's validation refuses it.
    pub fn dispatch_threads_per_tile(&mut self, threads: Size) -> Result<(), Error> {
        self.dispatch(threads, None)
    }
    pub fn dispatch_threads_per_tile_in_region(&mut self, threads: Size, region: Region, _: Option<u32>) -> Result<(), Error> {
        self.dispatch(threads, Some(region))
    }
    fn dispatch(&mut self, threads: Size, region: Option<Region>) -> Result<(), Error> {
        if !self.tile_state {
            return Err(Error("Invalid: the renderPipelineState was not created with a tileDescriptor".into()));
        }
        if threads.width == 0 || threads.height == 0 {
            return Err(Error("Invalid: threadsPerTile is empty".into()));
        }
        if threads.width > self.tile[0] || threads.height > self.tile[1] {
            return Err(Error(format!("Invalid: threadsPerTile.width({}) must be <= {}", threads.width, self.tile[0])));
        }
        CALLS.lock().unwrap().push(Call::Dispatch { threads, region });
        Ok(())
    }
}
impl ComputeCommandEncoder {
    pub fn set_buffer(&mut self, _: Option<&Buffer>, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_buffer_offset(&mut self, _: u64, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_bytes(&mut self, _: &[u8], _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_texture(&mut self, _: Option<&Texture>, _: u32) -> Result<(), Error> { Ok(()) }
    pub fn set_sampler_state(&mut self, _: Option<&SamplerState>, _: u32) -> Result<(), Error> { Ok(()) }
}
impl RenderPipelineState {
    pub fn max_total_threads_per_threadgroup(&self) -> u32 { self.max_threads }
    pub fn imageblock_sample_length(&self) -> Result<u64, Error> { Ok(self.sample_length) }
    pub fn imageblock_memory_length_for_dimensions(&self, dimensions: Size) -> Result<u64, Error> {
        Ok(self.imageblock_sample_length()?.saturating_mul(dimensions.width).saturating_mul(dimensions.height))
    }
}

// ---- the fixture's handles and readings ----
#[unsafe(no_mangle)]
pub extern "C" fn nmb_last_error() -> *const c_char {
    thread_local! { static HELD: std::cell::RefCell<Option<CString>> = const { std::cell::RefCell::new(None) }; }
    HELD.with(|held| {
        *held.borrow_mut() = Some(CString::new(LAST.with(|last| last.borrow().clone())).unwrap());
        held.borrow().as_ref().map_or(std::ptr::null(), |text| text.as_ptr())
    })
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_reflection_json(reflection: *const NmbReflection) -> *const c_char {
    get(reflection).map(|reflection| reflection.0.as_ptr()).unwrap_or(std::ptr::null())
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_reflection_release(reflection: *mut NmbReflection) { release(reflection) }
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_end(encoder: *mut NmbEncoder) -> bool {
    if encoder.is_null() { return false; }
    drop(unsafe { Box::from_raw(encoder) });
    true
}

// ---- the fixture's handles and readings ----
#[unsafe(no_mangle)]
pub extern "C" fn host_reset() {
    CALLS.lock().unwrap().clear();
    *LAST_PASS.lock().unwrap() = None;
    *REFUSAL.lock().unwrap() = None;
    set_error(String::new());
}
#[unsafe(no_mangle)]
pub extern "C" fn host_device_new() -> *mut NmbDevice { boxed(NmbDevice(Device)) }
#[unsafe(no_mangle)]
pub extern "C" fn host_command_buffer_new() -> *mut NmbCommandBuffer { boxed(NmbCommandBuffer(CommandBuffer)) }
#[unsafe(no_mangle)]
pub extern "C" fn host_function_new(id: u64) -> *mut NmbFunction { boxed(NmbFunction(Function { id: id as usize, foreign: false }, ())) }
#[unsafe(no_mangle)]
pub extern "C" fn host_buffer_new(tag: u64) -> *mut NmbBuffer { boxed(NmbBuffer(Buffer { tag: tag as usize })) }
#[unsafe(no_mangle)]
pub extern "C" fn host_texture_new(tag: u64) -> *mut NmbTexture { boxed(NmbTexture(Texture { tag: tag as usize })) }
#[unsafe(no_mangle)]
pub extern "C" fn host_sampler_new(tag: u64) -> *mut NmbSampler { boxed(NmbSampler(SamplerState { tag: tag as usize })) }
#[unsafe(no_mangle)]
pub extern "C" fn host_compute_encoder_new() -> *mut NmbEncoder { boxed(NmbEncoder::Compute(ComputeCommandEncoder)) }
/// The encoder's set pipeline is a tile pipeline's (true) or none (false), as the fixture's setRenderPipelineState left it.
#[unsafe(no_mangle)]
pub extern "C" fn host_set_tile_state(encoder: *mut NmbEncoder, tile: bool) -> bool {
    match get_mut(encoder) { Ok(NmbEncoder::Render(r)) => { r.tile_state = tile; true } _ => false }
}
/// Make the runtime's next tile pipeline creations fail with `why` (null: succeed again), as a refused compile does.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn host_refuse_pipeline(why: *const c_char) {
    *REFUSAL.lock().unwrap() = if why.is_null() { None } else { Some(unsafe { CStr::from_ptr(why) }.to_string_lossy().into_owned()) };
}
#[unsafe(no_mangle)]
pub extern "C" fn host_pipeline_calls() -> usize {
    CALLS.lock().unwrap().iter().filter(|call| matches!(call, Call::TilePipeline(..))).count()
}
fn raw_format(format: Option<PixelFormat>) -> u64 {
    match format { None => 0, Some(PixelFormat::R32Float) => 55, Some(PixelFormat::RGBA8Unorm) => 70, Some(PixelFormat::RGBA16Float) => 125 }
}
/// A field of the last tile pipeline the runtime was asked for; u64::MAX where none was or an option is unset.
#[unsafe(no_mangle)]
pub extern "C" fn host_pipeline_field(field: usize) -> u64 {
    let calls = CALLS.lock().unwrap();
    let Some(Call::TilePipeline(d, flags, _, reflect)) = calls.iter().rev().find(|call| matches!(call, Call::TilePipeline(..))) else { return u64::MAX };
    let StageSource::Function(function) = &d.tile;
    let unset = || u64::MAX;
    match field {
        0 => function.id as u64,
        1 => function.linked.functions.len() as u64,
        2 => function.linked.private_functions.len() as u64,
        3 => function.linked.binary_functions.len() as u64,
        4 => function.libraries.preloaded.len() as u64,
        5 => raw_format(d.color_attachment_formats[0]),
        6 => raw_format(d.color_attachment_formats[1]),
        7 => u64::from(d.raster_sample_count),
        8 => d.threadgroup_size_matches_tile_size as u64,
        9 => d.max_total_threads_per_threadgroup.map_or_else(unset, u64::from),
        10 => u64::from(d.max_call_stack_depth),
        11 => d.required_threads_per_threadgroup.map_or_else(unset, |t| u64::from(t[0])),
        12 => d.required_threads_per_threadgroup.map_or_else(unset, |t| u64::from(t[1])),
        13 => d.required_threads_per_threadgroup.map_or_else(unset, |t| u64::from(t[2])),
        14 => d.support_adding_binary_functions as u64,
        15 => d.buffers.len() as u64,
        16 => *flags,
        17 => *reflect as u64,
        _ => u64::MAX,
    }
}
static LABEL: Mutex<Option<CString>> = Mutex::new(None);
#[unsafe(no_mangle)]
pub extern "C" fn host_pipeline_label() -> *const c_char {
    let calls = CALLS.lock().unwrap();
    let label = match calls.iter().rev().find(|call| matches!(call, Call::TilePipeline(..))) {
        Some(Call::TilePipeline(_, _, label, _)) => CString::new(label.clone()).unwrap(),
        _ => CString::new("").unwrap(),
    };
    *LABEL.lock().unwrap() = Some(label);
    LABEL.lock().unwrap().as_ref().map_or(std::ptr::null(), |label| label.as_ptr())
}
/// A field of the last pass the runtime made an encoder of; u64::MAX where none was or an attachment is absent.
#[unsafe(no_mangle)]
pub extern "C" fn host_pass_field(field: usize) -> u64 {
    let held = LAST_PASS.lock().unwrap();
    let Some(pass) = held.as_ref() else { return u64::MAX };
    let tag = |attachment: &Attachment| attachment.texture.map_or(u64::MAX, |texture| texture.tag as u64);
    match field {
        0 => pass.tile_width,
        1 => pass.tile_height,
        2 => pass.imageblock_sample_length,
        3 => pass.threadgroup_memory_length,
        4 => pass.render_target_width,
        5 => pass.render_target_height,
        6 => pass.default_raster_sample_count,
        7 => tag(&pass.color_attachments[0]),
        8 => pass.color_attachments[0].level,
        9 => pass.color_attachments[0].load_action.0,
        10 => tag(&pass.color_attachments[7]),
        11 => u64::from(pass.stencil_attachment.clear_stencil),
        12 => pass.visibility_result_buffer.map_or(u64::MAX, |buffer| buffer.tag as u64),
        _ => u64::MAX,
    }
}
#[unsafe(no_mangle)]
pub extern "C" fn host_binds() -> usize {
    CALLS.lock().unwrap().iter().filter(|call| matches!(call, Call::Bind { .. })).count()
}
/// The `index`th tile binding: kind (1 buffer, 2 bytes, 3 texture, 4 sampler), its handle's tag, offset or length, index.
#[unsafe(no_mangle)]
pub extern "C" fn host_bind(index: usize, out: *mut u64) -> bool {
    let calls = CALLS.lock().unwrap();
    let Some(Call::Bind { kind, tag, value, index: at }) = calls.iter().filter(|call| matches!(call, Call::Bind { .. })).nth(index) else { return false };
    unsafe { out.write(*kind); out.add(1).write(*tag as u64); out.add(2).write(*value); out.add(3).write(u64::from(*at)); }
    true
}
/// The last tile threadgroup memory call: length, offset, index.
#[unsafe(no_mangle)]
pub extern "C" fn host_tile_memory(out: *mut u64) -> bool {
    let calls = CALLS.lock().unwrap();
    let Some(Call::TileMemory { length, offset, index }) = calls.iter().rev().find(|call| matches!(call, Call::TileMemory { .. })) else { return false };
    unsafe { out.write(*length); out.add(1).write(*offset); out.add(2).write(u64::from(*index)); }
    true
}
#[unsafe(no_mangle)]
pub extern "C" fn host_dispatches() -> usize {
    CALLS.lock().unwrap().iter().filter(|call| matches!(call, Call::Dispatch { .. })).count()
}
/// The `index`th tile dispatch: threads (3), whether it was in a region, the region's origin and size (6).
#[unsafe(no_mangle)]
pub extern "C" fn host_dispatch(index: usize, out: *mut u64) -> bool {
    let calls = CALLS.lock().unwrap();
    let Some(Call::Dispatch { threads, region }) = calls.iter().filter(|call| matches!(call, Call::Dispatch { .. })).nth(index) else { return false };
    let (x, y, z, w, h, d) = region.map_or((0, 0, 0, 0, 0, 0), |r| (r.origin[0], r.origin[1], r.origin[2], r.size[0], r.size[1], r.size[2]));
    let words = [threads.width, threads.height, threads.depth, region.is_some() as u64, x, y, z, w, h, d];
    unsafe { for (i, word) in words.iter().enumerate() { out.add(i).write(*word); } }
    true
}
