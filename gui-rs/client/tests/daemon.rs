//! lmux-client against a real daemon (build/lmux, built by
//! `node scripts/build-core.mjs && node scripts/build-cli.mjs`). Skipped
//! with a note when the binary is missing; set LMUX_BIN to use another.

use lmux_client::{args, AgentState, Client, Error, EventFilter};
use serde_json::json;
use std::io::Read;
use std::os::fd::AsRawFd;
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::mpsc;
use std::time::{Duration, Instant};

struct Daemon {
    child: Child,
    dir: PathBuf,
    client: Client,
}

impl Drop for Daemon {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

fn lmux_bin() -> Option<PathBuf> {
    let p = std::env::var_os("LMUX_BIN")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../build/lmux"));
    p.exists().then_some(p)
}

fn daemon(name: &str) -> Option<Daemon> {
    let Some(bin) = lmux_bin() else {
        eprintln!("skipped: build/lmux not built");
        return None;
    };
    let dir = std::env::temp_dir().join(format!("lmux-rs-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    for d in ["home/.config", "home/.local/share/lmux"] {
        std::fs::create_dir_all(dir.join(d)).unwrap();
    }
    let sock = dir.join("lmux.sock");
    let child = Command::new(bin)
        .arg("--socket")
        .arg(&sock)
        .arg("daemon")
        .env("HOME", dir.join("home"))
        .env("XDG_CONFIG_HOME", dir.join("home/.config"))
        .env("XDG_DATA_HOME", dir.join("home/.local/share"))
        .env("SHELL", "/bin/sh")
        .env_remove("LMUX_HTTP_PORT")
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .unwrap();
    let client = Client::new(&sock);
    let d = Daemon { child, dir, client };
    let start = Instant::now();
    while !d.client.is_alive() {
        assert!(start.elapsed() < Duration::from_secs(20), "daemon did not start");
        std::thread::sleep(Duration::from_millis(50));
    }
    Some(d)
}

#[test]
fn lists_workspaces_panes_and_reports_errors() {
    let Some(d) = daemon("list") else { return };
    let c = &d.client;
    let ws = c.request("workspace.create", args! {"title" => "rs-client"}).unwrap();
    let id = ws["id"].as_u64().unwrap() as u32;
    let all = c.workspaces().unwrap();
    let mine = all.iter().find(|w| w.id == id).expect("created workspace listed");
    assert_eq!(mine.title, "rs-client");
    assert!(mine.agent.is_none());
    let panes = c.panes(id).unwrap();
    assert_eq!(panes.len(), 1);
    c.request(
        "agent.report",
        args! {"pane_id" => panes[0].id, "state" => "blocked",
        "agent" => "claude", "reason" => "Bash"},
    )
    .unwrap();
    let mine = c.workspaces().unwrap().into_iter().find(|w| w.id == id).unwrap();
    assert_eq!(mine.agent.unwrap().state, AgentState::Blocked);
    assert_eq!(c.agent_states().unwrap().counts["blocked"], 1);
    assert!(c.tasks().unwrap().is_empty());
    match c.request("task.get", args! {"name" => "nope"}) {
        Err(Error::Daemon { code, .. }) => assert_eq!(code, "not_found"),
        other => panic!("{other:?}"),
    }
}

#[test]
fn events_stream_delivers_changes() {
    let Some(d) = daemon("events") else { return };
    let (tx, rx) = mpsc::channel();
    let mut events = d.client.events(EventFilter::default()).unwrap();
    std::thread::spawn(move || {
        for e in events.by_ref() {
            if tx.send(e.unwrap()).is_err() {
                break;
            }
        }
    });
    // Wait for the subscription to be live before causing an event.
    let ack = rx.recv_timeout(Duration::from_secs(5)).unwrap();
    assert!(ack.is_ack(), "{ack:?}");
    d.client.request("workspace.create", json!({"title": "evented"})).unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        let e = rx.recv_timeout(deadline - Instant::now()).expect("workspace.created event");
        if e.name == "workspace.created" {
            assert_eq!(e.data["title"], "evented");
            break;
        }
    }
}

#[test]
fn attach_pane_hands_over_a_live_pty() {
    let Some(d) = daemon("attach") else { return };
    let c = &d.client;
    let ws = c.request("workspace.create", json!({"title": "attached"})).unwrap();
    let id = ws["id"].as_u64().unwrap() as u32;
    let pane = c.panes(id).unwrap()[0].id;
    let (_res, fd) = c.attach_pane(pane).unwrap();
    assert_eq!(unsafe { libc::isatty(fd.as_raw_fd()) }, 1, "the fd is a terminal");
    c.request("surface.send_text", args! {"pane_id" => pane, "text" => "echo rs-$((6*7))\n"})
        .unwrap();
    // Output the daemon reads from the pane is relayed to the attached view.
    unsafe {
        let fl = libc::fcntl(fd.as_raw_fd(), libc::F_GETFL);
        libc::fcntl(fd.as_raw_fd(), libc::F_SETFL, fl | libc::O_NONBLOCK);
    }
    let mut f = std::fs::File::from(fd);
    let mut seen = Vec::new();
    let deadline = Instant::now() + Duration::from_secs(5);
    while Instant::now() < deadline && !String::from_utf8_lossy(&seen).contains("rs-42") {
        let mut buf = [0u8; 4096];
        match f.read(&mut buf) {
            Ok(n) if n > 0 => seen.extend_from_slice(&buf[..n]),
            _ => std::thread::sleep(Duration::from_millis(50)),
        }
    }
    assert!(
        String::from_utf8_lossy(&seen).contains("rs-42"),
        "{:?}",
        String::from_utf8_lossy(&seen)
    );
    assert!(matches!(c.attach_pane(999_999), Err(Error::Daemon { .. }) | Err(Error::Protocol(_))));
}

#[test]
fn splits_tabs_and_closing() {
    let Some(d) = daemon("layout") else { return };
    let c = &d.client;
    let ws = c.create_workspace("layout").unwrap();
    let first = c.panes(ws).unwrap()[0].id;
    let below = c.split_pane(ws, first, true).unwrap();
    let beside = c.split_pane(ws, below, false).unwrap();
    let (surfaces, panes) = c.layout(ws).unwrap();
    assert_eq!(surfaces.len(), 1);
    let p = |id| panes.iter().find(|p| p.id == id).unwrap().clone();
    assert_eq!((p(below).split_from, p(below).split_dir.as_str()), (first, "v"));
    assert_eq!((p(beside).split_from, p(beside).split_dir.as_str()), (below, "h"));
    let tab = c.create_surface(ws, "second").unwrap();
    assert_eq!(c.surfaces(ws).unwrap().len(), 2);
    c.focus_surface(ws, tab).unwrap();
    assert!(c.surfaces(ws).unwrap().iter().any(|s| s.id == tab && s.focused));
    c.close_surface(ws, tab).unwrap();
    c.close_pane(beside).unwrap();
    assert_eq!(c.panes(ws).unwrap().len(), 2);
    c.close_workspace(ws).unwrap();
    assert!(!c.workspaces().unwrap().iter().any(|w| w.id == ws));
}

#[test]
fn reads_and_changes_settings() {
    let Some(d) = daemon("config") else { return };
    let c = &d.client;
    let before = c.config().unwrap();
    assert!(before.font_size > 0, "{before:?}");
    assert!(before.theme == "dark" || before.theme == "light", "{before:?}");
    c.set_config("font_size", "17").unwrap();
    c.set_config("theme", "light").unwrap();
    let after = c.config().unwrap();
    assert_eq!((after.font_size, after.theme.as_str()), (17, "light"));
    // The daemon refuses what it cannot honour.
    assert!(matches!(c.set_config("theme", "purple"), Err(Error::Daemon { .. })));
}

/// Read `f` until `needle` shows up (or 5 s pass); returns what was read.
fn read_until(f: &mut std::fs::File, needle: &str) -> String {
    let mut seen = Vec::new();
    let deadline = Instant::now() + Duration::from_secs(5);
    while Instant::now() < deadline && !String::from_utf8_lossy(&seen).contains(needle) {
        let mut buf = [0u8; 4096];
        match f.read(&mut buf) {
            Ok(n) if n > 0 => seen.extend_from_slice(&buf[..n]),
            _ => std::thread::sleep(Duration::from_millis(30)),
        }
    }
    String::from_utf8_lossy(&seen).into_owned()
}

#[test]
fn stream_attach_gives_the_same_pty_without_fd_passing() {
    use std::io::Write;
    let Some(d) = daemon("stream") else { return };
    let c = d.client.clone().stream_attach(true);
    let ws = c.request("workspace.create", json!({"title": "streamed"})).unwrap();
    let id = ws["id"].as_u64().unwrap() as u32;
    let pane = c.panes(id).unwrap()[0].id;
    let (res, fd) = c.attach_pane(pane).unwrap();
    assert_eq!(res["transport"], "stream");
    assert_eq!(unsafe { libc::isatty(fd.as_raw_fd()) }, 1, "a local pty stands in");
    // The terminal's size reaches the pane, as with a passed fd.
    let w = libc::winsize { ws_row: 33, ws_col: 101, ws_xpixel: 0, ws_ypixel: 0 };
    unsafe {
        libc::ioctl(fd.as_raw_fd(), libc::TIOCSWINSZ, &w);
        let fl = libc::fcntl(fd.as_raw_fd(), libc::F_GETFL);
        libc::fcntl(fd.as_raw_fd(), libc::F_SETFL, fl | libc::O_NONBLOCK);
    }
    let mut f = std::fs::File::from(fd);
    std::thread::sleep(Duration::from_millis(400));
    f.write_all(b"echo st-$((6*7)); stty size\n").unwrap();
    let out = read_until(&mut f, "33 101");
    assert!(out.contains("st-42") && out.contains("33 101"), "{out:?}");
}
