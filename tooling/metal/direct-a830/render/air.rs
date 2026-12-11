// SPDX-License-Identifier: MIT
// Crate root for the unified direct library.
#[path = "compute.rs"]
mod compute;
mod gfx {
    include!("../gfx/air.rs");
    include!("GraphicsSpecialization.rs");
}
