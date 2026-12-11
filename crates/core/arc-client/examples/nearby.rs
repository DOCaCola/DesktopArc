// SPDX-License-Identifier: MPL-2.0

//! Lists DesktopArc hosts on the local network through the client's
//! `NearbyBrowser`. The optional argument is the number of seconds to browse,
//! 20 by default.

use std::sync::Arc;
use std::time::Duration;

use arc_client::{NearbyBrowser, NearbyDelegate, NearbyHostInfo};

struct Printer;

impl NearbyDelegate for Printer {
    fn on_host_found(&self, host: NearbyHostInfo) {
        println!("found {host:?}");
    }

    fn on_host_updated(&self, host: NearbyHostInfo) {
        println!("updated {host:?}");
    }

    fn on_host_lost(&self, host: NearbyHostInfo) {
        println!("lost {}", host.name);
    }
}

fn main() -> Result<(), std::num::ParseIntError> {
    let seconds = std::env::args().nth(1).map_or(Ok(20), |argument| argument.parse())?;
    let browser = NearbyBrowser::start(Arc::new(Printer));
    std::thread::sleep(Duration::from_secs(seconds));
    browser.stop();
    Ok(())
}
