// SPDX-License-Identifier: MPL-2.0

//! Writer for `vdd_settings.xml`.
//!
//! VDD builds one mode list from the resolutions section and adds every
//! global refresh rate to every resolution. DesktopArc writes the whole file
//! for each session with the catalog from arc-session, a single global rate
//! of 60 Hz, and the hardware cursor on, so Desktop Duplication reports the
//! pointer separately from the frame.

use std::fmt::Write as _;
use std::path::Path;

/// One entry of the resolutions section.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Mode {
    pub width: u32,
    pub height: u32,
    pub refresh_hz: u32,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct VddSettings {
    pub monitor_count: u32,
    /// Friendly name of the render GPU, or `default`.
    pub gpu_friendly_name: String,
    pub global_refresh_hz: u32,
    pub modes: Vec<Mode>,
}

impl VddSettings {
    pub fn to_xml(&self) -> String {
        let mut xml = String::new();
        xml.push_str("<?xml version='1.0' encoding='utf-8'?>\n");
        xml.push_str("<!-- Written by DesktopArc for the current session. -->\n");
        xml.push_str("<vdd_settings>\n");
        let _ = writeln!(xml, "    <monitors>\n        <count>{}</count>\n    </monitors>", self.monitor_count);
        let _ = writeln!(
            xml,
            "    <gpu>\n        <friendlyname>{}</friendlyname>\n    </gpu>",
            escape(&self.gpu_friendly_name)
        );
        let _ = writeln!(
            xml,
            "    <global>\n        <g_refresh_rate>{}</g_refresh_rate>\n    </global>",
            self.global_refresh_hz
        );
        xml.push_str("    <resolutions>\n");
        for mode in &self.modes {
            let _ = writeln!(
                xml,
                "        <resolution>\n            <width>{}</width>\n            <height>{}</height>\n            <refresh_rate>{}</refresh_rate>\n        </resolution>",
                mode.width, mode.height, mode.refresh_hz
            );
        }
        xml.push_str("    </resolutions>\n");
        xml.push_str("    <logging>\n        <SendLogsThroughPipe>false</SendLogsThroughPipe>\n        <logging>false</logging>\n        <debuglogging>false</debuglogging>\n    </logging>\n");
        xml.push_str("    <colour>\n        <SDR10bit>false</SDR10bit>\n        <HDRPlus>false</HDRPlus>\n        <ColourFormat>RGB</ColourFormat>\n    </colour>\n");
        xml.push_str("    <cursor>\n        <HardwareCursor>true</HardwareCursor>\n        <CursorMaxX>128</CursorMaxX>\n        <CursorMaxY>128</CursorMaxY>\n        <AlphaCursorSupport>true</AlphaCursorSupport>\n        <XorCursorSupportLevel>2</XorCursorSupportLevel>\n    </cursor>\n");
        xml.push_str("    <edid>\n        <CustomEdid>false</CustomEdid>\n        <CustomDisplayId>false</CustomDisplayId>\n        <PreventSpoof>false</PreventSpoof>\n        <EdidCeaOverride>false</EdidCeaOverride>\n    </edid>\n");
        xml.push_str("    <iddcx>\n        <D3D12SwapChain>true</D3D12SwapChain>\n        <VirtualI2c>false</VirtualI2c>\n        <StaticDesktopReencodeFrameCount>0</StaticDesktopReencodeFrameCount>\n    </iddcx>\n");
        xml.push_str("</vdd_settings>\n");
        xml
    }

    /// Writes the file through a temporary file, so VDD never reads half a file.
    pub fn write(&self, path: &Path) -> std::io::Result<()> {
        if let Some(directory) = path.parent() {
            std::fs::create_dir_all(directory)?;
        }
        let temporary = path.with_extension("xml.tmp");
        std::fs::write(&temporary, self.to_xml())?;
        std::fs::rename(&temporary, path)
    }
}

fn escape(text: &str) -> String {
    text.replace('&', "&amp;").replace('<', "&lt;").replace('>', "&gt;")
}
