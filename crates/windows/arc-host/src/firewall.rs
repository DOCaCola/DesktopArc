// SPDX-License-Identifier: MPL-2.0

//! Inbound rules in Windows Defender Firewall, design documents 05 and 15.
//!
//! ICE checks through a port mapping can arrive on any network profile, so
//! the UDP range is open on all of them. Direct-mode signaling and mDNS
//! answers stay on Private and Domain networks.

use std::path::Path;

use windows::Win32::Foundation::VARIANT_TRUE;
use windows::Win32::NetworkManagement::WindowsFirewall::{
    INetFwPolicy2, INetFwRule, NET_FW_ACTION_ALLOW, NET_FW_IP_PROTOCOL, NET_FW_IP_PROTOCOL_TCP, NET_FW_IP_PROTOCOL_UDP,
    NET_FW_PROFILE2_ALL, NET_FW_PROFILE2_DOMAIN, NET_FW_PROFILE2_PRIVATE, NET_FW_RULE_DIR_IN, NetFwPolicy2, NetFwRule,
};
use windows::Win32::System::Com::{CLSCTX_INPROC_SERVER, COINIT_APARTMENTTHREADED, CoCreateInstance};
use windows::core::BSTR;

use crate::com::ComApartment;
use crate::config::HostConfig;

const GROUPING: &str = "DesktopArc";
const ICE_RULE: &str = "DesktopArc Host (WebRTC UDP)";
const SIGNALING_RULE: &str = "DesktopArc Host (direct connections TCP)";
const MDNS_RULE: &str = "DesktopArc Host (local discovery UDP)";

pub const RULE_NAMES: [&str; 3] = [ICE_RULE, SIGNALING_RULE, MDNS_RULE];

struct Rule {
    name: &'static str,
    protocol: NET_FW_IP_PROTOCOL,
    ports: String,
    profiles: i32,
}

/// Adds the three rules for `program`, replacing rules of the same names.
pub fn add_rules(program: &Path, config: &HostConfig) -> windows::core::Result<Vec<String>> {
    let _com = ComApartment::initialize(COINIT_APARTMENTTHREADED)?;
    let private = NET_FW_PROFILE2_PRIVATE.0 | NET_FW_PROFILE2_DOMAIN.0;
    let rules = [
        Rule {
            name: ICE_RULE,
            protocol: NET_FW_IP_PROTOCOL_UDP,
            ports: format!("{}-{}", config.ice_port_first, config.ice_port_last),
            profiles: NET_FW_PROFILE2_ALL.0,
        },
        Rule {
            name: SIGNALING_RULE,
            protocol: NET_FW_IP_PROTOCOL_TCP,
            ports: config.signaling_port.to_string(),
            profiles: private,
        },
        Rule { name: MDNS_RULE, protocol: NET_FW_IP_PROTOCOL_UDP, ports: "5353".into(), profiles: private },
    ];
    let policy: INetFwPolicy2 = unsafe { CoCreateInstance(&NetFwPolicy2, None, CLSCTX_INPROC_SERVER)? };
    let existing = unsafe { policy.Rules()? };
    let program = BSTR::from(program.to_string_lossy().as_ref());
    let mut added = Vec::new();
    for rule in rules {
        unsafe {
            existing.Remove(&BSTR::from(rule.name))?;
            let entry: INetFwRule = CoCreateInstance(&NetFwRule, None, CLSCTX_INPROC_SERVER)?;
            entry.SetName(&BSTR::from(rule.name))?;
            entry.SetApplicationName(&program)?;
            entry.SetProtocol(rule.protocol.0)?;
            entry.SetLocalPorts(&BSTR::from(rule.ports.as_str()))?;
            entry.SetDirection(NET_FW_RULE_DIR_IN)?;
            entry.SetAction(NET_FW_ACTION_ALLOW)?;
            entry.SetProfiles(rule.profiles)?;
            entry.SetGrouping(&BSTR::from(GROUPING))?;
            entry.SetEnabled(VARIANT_TRUE)?;
            existing.Add(&entry)?;
        }
        tracing::info!(rule = rule.name, ports = %rule.ports, "firewall rule added");
        added.push(rule.name.to_string());
    }
    Ok(added)
}

/// Removes rules by name. Removing a rule that does not exist succeeds.
pub fn remove_rules(names: &[&str]) -> windows::core::Result<()> {
    let _com = ComApartment::initialize(COINIT_APARTMENTTHREADED)?;
    let policy: INetFwPolicy2 = unsafe { CoCreateInstance(&NetFwPolicy2, None, CLSCTX_INPROC_SERVER)? };
    let rules = unsafe { policy.Rules()? };
    for name in names {
        unsafe { rules.Remove(&BSTR::from(*name))? };
        tracing::info!(rule = name, "firewall rule removed");
    }
    Ok(())
}
