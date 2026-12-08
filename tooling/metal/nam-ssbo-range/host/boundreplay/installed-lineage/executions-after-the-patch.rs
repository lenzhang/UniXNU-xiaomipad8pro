// Excerpts of crates/metal2vulkan-runtime/src/render/executions.rs of the INSTALLED lineage's translator tree (tree digest
// 3918bba52c7a78415bfabcb06daf70302bac7a82d6612919defdac7ac7f0941a: the tree the installed NativeAdrenoMetal 5b611f03 was
// built from). This file's sha256 in that tree:
//   58f6b63d68e92a2c48d79587db82e5cf74c4f5866b203ae5c2ccd98e4e233559
// The line ranges are those of that file; the regions are joined by the [...] lines.
// source/bridge-inputs/patches/render-icb-a830-bound-replay-installed.patch applies to the whole file;
// host/boundreplay/test-bound-replay-host.py applies it to this excerpt and compiles the blocks it adds or changes.
// GPL-2.0-or-later OR LGPL-3.0-or-later, as the translator it quotes (steelbrain/metal2vulkan).
    steps: Option<RunSteps>,
    /// The stand-ins its framebuffer holds in place of the pass's attachments, by color index:
    /// through input attachments, those its draws read and render where a command's draw made
    /// one (`RunSteps` copies each in before it and back after).
    framed: Vec<(usize, Target)>,
    /// What records before it, after the runs before it, in order: the dispatches of its first
    /// draw, an emulated mesh command's behind its barrier whose compute work uses what an
    /// earlier draw's stages before its fragments touched (`RenderCommandEncoder::draw_resident`).
    /// A command's barrier begins every run that has them.
    before: Vec<Before>,
}

/// Whether a host step's replayed draws take their bound form (`BufferForms::Bound`) instead of
/// the large-buffer form: on Turnip's Adreno 830 under macOS. Measured on Pad1 (2026-12-04,
/// GravityMark 1.89, 50,000 asteroids, metal-final5b): every host-replayed indexed draw in the
/// large-buffer form, the first one already (`M2V_REPLAY_MAX_DRAWS=1`), made the GPU fault at an
/// address in no client's window (FAR 0x1fbe900000000 / 0x1cede43bf3100, the replay's IB2 in
/// GravityMark's IB1) and hang, the kernel's recovery then losing the GPU; with no draw recorded
/// (`M2V_REPLAY_SKIP=1`), and with the same draws in their bound form, the benchmark ran to the
/// end with no fault (Score 1071, the asteroid scene in its `-image`). Measured again on Pad1
/// (2026-12-08) with this form chosen for every host step (`M2V_REPLAY_BOUND` unset): the same
/// fault on the first benchmark frame; the same installed binary with `M2V_REPLAY_BOUND=1` ran
/// to the end on Pad2 (Score 1557, 9.3 fps, no fault). The bound form needs the draw's own
/// variant, which the step makes where `commit` did not settle it (as for a state made after the
/// commit). The large-buffer form's root-table and device-address slots in a replay's secondary
/// command buffers are the open question on this driver. `M2V_REPLAY_LARGE=1` records the
/// large-buffer form again (`diag::replay_large`); this is the device term alone.
fn bound_replay_forms(device: &Device) -> bool {
    let gpu = &device.properties().description;
    cfg!(target_os = "macos")
        && gpu.driver_id == Some(DriverId::MESA_TURNIP)
        && matches!(gpu.device_id, 0x4405_0000 | 0x4405_0001)
}

/// Limit the indexed work between attachment store/load boundaries in a native A830 replay.
/// Generated ranges can contain thousands of draws and millions of index fetches in a single
/// render pass. Split between whole draws, using the same attachment preservation and Vulkan
/// synchronization as an ICB command barrier.
// [...] lines 1401-2100 of the file are not part of this excerpt
        let draws = command_buffer.begin_draws(&snapshot.compatible)?;
        let raw = device.shared().vk();
        // The query the commands' draws count in, begun here and ended after the last of them.
        let visibility = Visibility::borrowing(
            snapshot.layout.visibility.clone(),
            self.lent.clone(),
            raw,
            draws,
        );
        // The host step's draws take the large-buffer form, whose variants `commit` settled
        // (`RenderExecution::settle`), but on Turnip's Adreno 830 (`bound_replay_forms`), where
        // they take each draw's bound form as the encoder's own draws do. `M2V_REPLAY_BOUND=1`,
        // the opt-in the Adreno 830 needed before its bound form was the default, still asks for
        // the bound form on any device. `M2V_REPLAY_LARGE=1` records the large-buffer form on
        // every device, whatever the two before it say.
        let forms = match step
            && (diag::replay_large()
                || !(bound_replay_forms(&device) || diag::replay_bound()))
        {
            true => BufferForms::Large,
            false => BufferForms::Bound,
        };
        // The call's layout, its memoryless attachments in the backings an earlier execution's
        // runs gave the pass.
        let layout = rendered.backing(&snapshot.layout)?;
        let mut encoder = self.replay_encoder(
            core,
            (draws, visibility),
            (storage, layout, residency),
            forms,
        );
// [...] lines 2125-3705 of the file are not part of this excerpt
/// DIAG (opus-gm-fix5): replay draw logging and limits, from the environment, for the A830 hang hunt.
mod diag {
    use std::sync::atomic::{AtomicU64, Ordering};
    pub static DRAWS: AtomicU64 = AtomicU64::new(0);
    static EXEC_DRAWS: AtomicU64 = AtomicU64::new(0);
    static EXECUTIONS: AtomicU64 = AtomicU64::new(0);
    fn env(name: &str, default: u64) -> u64 {
        std::env::var(name).ok().and_then(|t| t.trim().parse().ok()).unwrap_or(default)
    }
    pub fn log_limit() -> u64 {
        static V: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
        *V.get_or_init(|| env("M2V_REPLAY_LOG", 0))
    }
    pub fn max_draws() -> u64 {
        static V: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
        *V.get_or_init(|| env("M2V_REPLAY_MAX_DRAWS", u64::MAX))
    }
    pub fn skip() -> bool {
        static V: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
        *V.get_or_init(|| env("M2V_REPLAY_SKIP", 0) == 1)
    }
    pub fn start_execution(_hint: usize) {
        let e = EXECUTIONS.fetch_add(1, Ordering::Relaxed);
        let previous = EXEC_DRAWS.swap(0, Ordering::Relaxed);
        if e < log_limit() {
            eprintln!("m2v-replay execution #{e} (previous recorded {previous} indexed draws)");
        }
    }
    pub fn env_gpu_off() -> bool {
        static V: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
        *V.get_or_init(|| std::env::var("M2V_REPLAY_GPU_FORM").is_ok_and(|t| t.trim() == "0"))
    }
    pub fn replay_bound() -> bool {
        static V: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
        *V.get_or_init(|| std::env::var("M2V_REPLAY_BOUND").is_ok_and(|t| t.trim() == "1"))
    }
    /// `M2V_REPLAY_LARGE=1`: a host step's draws take the large-buffer form, on every device
    /// (`RenderExecution::record`).
    pub fn replay_large() -> bool {
        static V: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
        *V.get_or_init(|| std::env::var("M2V_REPLAY_LARGE").is_ok_and(|t| t.trim() == "1"))
    }
    pub fn bump_execution_draw() -> u64 {
        EXEC_DRAWS.fetch_add(1, Ordering::Relaxed)
    }
}
