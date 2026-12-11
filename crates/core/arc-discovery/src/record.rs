// SPDX-License-Identifier: MPL-2.0

/// Operating system of an advertising host, TXT key `os`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum HostOs {
    Windows,
    Mac,
}

impl HostOs {
    pub fn txt_value(self) -> &'static str {
        match self {
            HostOs::Windows => "win",
            HostOs::Mac => "mac",
        }
    }

    pub fn from_txt_value(value: &str) -> Option<HostOs> {
        match value {
            "win" => Some(HostOs::Windows),
            "mac" => Some(HostOs::Mac),
            _ => None,
        }
    }
}

/// The DNS-SD record of one host, design document 15.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ServiceRecord {
    /// Display name of the host, the computer name by default.
    pub instance: String,
    /// Computer name that becomes the `.local` host name of the SRV record.
    pub computer_name: String,
    /// Port of the direct-mode signaling listener.
    pub port: u16,
    /// Short ID of the host key, from `Fingerprint::short_id`.
    pub key_id: String,
    pub os: HostOs,
    /// Addresses of the host's network adapters for Wake-on-LAN, written as
    /// six colon-separated hex bytes.
    pub mac_addresses: Vec<String>,
}

impl ServiceRecord {
    /// TXT keys `v`, `id`, `os`, and `mac`, which lists the adapter
    /// addresses separated by commas.
    pub fn txt(&self) -> Vec<(&'static str, String)> {
        vec![
            ("v", arc_proto::PROTOCOL_MAJOR.to_string()),
            ("id", self.key_id.clone()),
            ("os", self.os.txt_value().to_string()),
            ("mac", self.mac_addresses.join(",")),
        ]
    }

    /// Host name in the `.local` domain for the SRV record, built from the
    /// computer name with every character outside letters, digits, and
    /// hyphens replaced. The suffix `-desktoparc` keeps it apart from the
    /// computer's own `.local` name, which the Windows DNS Client service
    /// already answers for with the addresses of every adapter.
    pub fn mdns_host_name(&self) -> String {
        let label: String = self
            .computer_name
            .chars()
            .map(|character| if character.is_ascii_alphanumeric() { character.to_ascii_lowercase() } else { '-' })
            .collect();
        let label = label.trim_matches('-');
        let label = if label.is_empty() { "desktoparc-host" } else { label };
        format!("{label}-desktoparc.local.")
    }
}
