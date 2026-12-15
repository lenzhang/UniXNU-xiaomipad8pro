// SPDX-License-Identifier: MIT
// Crate root for the unified direct library.
#[path = "compute.rs"]
mod compute;
mod gfx {
    include!("../gfx/air.rs");
    include!("GraphicsSpecialization.rs");
}

use metal2vulkan::library::{FunctionStage, Library};
use std::ffi::c_void;

/// Enumerate shader entry points using the same parser as both native compilers.
/// The name is borrowed for the duration of `visit` and is not NUL-terminated.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn piano_air_functions(
    bytes: *const u8,
    length: usize,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
) -> bool {
    if bytes.is_null() || length == 0 || length > isize::MAX as usize {
        return false;
    }
    std::panic::catch_unwind(|| {
        // The caller owns the complete input for the duration of the call.
        let bytes = unsafe { std::slice::from_raw_parts(bytes, length) };
        let library = if bytes.starts_with(b"MTLB") {
            Library::from_metallib(bytes)
        } else {
            Library::from_air(bytes)
        };
        let Ok(library) = library else { return false };
        for function in library.functions() {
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
        true
    })
    .unwrap_or(false)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn piano_air_constant_indices(
    bytes: *const u8,
    length: usize,
    entry: *const std::ffi::c_char,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
) -> bool {
    if bytes.is_null() || length == 0 || length > isize::MAX as usize || entry.is_null() {
        return false;
    }
    std::panic::catch_unwind(|| {
        let bytes = unsafe { std::slice::from_raw_parts(bytes, length) };
        let Ok(entry) = unsafe { std::ffi::CStr::from_ptr(entry) }.to_str() else { return false };
        let Ok(library) = Library::parse(bytes) else { return false };
        let Some(function) = library.functions().find(|function| function.name == entry) else { return false };
        for constant in function.constants {
            if let Some(index) = constant.index {
                visit(context, constant.name.as_ptr(), constant.name.len(), index);
            }
        }
        true
    })
    .unwrap_or(false)
}
