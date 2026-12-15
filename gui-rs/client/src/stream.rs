//! Stream attach: a pane's terminal over the connection itself, for a
//! daemon that cannot hand over an fd (one at the far end of an
//! SSH-forwarded socket: THREAT-MODEL.md T13).
//!
//! The daemon writes the pane's output as raw bytes after its JSON reply,
//! and reads frames: `D` u32 len + bytes (keys), `R` u16 cols u16 rows
//! (size), big-endian. Here a local pty pair stands in for the daemon's
//! view pty: the caller gets its master (VTE renders it as usual), and a
//! thread relays between the slave and the connection, turning size
//! changes on the pty into `R` frames.

use crate::{Error, Result};
use std::io::{Read, Write};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::net::UnixStream;

const MAX_FRAME: usize = 65536;

/// Read the reply line one byte at a time: the pane's output follows it on
/// the same connection, and must not be swallowed by a buffered reader.
pub(crate) fn read_reply_line(s: &mut UnixStream) -> Result<String> {
    let mut line = Vec::new();
    let mut b = [0u8; 1];
    loop {
        match s.read(&mut b)? {
            0 => break,
            _ if b[0] == b'\n' => break,
            _ => line.push(b[0]),
        }
        if line.len() > 64 * 1024 {
            return Err(Error::Protocol("pane.attach: reply too long".into()));
        }
    }
    Ok(String::from_utf8_lossy(&line).into_owned())
}

/// A raw local pty pair; the slave relays to `conn`. Returns the master.
pub(crate) fn relay(conn: UnixStream) -> Result<OwnedFd> {
    let (master, slave) = openpty_raw()?;
    conn.set_read_timeout(None)?;
    conn.set_nonblocking(true)?;
    std::thread::Builder::new()
        .name("lmux-stream".into())
        .spawn(move || pump(conn, slave))
        .map_err(Error::Io)?;
    Ok(master)
}

fn openpty_raw() -> Result<(OwnedFd, OwnedFd)> {
    let (mut m, mut s) = (-1, -1);
    // SAFETY: openpty writes two fds into m and s; null name/termp/winp
    // are allowed.
    let rc = unsafe {
        libc::openpty(&mut m, &mut s, std::ptr::null_mut(), std::ptr::null(), std::ptr::null())
    };
    if rc != 0 {
        return Err(Error::Io(std::io::Error::last_os_error()));
    }
    // SAFETY: both fds were just opened by openpty and are owned here.
    let (m, s) = unsafe { (OwnedFd::from_raw_fd(m), OwnedFd::from_raw_fd(s)) };
    // SAFETY: plain libc calls on fds we own; termios is fully initialised
    // by tcgetattr before use.
    unsafe {
        let mut t: libc::termios = std::mem::zeroed();
        if libc::tcgetattr(s.as_raw_fd(), &mut t) == 0 {
            libc::cfmakeraw(&mut t);
            libc::tcsetattr(s.as_raw_fd(), libc::TCSANOW, &t);
        }
        for fd in [m.as_raw_fd(), s.as_raw_fd()] {
            libc::fcntl(fd, libc::F_SETFD, libc::FD_CLOEXEC);
        }
        let fl = libc::fcntl(s.as_raw_fd(), libc::F_GETFL);
        libc::fcntl(s.as_raw_fd(), libc::F_SETFL, fl | libc::O_NONBLOCK);
    }
    Ok((m, s))
}

fn size_of(fd: i32) -> Option<(u16, u16)> {
    // SAFETY: TIOCGWINSZ fills a winsize we own.
    let mut w: libc::winsize = unsafe { std::mem::zeroed() };
    let ok = unsafe { libc::ioctl(fd, libc::TIOCGWINSZ, &mut w) } == 0;
    (ok && w.ws_col > 0 && w.ws_row > 0).then_some((w.ws_col, w.ws_row))
}

/// Encode keys as `D` frames (split at the daemon's frame limit).
pub(crate) fn key_frames(data: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(data.len() + 5);
    for chunk in data.chunks(MAX_FRAME) {
        out.push(b'D');
        out.extend_from_slice(&(chunk.len() as u32).to_be_bytes());
        out.extend_from_slice(chunk);
    }
    out
}

pub(crate) fn size_frame(cols: u16, rows: u16) -> [u8; 5] {
    let (c, r) = (cols.to_be_bytes(), rows.to_be_bytes());
    [b'R', c[0], c[1], r[0], r[1]]
}

fn write_all_retry(w: &mut impl Write, mut buf: &[u8]) -> std::io::Result<()> {
    while !buf.is_empty() {
        match w.write(buf) {
            Ok(0) => return Err(std::io::ErrorKind::WriteZero.into()),
            Ok(n) => buf = &buf[n..],
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                std::thread::sleep(std::time::Duration::from_millis(2));
            }
            Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
            Err(e) => return Err(e),
        }
    }
    Ok(())
}

/// Relay until either side goes away: the connection closes (network lost,
/// daemon gone, another view attached) or the terminal closes its master.
fn pump(mut conn: UnixStream, slave: OwnedFd) {
    let sfd = slave.as_raw_fd();
    let mut slave = std::fs::File::from(slave);
    let mut last = None;
    let mut buf = vec![0u8; 16384];
    loop {
        if let Some(sz) = size_of(sfd).filter(|s| Some(*s) != last) {
            last = Some(sz);
            if write_all_retry(&mut conn, &size_frame(sz.0, sz.1)).is_err() {
                return;
            }
        }
        let mut pf = [
            libc::pollfd { fd: conn.as_raw_fd(), events: libc::POLLIN, revents: 0 },
            libc::pollfd { fd: sfd, events: libc::POLLIN, revents: 0 },
        ];
        // SAFETY: pf is a valid array of two pollfds. The timeout bounds how
        // late a resize is noticed (it changes no data on either fd).
        let n = unsafe { libc::poll(pf.as_mut_ptr(), 2, 100) };
        if n < 0 {
            if std::io::Error::last_os_error().kind() == std::io::ErrorKind::Interrupted {
                continue;
            }
            return;
        }
        if pf[0].revents != 0 {
            match conn.read(&mut buf) {
                Ok(0) => return,
                Ok(k) => {
                    if write_all_retry(&mut slave, &buf[..k]).is_err() {
                        return;
                    }
                }
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {}
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                Err(_) => return,
            }
        }
        if pf[1].revents != 0 {
            match slave.read(&mut buf) {
                Ok(0) => return,
                Ok(k) => {
                    if write_all_retry(&mut conn, &key_frames(&buf[..k])).is_err() {
                        return;
                    }
                }
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {}
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                Err(_) => return, // EIO: the terminal closed its master
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frames_match_the_daemon_format() {
        assert_eq!(key_frames(b"ab"), b"D\0\0\0\x02ab");
        assert_eq!(size_frame(101, 33), *b"R\0\x65\0\x21");
        let big = vec![b'x'; MAX_FRAME + 3];
        let f = key_frames(&big);
        assert_eq!(f.len(), big.len() + 10, "split into two frames");
        assert_eq!(&f[..5], b"D\0\x01\0\0");
        assert_eq!(&f[5 + MAX_FRAME..5 + MAX_FRAME + 5], b"D\0\0\0\x03");
    }
}
