// SPDX-License-Identifier: MPL-2.0

//! Local network advertising, design document 15.
//!
//! The host advertises `_desktoparc._tcp` only on interfaces whose network
//! Windows places in the Private or Domain profile. The thread checks the
//! networks every few seconds, so the advertisement follows profile changes,
//! new addresses, and adapters that come and go.

use std::net::{IpAddr, Ipv4Addr, Ipv6Addr};
use std::thread::JoinHandle;
use std::time::Duration;

use arc_discovery::{MdnsAdvertiser, ServiceRecord};
use crossbeam_channel::{RecvTimeoutError, Sender};
use windows::Win32::Foundation::{ERROR_BUFFER_OVERFLOW, WIN32_ERROR};
use windows::Win32::NetworkManagement::IpHelper::{
    FreeMibTable, GAA_FLAG_SKIP_ANYCAST, GAA_FLAG_SKIP_DNS_SERVER, GAA_FLAG_SKIP_MULTICAST, GetAdaptersAddresses,
    GetIfTable2, IF_TYPE_ETHERNET_CSMACD, IF_TYPE_IEEE80211, IP_ADAPTER_ADDRESSES_LH, MIB_IF_TABLE2,
};
use windows::Win32::NetworkManagement::Ndis::IfOperStatusUp;
use windows::Win32::Networking::NetworkListManager::{
    INetworkListManager, NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED, NLM_NETWORK_CATEGORY_PRIVATE, NetworkListManager,
};
use windows::Win32::Networking::WinSock::{AF_INET, AF_INET6, AF_UNSPEC, SOCKADDR_IN, SOCKADDR_IN6, SOCKET_ADDRESS};
use windows::Win32::System::Com::{CLSCTX_ALL, COINIT_MULTITHREADED, CoCreateInstance};
use windows::core::GUID;

use crate::com::ComApartment;

const REFRESH: Duration = Duration::from_secs(5);

pub struct Discovery {
    stop: Sender<()>,
    thread: JoinHandle<()>,
}

impl Discovery {
    pub fn start(record: ServiceRecord) -> anyhow::Result<Discovery> {
        let advertiser = MdnsAdvertiser::new(record)?;
        let (stop_tx, stop_rx) = crossbeam_channel::bounded(1);
        let thread = std::thread::Builder::new().name("discovery".into()).spawn(move || {
            let _com = match ComApartment::initialize(COINIT_MULTITHREADED) {
                Ok(com) => com,
                Err(error) => {
                    tracing::error!(%error, "COM failed, local network advertising is off");
                    return;
                }
            };
            let mut advertiser = advertiser;
            loop {
                let addresses = private_addresses().unwrap_or_else(|error| {
                    tracing::warn!(%error, "network list failed");
                    Vec::new()
                });
                if let Err(error) = advertiser.set_network(addresses, wake_mac_addresses()) {
                    tracing::warn!(%error, "advertising update failed");
                }
                advertiser.log_name_changes();
                match stop_rx.recv_timeout(REFRESH) {
                    Err(RecvTimeoutError::Timeout) => continue,
                    Ok(()) | Err(RecvTimeoutError::Disconnected) => break,
                }
            }
            if let Err(error) = advertiser.stop() {
                tracing::warn!(%error, "goodbye packets failed");
            }
        })?;
        Ok(Discovery { stop: stop_tx, thread })
    }

    /// Sends goodbye packets and stops the responder.
    pub fn stop(self) {
        let _ = self.stop.send(());
        let _ = self.thread.join();
    }
}

/// Unicast addresses of the connected adapters on Private and Domain networks.
fn private_addresses() -> windows::core::Result<Vec<IpAddr>> {
    let adapters: Vec<String> = private_adapter_ids()?.iter().map(braced).collect();
    if adapters.is_empty() {
        return Ok(Vec::new());
    }
    adapter_addresses(&adapters)
}

fn private_adapter_ids() -> windows::core::Result<Vec<GUID>> {
    let manager: INetworkListManager = unsafe { CoCreateInstance(&NetworkListManager, None, CLSCTX_ALL)? };
    let connections = unsafe { manager.GetNetworkConnections()? };
    let mut adapters = Vec::new();
    loop {
        let mut slot = [None];
        let mut fetched = 0u32;
        unsafe { connections.Next(&mut slot, Some(&mut fetched))? };
        let [Some(connection)] = slot else {
            break;
        };
        let category = unsafe { connection.GetNetwork()?.GetCategory()? };
        if category == NLM_NETWORK_CATEGORY_PRIVATE || category == NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED {
            adapters.push(unsafe { connection.GetAdapterId()? });
        }
    }
    Ok(adapters)
}

/// Adapter names in `GetAdaptersAddresses` are GUIDs in braces.
fn braced(guid: &GUID) -> String {
    let d = guid.data4;
    format!(
        "{{{:08X}-{:04X}-{:04X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}}}",
        guid.data1, guid.data2, guid.data3, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]
    )
}

fn adapter_addresses(adapters: &[String]) -> windows::core::Result<Vec<IpAddr>> {
    let flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    let mut size = 16 * 1024u32;
    // A u64 buffer keeps the adapter structures aligned.
    let mut buffer = vec![0u64; size as usize / 8];
    loop {
        let result = unsafe {
            GetAdaptersAddresses(AF_UNSPEC.0 as u32, flags, None, Some(buffer.as_mut_ptr().cast()), &mut size)
        };
        if result == ERROR_BUFFER_OVERFLOW.0 {
            buffer = vec![0u64; (size as usize).div_ceil(8)];
            continue;
        }
        WIN32_ERROR(result).ok()?;
        break;
    }

    let mut addresses = Vec::new();
    let mut adapter = buffer.as_ptr() as *const IP_ADAPTER_ADDRESSES_LH;
    while !adapter.is_null() {
        let current = unsafe { &*adapter };
        let name = unsafe { current.AdapterName.to_string() }.unwrap_or_default();
        let wanted = adapters.iter().any(|id| id.eq_ignore_ascii_case(&name));
        if wanted && current.OperStatus == IfOperStatusUp {
            let mut unicast = current.FirstUnicastAddress;
            while !unicast.is_null() {
                let entry = unsafe { &*unicast };
                if let Some(address) = unsafe { ip_address(&entry.Address) }.filter(|address| !address.is_loopback()) {
                    addresses.push(address);
                }
                unicast = entry.Next;
            }
        }
        adapter = current.Next;
    }
    Ok(addresses)
}

/// # Safety
/// `address` must point to a valid socket address of its stated length.
unsafe fn ip_address(address: &SOCKET_ADDRESS) -> Option<IpAddr> {
    let family = unsafe { (*address.lpSockaddr).sa_family };
    if family == AF_INET {
        let ipv4 = unsafe { &*(address.lpSockaddr as *const SOCKADDR_IN) };
        let bytes = unsafe { ipv4.sin_addr.S_un.S_un_b };
        return Some(IpAddr::V4(Ipv4Addr::new(bytes.s_b1, bytes.s_b2, bytes.s_b3, bytes.s_b4)));
    }
    if family == AF_INET6 {
        let ipv6 = unsafe { &*(address.lpSockaddr as *const SOCKADDR_IN6) };
        return Some(IpAddr::V6(Ipv6Addr::from(unsafe { ipv6.sin6_addr.u.Byte })));
    }
    None
}

/// Bits of `InterfaceAndOperStatusFlags` in `MIB_IF_ROW2`.
const HARDWARE_INTERFACE: u8 = 1 << 0;
const FILTER_INTERFACE: u8 = 1 << 1;

/// Addresses of the connected Ethernet and Wi-Fi adapters for Wake-on-LAN,
/// as six colon-separated hex bytes. Virtual switches, VPN adapters, and
/// filter drivers are left out, because a magic packet to them wakes nothing.
pub fn wake_mac_addresses() -> Vec<String> {
    let mut table: *mut MIB_IF_TABLE2 = std::ptr::null_mut();
    if let Err(error) = unsafe { GetIfTable2(&mut table) }.ok() {
        tracing::warn!(%error, "the adapter list failed, so Wake-on-LAN addresses are missing");
        return Vec::new();
    }
    let rows = unsafe { std::slice::from_raw_parts((*table).Table.as_ptr(), (*table).NumEntries as usize) };
    let mut addresses: Vec<String> = rows
        .iter()
        .filter(|row| {
            let flags = row.InterfaceAndOperStatusFlags._bitfield;
            flags & HARDWARE_INTERFACE != 0
                && flags & FILTER_INTERFACE == 0
                && matches!(row.Type, IF_TYPE_ETHERNET_CSMACD | IF_TYPE_IEEE80211)
                && row.OperStatus == IfOperStatusUp
                && row.PhysicalAddressLength == 6
        })
        .map(|row| row.PhysicalAddress[..6].iter().map(|byte| format!("{byte:02x}")).collect::<Vec<_>>().join(":"))
        .collect();
    unsafe { FreeMibTable(table.cast()) };
    addresses.sort();
    addresses.dedup();
    addresses
}
