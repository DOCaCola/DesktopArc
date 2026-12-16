// SPDX-License-Identifier: MPL-2.0

//! Mode catalog for VDD, design document 03.
//!
//! Every virtual monitor shares one mode list that VDD reads when its adapter
//! initializes, capped at 100 modes. The catalog is built for the session
//! that is about to start.

use arc_proto::v1::{ClientScreen, VirtualDisplaySpec};

/// Most modes VDD reports.
pub const MAX_MODES: usize = 100;

/// Refresh rate that VDD's global list adds to every resolution.
pub const GLOBAL_REFRESH_HZ: u32 = 60;

/// Sizes of each client screen in percent, so a window that shrinks finds a
/// running mode close to its size.
const SCREEN_FRACTIONS: [u32; 6] = [90, 80, 75, 66, 60, 50];

/// Common sizes for resizing during the session.
const COMMON_SIZES: [(u32, u32); 8] =
    [(1280, 720), (1600, 900), (1920, 1080), (1920, 1200), (2560, 1440), (2560, 1600), (3440, 1440), (3840, 2160)];

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct VddMode {
    pub width: u32,
    pub height: u32,
    pub refresh_hz: u32,
}

impl VddMode {
    /// The mode a virtual display asks for.
    pub fn of(spec: &VirtualDisplaySpec) -> VddMode {
        VddMode { width: spec.width_px, height: spec.height_px, refresh_hz: hz(spec.refresh_mhz) }
    }
}

/// The largest mode of the catalog that fits within the display's size at
/// its refresh rate.
pub fn largest_fitting(modes: &[VddMode], spec: &VirtualDisplaySpec) -> Option<VddMode> {
    let wanted = VddMode::of(spec);
    modes
        .iter()
        .filter(|mode| {
            mode.refresh_hz == wanted.refresh_hz && mode.width <= wanted.width && mode.height <= wanted.height
        })
        .max_by_key(|mode| mode.width * mode.height)
        .copied()
}

/// Builds the catalog in the order of the design's table, so the modes the
/// session needs survive the cap. VDD adds the global refresh rate to every
/// resolution, so each new resolution costs that mode as well.
/// The sizes the client anticipates, such as a full-screen window on each of
/// its screens, follow the requested displays.
pub fn build(
    screens: &[ClientScreen],
    requested: &[VirtualDisplaySpec],
    anticipated: &[VirtualDisplaySpec],
    saved: &[VirtualDisplaySpec],
) -> Vec<VddMode> {
    let mut catalog = Catalog::default();
    for display in requested.iter().chain(anticipated) {
        catalog.add(display.width_px, display.height_px, hz(display.refresh_mhz));
    }
    for screen in screens {
        let refresh = hz(screen.refresh_mhz);
        catalog.add(screen.width_px, screen.height_px, refresh);
        catalog.add(screen.width_px, screen.height_px, GLOBAL_REFRESH_HZ);
    }
    for screen in screens {
        catalog.add(screen.fullscreen_width_px, screen.fullscreen_height_px, hz(screen.refresh_mhz));
    }
    for screen in screens {
        for percent in SCREEN_FRACTIONS {
            catalog.add(screen.width_px * percent / 100, screen.height_px * percent / 100, hz(screen.refresh_mhz));
        }
    }
    for display in saved {
        catalog.add(display.width_px, display.height_px, hz(display.refresh_mhz));
    }
    for (width, height) in COMMON_SIZES {
        catalog.add(width, height, GLOBAL_REFRESH_HZ);
        for screen in screens {
            catalog.add(width, height, hz(screen.refresh_mhz));
        }
    }
    catalog.modes
}

#[derive(Default)]
struct Catalog {
    modes: Vec<VddMode>,
}

impl Catalog {
    fn add(&mut self, width: u32, height: u32, refresh_hz: u32) {
        // Encoders and NV12 need even sizes.
        let (width, height) = (width & !1, height & !1);
        if width == 0 || height == 0 || refresh_hz == 0 {
            return;
        }
        let mode = VddMode { width, height, refresh_hz };
        let global = VddMode { refresh_hz: GLOBAL_REFRESH_HZ, ..mode };
        let mut added = Vec::new();
        for candidate in [mode, global] {
            if !self.modes.contains(&candidate) && !added.contains(&candidate) {
                added.push(candidate);
            }
        }
        if self.modes.len() + added.len() <= MAX_MODES {
            self.modes.extend(added);
        }
    }
}

/// Rounds millihertz to whole hertz, 59940 to 60.
fn hz(refresh_mhz: u32) -> u32 {
    (refresh_mhz + 500) / 1000
}

#[cfg(test)]
mod tests {
    use super::*;

    fn spec(width_px: u32, height_px: u32, refresh_mhz: u32) -> VirtualDisplaySpec {
        VirtualDisplaySpec { width_px, height_px, refresh_mhz, ..Default::default() }
    }

    /// A session without Retina resolution on a 120 Hz MacBook screen, whose
    /// full-screen display of 1512x950 at 1x appears nowhere among the
    /// screen's own sizes in backing pixels.
    #[test]
    fn anticipated_sizes_follow_the_requested_displays() {
        let screen = ClientScreen {
            width_px: 3024,
            height_px: 1964,
            scale_percent: 200,
            refresh_mhz: 120_000,
            fullscreen_width_px: 3024,
            fullscreen_height_px: 1900,
            ..Default::default()
        };
        let window = spec(1200, 800, 120_000);
        let full_screen = spec(1512, 950, 120_000);

        let modes = build(&[screen], &[window], &[full_screen], &[]);

        let mode = |width, height, refresh_hz| VddMode { width, height, refresh_hz };
        assert_eq!(modes[..4], [mode(1200, 800, 120), mode(1200, 800, 60), mode(1512, 950, 120), mode(1512, 950, 60)]);
        assert!(modes.len() <= MAX_MODES);
    }
}
