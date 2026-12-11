// SPDX-License-Identifier: MPL-2.0

//! The HTTP proxy for the broker and for TURN over TCP and TLS, design document 19.
//!
//! The host setting `proxy_url` wins. Without it the service asks WinHTTP,
//! which finds a proxy through automatic detection (WPAD) and otherwise
//! uses the settings of `netsh winhttp`. A LocalSystem service does not
//! see the proxy settings of the signed-in user.

use windows::Win32::Foundation::{GlobalFree, HGLOBAL};
use windows::Win32::Networking::WinHttp::{
    WINHTTP_ACCESS_TYPE_NAMED_PROXY, WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_AUTO_DETECT_TYPE_DHCP,
    WINHTTP_AUTO_DETECT_TYPE_DNS_A, WINHTTP_AUTOPROXY_AUTO_DETECT, WINHTTP_AUTOPROXY_OPTIONS, WINHTTP_PROXY_INFO,
    WinHttpCloseHandle, WinHttpGetDefaultProxyConfiguration, WinHttpGetProxyForUrl, WinHttpOpen,
};
use windows::core::{HSTRING, PCWSTR, w};

use crate::config::HostConfig;

/// The proxy as an `http://` URL, or `None` for direct connections. The
/// lookup can take seconds while automatic detection runs, so async callers
/// run it on a blocking thread.
pub fn for_broker(config: &HostConfig) -> Option<String> {
    if !config.proxy_url.is_empty() {
        return Some(config.proxy_url.clone());
    }
    let url = config.broker_url.split('#').next().unwrap_or_default();
    let info = match detected(url).or_else(|_| configured()) {
        Ok(info) => info,
        Err(error) => {
            tracing::info!(%error, "no WinHTTP proxy");
            return None;
        }
    };
    let proxy = info.proxy_list().and_then(|list| proxy_url(&list));
    tracing::info!(proxy = proxy.as_deref().unwrap_or("none"), "WinHTTP proxy for the broker");
    proxy
}

/// A `WINHTTP_PROXY_INFO` whose strings WinHTTP allocated.
struct ProxyInfo(WINHTTP_PROXY_INFO);

impl ProxyInfo {
    fn proxy_list(&self) -> Option<String> {
        if self.0.dwAccessType != WINHTTP_ACCESS_TYPE_NAMED_PROXY || self.0.lpszProxy.is_null() {
            return None;
        }
        unsafe { self.0.lpszProxy.to_string() }.ok()
    }
}

impl Drop for ProxyInfo {
    fn drop(&mut self) {
        for text in [self.0.lpszProxy, self.0.lpszProxyBypass] {
            if !text.is_null() {
                let _ = unsafe { GlobalFree(Some(HGLOBAL(text.0.cast()))) };
            }
        }
    }
}

/// The proxy that automatic detection through DHCP and DNS finds for the URL.
fn detected(url: &str) -> windows::core::Result<ProxyInfo> {
    let session =
        unsafe { WinHttpOpen(w!("DesktopArc"), WINHTTP_ACCESS_TYPE_NO_PROXY, PCWSTR::null(), PCWSTR::null(), 0) };
    if session.is_null() {
        return Err(windows::core::Error::from_win32());
    }
    let mut options = WINHTTP_AUTOPROXY_OPTIONS {
        dwFlags: WINHTTP_AUTOPROXY_AUTO_DETECT,
        dwAutoDetectFlags: WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A,
        ..Default::default()
    };
    let mut info = WINHTTP_PROXY_INFO::default();
    let result = unsafe { WinHttpGetProxyForUrl(session, &HSTRING::from(url), &mut options, &mut info) };
    let _ = unsafe { WinHttpCloseHandle(session) };
    result.map(|()| ProxyInfo(info))
}

/// The proxy that `netsh winhttp set proxy` configured.
fn configured() -> windows::core::Result<ProxyInfo> {
    let mut info = WINHTTP_PROXY_INFO::default();
    unsafe { WinHttpGetDefaultProxyConfiguration(&mut info)? };
    Ok(ProxyInfo(info))
}

/// Turns a WinHTTP proxy list such as `proxy.example.com:8080` or
/// `http=proxy.example.com:80;https=proxy.example.com:8443` into the URL of
/// the proxy for HTTPS.
fn proxy_url(list: &str) -> Option<String> {
    let entries: Vec<&str> = list.split([';', ' ']).filter(|entry| !entry.is_empty()).collect();
    let entry = entries
        .iter()
        .find_map(|entry| entry.strip_prefix("https="))
        .or_else(|| entries.iter().find(|entry| !entry.contains('=')).copied())?;
    Some(format!("http://{}", entry.trim_start_matches("http://")))
}

#[cfg(test)]
mod tests {
    use super::proxy_url;

    #[test]
    fn reads_proxy_lists() {
        assert_eq!(proxy_url("proxy.example.com:8080").as_deref(), Some("http://proxy.example.com:8080"));
        assert_eq!(
            proxy_url("http=web.example.com:80;https=secure.example.com:8443").as_deref(),
            Some("http://secure.example.com:8443")
        );
        assert_eq!(
            proxy_url("first.example.com:3128; second.example.com:3128").as_deref(),
            Some("http://first.example.com:3128")
        );
        assert_eq!(proxy_url("ftp=files.example.com:21"), None);
    }
}
