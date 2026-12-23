// SPDX-License-Identifier: MIT
// Crate root for the unified direct library.
#[path = "compute.rs"]
mod compute;
mod gfx {
    include!("../gfx/air.rs");
    include!("GraphicsSpecialization.rs");
}

use metal2vulkan::library::{Function, FunctionStage, Library};
use std::ffi::{CStr, c_char, c_void};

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
    entry: *const c_char,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
) -> bool {
    unsafe { with_constant_function(bytes, length, entry, |function| {
        for constant in function.info().constants {
            if let Some(index) = constant.index {
                visit(context, constant.name.as_ptr(), constant.name.len(), index);
            }
        }
    }) }
}

/// Typed form of piano_air_constant_indices for callers that construct values.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn piano_air_constant_indices_typed(
    bytes: *const u8,
    length: usize,
    entry: *const c_char,
    context: *mut c_void,
    visit: extern "C" fn(*mut c_void, u32, u32, usize),
) -> bool {
    unsafe { with_constant_function(bytes, length, entry, |function| {
        let constants = function.info().constants;
        // For raw AIR only the reflection dictionary can recover the MSL type.
        let reflected = if constants.iter().any(|c| c.index.is_some() && c.ty.is_none()) {
            function.function_constants_dictionary().unwrap_or_default()
        } else {
            Default::default()
        };
        for constant in constants {
            let Some(index) = constant.index else { continue };
            let ty = constant.ty.or_else(|| reflected.get(&constant.name).map(|c| c.data_type()));
            if let Some(ty) = ty {
                let size = gfx::constant_bytes(ty.as_raw());
                if size != 0 {
                    visit(context, index, ty.as_raw(), size);
                }
            }
        }
    }) }
}

unsafe fn with_constant_function(
    bytes: *const u8,
    length: usize,
    entry: *const c_char,
    visit: impl FnOnce(Function),
) -> bool {
    if bytes.is_null() || length == 0 || length > isize::MAX as usize || entry.is_null() {
        return false;
    }
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let bytes = unsafe { std::slice::from_raw_parts(bytes, length) };
        let Ok(entry) = unsafe { CStr::from_ptr(entry) }.to_str() else { return false };
        let Ok(library) = gfx::library_cache::cached_library(bytes, gfx::library_cache::ParseKind::Parse)
            else { return false };
        let Some(index) = library.functions().position(|function| function.name == entry) else {
            return false;
        };
        let Ok(function) = library.function_at(index as u32) else { return false };
        visit(function);
        true
    }))
    .unwrap_or(false)
}
