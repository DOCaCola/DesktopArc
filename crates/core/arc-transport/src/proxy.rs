// SPDX-License-Identifier: MPL-2.0

//! HTTP CONNECT tunnels for TURN over TCP and TLS on networks that reach
//! the internet only through a proxy, design document 19.

use std::io::{Read, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::time::Duration;

use data_encoding::BASE64;
use url::Url;

use crate::TransportError;

/// Time for each TCP connection attempt and for the proxy's answer.
const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);

/// The proxy's answer ends with an empty line long before this many bytes.
const MAX_RESPONSE_HEAD: usize = 8 * 1024;

/// An HTTP proxy from a URL such as `http://user:password@proxy.example.com:8080`.
#[derive(Clone, Debug)]
pub(crate) struct HttpProxy {
    host: String,
    port: u16,
    /// The value of the Proxy-Authorization header for a URL with credentials.
    authorization: Option<String>,
}

impl HttpProxy {
    pub fn parse(text: &str) -> Result<HttpProxy, TransportError> {
        let invalid = || TransportError::InvalidProxy(text.to_string());
        let url = Url::parse(text).map_err(|_| invalid())?;
        if url.scheme() != "http" {
            return Err(invalid());
        }
        let host = url.host_str().ok_or_else(invalid)?.trim_start_matches('[').trim_end_matches(']').to_string();
        let port = url.port_or_known_default().ok_or_else(invalid)?;
        let authorization = (!url.username().is_empty()).then(|| {
            let user = percent_decode(url.username());
            let password = percent_decode(url.password().unwrap_or(""));
            format!("Basic {}", BASE64.encode(format!("{user}:{password}").as_bytes()))
        });
        Ok(HttpProxy { host, port, authorization })
    }
}

/// Opens a TCP connection to the host, through the proxy when one is set.
pub(crate) fn connect(host: &str, port: u16, proxy: Option<&HttpProxy>) -> std::io::Result<TcpStream> {
    let Some(proxy) = proxy else {
        return connect_direct(host, port);
    };
    let mut stream = connect_direct(&proxy.host, proxy.port)?;
    stream.set_read_timeout(Some(CONNECT_TIMEOUT))?;
    let authority = if host.contains(':') { format!("[{host}]:{port}") } else { format!("{host}:{port}") };
    let mut request = format!("CONNECT {authority} HTTP/1.1\r\nHost: {authority}\r\n");
    if let Some(authorization) = &proxy.authorization {
        request.push_str(&format!("Proxy-Authorization: {authorization}\r\n"));
    }
    request.push_str("\r\n");
    stream.write_all(request.as_bytes())?;

    // Byte by byte, so no byte of the tunnel ends up in a buffer here.
    let mut head = Vec::new();
    let mut byte = [0u8];
    while !head.ends_with(b"\r\n\r\n") {
        if stream.read(&mut byte)? == 0 || head.len() == MAX_RESPONSE_HEAD {
            return Err(std::io::Error::other("the proxy closed the connection without an answer"));
        }
        head.push(byte[0]);
    }
    let status_line = String::from_utf8_lossy(&head);
    let status_line = status_line.lines().next().unwrap_or_default();
    let status = status_line.split_whitespace().nth(1);
    if status != Some("200") {
        return Err(std::io::Error::other(format!("the proxy refused the tunnel to {authority}: {status_line}")));
    }
    stream.set_read_timeout(None)?;
    Ok(stream)
}

/// Tries each address of the host in turn.
fn connect_direct(host: &str, port: u16) -> std::io::Result<TcpStream> {
    let mut last_error = None;
    for address in (host, port).to_socket_addrs()? {
        match TcpStream::connect_timeout(&address, CONNECT_TIMEOUT) {
            Ok(stream) => {
                stream.set_nodelay(true)?;
                return Ok(stream);
            }
            Err(error) => last_error = Some(error),
        }
    }
    Err(last_error.unwrap_or_else(|| std::io::Error::other(format!("{host} has no address"))))
}

/// Decodes the %XX escapes of a URL's user name or password.
fn percent_decode(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut decoded = Vec::with_capacity(bytes.len());
    let mut index = 0;
    while index < bytes.len() {
        let escaped = (bytes[index] == b'%')
            .then(|| text.get(index + 1..index + 3))
            .flatten()
            .and_then(|hex| u8::from_str_radix(hex, 16).ok());
        match escaped {
            Some(byte) => {
                decoded.push(byte);
                index += 3;
            }
            None => {
                decoded.push(bytes[index]);
                index += 1;
            }
        }
    }
    String::from_utf8_lossy(&decoded).into_owned()
}

#[cfg(test)]
mod tests {
    use super::HttpProxy;

    #[test]
    fn parses_proxy_urls() {
        let proxy = HttpProxy::parse("http://proxy.example.com:8080").unwrap();
        assert_eq!((proxy.host.as_str(), proxy.port, proxy.authorization), ("proxy.example.com", 8080, None));

        let proxy = HttpProxy::parse("http://ann%40example.com:p%3Ass@[2001:db8::1]").unwrap();
        assert_eq!((proxy.host.as_str(), proxy.port), ("2001:db8::1", 80));
        // ann@example.com:p:ss
        assert_eq!(proxy.authorization.as_deref(), Some("Basic YW5uQGV4YW1wbGUuY29tOnA6c3M="));

        assert!(HttpProxy::parse("socks5://proxy.example.com:1080").is_err());
        assert!(HttpProxy::parse("proxy.example.com:8080").is_err());
    }
}
