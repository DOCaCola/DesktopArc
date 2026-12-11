// SPDX-License-Identifier: MPL-2.0

//! COM initialization for the threads that call the firewall and network list APIs.

use windows::Win32::System::Com::{COINIT, CoInitializeEx, CoUninitialize};

/// Keeps COM initialized on the current thread until dropped.
pub struct ComApartment(());

impl ComApartment {
    pub fn initialize(model: COINIT) -> windows::core::Result<ComApartment> {
        unsafe { CoInitializeEx(None, model).ok()? };
        Ok(ComApartment(()))
    }
}

impl Drop for ComApartment {
    fn drop(&mut self) {
        unsafe { CoUninitialize() };
    }
}
