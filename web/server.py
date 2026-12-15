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
import http.server
import json
import os
import secrets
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
<body><main style="max-width:28rem;margin:4rem auto;padding:0 1rem">
<h1>lmux</h1>
<p>Paste the token printed where <code>web/server.py</code> was started.</p>
<form method="post" action="/login">
<input name="token" type="password" autocomplete="off" autofocus
       style="width:100%" aria-label="Token">
<p><button type="submit">Sign in</button></p>
</form>__ERROR__</main></body></html>
"""


# ── API handler ─────────────────────────────────────────────

class LmuxAPIHandler(http.server.SimpleHTTPRequestHandler):
    """HTTP handler that serves API endpoints and static files."""

    client = None  # Set by main()
    web_token = WEB_TOKEN  # Per-boot auth token (ISS-0018)
    extra_host = None  # a non-loopback --host, set by main()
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

    def _serve_index(self):
        """Serve the dashboard with the per-boot token injected same-origin."""
        filepath = os.path.join(WEB_DIR, "index.html")
        if not os.path.isfile(filepath):
            self.send_error(404)
            return
        with open(filepath, "rb") as f:
            body = f.read().replace(b"__LMUX_WEB_TOKEN__",
                                    self.web_token.encode())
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
    args = parser.parse_args()

    client = DaemonClient()
    LmuxAPIHandler.client = client
    if args.host not in LOOPBACK_NAMES:
        LmuxAPIHandler.extra_host = args.host

    server = ThreadedHTTPServer((args.host, args.port), LmuxAPIHandler)
    print(f"lmux web dashboard running at http://{args.host}:{args.port}",
          flush=True)
    print(f"Sign in with this token (scripts: header {WEB_TOKEN_HEADER}):\n"
          f"  {WEB_TOKEN}", flush=True)
    if args.host not in ("127.0.0.1", "::1", "localhost"):
        print(f"WARNING: web dashboard bound to non-loopback host "
              f"{args.host!r} — the dashboard has no TLS and the POST "
              f"token is bearer-only. Prefer --host 127.0.0.1.",
              file=sys.stderr)
    print("Press Ctrl+C to stop", flush=True)

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down...")
        server.shutdown()


if __name__ == "__main__":
    main()
