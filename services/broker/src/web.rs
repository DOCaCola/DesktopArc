// SPDX-License-Identifier: MPL-2.0

//! The account's web pages: sign-in, registration, device approval, the
//! device list, and enrollment tokens. Form posts must come from the
//! broker's own origin.

use std::collections::{HashMap, VecDeque};
use std::net::{IpAddr, SocketAddr};
use std::sync::Arc;
use std::time::{Duration, Instant};

use arc_broker_proto::DeviceRole;
use axum::Router;
use axum::extract::{ConnectInfo, Form, Query, Request, State};
use axum::http::{HeaderMap, Method, StatusCode, header};
use axum::middleware::{self, Next};
use axum::response::{Html, IntoResponse, Redirect, Response};
use axum::routing::{get, post};
use data_encoding::{BASE64, BASE64URL_NOPAD};
use serde::Deserialize;

use crate::config::{Config, Registration};
use crate::enrollment::normalize_user_code;
use crate::store::{AccountRecord, CodeState, DeviceRecord};
use crate::{App, unix_now};

const COOKIE: &str = "arc_session";
/// Seconds a web sign-in lasts.
const WEB_SESSION_LIFETIME: u64 = 7 * 24 * 60 * 60;
/// Seconds an enrollment token stays valid.
const TOKEN_LIFETIME: u64 = 24 * 60 * 60;
/// Failures that lock sign-in, the window they count in, and the lock time,
/// the same as host sign-in.
const MAX_FAILURES: usize = 5;
const FAILURE_WINDOW: Duration = Duration::from_secs(15 * 60);
const LOCK_TIME: Duration = Duration::from_secs(5 * 60);

#[derive(Clone, Debug, PartialEq, Eq, Hash)]
enum LimitKey {
    Address(IpAddr),
    Email(String),
}

#[derive(Debug, Default)]
struct Record {
    failures: VecDeque<Instant>,
    locked_until: Option<Instant>,
}

/// Rate limiting of web sign-in per address and per email address.
#[derive(Debug, Default)]
pub struct LoginLimiter {
    records: HashMap<LimitKey, Record>,
}

impl LoginLimiter {
    fn keys(address: IpAddr, email: &str) -> [LimitKey; 2] {
        [LimitKey::Address(address), LimitKey::Email(email.to_lowercase())]
    }

    fn locked(&self, address: IpAddr, email: &str, now: Instant) -> bool {
        Self::keys(address, email).iter().filter_map(|key| self.records.get(key)?.locked_until).any(|until| until > now)
    }

    fn failure(&mut self, address: IpAddr, email: &str, now: Instant) {
        for key in Self::keys(address, email) {
            let record = self.records.entry(key).or_default();
            while record.failures.front().is_some_and(|time| now.duration_since(*time) > FAILURE_WINDOW) {
                record.failures.pop_front();
            }
            record.failures.push_back(now);
            if record.failures.len() >= MAX_FAILURES {
                record.failures.clear();
                record.locked_until = Some(now + LOCK_TIME);
            }
        }
    }

    fn success(&mut self, email: &str) {
        self.records.remove(&LimitKey::Email(email.to_lowercase()));
    }

    /// Drops records without recent failures or an active lock.
    pub fn purge(&mut self, now: Instant) {
        self.records.retain(|_, record| {
            let recent = record.failures.back().is_some_and(|time| now.duration_since(*time) <= FAILURE_WINDOW);
            let locked = record.locked_until.is_some_and(|until| until > now);
            recent || locked
        });
    }
}

pub fn routes(app: &Arc<App>) -> Router<Arc<App>> {
    Router::new()
        .route("/", get(account_page))
        .route("/login", get(login_page).post(login))
        .route("/logout", post(logout))
        .route("/register", get(register_page).post(register))
        .route("/device", get(device_page).post(decide))
        .route("/devices/remove", post(remove_device))
        .route("/tokens", post(create_token))
        .route_layer(middleware::from_fn_with_state(app.clone(), same_origin))
}

/// Refuses form posts whose `Origin` is another site's, which covers
/// cross-site request forgery of every form, sign-in included. Browsers send
/// `Origin` with every post, and programs without it carry no cookies of a
/// victim.
async fn same_origin(State(app): State<Arc<App>>, request: Request, next: Next) -> Response {
    let foreign = request.method() == Method::POST
        && request
            .headers()
            .get(header::ORIGIN)
            .is_some_and(|origin| origin.as_bytes() != app.config.origin().as_bytes());
    if foreign {
        let body = "<p>The form was sent from another site. Open this site's address directly and try again.</p>";
        return (StatusCode::FORBIDDEN, page("Request refused", body)).into_response();
    }
    next.run(request).await
}

/// The address a request came from. For a trusted reverse proxy, that is
/// the last address the proxy appended to `X-Forwarded-For`.
fn client_address(config: &Config, peer: IpAddr, headers: &HeaderMap) -> IpAddr {
    if !config.trusted_proxies.contains(&peer) {
        return peer;
    }
    headers
        .get_all("x-forwarded-for")
        .iter()
        .next_back()
        .and_then(|value| value.to_str().ok())
        .and_then(|value| value.rsplit(',').next())
        .and_then(|address| address.trim().parse().ok())
        .unwrap_or(peer)
}

fn escape(text: &str) -> String {
    let mut escaped = String::with_capacity(text.len());
    for c in text.chars() {
        match c {
            '&' => escaped.push_str("&amp;"),
            '<' => escaped.push_str("&lt;"),
            '>' => escaped.push_str("&gt;"),
            '"' => escaped.push_str("&quot;"),
            '\'' => escaped.push_str("&#39;"),
            _ => escaped.push(c),
        }
    }
    escaped
}

fn page(title: &str, body: &str) -> Html<String> {
    Html(format!(
        r#"<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{title} · DesktopArc</title>
<style>
body {{ font: 16px/1.5 -apple-system, "Segoe UI", system-ui, sans-serif; max-width: 46rem; margin: 2rem auto; padding: 0 1rem; color: #1d1d1f; }}
h1 {{ font-size: 1.6rem; }}
label {{ display: block; margin: .75rem 0 .25rem; }}
input[type=text], input[type=email], input[type=password] {{ width: 100%; max-width: 22rem; padding: .4rem; font: inherit; }}
button {{ font: inherit; padding: .35rem .9rem; margin-top: .75rem; }}
table {{ border-collapse: collapse; width: 100%; }}
th, td {{ text-align: left; padding: .35rem .5rem; border-bottom: 1px solid #d2d2d7; }}
td form, td button {{ margin: 0; }}
.code {{ font: 1.8rem ui-monospace, monospace; letter-spacing: .1em; }}
.error {{ color: #b3261e; }}
.muted {{ color: #6e6e73; }}
</style>
</head>
<body>
<h1>{title}</h1>
{body}
</body>
</html>"#,
        title = escape(title),
    ))
}

/// A UTC date and time from Unix seconds.
fn format_time(seconds: u64) -> String {
    let days = (seconds / 86_400) as i64;
    let time = seconds % 86_400;
    // Civil date from days since 1970-01-01, Howard Hinnant's algorithm.
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let day_of_era = z.rem_euclid(146_097);
    let year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36_524 - day_of_era / 146_096) / 365;
    let day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    let month_index = (5 * day_of_year + 2) / 153;
    let day = day_of_year - (153 * month_index + 2) / 5 + 1;
    let month = if month_index < 10 { month_index + 3 } else { month_index - 9 };
    let year = year_of_era + era * 400 + i64::from(month <= 2);
    format!("{year}-{month:02}-{day:02} {:02}:{:02} UTC", time / 3600, time % 3600 / 60)
}

fn fingerprint(key: &str) -> String {
    BASE64
        .decode(key.as_bytes())
        .ok()
        .and_then(|point| arc_identity::decode_public_key(&point).ok())
        .map(|key| arc_identity::Fingerprint::of(&key).display_groups())
        .unwrap_or_default()
}

fn role_name(role: DeviceRole) -> &'static str {
    match role {
        DeviceRole::Host => "Host",
        DeviceRole::Client => "Client",
    }
}

fn session_token(headers: &HeaderMap) -> Option<String> {
    headers
        .get_all(header::COOKIE)
        .iter()
        .filter_map(|value| value.to_str().ok())
        .flat_map(|value| value.split(';'))
        .find_map(|pair| pair.trim().strip_prefix(&format!("{COOKIE}=")).map(str::to_string))
}

/// Keeps redirects after sign-in on this site.
fn local_path(next: Option<&str>) -> &str {
    next.filter(|path| path.starts_with('/') && !path.starts_with("//")).unwrap_or("/")
}

enum WebError {
    SignIn(String),
    Internal(anyhow::Error),
}

impl<E: Into<anyhow::Error>> From<E> for WebError {
    fn from(error: E) -> WebError {
        WebError::Internal(error.into())
    }
}

impl IntoResponse for WebError {
    fn into_response(self) -> Response {
        match self {
            WebError::SignIn(next) => Redirect::to(&format!("/login?next={}", url_component(&next))).into_response(),
            WebError::Internal(error) => {
                tracing::error!("a web request failed: {error:#}");
                (StatusCode::INTERNAL_SERVER_ERROR, page("Something went wrong", "<p>Please try again.</p>"))
                    .into_response()
            }
        }
    }
}

fn url_component(text: &str) -> String {
    text.bytes()
        .map(|byte| match byte {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_' | b'.' | b'~' | b'/' => (byte as char).to_string(),
            _ => format!("%{byte:02X}"),
        })
        .collect()
}

/// The signed-in account, or a redirect to the sign-in page that comes back to `here`.
fn signed_in(app: &App, headers: &HeaderMap, here: &str) -> Result<AccountRecord, WebError> {
    let store = app.hub.store();
    let token = session_token(headers).ok_or_else(|| WebError::SignIn(here.to_string()))?;
    let account_id = store.web_session(&token, unix_now())?.ok_or_else(|| WebError::SignIn(here.to_string()))?;
    Ok(store.account(account_id)?)
}

fn session_cookie(app: &App, token: &str, max_age: u64) -> String {
    let secure = if app.config.origin().starts_with("https://") { "; Secure" } else { "" };
    format!("{COOKIE}={token}; Path=/; HttpOnly; SameSite=Lax; Max-Age={max_age}{secure}")
}

fn device_row(app: &App, device: &DeviceRecord) -> String {
    let status = if app.hub.is_online(&device.device_id) {
        "Online".to_string()
    } else {
        device.last_seen.map_or("Never connected".to_string(), |time| format!("Last seen {}", format_time(time)))
    };
    format!(
        r#"<tr><td>{name}</td><td>{role}</td><td>{platform}</td><td class="muted">{fingerprint}</td><td>{status}</td>
<td><form method="post" action="/devices/remove"><input type="hidden" name="device_id" value="{id}"><button>Remove</button></form></td></tr>"#,
        name = escape(&device.name),
        role = role_name(device.role),
        platform = escape(&device.platform),
        fingerprint = escape(&fingerprint(&device.key)),
        id = escape(&device.device_id),
    )
}

async fn account_page(State(app): State<Arc<App>>, headers: HeaderMap) -> Result<Html<String>, WebError> {
    let account = signed_in(&app, &headers, "/")?;
    let devices = app.hub.store().devices(account.id)?;
    let rows: String = devices.iter().map(|device| device_row(&app, device)).collect();
    let table = if devices.is_empty() {
        "<p class=\"muted\">No devices yet. Sign in on a Mac or enroll a host to add one.</p>".to_string()
    } else {
        format!(
            "<table><tr><th>Name</th><th>Role</th><th>Platform</th><th>Key fingerprint</th><th>Status</th><th></th></tr>{rows}</table>"
        )
    };
    let body = format!(
        r#"<p>{name} · {email}</p>
<h2>Devices</h2>
{table}
<h2>Enroll a host without signing in</h2>
<p>An enrollment token lets a silent installation add one host to this account within 24 hours.</p>
<form method="post" action="/tokens"><button>Create enrollment token</button></form>
<form method="post" action="/logout"><button>Sign out</button></form>"#,
        name = escape(&account.display_name),
        email = escape(&account.email),
    );
    Ok(page("Your account", &body))
}

#[derive(Deserialize)]
struct NextQuery {
    next: Option<String>,
}

fn login_form(next: &str, message: &str, registration: Registration) -> Html<String> {
    let register = match registration {
        Registration::Open => "<p><a href=\"/register\">Create an account</a></p>",
        Registration::Closed => "",
    };
    page(
        "Sign in",
        &format!(
            r#"{message}<form method="post" action="/login">
<input type="hidden" name="next" value="{next}">
<label for="email">Email address</label><input type="email" id="email" name="email" autocomplete="username" required autofocus>
<label for="password">Password</label><input type="password" id="password" name="password" autocomplete="current-password" required>
<button>Sign in</button>
</form>{register}"#,
            next = escape(next),
        ),
    )
}

async fn login_page(State(app): State<Arc<App>>, Query(query): Query<NextQuery>) -> Html<String> {
    login_form(local_path(query.next.as_deref()), "", app.config.registration)
}

#[derive(Deserialize)]
struct LoginForm {
    email: String,
    password: String,
    next: Option<String>,
}

async fn login(
    State(app): State<Arc<App>>,
    ConnectInfo(peer): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    Form(form): Form<LoginForm>,
) -> Result<Response, WebError> {
    let next = local_path(form.next.as_deref()).to_string();
    let address = client_address(&app.config, peer.ip(), &headers);
    let locked = app.logins.lock().expect("the login limiter panicked").locked(address, &form.email, Instant::now());
    if locked {
        let message = "<p class=\"error\">Too many failed attempts. Try again in a few minutes.</p>";
        return Ok((StatusCode::TOO_MANY_REQUESTS, login_form(&next, message, app.config.registration)).into_response());
    }
    let checked = {
        let app = app.clone();
        let (email, password) = (form.email.clone(), form.password);
        tokio::task::spawn_blocking(move || app.hub.store().check_password(&email, &password)).await??
    };
    let mut logins = app.logins.lock().expect("the login limiter panicked");
    let Some(account) = checked else {
        logins.failure(address, &form.email, Instant::now());
        let message = "<p class=\"error\">The email address or the password is wrong.</p>";
        return Ok((StatusCode::UNAUTHORIZED, login_form(&next, message, app.config.registration)).into_response());
    };
    logins.success(&form.email);
    drop(logins);
    let token = BASE64URL_NOPAD.encode(&rand::random::<[u8; 32]>());
    app.hub.store().add_web_session(&token, account.id, unix_now() + WEB_SESSION_LIFETIME)?;
    Ok(([(header::SET_COOKIE, session_cookie(&app, &token, WEB_SESSION_LIFETIME))], Redirect::to(&next))
        .into_response())
}

async fn logout(State(app): State<Arc<App>>, headers: HeaderMap) -> Result<Response, WebError> {
    if let Some(token) = session_token(&headers) {
        app.hub.store().remove_web_session(&token)?;
    }
    Ok(([(header::SET_COOKIE, session_cookie(&app, "", 0))], Redirect::to("/login")).into_response())
}

fn register_form(message: &str) -> Html<String> {
    page(
        "Create an account",
        &format!(
            r#"{message}<form method="post" action="/register">
<label for="name">Your name</label><input type="text" id="name" name="display_name" autocomplete="name" required autofocus>
<label for="email">Email address</label><input type="email" id="email" name="email" autocomplete="username" required>
<label for="password">Password</label><input type="password" id="password" name="password" autocomplete="new-password" minlength="10" required>
<button>Create account</button>
</form>"#
        ),
    )
}

async fn register_page(State(app): State<Arc<App>>) -> Response {
    match app.config.registration {
        Registration::Open => register_form("").into_response(),
        Registration::Closed => StatusCode::NOT_FOUND.into_response(),
    }
}

#[derive(Deserialize)]
struct RegisterForm {
    display_name: String,
    email: String,
    password: String,
}

async fn register(State(app): State<Arc<App>>, Form(form): Form<RegisterForm>) -> Result<Response, WebError> {
    if app.config.registration == Registration::Closed {
        return Ok(StatusCode::NOT_FOUND.into_response());
    }
    if form.password.chars().count() < 10 || form.display_name.trim().is_empty() || !form.email.contains('@') {
        let message =
            "<p class=\"error\">Enter your name, your email address, and a password of at least 10 characters.</p>";
        return Ok((StatusCode::BAD_REQUEST, register_form(message)).into_response());
    }
    let added = {
        let app = app.clone();
        tokio::task::spawn_blocking(move || {
            app.hub.store().add_account(form.email.trim(), form.display_name.trim(), &form.password, unix_now())
        })
        .await??
    };
    match added {
        Some(account) => {
            tracing::info!(account = account.email, "account registered");
            Ok(Redirect::to("/login").into_response())
        }
        None => {
            let message = "<p class=\"error\">An account with this email address exists.</p>";
            Ok((StatusCode::CONFLICT, register_form(message)).into_response())
        }
    }
}

#[derive(Deserialize)]
struct CodeQuery {
    code: Option<String>,
}

async fn device_page(
    State(app): State<Arc<App>>,
    headers: HeaderMap,
    Query(query): Query<CodeQuery>,
) -> Result<Html<String>, WebError> {
    let here = match &query.code {
        Some(code) => format!("/device?code={}", url_component(code)),
        None => "/device".to_string(),
    };
    signed_in(&app, &headers, &here)?;
    let enter_code = |message: &str| {
        page(
            "Add a device",
            &format!(
                r#"{message}<form method="get" action="/device">
<label for="code">Enter the code that the device shows</label>
<input type="text" id="code" name="code" autocomplete="off" autocapitalize="characters" required autofocus>
<button>Continue</button>
</form>"#
            ),
        )
    };
    let Some(typed) = query.code else { return Ok(enter_code("")) };
    let user_code = normalize_user_code(&typed);
    let code = app.hub.store().device_code_for_user_code(&user_code)?;
    let Some(code) = code.filter(|code| code.state == CodeState::Pending && code.expires > unix_now()) else {
        return Ok(enter_code(
            "<p class=\"error\">No device waits with this code. Check the code or start again on the device.</p>",
        ));
    };
    let body = format!(
        r#"<p>Check that the device shows this code and that you started the sign-in there.</p>
<p class="code">{user_code}</p>
<table>
<tr><th>Name</th><td>{name}</td></tr>
<tr><th>Role</th><td>{role}</td></tr>
<tr><th>Platform</th><td>{platform}</td></tr>
<tr><th>Key fingerprint</th><td>{fingerprint}</td></tr>
</table>
<form method="post" action="/device">
<input type="hidden" name="code" value="{user_code}">
<button name="decision" value="approve">Add to my account</button>
<button name="decision" value="decline">Decline</button>
</form>"#,
        user_code = escape(&user_code),
        name = escape(&code.device.name),
        role = role_name(code.device.role),
        platform = escape(&code.device.platform),
        fingerprint = escape(&fingerprint(&code.device.key)),
    );
    Ok(page("Add a device", &body))
}

#[derive(Deserialize)]
struct DecisionForm {
    code: String,
    decision: String,
}

async fn decide(
    State(app): State<Arc<App>>,
    headers: HeaderMap,
    Form(form): Form<DecisionForm>,
) -> Result<Html<String>, WebError> {
    let account = signed_in(&app, &headers, "/device")?;
    let approved = form.decision == "approve";
    let decided = app.hub.store().decide(&normalize_user_code(&form.code), account.id, approved)?;
    let (title, message) = match (decided, approved) {
        (true, true) => ("Device added", "The device finishes signing in by itself in a few seconds."),
        (true, false) => ("Device declined", "The device was not added to your account."),
        (false, _) => ("Code expired", "No device waits with this code anymore. Start again on the device."),
    };
    Ok(page(title, &format!("<p>{message}</p><p><a href=\"/\">Your account</a></p>")))
}

#[derive(Deserialize)]
struct RemoveForm {
    device_id: String,
}

async fn remove_device(
    State(app): State<Arc<App>>,
    headers: HeaderMap,
    Form(form): Form<RemoveForm>,
) -> Result<Response, WebError> {
    let account = signed_in(&app, &headers, "/")?;
    let owned = app.hub.store().device(&form.device_id)?.is_some_and(|device| device.account_id == account.id);
    if owned {
        app.hub.remove_device(&form.device_id)?;
    }
    Ok(Redirect::to("/").into_response())
}

async fn create_token(State(app): State<Arc<App>>, headers: HeaderMap) -> Result<Html<String>, WebError> {
    let account = signed_in(&app, &headers, "/")?;
    let token = BASE64URL_NOPAD.encode(&rand::random::<[u8; 32]>());
    let expires = unix_now() + TOKEN_LIFETIME;
    app.hub.store().add_enrollment_token(&token, account.id, expires)?;
    tracing::info!(account = account.email, "enrollment token created");
    let body = format!(
        r#"<p>Pass this token to a silent host installation as <code>/ENROLL={token}</code>. It adds one host to your account until {expires}. This page shows it only once.</p>
<p class="code" style="font-size:1rem; word-break: break-all;">{token}</p>
<p><a href="/">Your account</a></p>"#,
        expires = format_time(expires),
    );
    Ok(page("Enrollment token", &body))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn times_format_as_utc() {
        assert_eq!(format_time(0), "1970-01-01 00:00 UTC");
        assert_eq!(format_time(1_798_000_000), "2026-12-23 04:26 UTC");
    }

    #[test]
    fn redirects_stay_local() {
        assert_eq!(local_path(Some("/device?code=AB")), "/device?code=AB");
        assert_eq!(local_path(Some("//example.com")), "/");
        assert_eq!(local_path(Some("https://example.com")), "/");
    }
}
