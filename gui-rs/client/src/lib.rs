//! Client for the lmux daemon.
//!
//! The daemon speaks JSON over a Unix socket, one request per connection:
//! the client writes `{"cmd": "...", "args": {...}}\n` and reads one JSON
//! reply, `{"ok": true, "result": ...}` or `{"ok": false, "error": {...}}`.
//! Two requests are special:
//!
//! * `events` keeps the connection open and streams one JSON event per line
//!   ([`Client::events`]).
//! * `pane.attach` answers with JSON and passes the pane's view pty master
//!   as `SCM_RIGHTS` ancillary data ([`Client::attach_pane`]).
//!
//! The socket must be owned by the current user; the daemon checks the
//! peer's uid too (`SO_PEERCRED`).

use serde::de::DeserializeOwned;
use serde::Deserialize;
use serde_json::{json, Map, Value};
use std::collections::HashMap;
use std::fmt;
use std::io::{self, BufRead, BufReader, Read, Write};
use std::os::fd::{FromRawFd, OwnedFd};
use std::os::unix::fs::{FileTypeExt, MetadataExt};
use std::os::unix::io::AsRawFd;
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::time::Duration;

mod stream;
mod types;
pub use types::*;

/// Anything that can go wrong talking to the daemon.
#[derive(Debug)]
pub enum Error {
    /// The socket could not be reached or read.
    Io(io::Error),
    /// The socket exists but is not ours (or not a socket).
    Untrusted(String),
    /// The reply was not the JSON we expect.
    Protocol(String),
    /// The daemon answered `ok: false`.
    Daemon { code: String, message: String },
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Error::Io(e) => write!(f, "cannot reach the lmux daemon: {e}"),
            Error::Untrusted(m) => write!(f, "refusing the lmux socket: {m}"),
            Error::Protocol(m) => write!(f, "unexpected reply from the lmux daemon: {m}"),
            Error::Daemon { code, message } => write!(f, "{message} ({code})"),
        }
    }
}

impl std::error::Error for Error {}

impl From<io::Error> for Error {
    fn from(e: io::Error) -> Self {
        Error::Io(e)
    }
}

pub type Result<T> = std::result::Result<T, Error>;

/// `$LMUX_SOCKET_PATH`, else `$XDG_RUNTIME_DIR/lmux.sock`, else
/// `/run/user/<uid>/lmux.sock` (as the CLI and the GTK3 GUI do).
pub fn default_socket_path() -> PathBuf {
    if let Some(p) = std::env::var_os("LMUX_SOCKET_PATH").filter(|p| !p.is_empty()) {
        return PathBuf::from(p);
    }
    let runtime = std::env::var_os("XDG_RUNTIME_DIR")
        .filter(|p| !p.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(format!("/run/user/{}", unsafe { libc::getuid() })));
    runtime.join("lmux.sock")
}

/// A handle on the daemon's socket. Cheap to clone; every call opens its
/// own connection, so a `Client` can be used from any thread.
#[derive(Clone, Debug)]
pub struct Client {
    path: PathBuf,
    timeout: Duration,
    /// Attach panes over the connection instead of by fd passing: needed
    /// when the socket is forwarded (SSH), where an fd cannot travel.
    stream_attach: bool,
}

impl Default for Client {
    fn default() -> Self {
        Client::new(default_socket_path())
    }
}

impl Client {
    pub fn new(path: impl Into<PathBuf>) -> Self {
        Client { path: path.into(), timeout: Duration::from_secs(10), stream_attach: false }
    }

    /// Attach panes as a byte stream (`pane.attach` mode "stream") rather
    /// than by fd passing. `attach_pane` still returns a pty master.
    pub fn stream_attach(mut self, on: bool) -> Self {
        self.stream_attach = on;
        self
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    /// Per-request read/write timeout (not used by the event stream).
    pub fn with_timeout(mut self, timeout: Duration) -> Self {
        self.timeout = timeout;
        self
    }

    /// The socket must be a socket and owned by us: another user's socket
    /// at a predictable path could otherwise answer as the daemon.
    fn verify_socket(&self) -> Result<()> {
        let md = std::fs::metadata(&self.path)?;
        if !md.file_type().is_socket() {
            return Err(Error::Untrusted(format!("{} is not a socket", self.path.display())));
        }
        let uid = unsafe { libc::getuid() };
        if md.uid() != uid {
            return Err(Error::Untrusted(format!(
                "{} is owned by uid {}, not {}",
                self.path.display(),
                md.uid(),
                uid
            )));
        }
        Ok(())
    }

    fn connect(&self) -> Result<UnixStream> {
        self.verify_socket()?;
        let s = UnixStream::connect(&self.path)?;
        s.set_read_timeout(Some(self.timeout))?;
        s.set_write_timeout(Some(self.timeout))?;
        Ok(s)
    }

    /// True when the daemon accepts connections.
    pub fn is_alive(&self) -> bool {
        self.connect().is_ok()
    }

    /// Send one command and return its `result` (or the daemon's error).
    /// Values in `args` are sent as given; the daemon reads ids as strings,
    /// which [`args!`] takes care of.
    pub fn request(&self, cmd: &str, args: Value) -> Result<Value> {
        let mut s = self.connect()?;
        write_request(&mut s, cmd, args)?;
        let mut line = String::new();
        BufReader::new(s).read_line(&mut line)?;
        parse_reply(&line)
    }

    /// [`Client::request`], with the result deserialized into `T`.
    pub fn call<T: DeserializeOwned>(&self, cmd: &str, args: Value) -> Result<T> {
        let v = self.request(cmd, args)?;
        serde_json::from_value(v).map_err(|e| Error::Protocol(format!("{cmd}: {e}")))
    }

    // ── typed commands ────────────────────────────────────────────

    pub fn workspaces(&self) -> Result<Vec<Workspace>> {
        #[derive(Deserialize)]
        struct R {
            workspaces: Vec<Workspace>,
        }
        Ok(self.call::<R>("workspace.list", json!({}))?.workspaces)
    }

    pub fn panes(&self, workspace_id: u32) -> Result<Vec<Pane>> {
        #[derive(Deserialize)]
        struct R {
            panes: Vec<Pane>,
        }
        Ok(self.call::<R>("pane.list", args! {"workspace_id" => workspace_id})?.panes)
    }

    pub fn tasks(&self) -> Result<Vec<Task>> {
        #[derive(Deserialize)]
        struct R {
            tasks: Vec<Task>,
        }
        Ok(self.call::<R>("task.list", json!({}))?.tasks)
    }

    pub fn agent_states(&self) -> Result<AgentStates> {
        self.call("agent.states", json!({}))
    }

    /// A workspace's tabs.
    pub fn surfaces(&self, workspace_id: u32) -> Result<Vec<Surface>> {
        #[derive(Deserialize)]
        struct R {
            surfaces: Vec<Surface>,
        }
        Ok(self.call::<R>("surface.list", args! {"workspace_id" => workspace_id})?.surfaces)
    }

    /// Everything the GUI draws for one workspace, in two requests.
    pub fn layout(&self, workspace_id: u32) -> Result<(Vec<Surface>, Vec<Pane>)> {
        Ok((self.surfaces(workspace_id)?, self.panes(workspace_id)?))
    }

    pub fn create_workspace(&self, title: &str) -> Result<u32> {
        let r = self.request("workspace.create", args! {"title" => title})?;
        id_of(&r, "workspace.create")
    }

    pub fn close_workspace(&self, id: u32) -> Result<()> {
        self.request("workspace.close", args! {"id" => id}).map(|_| ())
    }

    pub fn create_surface(&self, workspace_id: u32, title: &str) -> Result<u32> {
        let r = self
            .request("surface.create", args! {"workspace_id" => workspace_id, "title" => title})?;
        id_of(&r, "surface.create")
    }

    pub fn close_surface(&self, workspace_id: u32, surface_id: u32) -> Result<()> {
        self.request("surface.close", args! {"workspace_id" => workspace_id, "id" => surface_id})
            .map(|_| ())
    }

    pub fn focus_surface(&self, workspace_id: u32, surface_id: u32) -> Result<()> {
        self.request("surface.focus", args! {"workspace_id" => workspace_id, "id" => surface_id})
            .map(|_| ())
    }

    /// Split `pane_id`: `vertical` stacks the new pane below it, otherwise
    /// it goes beside it. Returns the new pane's id.
    pub fn split_pane(&self, workspace_id: u32, pane_id: u32, vertical: bool) -> Result<u32> {
        let r = self.request(
            "surface.split",
            args! {"workspace_id" => workspace_id, "pane_id" => pane_id,
            "direction" => if vertical { "v" } else { "h" }},
        )?;
        id_of(&r, "surface.split")
    }

    /// The daemon's settings (config.json), as `config.get` reports them.
    pub fn config(&self) -> Result<Config> {
        self.call("config.get", json!({}))
    }

    /// Change one setting; the daemon validates it and saves config.json.
    pub fn set_config(&self, key: &str, value: &str) -> Result<()> {
        self.request("config.set", args! {"key" => key, "value" => value}).map(|_| ())
    }

    pub fn close_pane(&self, pane_id: u32) -> Result<()> {
        self.request("pane.close", args! {"id" => pane_id}).map(|_| ())
    }

    pub fn select_workspace(&self, id: u32) -> Result<()> {
        self.request("workspace.select", args! {"id" => id}).map(|_| ())
    }

    pub fn focus_pane(&self, workspace_id: u32, pane_id: u32) -> Result<()> {
        self.request("pane.focus", args! {"workspace_id" => workspace_id, "id" => pane_id})
            .map(|_| ())
    }

    /// Attach to a pane's terminal: the reply's `result` and the view pty
    /// master, which the caller owns (hand it to `vte::Pty::foreign_sync`).
    pub fn attach_pane(&self, pane_id: u32) -> Result<(Value, OwnedFd)> {
        if self.stream_attach {
            return self.attach_pane_stream(pane_id);
        }
        let s = self.connect()?;
        let mut w = &s;
        write_request(&mut w, "pane.attach", args! {"pane_id" => pane_id})?;
        let (first, fd) = recv_with_fd(&s)?;
        let mut text = first;
        if !text.contains(&b'\n') {
            let mut rest = Vec::new();
            (&s).read_to_end(&mut rest)?;
            text.extend_from_slice(&rest);
        }
        let line = String::from_utf8_lossy(&text);
        let result = parse_reply(line.lines().next().unwrap_or(""))?;
        match fd {
            Some(fd) => Ok((result, fd)),
            None => Err(Error::Protocol("pane.attach: no pty was passed".into())),
        }
    }

    /// Stream attach: the pane's terminal over this connection, behind a
    /// local pty whose master is returned (see stream.rs).
    pub fn attach_pane_stream(&self, pane_id: u32) -> Result<(Value, OwnedFd)> {
        let mut s = self.connect()?;
        write_request(&mut s, "pane.attach", args! {"pane_id" => pane_id, "mode" => "stream"})?;
        let result = parse_reply(&stream::read_reply_line(&mut s)?)?;
        if result.get("transport").and_then(Value::as_str) != Some("stream") {
            return Err(Error::Protocol("pane.attach: this daemon has no stream mode".into()));
        }
        Ok((result, stream::relay(s)?))
    }

    /// Subscribe to the event stream. Blocks reading, so run it on its own
    /// thread; dropping the iterator closes the connection.
    pub fn events(&self, filter: EventFilter) -> Result<Events> {
        let mut s = self.connect()?;
        s.set_read_timeout(None)?;
        let mut args = Map::new();
        if let Some(n) = filter.name {
            args.insert("name".into(), Value::String(n));
        }
        if let Some(c) = filter.category {
            args.insert("category".into(), Value::String(c));
        }
        write_request(&mut s, "events", Value::Object(args))?;
        // The stream opens with an ordinary reply ({"ok":true,"result":
        // {"stream":"events"}}); a refusal is an error, not an event.
        let mut reader = BufReader::new(s);
        let mut first = String::new();
        reader.read_line(&mut first)?;
        parse_reply(&first)?;
        Ok(Events { reader })
    }
}

/// Build a JSON object of request arguments; every value is sent as a
/// string, which is what the daemon's argument readers expect.
#[macro_export]
macro_rules! args {
    ($($k:expr => $v:expr),* $(,)?) => {{
        let mut m = ::serde_json::Map::new();
        $( m.insert(($k).to_string(), ::serde_json::Value::String(($v).to_string())); )*
        ::serde_json::Value::Object(m)
    }};
}

/// The `id` of a create/split reply (a number, or a numeric string).
fn id_of(v: &Value, cmd: &str) -> Result<u32> {
    match v.get("id") {
        Some(Value::Number(n)) => n.as_u64().map(|n| n as u32),
        Some(Value::String(s)) => s.parse().ok(),
        _ => None,
    }
    .ok_or_else(|| Error::Protocol(format!("{cmd}: no id in {v}")))
}

fn write_request(w: &mut impl Write, cmd: &str, args: Value) -> Result<()> {
    let mut line = serde_json::to_vec(&json!({ "cmd": cmd, "args": args }))
        .map_err(|e| Error::Protocol(e.to_string()))?;
    line.push(b'\n');
    w.write_all(&line)?;
    Ok(())
}

fn parse_reply(line: &str) -> Result<Value> {
    if line.trim().is_empty() {
        return Err(Error::Protocol("empty reply".into()));
    }
    let v: Value = serde_json::from_str(line.trim()).map_err(|e| Error::Protocol(e.to_string()))?;
    if v.get("ok").and_then(Value::as_bool) == Some(true) {
        return Ok(v.get("result").cloned().unwrap_or(Value::Null));
    }
    let err = v.get("error").cloned().unwrap_or(Value::Null);
    let (code, message) = match &err {
        Value::Object(o) => (
            o.get("code").and_then(Value::as_str).unwrap_or("error").to_string(),
            o.get("message").and_then(Value::as_str).unwrap_or("").to_string(),
        ),
        Value::String(s) => ("error".to_string(), s.clone()),
        _ => ("error".to_string(), err.to_string()),
    };
    Err(Error::Daemon { code, message })
}

/// Read once with recvmsg, collecting at most one SCM_RIGHTS descriptor.
/// Any extra descriptors are closed.
fn recv_with_fd(s: &UnixStream) -> Result<(Vec<u8>, Option<OwnedFd>)> {
    let mut buf = vec![0u8; 65536];
    // Room for a few descriptors, so extras are received (and closed)
    // rather than truncated.
    let mut cbuf = [0u64; 16];
    let mut iov = libc::iovec { iov_base: buf.as_mut_ptr().cast(), iov_len: buf.len() };
    let mut msg: libc::msghdr = unsafe { std::mem::zeroed() };
    msg.msg_iov = &mut iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf.as_mut_ptr().cast();
    msg.msg_controllen = std::mem::size_of_val(&cbuf) as _;
    let n = loop {
        let n = unsafe { libc::recvmsg(s.as_raw_fd(), &mut msg, libc::MSG_CMSG_CLOEXEC) };
        if n >= 0 {
            break n as usize;
        }
        let e = io::Error::last_os_error();
        if e.kind() != io::ErrorKind::Interrupted {
            return Err(e.into());
        }
    };
    let mut fds = Vec::new();
    unsafe {
        let mut cm = libc::CMSG_FIRSTHDR(&msg);
        while !cm.is_null() {
            if (*cm).cmsg_level == libc::SOL_SOCKET && (*cm).cmsg_type == libc::SCM_RIGHTS {
                let data = libc::CMSG_DATA(cm) as *const libc::c_int;
                let len = (*cm).cmsg_len as usize - libc::CMSG_LEN(0) as usize;
                for i in 0..len / std::mem::size_of::<libc::c_int>() {
                    fds.push(OwnedFd::from_raw_fd(std::ptr::read_unaligned(data.add(i))));
                }
            }
            cm = libc::CMSG_NXTHDR(&msg, cm);
        }
    }
    buf.truncate(n);
    let mut it = fds.into_iter();
    let first = it.next();
    drop(it); // closes any extra descriptors
    Ok((buf, first))
}

/// Which events to receive (both `None`: all of them).
#[derive(Clone, Debug, Default)]
pub struct EventFilter {
    pub name: Option<String>,
    pub category: Option<String>,
}

/// The event stream: one item per line the daemon sends. The first item is
/// usually the subscription's `ack`.
pub struct Events {
    reader: BufReader<UnixStream>,
}

impl Iterator for Events {
    type Item = Result<Event>;

    fn next(&mut self) -> Option<Self::Item> {
        loop {
            let mut line = String::new();
            match self.reader.read_line(&mut line) {
                Ok(0) => return None,
                Ok(_) if line.trim().is_empty() => continue,
                Ok(_) => {
                    return Some(
                        serde_json::from_str(line.trim())
                            .map_err(|e| Error::Protocol(format!("event: {e}"))),
                    )
                }
                Err(e) => return Some(Err(e.into())),
            }
        }
    }
}

/// Counts of agents per state, from `agent.states`.
pub type StateCounts = HashMap<String, u32>;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reply_ok_returns_result() {
        assert_eq!(parse_reply(r#"{"ok":true,"result":{"a":1}}"#).unwrap(), json!({"a":1}));
        assert_eq!(parse_reply(r#"{"ok":true}"#).unwrap(), Value::Null);
    }

    #[test]
    fn reply_error_forms() {
        match parse_reply(r#"{"ok":false,"error":{"code":"not_found","message":"no such task"}}"#) {
            Err(Error::Daemon { code, message }) => {
                assert_eq!((code.as_str(), message.as_str()), ("not_found", "no such task"))
            }
            other => panic!("{other:?}"),
        }
        match parse_reply(r#"{"ok":false,"error":"boom"}"#) {
            Err(Error::Daemon { message, .. }) => assert_eq!(message, "boom"),
            other => panic!("{other:?}"),
        }
        assert!(matches!(parse_reply(""), Err(Error::Protocol(_))));
        assert!(matches!(parse_reply("{nope"), Err(Error::Protocol(_))));
    }

    #[test]
    fn args_are_strings() {
        assert_eq!(args! {"pane_id" => 7, "name" => "x"}, json!({"pane_id": "7", "name": "x"}));
    }

    #[test]
    fn socket_path_prefers_the_env() {
        // One test touches the environment, so there is no race between tests.
        std::env::set_var("LMUX_SOCKET_PATH", "/tmp/x.sock");
        assert_eq!(default_socket_path(), PathBuf::from("/tmp/x.sock"));
        std::env::remove_var("LMUX_SOCKET_PATH");
        std::env::set_var("XDG_RUNTIME_DIR", "/run/test");
        assert_eq!(default_socket_path(), PathBuf::from("/run/test/lmux.sock"));
    }

    #[test]
    fn refuses_a_path_that_is_not_a_socket() {
        let dir = std::env::temp_dir().join(format!("lmux-client-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let f = dir.join("plain-file");
        std::fs::write(&f, b"x").unwrap();
        assert!(matches!(Client::new(&f).request("ping", json!({})), Err(Error::Untrusted(_))));
        std::fs::remove_dir_all(&dir).ok();
    }
}
