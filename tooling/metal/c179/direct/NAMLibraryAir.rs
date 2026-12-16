// SPDX-License-Identifier: MIT
// Included in the Direct AIR archive for the NAM object layer.
mod nam_library_air {
    use metal2vulkan::Budget;
    use metal2vulkan::library::{DynamicLibrary, FunctionStage, Library};
    use std::ffi::{CStr, c_char, c_void};
    use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

    static CONTAINERS_HASHED: AtomicU64 = AtomicU64::new(0);
    static CONTAINER_BYTES_HASHED: AtomicU64 = AtomicU64::new(0);

    #[unsafe(no_mangle)]
    unsafe extern "C" fn piano_nam_air_library_create(
        bytes: *const u8, length: usize,
    ) -> *mut Library {
        if bytes.is_null() || length == 0 || length > isize::MAX as usize {
            return std::ptr::null_mut();
        }
        std::panic::catch_unwind(|| {
            let bytes = unsafe { std::slice::from_raw_parts(bytes, length) };
            let library = Library::parse(bytes).ok()?;
            // Library::parse computed one whole-input hash. The metallib parser
            // also verifies the hashes of individual AIR sections.
            CONTAINERS_HASHED.fetch_add(1, Relaxed);
            CONTAINER_BYTES_HASHED.fetch_add(length as u64, Relaxed);
            Some(Box::into_raw(Box::new(library)))
        }).ok().flatten().unwrap_or(std::ptr::null_mut())
    }

    #[unsafe(no_mangle)]
    unsafe extern "C" fn piano_nam_air_library_destroy(library: *mut Library) {
        drop(unsafe { Box::from_raw(library) });
    }

    #[unsafe(no_mangle)]
    extern "C" fn piano_nam_air_library_hash(library: &Library) -> *const u8 {
        library.content_hash().as_ptr()
    }

    #[unsafe(no_mangle)]
    extern "C" fn piano_nam_air_library_bytes(library: &Library) -> *const u8 {
        library.bytes().as_ptr()
    }

    #[unsafe(no_mangle)]
    extern "C" fn piano_nam_air_library_functions(
        library: &Library, context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
    ) {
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
    }

    #[unsafe(no_mangle)]
    unsafe extern "C" fn piano_nam_air_constant_indices(
        library: &Library, entry: *const c_char, context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
    ) -> bool {
        if entry.is_null() {
            return false;
        }
        std::panic::catch_unwind(|| {
            let entry = unsafe { CStr::from_ptr(entry) }.to_str().ok()?;
            let index = library.functions().position(|function| function.name == entry)?;
            let function = library.function_at(index as u32).ok()?;
            for constant in function.info().constants {
                if let Some(index) = constant.index {
                    visit(context, constant.name.as_ptr(), constant.name.len(), index);
                }
            }
            Some(())
        }).ok().flatten().is_some()
    }

    #[unsafe(no_mangle)]
    extern "C" fn piano_nam_air_dynamic_library(
        library: &Library, validate: bool, context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize),
    ) -> bool {
        std::panic::catch_unwind(|| {
            let dynamic = if validate {
                DynamicLibrary::new(library.clone(), &Budget::standard())
            } else {
                DynamicLibrary::loaded(library.clone())
            }.ok()?;
            let name = dynamic.install_name();
            visit(context, name.as_ptr(), name.len());
            Some(())
        }).ok().flatten().is_some()
    }

    #[unsafe(no_mangle)]
    extern "C" fn piano_nam_air_hash_stats(containers: &mut u64, bytes: &mut u64) {
        *containers = CONTAINERS_HASHED.load(Relaxed);
        *bytes = CONTAINER_BYTES_HASHED.load(Relaxed);
    }
}
