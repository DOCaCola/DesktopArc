// SPDX-License-Identifier: MPL-2.0

//! JSON requests to the broker's enrollment endpoints over HTTP/1.1, one
//! connection per request.

use std::time::Duration;

use arc_broker_proto::enroll::ErrorResponse;
use serde::Serialize;
use serde::de::DeserializeOwned;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWriteExt};
use tokio::time::timeout;

use crate::{BrokerAddress, BrokerError, connect};

/// Time for the connection, the request, and the whole answer.
const REQUEST_TIMEOUT: Duration = Duration::from_secs(30);

/// Enrollment answers are small JSON bodies.
const MAX_RESPONSE: usize = 1024 * 1024;

/// Posts `body` as JSON to `path` and parses a 200 answer as `T`. A 400
/// answer with an error body becomes [`BrokerError::Refused`].
pub(crate) async fn post<B: Serialize, T: DeserializeOwned>(
    address: &BrokerAddress,
    proxy: Option<&str>,
    path: &str,
    body: &B,
) -> Result<T, BrokerError> {
    let exchange = async {
        let mut stream = connect::open(address, proxy).await?;
        let body = serde_json::to_vec(body)?;
        let head = format!(
            "POST {path} HTTP/1.1\r\nHost: {}\r\nContent-Type: application/json\r\nAccept: application/json\r\n\
             Content-Length: {}\r\nConnection: close\r\nUser-Agent: DesktopArc/{}\r\n\r\n",
            address.authority(),
            body.len(),
            env!("CARGO_PKG_VERSION"),
        );
        stream.write_all(head.as_bytes()).await?;
        stream.write_all(&body).await?;
        stream.flush().await?;
        read_response(&mut stream).await
    };
    let (status, body) =
        timeout(REQUEST_TIMEOUT, exchange).await.map_err(|_| BrokerError::Timeout(path_name(path)))??;
    match status {
        200 => Ok(serde_json::from_slice(&body)?),
        400 => match serde_json::from_slice::<ErrorResponse>(&body) {
            Ok(error) => Err(BrokerError::Refused {
                code: error.error,
                description: error.error_description.unwrap_or_default(),
            }),
            Err(_) => Err(http_error(status, &body)),
        },
        _ => Err(http_error(status, &body)),
    }
}

fn path_name(path: &str) -> &'static str {
    match path {
        arc_broker_proto::enroll::AUTHORIZE_PATH => "the device authorization request",
        arc_broker_proto::enroll::TOKEN_PATH => "the token request",
        _ => "the enrollment request",
    }
}

fn http_error(status: u16, body: &[u8]) -> BrokerError {
    let text = String::from_utf8_lossy(body);
    BrokerError::Http { status, body: text.chars().take(200).collect() }
}

/// Reads the status and the body of an answer, which has a Content-Length,
/// chunked transfer encoding, or a body that ends with the connection.
async fn read_response<S: AsyncRead + Unpin>(stream: &mut S) -> Result<(u16, Vec<u8>), BrokerError> {
    let mut buffer = Vec::new();
    let head_end = loop {
        if let Some(position) = buffer.windows(4).position(|window| window == b"\r\n\r\n") {
            break position + 4;
        }
        if read_more(stream, &mut buffer).await? == 0 {
            return Err(BrokerError::Protocol("the broker closed the connection before its answer".into()));
        }
    };
    let head = String::from_utf8_lossy(&buffer[..head_end]).into_owned();
    let mut lines = head.split("\r\n");
    let status = lines
        .next()
        .and_then(|line| line.split_whitespace().nth(1))
        .and_then(|code| code.parse::<u16>().ok())
        .ok_or_else(|| BrokerError::Protocol("the answer has no HTTP status line".into()))?;
    let mut content_length = None;
    let mut chunked = false;
    for line in lines {
        let Some((name, value)) = line.split_once(':') else { continue };
        let (name, value) = (name.trim(), value.trim());
        if name.eq_ignore_ascii_case("content-length") {
            content_length = value.parse::<usize>().ok();
        } else if name.eq_ignore_ascii_case("transfer-encoding") {
            chunked = value.eq_ignore_ascii_case("chunked");
        }
    }
    let mut body = buffer.split_off(head_end);
    if chunked {
        return Ok((status, dechunk(stream, body).await?));
    }
    match content_length {
        Some(length) => {
            while body.len() < length {
                if read_more(stream, &mut body).await? == 0 {
                    return Err(BrokerError::Protocol("the answer ended early".into()));
                }
            }
            body.truncate(length);
        }
        // The body ends with the connection. Brokers behind some TLS front
        // ends close without a TLS close_notify, which counts as the end here.
        None => loop {
            match read_more(stream, &mut body).await {
                Ok(0) => break,
                Ok(_) => {}
                Err(BrokerError::Io(error)) if error.kind() == std::io::ErrorKind::UnexpectedEof => break,
                Err(error) => return Err(error),
            }
        },
    }
    Ok((status, body))
}

/// Decodes a chunked body. `data` holds the bytes read after the head.
async fn dechunk<S: AsyncRead + Unpin>(stream: &mut S, mut data: Vec<u8>) -> Result<Vec<u8>, BrokerError> {
    let mut body = Vec::new();
    loop {
        let line_end = loop {
            if let Some(position) = data.windows(2).position(|window| window == b"\r\n") {
                break position;
            }
            if read_more(stream, &mut data).await? == 0 {
                return Err(BrokerError::Protocol("a chunked answer ended early".into()));
            }
        };
        let size_text = String::from_utf8_lossy(&data[..line_end]);
        let size_text = size_text.split(';').next().unwrap_or_default().trim();
        let size = usize::from_str_radix(size_text, 16)
            .map_err(|_| BrokerError::Protocol(format!("invalid chunk size {size_text}")))?;
        if size == 0 {
            return Ok(body);
        }
        let chunk_end = line_end + 2 + size;
        while data.len() < chunk_end + 2 {
            if read_more(stream, &mut data).await? == 0 {
                return Err(BrokerError::Protocol("a chunked answer ended early".into()));
            }
        }
        body.extend_from_slice(&data[line_end + 2..chunk_end]);
        data.drain(..chunk_end + 2);
    }
}

async fn read_more<S: AsyncRead + Unpin>(stream: &mut S, buffer: &mut Vec<u8>) -> Result<usize, BrokerError> {
    if buffer.len() > MAX_RESPONSE {
        return Err(BrokerError::Protocol("the answer is too large".into()));
    }
    let mut chunk = [0u8; 8192];
    let read = stream.read(&mut chunk).await?;
    buffer.extend_from_slice(&chunk[..read]);
    Ok(read)
}

#[cfg(test)]
mod tests {
    use super::read_response;

    #[tokio::test]
    async fn reads_answers_with_length_chunks_or_until_the_end() {
        let mut sized: &[u8] = b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n{}{}extra";
        assert_eq!(read_response(&mut sized).await.unwrap(), (200, b"{}{}".to_vec()));

        let mut chunked: &[u8] =
            b"HTTP/1.1 400 Bad Request\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2;x=y\r\nde\r\n0\r\n\r\n";
        assert_eq!(read_response(&mut chunked).await.unwrap(), (400, b"abcde".to_vec()));

        let mut open_ended: &[u8] = b"HTTP/1.0 200 OK\r\n\r\nbody";
        assert_eq!(read_response(&mut open_ended).await.unwrap(), (200, b"body".to_vec()));

        let mut cut: &[u8] = b"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort";
        assert!(read_response(&mut cut).await.is_err());
    }
}
