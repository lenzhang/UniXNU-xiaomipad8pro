// SPDX-License-Identifier: MIT

use metal2vulkan::error::{Error, InternalError, InternalKind};
use metal2vulkan::library::Library;
use std::sync::{Arc, Mutex, OnceLock};

// Parsed libraries by content. A parse checks the SHA-256 of every function's
// bitcode and copies the container, and the callers below parse the same
// application library again for each argument encoder, each linked function
// of a pipeline and each specialization: Weather (VFX) spent ~3 of its 5 busy
// cores in SHA-256 while compiling its pipelines and ~85 % of its VFX runtime
// thread on every frame's newArgumentEncoderWithBufferBinding: (12-20,
// smooth-1220/s1). Compare the full container outside the index mutex so
// address reuse and concurrent parses cannot change the selected library.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum ParseKind {
    /// `MTLB` containers through `from_metallib`, anything else through `from_air`.
    Load,
    /// `Library::parse`.
    Parse,
}
const PARSED_ENTRIES: usize = 16;
const PARSED_BYTES: usize = 128 << 20;
struct ParseFlight {
    bytes: Box<[u8]>,
    result: OnceLock<Result<Library, Error>>,
}

struct ParseCache {
    generation: u64,
    libraries: Vec<(u64, ParseKind, Library)>,
    flights: Vec<(u64, ParseKind, Arc<ParseFlight>)>,
}

static PARSED: Mutex<ParseCache> = Mutex::new(ParseCache {
    generation: 0,
    libraries: Vec::new(),
    flights: Vec::new(),
});
pub(crate) static PARSED_HITS: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
pub(crate) static PARSED_MISSES: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

pub(crate) fn cached_library(bytes: &[u8], kind: ParseKind) -> Result<Library, Error> {
    use std::sync::atomic::Ordering::Relaxed;
    let lock = || PARSED.lock().unwrap_or_else(|poisoned| poisoned.into_inner());
    let touch = |id| {
        let mut cache = lock();
        if let Some(at) = cache.libraries.iter().position(|(known, _, _)| *known == id) {
            let entry = cache.libraries.remove(at);
            cache.libraries.insert(0, entry);
        }
    };
    let (id, flight) = loop {
        let (generation, libraries, flights) = {
            let cache = lock();
            let libraries: Vec<_> = cache.libraries.iter()
                .filter(|(_, k, library)| *k == kind && library.bytes().len() == bytes.len())
                .cloned().collect();
            let flights: Vec<_> = cache.flights.iter()
                .filter(|(_, k, flight)| *k == kind && flight.bytes.len() == bytes.len())
                .cloned().collect();
            (cache.generation, libraries, flights)
        };
        if let Some((id, _, library)) = libraries.into_iter().find(|(_, _, lib)| lib.bytes() == bytes) {
            touch(id);
            PARSED_HITS.fetch_add(1, Relaxed);
            return Ok(library);
        }
        if let Some((id, _, flight)) = flights.into_iter().find(|(_, _, f)| f.bytes.as_ref() == bytes) {
            let result = flight.result.wait().clone();
            if result.is_ok() {
                touch(id);
                PARSED_HITS.fetch_add(1, Relaxed);
            }
            return result;
        }
        let mut cache = lock();
        // An insertion since the snapshot may be the same key. Recheck before
        // publishing a new flight.
        if cache.generation != generation {
            continue;
        }
        // Copy the container only here, under the index mutex, by the one
        // thread that publishes the flight: N concurrent misses of one library
        // then hold one copy, not N (direct-render-pipeline-key-library's
        // memory bound: 20 workers on a 9 MB library peaked at +88 MB).
        let flight = Arc::new(ParseFlight {
            bytes: bytes.into(),
            result: OnceLock::new(),
        });
        cache.generation += 1;
        let id = cache.generation;
        cache.flights.push((id, kind, Arc::clone(&flight)));
        break (id, flight);
    };
    let result = std::panic::catch_unwind(|| match kind {
        ParseKind::Load if bytes.starts_with(b"MTLB") => Library::from_metallib(bytes),
        ParseKind::Load => Library::from_air(bytes),
        ParseKind::Parse => Library::parse(bytes),
    })
    .unwrap_or_else(|_| Err(Error::Internal(InternalError::new(InternalKind::Panic, "AIR library parse"))));
    let retired = {
        let mut cache = lock();
        cache.flights.retain(|(known, _, _)| *known != id);
        if let Ok(library) = &result {
            PARSED_MISSES.fetch_add(1, Relaxed);
            cache.libraries.insert(0, (id, kind, library.clone()));
            let mut bytes_left = PARSED_BYTES;
            let mut keep = 0;
            for (_, _, known) in &cache.libraries {
                // Keep the newest library even if it exceeds the budget.
                if keep == PARSED_ENTRIES || (keep > 0 && known.bytes().len() > bytes_left) {
                    break;
                }
                bytes_left = bytes_left.saturating_sub(known.bytes().len());
                keep += 1;
            }
            cache.libraries.split_off(keep)
        } else {
            Vec::new()
        }
    };
    let _ = flight.result.set(result.clone());
    drop(retired);
    result
}

/// Parse-cache counters (host tests and diagnostics): hits, misses since process start.
#[unsafe(no_mangle)]
pub extern "C" fn piano_air_parse_stats(hits: *mut u64, misses: *mut u64) {
    use std::sync::atomic::Ordering::Relaxed;
    if !hits.is_null() {
        unsafe { *hits = PARSED_HITS.load(Relaxed) };
    }
    if !misses.is_null() {
        unsafe { *misses = PARSED_MISSES.load(Relaxed) };
    }
}
