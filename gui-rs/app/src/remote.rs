//! `lmux-gtk --remote [user@]host`: the GUI on this machine, the daemon on
//! that one (THREAT-MODEL.md, D4 and T13-T16).
//!
//! No lmux network port: an SSH tunnel forwards a local Unix socket to the
//! remote daemon's socket, so SSH authenticates and encrypts, and the
//! remote daemon still admits only its own user (sshd connects as them).
//! Panes are attached as a byte stream (an fd cannot cross the tunnel).
//! When the tunnel drops, the agents keep running over there; this side
//! starts the tunnel again and the window reattaches.
//!
//! SSH runs non-interactively (BatchMode): the window has no terminal for
//! a password prompt, so use a key or an agent.

use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::Mutex;
use std::time::{Duration, Instant};

/// Run over SSH: start the daemon if none answers, print its socket.
/// The socket default matches the CLI's (src/cli/main.c).
const PROBE: &str = r#"S="${LMUX_SOCKET_PATH:-${XDG_RUNTIME_DIR:-/tmp}/lmux.sock}"
if ! lmux --socket "$S" ping >/dev/null 2>&1; then
  command -v lmux >/dev/null 2>&1 || { echo "lmux is not installed (or not on PATH) on this host" >&2; exit 3; }
  setsid lmux --socket "$S" daemon >/dev/null 2>&1 </dev/null &
  i=0
  while [ $i -lt 50 ] && ! lmux --socket "$S" ping >/dev/null 2>&1; do sleep 0.1; i=$((i+1)); done
fi
printf 'LMUX_SOCKET=%s\n' "$S""#;

pub struct Remote {
    host: String,
    local: PathBuf,
    tunnel: Mutex<Option<Child>>,
}

impl Remote {
    pub fn new(host: &str) -> Remote {
        Remote { host: host.to_string(), local: local_socket(host), tunnel: Mutex::new(None) }
    }

    pub fn host(&self) -> &str {
        &self.host
    }

    /// Where the forwarded socket appears on this machine.
    pub fn local_socket(&self) -> &Path {
        &self.local
    }

    /// The tunnel is up (started now if it was not). Errors are for the
    /// window's offline page.
    pub fn ensure(&self) -> Result<(), String> {
        let mut t = self.tunnel.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(child) = t.as_mut() {
            if matches!(child.try_wait(), Ok(None)) && self.local.exists() {
                return Ok(());
            }
            let _ = child.kill();
            let _ = child.wait();
            *t = None;
        }
        let remote_socket = probe(&self.host)?;
        let _ = std::fs::remove_file(&self.local);
        let mut child = Command::new("ssh")
            .args(tunnel_args(&self.host, &self.local, &remote_socket))
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| format!("cannot run ssh: {e}"))?;
        let deadline = Instant::now() + Duration::from_secs(15);
        while Instant::now() < deadline {
            if self.local.exists() {
                *t = Some(child);
                return Ok(());
            }
            if let Ok(Some(_)) = child.try_wait() {
                let mut err = String::new();
                if let Some(mut e) = child.stderr.take() {
                    use std::io::Read;
                    let _ = e.read_to_string(&mut err);
                }
                return Err(format!("ssh {}: {}", self.host, err.trim()));
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        let _ = child.kill();
        let _ = child.wait();
        Err(format!("ssh {}: the tunnel did not come up", self.host))
    }
}

impl Drop for Remote {
    fn drop(&mut self) {
        if let Some(mut c) = self.tunnel.lock().ok().and_then(|mut t| t.take()) {
            let _ = c.kill();
            let _ = c.wait();
        }
        let _ = std::fs::remove_file(&self.local);
    }
}

/// $XDG_RUNTIME_DIR (owner-only) /lmux-remote-<host>.sock.
fn local_socket(host: &str) -> PathBuf {
    let dir = std::env::var_os("XDG_RUNTIME_DIR").map(PathBuf::from).unwrap_or_else(|| {
        // SAFETY: getuid has no failure mode.
        PathBuf::from(format!("/run/user/{}", unsafe { libc::getuid() }))
    });
    let safe: String =
        host.chars().map(|c| if c.is_ascii_alphanumeric() || c == '.' { c } else { '_' }).collect();
    dir.join(format!("lmux-remote-{safe}.sock"))
}

fn common_ssh_options() -> [&'static str; 8] {
    [
        "-o",
        "BatchMode=yes", // no password prompt: the window has no terminal
        "-o",
        "StrictHostKeyChecking=accept-new",
        "-o",
        "ServerAliveInterval=10", // notice a dead network in ~30 s
        "-o",
        "ServerAliveCountMax=3",
    ]
}

/// ssh arguments for the tunnel. `--` ends options: a host beginning with
/// "-" cannot become one.
pub fn tunnel_args(host: &str, local: &Path, remote_socket: &str) -> Vec<String> {
    let mut a: Vec<String> = common_ssh_options().iter().map(|s| s.to_string()).collect();
    a.extend(
        [
            "-o",
            "ExitOnForwardFailure=yes",
            "-o",
            "StreamLocalBindUnlink=yes",
            "-o",
            "StreamLocalBindMask=0177", // the forwarded socket: owner only (T14)
            "-N",
            "-L",
        ]
        .iter()
        .map(|s| s.to_string()),
    );
    a.push(format!("{}:{}", local.display(), remote_socket));
    a.push("--".into());
    a.push(host.into());
    a
}

pub fn probe_args(host: &str) -> Vec<String> {
    let mut a: Vec<String> = common_ssh_options().iter().map(|s| s.to_string()).collect();
    a.extend(["-T".into(), "--".into(), host.into(), PROBE.into()]);
    a
}

/// Ask the remote side for its daemon's socket (starting the daemon).
fn probe(host: &str) -> Result<String, String> {
    let out = Command::new("ssh")
        .args(probe_args(host))
        .stdin(Stdio::null())
        .output()
        .map_err(|e| format!("cannot run ssh: {e}"))?;
    let text = String::from_utf8_lossy(&out.stdout);
    match text.lines().find_map(|l| l.strip_prefix("LMUX_SOCKET=")) {
        Some(p) if out.status.success() && p.starts_with('/') => Ok(p.to_string()),
        _ => Err(format!(
            "ssh {host}: {}",
            String::from_utf8_lossy(&out.stderr).trim().lines().last().unwrap_or("no answer")
        )),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_tunnel_is_owner_only_and_the_host_cannot_be_an_option() {
        let a = tunnel_args("-oProxyCommand=evil", Path::new("/run/user/1/l.sock"), "/run/r.sock");
        let dd = a.iter().position(|x| x == "--").unwrap();
        assert_eq!(a[dd + 1], "-oProxyCommand=evil", "after --, a host is only a host");
        assert!(a.windows(2).any(|w| w == ["-o", "StreamLocalBindMask=0177"]));
        assert!(a.windows(2).any(|w| w == ["-o", "BatchMode=yes"]));
        assert!(a.windows(2).any(|w| w == ["-L", "/run/user/1/l.sock:/run/r.sock"]));
        let p = probe_args("box");
        assert_eq!(p[p.len() - 2], "box");
        assert!(p.last().unwrap().contains("LMUX_SOCKET="));
    }

    #[test]
    fn local_socket_names_are_tame() {
        let p = local_socket("me@box:22/../x");
        let name = p.file_name().unwrap().to_str().unwrap();
        assert!(!name.contains('/') && !name.contains('@') && !name.contains(':'), "{name}");
        assert_eq!(name, "lmux-remote-me_box_22_.._x.sock");
    }
}
