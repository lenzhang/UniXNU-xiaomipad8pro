// SPDX-License-Identifier: MIT
// Host stand-ins around the production nmb_debug_marker function, spliced in by the Python guard.
use std::ffi::{c_char, CStr, CString};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Mutex;

static RENDER_OPEN: AtomicBool = AtomicBool::new(false);
static BLIT_CALLS: AtomicUsize = AtomicUsize::new(0);
static REFUSALS: AtomicUsize = AtomicUsize::new(0);
static LAST_ERROR: Mutex<Option<CString>> = Mutex::new(None);

pub struct CommandBuffer;
pub struct NmbCommandBuffer(pub CommandBuffer);
pub struct RenderCommandEncoder;
pub struct ComputeCommandEncoder;
pub struct BlitCommandEncoder;

pub enum NmbEncoder {
    Compute(ComputeCommandEncoder),
    Render(RenderCommandEncoder),
    Blit(BlitCommandEncoder),
}

impl CommandBuffer {
    fn blit_command_encoder(&mut self) -> Result<BlitCommandEncoder, String> {
        BLIT_CALLS.fetch_add(1, Ordering::SeqCst);
        if RENDER_OPEN.load(Ordering::SeqCst) {
            Err("Invalid{call:\"blit_command_encoder\", problem:EncoderOpen}".into())
        } else {
            Ok(BlitCommandEncoder)
        }
    }
}

macro_rules! encoder {
    ($ty:ty) => {
        impl $ty {
            fn debug_marker(&mut self, _label: &CStr) -> Result<(), String> { Ok(()) }
            fn end_encoding(&mut self) -> Result<(), String> { Ok(()) }
        }
    };
}
encoder!(RenderCommandEncoder);
encoder!(ComputeCommandEncoder);
encoder!(BlitCommandEncoder);

fn get<'a, T>(pointer: *mut T) -> Result<&'a mut T, String> {
    unsafe { pointer.as_mut() }.ok_or_else(|| "null pointer".into())
}
fn get_mut<'a, T>(pointer: *mut T) -> Result<&'a mut T, String> { get(pointer) }
fn e(context: &'static str) -> impl FnOnce(String) -> String {
    move |why| format!("{context}: {why}")
}
fn guard(fallback: bool, call: impl FnOnce() -> Result<bool, String>) -> bool {
    match call() {
        Ok(answer) => answer,
        Err(why) => {
            REFUSALS.fetch_add(1, Ordering::SeqCst);
            *LAST_ERROR.lock().unwrap() = Some(CString::new(why).unwrap());
            fallback
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn host_command_buffer_new() -> *mut NmbCommandBuffer {
    Box::into_raw(Box::new(NmbCommandBuffer(CommandBuffer)))
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn host_command_buffer_free(pointer: *mut NmbCommandBuffer) {
    if !pointer.is_null() { drop(unsafe { Box::from_raw(pointer) }); }
}
#[unsafe(no_mangle)]
pub extern "C" fn host_set_render_open(open: bool) { RENDER_OPEN.store(open, Ordering::SeqCst); }
#[unsafe(no_mangle)]
pub extern "C" fn host_blit_calls() -> usize { BLIT_CALLS.load(Ordering::SeqCst) }
#[unsafe(no_mangle)]
pub extern "C" fn host_refusals() -> usize { REFUSALS.load(Ordering::SeqCst) }
#[unsafe(no_mangle)]
pub extern "C" fn host_last_error() -> *const c_char {
    match LAST_ERROR.lock().unwrap().as_ref() {
        Some(error) => error.as_ptr(),
        None => std::ptr::null(),
    }
}

// @PRODUCTION_DEBUG_MARKER@
