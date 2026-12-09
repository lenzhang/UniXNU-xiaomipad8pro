// SPDX-License-Identifier: MIT
// Host stand-ins around the production nmb_compute_set_imageblock_size export.
use std::ffi::{c_char, CString};
use std::sync::Mutex;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ComputeCall {
    ImageblockSize(u64, u64),
}

pub struct ComputeCommandEncoder {
    calls: Vec<ComputeCall>,
    width: u32,
    height: u32,
}

impl ComputeCommandEncoder {
    fn set_imageblock_size(&mut self, width: u64, height: u64) -> Result<(), String> {
        self.calls.push(ComputeCall::ImageblockSize(width, height));
        if width == 0 || height == 0 {
            self.width = 1;
            self.height = 1;
            return Ok(());
        }
        if width.max(height) > 65536 {
            return Err(format!("Invalid{{call:\"set_imageblock_size\",problem:ImageblockSize{{{width},{height}}}}}"));
        }
        let (w, h) = (width.next_power_of_two(), height.next_power_of_two());
        if w * h > 1024 && w > 1 && h > 1 {
            return Err(format!("Invalid{{call:\"set_imageblock_size\",problem:ImageblockSize{{{width},{height}}}}}"));
        }
        if w * h > 1024 {
            self.width = 1;
            self.height = 1;
        } else {
            self.width = w as u32;
            self.height = h as u32;
        }
        Ok(())
    }
}

pub enum NmbEncoder {
    Compute(ComputeCommandEncoder),
}

static LAST_ERROR: Mutex<Option<CString>> = Mutex::new(None);

fn get_mut<'a, T>(pointer: *mut T) -> Result<&'a mut T, String> {
    unsafe { pointer.as_mut() }.ok_or_else(|| "null pointer".into())
}

fn compute<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut ComputeCommandEncoder, String> {
    match get_mut(encoder)? {
        NmbEncoder::Compute(compute) => Ok(compute),
    }
}

fn e(context: &'static str) -> impl FnOnce(String) -> String {
    move |why| format!("{context}: {why}")
}

fn guard(fallback: bool, call: impl FnOnce() -> Result<bool, String>) -> bool {
    match call() {
        Ok(answer) => answer,
        Err(why) => {
            *LAST_ERROR.lock().unwrap() = Some(CString::new(why).unwrap());
            fallback
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn host_compute_new() -> *mut NmbEncoder {
    Box::into_raw(Box::new(NmbEncoder::Compute(ComputeCommandEncoder {
        calls: Vec::new(),
        width: 1,
        height: 1,
    })))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn host_compute_free(pointer: *mut NmbEncoder) {
    if !pointer.is_null() { drop(unsafe { Box::from_raw(pointer) }); }
}

#[unsafe(no_mangle)]
pub extern "C" fn host_last_call(pointer: *mut NmbEncoder, width: *mut u64, height: *mut u64) -> bool {
    let Some(compute) = (unsafe { pointer.as_ref() }) else { return false };
    let NmbEncoder::Compute(compute) = compute;
    let Some(ComputeCall::ImageblockSize(w, h)) = compute.calls.last().copied() else { return false };
    unsafe { *width = w; *height = h; }
    true
}

#[unsafe(no_mangle)]
pub extern "C" fn host_extent(pointer: *mut NmbEncoder, width: *mut u32, height: *mut u32) {
    let Some(compute) = (unsafe { pointer.as_ref() }) else { return };
    let NmbEncoder::Compute(compute) = compute;
    unsafe { *width = compute.width; *height = compute.height; }
}

#[unsafe(no_mangle)]
pub extern "C" fn host_last_error() -> *const c_char {
    match LAST_ERROR.lock().unwrap().as_ref() {
        Some(error) => error.as_ptr(),
        None => std::ptr::null(),
    }
}

// @PRODUCTION_IMAGEBLOCK_EXPORT@
