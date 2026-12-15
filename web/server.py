"""lmux web dashboard — lightweight HTTP API + static file server.

Usage:
    python3 web/server.py [--port 8080] [--host 127.0.0.1]

Endpoints:
    GET  /api/tree          — workspace/surface/pane tree
    GET  /api/workspaces    — workspace list
    GET  /api/events        — SSE event stream
    POST /api/command       — execute daemon command
    GET  /api/agents        — list agents
    GET  /api/notifications — list notifications
    GET  /                  — dashboard UI
"""
import base64
import http.server
import ipaddress
import json
import os
import secrets
import socket
import struct
import sys
import socketserver
import threading
import time
import urllib.parse
import urllib.request

# Add parent dir for daemon_client import
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gui"))
from daemon_client import DaemonClient


# ── Configuration ───────────────────────────────────────────

DEFAULT_PORT = 8080
DEFAULT_HOST = "127.0.0.1"
WEB_DIR = os.path.realpath(os.path.dirname(os.path.abspath(__file__)))

# ISS-0018: per-boot token authorizing POST /api/command (loopback-CSRF
# defense once ACAO:* is dropped). Dashboard JS learns it same-origin via
# the meta tag injected into index.html at serve time; cross-origin pages
# cannot read it (no ACAO header). Accepted via header or JSON body only —
# never via query string (URLs leak to logs/history, N6 lesson).
WEB_TOKEN = secrets.token_hex(32)
WEB_TOKEN_HEADER = "X-Lmux-Token"
WEB_COOKIE = "lmux_web"

# Every response: scripts and styles from this origin only (no inline
# script: web/app.js), never framed, no referrer. 'unsafe-inline' styles
# because xterm.js sizes its rows with a <style> element; the page holds
# no secret for CSS to leak, and images/fonts/connections stay same-origin.
CSP = ("default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
       "img-src 'self' data:; font-src 'self'; connect-src 'self'; "
       "object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'")

# Web terminal sessions (THREAT-MODEL.md T8): each is a stream attach to
# the daemon (pane.attach mode "stream"), opened by GET /api/term/stream
# and fed by POST /api/term/input and /api/term/resize.
TERM_MAX_SESSIONS = 16
TERM_MAX_INPUT = 64 * 1024
_term_sessions = {}            # session id -> (socket, lock)
_term_lock = threading.Lock()

# Who may listen beyond loopback (THREAT-MODEL.md D1/T5): Tailscale's
# addresses (its network encrypts and authenticates), or anything with an
# explicit --insecure-listen.
TAILSCALE_NETS = (ipaddress.ip_network("100.64.0.0/10"),
                  ipaddress.ip_network("fd7a:115c:a1e0::/48"))


def listen_allowed(host, insecure=False):
    """(allowed, why) for binding the dashboard to `host`."""
    if host in LOOPBACK_NAMES:
        return True, "loopback"
    try:
        ip = ipaddress.ip_address(host.strip("[]"))
    except ValueError:
        ip = None
    if ip is not None and any(ip in n for n in TAILSCALE_NETS):
        return True, "tailscale"
    if insecure:
        return True, "insecure"
    return False, ("not loopback or a Tailscale address; reach the dashboard "
                   "through SSH (ssh -L) or Tailscale instead, or pass "
                   "--insecure-listen to serve plain HTTP on this address")
LOOPBACK_NAMES = ("127.0.0.1", "localhost", "::1")

# Who may use the dashboard:
#  * Host must name this server (loopback, or the --host given). A page on
#    attacker.example that rebinds its name to 127.0.0.1 sends
#    "Host: attacker.example": refused, so it can read nothing (DNS
#    rebinding used to get the token from "/" and run commands).
#  * Every /api/* request needs the token: the X-Lmux-Token header (scripts)
#    or the cookie set by signing in with it. "/" only shows the page to a
#    signed-in browser; anyone else gets the sign-in form. The token is
#    printed where the server was started, not served: another local user
#    who can reach the port cannot read it.
#  * A POST must come from this origin (Origin header): cookies are not
#    scoped by port, so a page on another localhost port would otherwise
#    send ours along.

SIGN_IN_PAGE = """<!DOCTYPE html>
<html lang="en"><head><meta charset="UTF-8"><title>lmux</title>
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<link rel="stylesheet" href="/style.css"></head>
<body><main class="sign-in">
<h1>lmux</h1>
<p>Paste the token printed where <code>web/server.py</code> was started.</p>
<form method="post" action="/login">
<input name="token" type="password" autocomplete="off" autofocus
       aria-label="Token">
<p><button type="submit">Sign in</button></p>
</form>__ERROR__</main></body></html>
"""


# ── API handler ─────────────────────────────────────────────

class LmuxAPIHandler(http.server.SimpleHTTPRequestHandler):
    """HTTP handler that serves API endpoints and static files."""

    client = None  # Set by main()
    web_token = WEB_TOKEN  # Per-boot auth token (ISS-0018)
    extra_host = None  # a non-loopback --host, set by main()
    # T8: a connection that sends nothing for 30 s is dropped (a stalled or
    # idle client cannot hold a thread). Terminal streams send a keepalive
    # every 15 s, so they stay open while the browser reads.
    timeout = 30
    eventslients = []  # SSE client connections

    # ── who may ask ──────────────────────────────────────────

    def _host_ok(self):
        """The Host header names this server: a known name, our port."""
        host = self.headers.get("Host", "")
        port = str(self.server.server_address[1])
        if host.startswith("["):  # [::1]:port
            name, _, rest = host[1:].partition("]")
            hport = rest[1:] if rest.startswith(":") else ""
        elif ":" in host:
            name, _, hport = host.rpartition(":")
        else:
            name, hport = host, ""
        if hport != port:
            return False
        return name in LOOPBACK_NAMES or (self.extra_host is not None
                                          and name == self.extra_host)

    def _origin_ok(self):
        """A browser's POST names its origin: it must be this server."""
        origin = self.headers.get("Origin")
        if origin is None:
            return True  # not a browser (curl, scripts): the token decides
        return origin == "http://" + self.headers.get("Host", "")

    def _cookie_token(self):
        for part in self.headers.get("Cookie", "").split(";"):
            name, _, value = part.strip().partition("=")
            if name == WEB_COOKIE:
                return value
        return ""

    def _authed(self, body_token=""):
        presented = (self.headers.get(WEB_TOKEN_HEADER) or body_token
                     or self._cookie_token())
        return bool(presented) and secrets.compare_digest(
            str(presented), self.web_token)

    def _refuse_host(self):
        self.send_error(421, "Misdirected Request",
                        "this server answers to its own host names only")

    def do_GET(self):
        if not self._host_ok():
            return self._refuse_host()
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path

        if (path.startswith("/api/") and path != "/api/ping"
                and not self._authed()):
            self._json_response({"ok": False, "error": "unauthorized"}, 401)
            return
        if path == "/api/tree":
            self._json_response(self._api_tree())
        elif path == "/api/workspaces":
            self._json_response(self._api_workspaces())
        elif path == "/api/events":
            self._handle_sse()
        elif path == "/api/agents":
            self._json_response(self._api_agents())
        elif path == "/api/notifications":
            self._json_response(self._api_notifications())
        elif path == "/api/panes":
            self._json_response(self._api_panes())
        elif path == "/api/term/stream":
            self._term_stream(urllib.parse.parse_qs(parsed.query))
        elif path == "/api/ping":
            self._json_response({"ok": True, "version": "1.2.0"})
        elif path == "/" or path == "/index.html":
            if self._authed():
                self._serve_index()
            else:
                self._serve_sign_in()
        elif path.endswith(".css"):
            self._serve_file(path.lstrip("/"), "text/css")
        elif path.endswith(".js"):
            self._serve_file(path.lstrip("/"), "application/javascript")
        elif path.endswith(".svg"):
            self._serve_file(path.lstrip("/"), "image/svg+xml")
        else:
            self.send_error(404)

    def do_POST(self):
        if not self._host_ok():
            return self._refuse_host()
        if not self._origin_ok():
            self._json_response({"ok": False, "error": "cross-origin"}, 403)
            return
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path == "/login":
            self._sign_in()
            return
        if parsed.path in ("/api/term/input", "/api/term/resize"):
            self._term_post(parsed.path)
            return
        if parsed.path == "/api/command":
            content_length = int(self.headers.get("Content-Length", 0))
            body = self.rfile.read(content_length)
            try:
                data = json.loads(body)
            except json.JSONDecodeError:
                self._json_response({"ok": False, "error": "Invalid JSON"}, 400)
                return
            if not isinstance(data, dict):
                self._json_response({"ok": False, "error": "Invalid JSON"}, 400)
                return
            if not self._check_post_token(data):
                self._json_response({"ok": False, "error": "unauthorized"}, 401)
                return
            try:
                command = data.get("command", "")
                args = data.get("args", {})
                result = self.client.send(command, args)
                self._json_response(result)
            except Exception as e:
                self._json_response({"ok": False, "error": str(e)}, 500)
        else:
            self.send_error(404)

    def _check_post_token(self, data):
        """ISS-0018: the per-boot token, via header, JSON body or the
        sign-in cookie. Query-string tokens are never accepted (URLs
        leak). compare_digest against timing attacks."""
        return self._authed(str(data.get("token", "")))

    def _sign_in(self):
        """POST /login with the token: set the cookie, go to the page."""
        length = min(int(self.headers.get("Content-Length", 0) or 0), 4096)
        raw = self.rfile.read(length).decode("utf-8", "replace")
        token = (urllib.parse.parse_qs(raw).get("token") or [""])[0].strip()
        if not token or not secrets.compare_digest(token, self.web_token):
            self._serve_sign_in(401, '<p role="alert">That is not the token.</p>')
            return
        self.send_response(303)
        self.send_header("Location", "/")
        self.send_header("Set-Cookie", f"{WEB_COOKIE}={self.web_token}; "
                                       "HttpOnly; SameSite=Strict; Path=/")
        self.send_header("Content-Length", "0")
        self.end_headers()

    def _serve_sign_in(self, status=200, error=""):
        body = SIGN_IN_PAGE.replace("__ERROR__", error).encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _json_response(self, data, status=200):
        """Send JSON response (same-origin only — no CORS headers, ISS-0018)."""
        body = json.dumps(data).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        self.wfile.write(body)

    def end_headers(self):
        """Security headers on every response, errors included."""
        self.send_header("Content-Security-Policy", CSP)
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("X-Frame-Options", "DENY")
        # same-origin, not no-referrer: under no-referrer browsers send
        # "Origin: null" on form POSTs, which the Origin check refuses.
        self.send_header("Referrer-Policy", "same-origin")
        super().end_headers()

    def _serve_index(self):
        """The dashboard (signed-in browsers only). It carries no token:
        the sign-in cookie authenticates its requests."""
        filepath = os.path.join(WEB_DIR, "index.html")
        if not os.path.isfile(filepath):
            self.send_error(404)
            return
        with open(filepath, "rb") as f:
            body = f.read()
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _serve_file(self, filename, content_type):
        """Serve a static file from the web directory.

        ISS-0018: unquote first (so %2e%2e is caught too), then resolve
        and contain within WEB_DIR — plain or encoded .. escapes 404.
        """
        raw = urllib.parse.unquote(filename)
        target = os.path.realpath(os.path.join(WEB_DIR, raw))
        try:
            inside = os.path.commonpath([WEB_DIR, target]) == WEB_DIR
        except ValueError:
            inside = False
        if not inside or not os.path.isfile(target):
            self.send_error(404)
            return
        with open(target, "rb") as f:
            body = f.read()
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _handle_sse(self):
        """Handle Server-Sent Events stream."""
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Connection", "keep-alive")
        self.end_headers()

        # Send initial keepalive
        self.wfile.write(b": keepalive\n\n")
        self.wfile.flush()

        # Subscribe to daemon events
        stop_event = threading.Event()

        def on_event(evt):
            try:
                data = json.dumps(evt)
                self.wfile.write(f"data: {data}\n\n".encode())
                self.wfile.flush()
            except Exception:
                stop_event.set()

        stop = self.client.send_events(callback=on_event)

        # Keep connection alive until client disconnects
        try:
            while not stop_event.is_set():
                time.sleep(1)
                try:
                    self.wfile.write(b": ping\n\n")
                    self.wfile.flush()
                except Exception:
                    break
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            if stop:
                stop.set()

    def _api_tree(self):
        """Get workspace tree."""
        return self.client.send("tree")

    def _api_workspaces(self):
        """Get workspace list."""
        return self.client.send("workspace.list")

    def _api_agents(self):
        """Get agent list."""
        return self.client.send("agent.list")

    def _api_panes(self):
        """Every pane, with its workspace's title, for the terminal picker."""
        wss = self.client.send("workspace.list") or {}
        out = []
        for ws in (wss.get("result") or {}).get("workspaces", []):
            r = self.client.send("pane.list", {"workspace_id": str(ws.get("id"))}) or {}
            for p in (r.get("result") or {}).get("panes", []):
                out.append({"id": p.get("id"), "workspace_id": ws.get("id"),
                            "workspace": ws.get("title", ""),
                            "surface_id": p.get("surface_id")})
        return {"ok": True, "result": {"panes": out}}

    # ── web terminal ────────────────────────────────────────

    def _daemon_socket(self):
        path = getattr(self.client, "path", None)
        if not path:
            raise OSError("no daemon socket")
        verify = getattr(self.client, "_verify_socket", None)
        if verify:
            verify()  # ours, and a socket: the same check the client makes
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(10)
        s.connect(path)
        return s

    def _term_stream(self, query):
        """GET /api/term/stream?pane_id=N: the pane as server-sent events.
        First `session` (the id for input and resize), then `out` (base64
        output) until `end`."""
        pane = (query.get("pane_id") or [""])[0]
        if not pane.isdigit():
            self._json_response({"ok": False, "error": "pane_id"}, 400)
            return
        with _term_lock:
            busy = len(_term_sessions) >= TERM_MAX_SESSIONS
        if busy:
            self._json_response({"ok": False, "error": "too many terminals"}, 503)
            return
        try:
            d = self._daemon_socket()
            d.sendall((json.dumps({"cmd": "pane.attach",
                                   "args": {"pane_id": pane, "mode": "stream"}})
                       + "\n").encode())
            line = b""
            while not line.endswith(b"\n") and len(line) < 65536:
                ch = d.recv(1)
                if not ch:
                    break
                line += ch
            reply = json.loads(line or b"{}")
        except (OSError, ValueError) as e:
            self._json_response({"ok": False, "error": f"daemon: {e}"}, 502)
            return
        if not reply.get("ok") or (reply.get("result") or {}).get("transport") != "stream":
            d.close()
            self._json_response({"ok": False, "error": reply.get("error", "attach failed")}, 404)
            return
        sid = secrets.token_urlsafe(24)
        with _term_lock:
            _term_sessions[sid] = (d, threading.Lock())
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(f"event: session\ndata: {sid}\n\n".encode())
            self.wfile.flush()
            d.settimeout(15)
            while True:
                try:
                    chunk = d.recv(16384)
                except socket.timeout:
                    self.wfile.write(b": ping\n\n")  # notice a gone browser
                    self.wfile.flush()
                    continue
                if not chunk:
                    self.wfile.write(b"event: end\ndata: \n\n")
                    self.wfile.flush()
                    break
                self.wfile.write(b"event: out\ndata: " + base64.b64encode(chunk) + b"\n\n")
                self.wfile.flush()
        except (OSError, ValueError):
            pass  # the browser went away
        finally:
            with _term_lock:
                _term_sessions.pop(sid, None)
            try:
                d.close()
            except OSError:
                pass

    def _term_post(self, path):
        """POST /api/term/input {session, data: base64} or
        /api/term/resize {session, cols, rows}."""
        length = min(int(self.headers.get("Content-Length", 0) or 0), TERM_MAX_INPUT * 2)
        try:
            data = json.loads(self.rfile.read(length) or b"{}")
        except ValueError:
            data = None
        if not isinstance(data, dict):
            self._json_response({"ok": False, "error": "Invalid JSON"}, 400)
            return
        if not self._check_post_token(data):
            self._json_response({"ok": False, "error": "unauthorized"}, 401)
            return
        with _term_lock:
            entry = _term_sessions.get(str(data.get("session", "")))
        if not entry:
            self._json_response({"ok": False, "error": "no such terminal"}, 404)
            return
        sock, lock = entry
        try:
            if path == "/api/term/input":
                raw = base64.b64decode(str(data.get("data", "")), validate=True)
                if len(raw) > TERM_MAX_INPUT:
                    self._json_response({"ok": False, "error": "too much input"}, 413)
                    return
                frame = b"D" + struct.pack(">I", len(raw)) + raw
            else:
                cols, rows = int(data.get("cols", 0)), int(data.get("rows", 0))
                if not (0 < cols <= 1000 and 0 < rows <= 1000):
                    self._json_response({"ok": False, "error": "size"}, 400)
                    return
                frame = b"R" + struct.pack(">HH", cols, rows)
            with lock:
                sock.sendall(frame)
        except (ValueError, TypeError):
            self._json_response({"ok": False, "error": "bad request"}, 400)
            return
        except OSError:
            self._json_response({"ok": False, "error": "terminal closed"}, 410)
            return
        self._json_response({"ok": True})

    def _api_notifications(self):
        """Get notification list."""
        return self.client.send("notification.list")

    def log_message(self, format, *args):
        """Suppress default HTTP logging."""
        pass


# ── Threaded server ─────────────────────────────────────────

class ThreadedHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    """HTTP server that handles each request in a new thread."""
    daemon_threads = True
    allow_reuse_address = True


# ── Main ────────────────────────────────────────────────────

def main():
    import argparse
    parser = argparse.ArgumentParser(description="lmux web dashboard")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--host", default=DEFAULT_HOST)
    parser.add_argument("--insecure-listen", action="store_true",
                        help="allow a non-loopback, non-Tailscale --host "
                             "(plain HTTP: anyone on that network can watch)")
    args = parser.parse_args()

    allowed, why = listen_allowed(args.host, args.insecure_listen)
    if not allowed:
        print(f"lmux web: refusing to listen on {args.host}: {why}", file=sys.stderr)
        sys.exit(2)

    client = DaemonClient()
    LmuxAPIHandler.client = client
    if args.host not in LOOPBACK_NAMES:
        LmuxAPIHandler.extra_host = args.host

    server = ThreadedHTTPServer((args.host, args.port), LmuxAPIHandler)
    print(f"lmux web dashboard running at http://{args.host}:{args.port}",
          flush=True)
    print(f"Sign in with this token (scripts: header {WEB_TOKEN_HEADER}):\n"
          f"  {WEB_TOKEN}", flush=True)
    if why == "insecure":
        print(f"WARNING: serving plain HTTP on {args.host!r}: anyone on that "
              f"network can read the terminals and the sign-in token. "
              f"Prefer 127.0.0.1 with ssh -L, or a Tailscale address.",
              file=sys.stderr)
    print("Press Ctrl+C to stop", flush=True)

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down...")
        server.shutdown()


if __name__ == "__main__":
    main()
