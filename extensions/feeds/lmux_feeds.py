#!/usr/bin/env python3
"""lmux-feeds: optional calendar (.ics) and email (mbox) feeds for lmux.

This used to live in the daemon as the calendar.* and email.* commands.
It moved out of the core because it has nothing to do with running
terminals or agents. It is not installed by default; see README.md.

It reads a local file, turns each event or message into one line, and
stores the lines in a daemon feed panel (feed.panel.create /
feed.entry.add), so they show up wherever feed panels do. Queries read the
panel back with feed.entry.list.

Standard library only. Usage:

    lmux-feeds calendar import FILE.ics
    lmux-feeds calendar today
    lmux-feeds calendar upcoming [--days N]
    lmux-feeds email import FILE.mbox
    lmux-feeds email list
    lmux-feeds email search QUERY

Add --json for machine-readable output and --socket PATH to pick a daemon.
"""
import argparse
import datetime as dt
import email.header
import email.utils
import json
import mailbox
import os
import re
import socket
import struct
import sys

MAX_FILE_BYTES = 2 * 1024 * 1024   # same limit the daemon importer had
MAX_TEXT = 2000                    # daemon feed entries hold 2048 bytes
CALENDAR_PANEL = ("Calendar", "event")
EMAIL_PANEL = ("Email", "message")


class FeedsError(Exception):
    pass


# ── daemon connection ────────────────────────────────────────────────

def default_socket_path():
    env = os.environ.get("LMUX_SOCKET_PATH")
    if env:
        return env
    run = os.environ.get("XDG_RUNTIME_DIR") or "/tmp"
    return os.path.join(run, "lmux.sock")


class Daemon:
    """One request per connection, newline-terminated JSON, like the CLI."""

    def __init__(self, path=None, timeout=5.0):
        self.path = path or default_socket_path()
        self.timeout = timeout

    def send(self, cmd, args=None):
        payload = (json.dumps({"cmd": cmd, "args": args or {}}) + "\n").encode()
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(self.timeout)
            try:
                s.connect(self.path)
            except OSError as exc:
                raise FeedsError(f"cannot connect to lmux at {self.path}: {exc}")
            _check_peer_owner(s, self.path)
            s.sendall(payload)
            chunks = []
            while True:
                try:
                    chunk = s.recv(65536)
                except socket.timeout:
                    break
                if not chunk:
                    break
                chunks.append(chunk)
        raw = b"".join(chunks).decode("utf-8", "replace").strip()
        try:
            reply = json.loads(raw)
        except ValueError:
            raise FeedsError(f"unexpected reply to {cmd}: {raw[:120]!r}")
        if not reply.get("ok"):
            err = reply.get("error") or {}
            msg = err.get("message", err) if isinstance(err, dict) else err
            raise FeedsError(f"{cmd} failed: {msg}")
        return reply.get("result") or {}


def _check_peer_owner(sock, path):
    """Refuse to talk to a socket run by another user (e.g. a squatted
    /tmp/lmux.sock). Root may own it; anyone else is an error."""
    so_peercred = getattr(socket, "SO_PEERCRED", None)
    if so_peercred is None:
        return
    creds = sock.getsockopt(socket.SOL_SOCKET, so_peercred, struct.calcsize("3i"))
    _pid, uid, _gid = struct.unpack("3i", creds)
    if uid not in (os.getuid(), 0):
        raise FeedsError(f"{path} belongs to uid {uid}, not you; refusing to use it")


# ── panels ───────────────────────────────────────────────────────────

def find_or_create_panel(daemon, title, kind):
    for p in daemon.send("feed.panel.list").get("panels", []):
        if p.get("title") == title and p.get("filter") == kind:
            return p["id"]
    return daemon.send("feed.panel.create", {"title": title, "filter": kind})["panel_id"]


def panel_entries(daemon, title, kind):
    texts = []
    for p in daemon.send("feed.panel.list").get("panels", []):
        if p.get("title") == title and p.get("filter") == kind:
            res = daemon.send("feed.entry.list", {"panel_id": str(p["id"])})
            texts.extend(e.get("text", "") for e in res.get("entries", []))
    return texts


def add_entries(daemon, panel_id, kind, source, lines):
    for line in lines:
        daemon.send("feed.entry.add", {"panel_id": str(panel_id), "event_type": kind,
                                       "source": source, "text": line[:MAX_TEXT]})


def _read_limited(path):
    try:
        size = os.path.getsize(path)
    except OSError as exc:
        raise FeedsError(f"cannot open {path}: {exc.strerror}")
    if size > MAX_FILE_BYTES:
        raise FeedsError(f"{path} is larger than {MAX_FILE_BYTES // (1024 * 1024)} MiB")
    with open(path, "rb") as fh:
        return fh.read().decode("utf-8", "replace")


# ── calendar ─────────────────────────────────────────────────────────

def _unfold(text):
    # RFC 5545 3.1: a CRLF followed by a space or tab continues the line.
    return re.sub(r"\r?\n[ \t]", "", text).replace("\r\n", "\n")


def _ics_unescape(value):
    return (value.replace("\\n", " ").replace("\\N", " ").replace("\\,", ",")
                 .replace("\\;", ";").replace("\\\\", "\\"))


def _parse_ics_time(value, params):
    """Return (datetime-or-date, all_day). Times with Z are converted to
    local time; TZID-qualified and floating times are taken as written."""
    value = value.strip()
    if "VALUE=DATE" in params.upper() or re.fullmatch(r"\d{8}", value):
        return dt.datetime.strptime(value[:8], "%Y%m%d").date(), True
    m = re.fullmatch(r"(\d{8})T(\d{4})(\d{2})?(Z?)", value)
    if not m:
        return None, False
    stamp = dt.datetime.strptime(m.group(1) + m.group(2), "%Y%m%d%H%M")
    if m.group(4):
        stamp = stamp.replace(tzinfo=dt.timezone.utc).astimezone().replace(tzinfo=None)
    return stamp, False


def parse_ics(text):
    """Yield (start, all_day, summary) for each VEVENT."""
    events = []
    current = None
    for line in _unfold(text).split("\n"):
        if line == "BEGIN:VEVENT":
            current = {}
        elif line == "END:VEVENT" and current is not None:
            events.append(current)
            current = None
        elif current is not None and ":" in line:
            head, value = line.split(":", 1)
            name, _, params = head.partition(";")
            current.setdefault(name.upper(), (params, value))
    out = []
    for ev in events:
        params, raw = ev.get("DTSTART", ("", ""))
        start, all_day = _parse_ics_time(raw, params) if raw else (None, False)
        summary = _ics_unescape(ev.get("SUMMARY", ("", "Untitled"))[1]).strip() or "Untitled"
        out.append((start, all_day, summary))
    return out


def format_event(start, all_day, summary):
    if start is None:
        return summary
    if all_day:
        return f"[{start:%Y-%m-%d}] {summary}"
    return f"[{start:%Y-%m-%d %H:%M}] {summary}"


def _event_date(line):
    m = re.match(r"\[(\d{4}-\d{2}-\d{2})", line)
    return dt.date.fromisoformat(m.group(1)) if m else None


def calendar_import(daemon, path):
    events = parse_ics(_read_limited(path))
    panel = find_or_create_panel(daemon, *CALENDAR_PANEL)
    add_entries(daemon, panel, "event", "calendar", [format_event(*e) for e in events])
    return {"panel_id": panel, "count": len(events)}


def calendar_query(daemon, days, today=None):
    """Events from today through today + days - 1, in date order."""
    today = today or dt.date.today()
    last = today + dt.timedelta(days=max(days, 1) - 1)
    hits = [t for t in panel_entries(daemon, *CALENDAR_PANEL)
            if (d := _event_date(t)) is not None and today <= d <= last]
    return sorted(hits)


# ── email ────────────────────────────────────────────────────────────

def _decode(value):
    if not value:
        return ""
    try:
        return str(email.header.make_header(email.header.decode_header(value))).strip()
    except (ValueError, LookupError):
        return str(value).strip()


def parse_mbox(path):
    """Yield (date, sender, subject) for each message in an mbox file."""
    _read_limited(path)              # size check and a readable error first
    box = mailbox.mbox(path, create=False)
    out = []
    try:
        for msg in box:
            sender = _decode(msg.get("From")) or (msg.get_from() or "").split(" ")[0] or "unknown"
            subject = _decode(msg.get("Subject")) or "(no subject)"
            date = msg.get("Date") or ""
            try:
                parsed = email.utils.parsedate_to_datetime(date)
                date = parsed.astimezone().strftime("%Y-%m-%d %H:%M")
            except (TypeError, ValueError, IndexError):
                date = date.strip() or "unknown"
            out.append((date, sender, subject))
    finally:
        box.close()
    return out


def email_import(daemon, path):
    messages = parse_mbox(path)
    panel = find_or_create_panel(daemon, *EMAIL_PANEL)
    add_entries(daemon, panel, "message", "email",
                [f"[{d}] From: {s} — {subj}" for d, s, subj in messages])
    return {"panel_id": panel, "count": len(messages)}


def email_search(daemon, query):
    q = query.casefold()
    return [t for t in panel_entries(daemon, *EMAIL_PANEL) if q in t.casefold()]


# ── CLI ──────────────────────────────────────────────────────────────

def main(argv=None):
    ap = argparse.ArgumentParser(prog="lmux-feeds", description=__doc__.split("\n\n")[0])
    ap.add_argument("--socket", help="daemon socket (default: $LMUX_SOCKET_PATH, "
                                     "then $XDG_RUNTIME_DIR/lmux.sock, then /tmp/lmux.sock)")
    ap.add_argument("--json", action="store_true", help="print JSON")
    sub = ap.add_subparsers(dest="feed", required=True)
    cal = sub.add_parser("calendar").add_subparsers(dest="action", required=True)
    cal.add_parser("import").add_argument("file")
    cal.add_parser("today")
    up = cal.add_parser("upcoming")
    up.add_argument("--days", type=int, default=7)
    mail = sub.add_parser("email").add_subparsers(dest="action", required=True)
    mail.add_parser("import").add_argument("file")
    mail.add_parser("list")
    mail.add_parser("search").add_argument("query")
    args = ap.parse_args(argv)

    daemon = Daemon(args.socket)
    try:
        if args.feed == "calendar" and args.action == "import":
            result = calendar_import(daemon, args.file)
        elif args.feed == "calendar":
            days = 1 if args.action == "today" else args.days
            result = {"events": calendar_query(daemon, days)}
        elif args.action == "import":
            result = email_import(daemon, args.file)
        elif args.action == "list":
            result = {"emails": panel_entries(daemon, *EMAIL_PANEL)}
        else:
            result = {"emails": email_search(daemon, args.query)}
    except FeedsError as exc:
        print(f"lmux-feeds: {exc}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(result, ensure_ascii=False))
    elif "count" in result:
        print(f"imported {result['count']} into panel {result['panel_id']}")
    else:
        for line in result.get("events", result.get("emails", [])):
            print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
