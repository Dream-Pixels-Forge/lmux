//! Start the daemon when none is running, as the GTK3 GUI does
//! (gui/daemon_client.py ensure_daemon): opening the app from a launcher
//! must not land on "the daemon is not running".
//!
//! `lmux daemon` runs in its own session so it outlives the window, with
//! its output in $XDG_STATE_HOME/lmux/daemon.log. LMUX_NO_AUTOSTART=1
//! turns this off.

use lmux_client::Client;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

/// True once a daemon answers on the client's socket (started here if
/// needed, waiting up to `timeout`).
pub fn ensure(client: &Client, timeout: Duration) -> bool {
    if alive(client) {
        return true;
    }
    if std::env::var("LMUX_NO_AUTOSTART").as_deref() == Ok("1") {
        return false;
    }
    let Some(bin) = lmux_binary() else {
        eprintln!(
            "lmux-gtk: no daemon on {}, and no lmux binary to start one",
            client.path().display()
        );
        return false;
    };
    if let Err(e) = spawn(&bin, client.path()) {
        eprintln!("lmux-gtk: cannot start {} daemon: {e}", bin.display());
        return false;
    }
    let end = Instant::now() + timeout;
    while Instant::now() < end {
        if alive(client) {
            return true;
        }
        std::thread::sleep(Duration::from_millis(50));
    }
    false
}

fn alive(client: &Client) -> bool {
    client.workspaces().is_ok()
}

/// $LMUX_BIN, then `lmux` beside this binary (Flatpak, .deb), then the
/// source tree's build/lmux (gui-rs/target/<profile>/lmux-gtk), then PATH.
fn lmux_binary() -> Option<PathBuf> {
    if let Some(p) = std::env::var_os("LMUX_BIN") {
        let p = PathBuf::from(p);
        return executable(&p).then_some(p);
    }
    let exe = std::env::current_exe().ok()?;
    let dir = exe.parent()?;
    let candidates = [dir.join("lmux"), dir.join("../../../build/lmux")];
    if let Some(p) = candidates.into_iter().find(|p| executable(p)) {
        return Some(p);
    }
    std::env::var_os("PATH")?
        .to_str()?
        .split(':')
        .map(|d| Path::new(d).join("lmux"))
        .find(|p| executable(p))
}

fn executable(p: &Path) -> bool {
    use std::os::unix::fs::PermissionsExt;
    p.metadata().is_ok_and(|m| m.is_file() && m.permissions().mode() & 0o111 != 0)
}

fn log_path() -> PathBuf {
    let state = std::env::var_os("XDG_STATE_HOME").map(PathBuf::from).unwrap_or_else(|| {
        PathBuf::from(std::env::var_os("HOME").unwrap_or_default()).join(".local/state")
    });
    state.join("lmux").join("daemon.log")
}

fn spawn(bin: &Path, socket: &Path) -> std::io::Result<()> {
    let log = log_path();
    if let Some(dir) = log.parent() {
        std::fs::create_dir_all(dir)?;
    }
    let out = std::fs::OpenOptions::new().create(true).append(true).open(&log)?;
    let mut cmd = Command::new(bin);
    cmd.arg("--socket").arg(socket).arg("daemon");
    cmd.stdin(Stdio::null()).stdout(out.try_clone()?).stderr(out);
    // SAFETY: setsid() is async-signal-safe; it only detaches the child
    // from our session so closing the window does not end the daemon.
    unsafe {
        cmd.pre_exec(|| {
            libc::setsid();
            Ok(())
        });
    }
    let mut child = cmd.spawn()?;
    // Reap it if it exits early (bad socket path), so no zombie stays.
    std::thread::spawn(move || {
        let _ = child.wait();
    });
    Ok(())
}
