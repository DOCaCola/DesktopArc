// SPDX-License-Identifier: MPL-2.0

//! Enrollment, presence, sessions, signal forwarding, and resuming against a
//! broker on the loopback interface.

use std::net::SocketAddr;
use std::sync::Arc;

use arc_broker::App;
use arc_broker::config::Config;
use arc_broker_proto::enroll::{
    AUTHORIZE_PATH, AuthorizeRequest, AuthorizeResponse, DeviceDescription, ENROLL_PATH, EnrollRequest, Enrolled,
    ErrorCode, ErrorResponse, TOKEN_PATH, TokenRequest,
};
use arc_broker_proto::{CONNECT_PATH, ConnectFailure, ConnectionMode, DeviceRole, FromBroker, ToBroker};
use arc_identity::{DeviceKey, SoftwareKey};
use axum::body::Body;
use axum::http::{Request, StatusCode};
use data_encoding::BASE64;
use futures_util::{SinkExt, StreamExt};
use serde_json::json;
use tokio::net::TcpStream;
use tokio_tungstenite::tungstenite::Message;
use tokio_tungstenite::{MaybeTlsStream, WebSocketStream};
use tower::ServiceExt;

type Socket = WebSocketStream<MaybeTlsStream<TcpStream>>;

struct Broker {
    app: Arc<App>,
    address: SocketAddr,
    origin: String,
    _directory: tempfile::TempDir,
}

async fn start() -> Broker {
    let directory = tempfile::tempdir().unwrap();
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let address = listener.local_addr().unwrap();
    let origin = format!("http://{address}");
    let config = Config::parse(&format!(
        r#"
listen = "{address}"
public_url = "{origin}/"
database = '{database}'

[relays]
urls = ["turn:turn.example.com:3478?transport=udp"]
secret = "secret"
"#,
        database = directory.path().join("broker.sqlite").display(),
    ))
    .unwrap();
    let app = App::open(config).unwrap();
    let service = arc_broker::router(app.clone()).into_make_service_with_connect_info::<SocketAddr>();
    tokio::spawn(async move { axum::serve(listener, service).await.unwrap() });
    Broker { app, address, origin, _directory: directory }
}

impl Broker {
    async fn post<T: serde::Serialize>(&self, path: &str, body: &T) -> (StatusCode, serde_json::Value) {
        let request = Request::post(path)
            .header("content-type", "application/json")
            .body(Body::from(serde_json::to_vec(body).unwrap()))
            .unwrap();
        let response = arc_broker::router(self.app.clone()).oneshot(request).await.unwrap();
        let status = response.status();
        let bytes = axum::body::to_bytes(response.into_body(), 1 << 20).await.unwrap();
        (status, serde_json::from_slice(&bytes).unwrap())
    }

    /// Opens a broker connection and answers the challenge.
    async fn connect(&self, key: &SoftwareKey, name: &str) -> (Socket, FromBroker) {
        let (mut socket, _) =
            tokio_tungstenite::connect_async(format!("ws://{}{CONNECT_PATH}", self.address)).await.unwrap();
        let FromBroker::Challenge { nonce } = receive(&mut socket).await else { panic!("no challenge") };
        let signature =
            arc_identity::sign_broker_challenge(key, &self.origin, &BASE64.decode(nonce.as_bytes()).unwrap()).unwrap();
        let authenticate = ToBroker::Authenticate {
            key: public_key(key),
            name: name.into(),
            platform: "test".into(),
            protocol_major: 1,
            signature: BASE64.encode(&signature),
        };
        send(&mut socket, &authenticate).await;
        let answer = receive(&mut socket).await;
        (socket, answer)
    }
}

fn public_key(key: &SoftwareKey) -> String {
    BASE64.encode(&arc_identity::encode_public_key(key.verifying_key()))
}

fn description(key: &SoftwareKey, role: DeviceRole, name: &str) -> DeviceDescription {
    DeviceDescription { key: public_key(key), role, name: name.into(), platform: "test".into() }
}

async fn send(socket: &mut Socket, message: &ToBroker) {
    socket.send(Message::text(serde_json::to_string(message).unwrap())).await.unwrap();
}

async fn receive(socket: &mut Socket) -> FromBroker {
    loop {
        let frame = tokio::time::timeout(std::time::Duration::from_secs(5), socket.next())
            .await
            .expect("the broker answers")
            .unwrap()
            .unwrap();
        if let Message::Text(text) = frame {
            return serde_json::from_str(&text).unwrap();
        }
    }
}

fn error_code(body: serde_json::Value) -> ErrorCode {
    serde_json::from_value::<ErrorResponse>(body).unwrap().error
}

#[tokio::test]
async fn devices_enroll_and_meet_through_the_broker() {
    let broker = start().await;
    let store = broker.app.hub.store();
    let account = store.add_account("ann@example.com", "Ann", "correct horse battery", 0).unwrap().unwrap();

    // The host enrolls with a device code that Ann approves.
    let host_key = SoftwareKey::generate();
    let request = AuthorizeRequest { device: description(&host_key, DeviceRole::Host, "Studio PC") };
    let (status, body) = broker.post(AUTHORIZE_PATH, &request).await;
    assert_eq!(status, StatusCode::OK);
    let authorization: AuthorizeResponse = serde_json::from_value(body).unwrap();
    assert!(authorization.verification_uri_complete.ends_with(&authorization.user_code));
    let poll = |key: &SoftwareKey| TokenRequest {
        device_code: authorization.device_code.clone(),
        signature: BASE64
            .encode(&arc_identity::sign_enrollment(key, &broker.origin, &authorization.device_code).unwrap()),
    };
    let (status, body) = broker.post(TOKEN_PATH, &poll(&host_key)).await;
    assert_eq!((status, error_code(body)), (StatusCode::BAD_REQUEST, ErrorCode::AuthorizationPending));
    assert!(store.decide(&authorization.user_code, account.id, true).unwrap());
    let (_, body) = broker.post(TOKEN_PATH, &poll(&host_key)).await;
    assert_eq!(error_code(body), ErrorCode::SlowDown);
    // Another key cannot take over the code.
    let (_, body) = broker.post(TOKEN_PATH, &poll(&SoftwareKey::generate())).await;
    assert_eq!(error_code(body), ErrorCode::InvalidRequest);
    store.record_poll(&authorization.device_code, 0, 5).unwrap();
    let (status, body) = broker.post(TOKEN_PATH, &poll(&host_key)).await;
    assert_eq!(status, StatusCode::OK);
    let host: Enrolled = serde_json::from_value(body).unwrap();
    assert_eq!(host.account.display_name, "Ann");

    // The client enrolls with a token from the web page.
    let client_key = SoftwareKey::generate();
    store.add_enrollment_token("token", account.id, u64::MAX >> 1).unwrap();
    let enroll = |token: &str| EnrollRequest {
        token: token.into(),
        device: description(&client_key, DeviceRole::Client, "Laptop"),
        signature: BASE64.encode(&arc_identity::sign_enrollment(&client_key, &broker.origin, token).unwrap()),
    };
    let (status, body) = broker.post(ENROLL_PATH, &enroll("token")).await;
    assert_eq!(status, StatusCode::OK);
    let client: Enrolled = serde_json::from_value(body).unwrap();
    let (_, body) = broker.post(ENROLL_PATH, &enroll("token")).await;
    assert_eq!(error_code(body), ErrorCode::InvalidToken);

    // Unknown keys are refused.
    let (_, answer) = broker.connect(&SoftwareKey::generate(), "Stranger").await;
    assert!(matches!(answer, FromBroker::UnknownDevice));

    // The host connects and reports one person.
    let (mut host_socket, welcome) = broker.connect(&host_key, "Studio PC").await;
    let FromBroker::Welcome { device_id, relays, .. } = welcome else { panic!("no welcome: {welcome:?}") };
    assert_eq!(device_id, host.device_id);
    assert!(relays.username.ends_with(&format!(":{}", host.device_id)));
    send(&mut host_socket, &ToBroker::Presence { users: vec!["Ann".into()], user_count: 1 }).await;

    // The client sees the host and its person.
    let (mut client_socket, welcome) = broker.connect(&client_key, "Laptop").await;
    assert!(matches!(welcome, FromBroker::Welcome { .. }));
    let FromBroker::Hosts { hosts } = receive(&mut client_socket).await else { panic!("no hosts") };
    assert_eq!(hosts.len(), 1);
    assert!(hosts[0].online);
    assert_eq!(hosts[0].key, public_key(&host_key));
    assert_eq!((hosts[0].users.clone(), hosts[0].user_count), (vec!["Ann".to_string()], 1));

    // A session starts and signals pass both ways.
    send(
        &mut client_socket,
        &ToBroker::Connect { request_id: 1, host: "nobody".into(), mode: ConnectionMode::Automatic },
    )
    .await;
    let failed = receive(&mut client_socket).await;
    assert!(matches!(failed, FromBroker::ConnectFailed { request_id: 1, reason: ConnectFailure::UnknownHost, .. }));
    send(
        &mut client_socket,
        &ToBroker::Connect { request_id: 2, host: host.device_id.clone(), mode: ConnectionMode::RelayOnly },
    )
    .await;
    let FromBroker::Incoming { session_id, client: asking, mode, .. } = receive(&mut host_socket).await else {
        panic!("no incoming")
    };
    assert_eq!((asking.device_id.as_str(), asking.account_name.as_str()), (client.device_id.as_str(), "Ann"));
    assert_eq!(asking.key, public_key(&client_key));
    assert_eq!(mode, ConnectionMode::RelayOnly);
    let FromBroker::Session { request_id: 2, session_id: client_session, .. } = receive(&mut client_socket).await
    else {
        panic!("no session")
    };
    assert_eq!(client_session, session_id);
    let hello = json!({"type": "hello", "device_key": "k", "device_name": "Laptop", "protocol_major": 1});
    send(&mut client_socket, &ToBroker::Signal { session_id: session_id.clone(), signal: hello.clone() }).await;
    let FromBroker::Signal { signal, .. } = receive(&mut host_socket).await else { panic!("no signal") };
    assert_eq!(signal, hello);

    // The host's connection drops, the broker holds the client's signal, and
    // the host gets it after resuming.
    host_socket.close(None).await.unwrap();
    let FromBroker::HostChanged { host: offline } = receive(&mut client_socket).await else { panic!("no change") };
    assert!(!offline.online && offline.last_seen.is_some() && offline.users.is_empty());
    let candidate = json!({"type": "candidate", "candidate": null});
    send(&mut client_socket, &ToBroker::Signal { session_id: session_id.clone(), signal: candidate.clone() }).await;
    let (mut host_socket, _) = broker.connect(&host_key, "Studio PC").await;
    let FromBroker::HostChanged { host: online } = receive(&mut client_socket).await else { panic!("no change") };
    assert!(online.online);
    send(&mut host_socket, &ToBroker::Resume { session_ids: vec![session_id.clone(), "gone".into()] }).await;
    let FromBroker::Signal { signal, .. } = receive(&mut host_socket).await else { panic!("no held signal") };
    assert_eq!(signal, candidate);
    let FromBroker::SessionEnded { session_id: gone } = receive(&mut host_socket).await else { panic!("no end") };
    assert_eq!(gone, "gone");

    // A bye ends the session.
    let bye = json!({"type": "bye", "reason": "ended", "message": ""});
    send(&mut host_socket, &ToBroker::Signal { session_id: session_id.clone(), signal: bye.clone() }).await;
    let FromBroker::Signal { signal, .. } = receive(&mut client_socket).await else { panic!("no bye") };
    assert_eq!(signal, bye);
    send(&mut client_socket, &ToBroker::Signal { session_id: session_id.clone(), signal: candidate }).await;
    assert!(matches!(receive(&mut client_socket).await, FromBroker::SessionEnded { .. }));

    // Removing the host closes its connection and tells the client.
    broker.app.hub.remove_device(&host.device_id).unwrap();
    assert!(matches!(receive(&mut client_socket).await, FromBroker::HostRemoved { .. }));
}

#[tokio::test]
async fn connect_requests_are_rate_limited() {
    let broker = start().await;
    let store = broker.app.hub.store();
    let account = store.add_account("bob@example.com", "Bob", "correct horse battery", 0).unwrap().unwrap();
    let client_key = SoftwareKey::generate();
    store.add_enrollment_token("token", account.id, u64::MAX >> 1).unwrap();
    let request = EnrollRequest {
        token: "token".into(),
        device: description(&client_key, DeviceRole::Client, "Laptop"),
        signature: BASE64.encode(&arc_identity::sign_enrollment(&client_key, &broker.origin, "token").unwrap()),
    };
    broker.post(ENROLL_PATH, &request).await;
    let (mut socket, _) = broker.connect(&client_key, "Laptop").await;
    receive(&mut socket).await;
    for request_id in 0..11 {
        send(&mut socket, &ToBroker::Connect { request_id, host: "nobody".into(), mode: ConnectionMode::Automatic })
            .await;
        let FromBroker::ConnectFailed { reason, retry_after, .. } = receive(&mut socket).await else {
            panic!("no answer")
        };
        match request_id {
            10 => assert_eq!((reason, retry_after.is_some()), (ConnectFailure::RateLimited, true)),
            _ => assert_eq!(reason, ConnectFailure::UnknownHost),
        }
    }

    // Leaving removes the device from the account.
    send(&mut socket, &ToBroker::Leave).await;
    let closed = tokio::time::timeout(std::time::Duration::from_secs(5), socket.next()).await.unwrap();
    assert!(matches!(closed, Some(Ok(Message::Close(_))) | None));
    assert!(store.devices(account.id).unwrap().is_empty());
}
