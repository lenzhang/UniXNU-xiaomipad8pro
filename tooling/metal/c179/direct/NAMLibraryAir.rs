// SPDX-License-Identifier: MIT
// Included in the Direct AIR archive for the NAM object layer.
mod nam_library_air {
    use metal2vulkan::Budget;
    use metal2vulkan::library::{DynamicLibrary, FunctionStage, Library};
    use std::ffi::{CStr, c_char, c_void};
    use std::sync::Mutex;
    use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

    static CONTAINERS_HASHED: AtomicU64 = AtomicU64::new(0);
    static CONTAINER_BYTES_HASHED: AtomicU64 = AtomicU64::new(0);

    // The object that owns one parsed library's AIR bytes. key_seed stores the
    // serialized Direct shader-key SHA-256 mid-state for this library's bytes,
    // computed once on first use and shared by every later key of the site.
    struct AirLibrary {
        library: Library,
        key_seed: Mutex<Option<Box<[u8]>>>,
    }

    // C side that fills the serialized seed: (context, out, capacity, written) -> ok.
    type KeySeedCompute = extern "C" fn(*mut c_void, *mut u8, usize, *mut usize) -> bool;

    // Generous fixed stack buffer for the serialized seed: identity fields,
    // build tag, source pointer/length and the SHA-256 context. The C side
    // refuses anything larger, which leaves the key path hashing as before.
    const KEY_SEED_CAPACITY: usize = 512;

    #[unsafe(no_mangle)]
    unsafe extern "C" fn piano_nam_air_library_create(
        bytes: *const u8, length: usize,
    ) -> *mut AirLibrary {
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
            Some(Box::into_raw(Box::new(AirLibrary {
                library,
                key_seed: Mutex::new(None),
            })))
        }).ok().flatten().unwrap_or(std::ptr::null_mut())
    }

    #[unsafe(no_mangle)]
    unsafe extern "C" fn piano_nam_air_library_destroy(library: *mut AirLibrary) {
        drop(unsafe { Box::from_raw(library) });
    }

    // Computes this library's key seed once and returns its serialized bytes,
    // valid until the library is destroyed. compute supplies the key identity
    // and the library bytes; a false result or a too-small buffer stores
    // nothing and returns null, which leaves callers on the full-hash path.
    // One lock covers get-or-compute: racing callers produce exactly one
    // computation and identical bytes.
    #[unsafe(no_mangle)]
    unsafe extern "C" fn piano_nam_air_library_key_seed(
        library: *const AirLibrary, compute: Option<KeySeedCompute>, context: *mut c_void,
    ) -> *const u8 {
        if library.is_null() || compute.is_none() {
            return std::ptr::null();
        }
        let owner: &AirLibrary = unsafe { &*library };
        let mut seed = owner.key_seed.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
        if seed.is_none() {
            let mut buffer = [0u8; KEY_SEED_CAPACITY];
            let mut written = 0usize;
            let ok = unsafe { compute.unwrap()(context, buffer.as_mut_ptr(), buffer.len(), &mut written) };
            if ok && written != 0 && written <= buffer.len() {
                *seed = Some(buffer[..written].to_vec().into_boxed_slice());
            }
        }
        match seed.as_ref() {
            Some(bytes) => bytes.as_ptr(),
            None => std::ptr::null(),
        }
    }

    #[unsafe(no_mangle)]
    extern "C" fn piano_nam_air_library_hash(library: &AirLibrary) -> *const u8 {
        library.library.content_hash().as_ptr()
    }

    #[unsafe(no_mangle)]
    extern "C" fn piano_nam_air_library_bytes(library: &AirLibrary) -> *const u8 {
        library.library.bytes().as_ptr()
    }

    #[unsafe(no_mangle)]
    extern "C" fn piano_nam_air_library_functions(
        library: &AirLibrary, context: *mut c_void,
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

    #[unsafe(no_mangle)]
    unsafe extern "C" fn piano_nam_air_constant_indices(
        library: &AirLibrary, entry: *const c_char, context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize, u32),
    ) -> bool {
        if entry.is_null() {
            return false;
        }
        std::panic::catch_unwind(|| {
            let entry = unsafe { CStr::from_ptr(entry) }.to_str().ok()?;
            let index = library.library.functions().position(|function| function.name == entry)?;
            let function = library.library.function_at(index as u32).ok()?;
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
        library: &AirLibrary, validate: bool, context: *mut c_void,
        visit: extern "C" fn(*mut c_void, *const u8, usize),
    ) -> bool {
        std::panic::catch_unwind(|| {
            let dynamic = if validate {
                DynamicLibrary::new(library.library.clone(), &Budget::standard())
            } else {
                DynamicLibrary::loaded(library.library.clone())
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