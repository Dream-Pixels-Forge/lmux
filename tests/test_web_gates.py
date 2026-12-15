#!/usr/bin/env python3
"""Web shippability gates — ISS-0021 (dashboard XSS) + ISS-0018 (traversal/CORS/auth).

Fast, daemon-free: exercises web/server.py over loopback HTTP with a stub
daemon client, and asserts on web/index.html content + esc() behavior via node.
"""
import http.client
import time
import os
import base64
import json
import re
import subprocess
import threading
import unittest
import urllib.parse
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
WEB_DIR = REPO / "web"
INDEX = WEB_DIR / "index.html"
APP = WEB_DIR / "app.js"  # the page's script (no inline script: CSP)

import sys
sys.path.insert(0, str(REPO / "web"))
sys.path.insert(0, str(REPO / "gui"))
import server as webserver


EVIL_NAMES = [
    '<img src=x onerror="PWNED">',
    '<script>alert(1)</script>',
    '"><script>alert(2)</script>',
    "'\"><svg onload=alert(3)>",
    '&<>"\'',
]


class _StubClient:
    def __init__(self):
        self.calls = []

    def send(self, command, args=None):
        self.calls.append((command, args or {}))
        return {"ok": True, "echo": command}

    def send_events(self, callback=None):
        import threading as _t
        return _t.Event()


def _start_server(stub):
    webserver.LmuxAPIHandler.client = stub
    # The real server's class: one thread per request (a terminal stream
    # stays open while its input arrives on other requests).
    httpd = webserver.ThreadedHTTPServer(("127.0.0.1", 0), webserver.LmuxAPIHandler)
    port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd, port


def _get(port, path, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    conn.request("GET", path, headers=headers or {})
    resp = conn.getresponse()
    body = resp.read()
    hdrs = dict(resp.getheaders())
    conn.close()
    return resp.status, hdrs, body


def _post(port, path, payload, headers=None):
    body = json.dumps(payload).encode()
    hdrs = {"Content-Type": "application/json",
            "Content-Length": str(len(body))}
    hdrs.update(headers or {})
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    conn.request("POST", path, body=body, headers=hdrs)
    resp = conn.getresponse()
    data = resp.read()
    h = dict(resp.getheaders())
    conn.close()
    return resp.status, h, data


def _extract_esc_source(html):
    m = re.search(r"function esc\(.*?\{.*?\n\}", html, re.S)
    return m.group(0) if m else ""


def _node_esc(payload):
    html = APP.read_text()
    m = re.search(r"function esc\(s\).*?return String\(s\).*?;\s*\}", html, re.S)
    if not m:
        return None
    js = m.group(0) + f"\nconsole.log(esc({json.dumps(payload)}));"
    out = subprocess.run(["node", "-e", js], capture_output=True,
                         text=True, timeout=10)
    assert out.returncode == 0, f"node failed: {out.stderr}"
    return out.stdout.rstrip("\n")


class TestDashboardXSS(unittest.TestCase):
    """ISS-0021: daemon-controlled strings must never hit innerHTML raw."""

    def test_escape_helper_exists(self):
        js = APP.read_text()
        self.assertIn("function esc(", js, "app.js must define an esc() helper")

    def test_escape_helper_escapes_all_five_chars(self):
        for evil in EVIL_NAMES:
            got = _node_esc(evil)
            self.assertIsNotNone(got, "esc() must be extractable for node eval")
            # Escaped output must contain no raw angle brackets: without
            # a literal < or > no tag (script/img/svg) can form, and any
            # event-handler text (e.g. onerror=) is inert without markup.
            self.assertNotIn("<", got, f"raw < in {got!r}")
            self.assertNotIn(">", got, f"raw > in {got!r}")
        # exact-entity check on the canonical nasty input
        self.assertEqual(_node_esc('&<>"\''),
                         "&amp;&lt;&gt;&quot;&#39;")

    def test_no_raw_daemon_interpolation_in_renderers(self):
        script = APP.read_text()
        # Every ${...} interpolation that touches daemon-controlled fields
        # (title/name/text/message/branch/status/error/id) must go through esc(.
        daemon_pat = re.compile(
            r"\$\{[^}]*\b(ws\.title|sf\.title|w\.title|w\.git_branch|"
            r"a\.name|a\.status|n\.text|n\.message|data\.error|pane\.id)\b[^}]*\}")
        for m in daemon_pat.finditer(script):
            self.assertIn("esc(", m.group(0),
                          f"raw daemon interpolation without esc(): {m.group(0)}")

    def test_evil_names_have_no_executable_markup_after_esc(self):
        for evil in EVIL_NAMES:
            esc = _node_esc(evil)
            self.assertIsNotNone(esc)
            self.assertNotRegex(esc, r"<(script|img|svg)\b",
                                f"escaped output must not contain executable markup: {esc!r}")


class TestWebServerGates(unittest.TestCase):
    """ISS-0018: traversal containment, no ACAO*, POST token auth."""

    CANARY = REPO / "canary_traversal.css"
    CANARY_TEXT = "CANARY-TRAVERSAL-PROBE-9f8e"

    @classmethod
    def setUpClass(cls):
        cls.CANARY.write_text(cls.CANARY_TEXT)

    @classmethod
    def tearDownClass(cls):
        cls.CANARY.unlink(missing_ok=True)

    def setUp(self):
        self.stub = _StubClient()
        self.httpd, self.port = _start_server(self.stub)

    def tearDown(self):
        self.httpd.shutdown()
        self.httpd.server_close()

    def test_traversal_plain_dotdot_blocked(self):
        status, _, body = _get(self.port, "/../canary_traversal.css")
        self.assertEqual(status, 404)
        self.assertNotIn(self.CANARY_TEXT.encode(), body,
                         "sibling file outside web/ must not be served")

    def test_traversal_encoded_dotdot_blocked(self):
        for bad in ("/%2e%2e/canary_traversal.css",
                    "/..%2fcanary_traversal.css",
                    "/%252e%252e/canary_traversal.css",
                    "/../../etc/hostname.css"):
            status, _, body = _get(self.port, bad)
            self.assertIn(status, (400, 403, 404),
                          f"{bad} must be rejected, got {status}")
            self.assertNotIn(self.CANARY_TEXT.encode(), body)

    def test_valid_asset_still_served(self):
        status, hdrs, body = _get(self.port, "/style.css")
        self.assertEqual(status, 200)
        self.assertIn("text/css", hdrs.get("Content-Type", ""))
        self.assertTrue(len(body) > 0)

    def test_no_acao_wildcard_on_json(self):
        _, hdrs, _ = _get(self.port, "/api/ping")
        lowered = {k.lower(): v for k, v in hdrs.items()}
        self.assertNotIn("access-control-allow-origin", lowered,
                         "same-origin only: ACAO:* must be gone")

    def test_post_without_token_rejected(self):
        status, _, data = _post(self.port, "/api/command",
                                {"command": "ping", "args": {}})
        self.assertIn(status, (401, 403), f"got {status}: {data!r}")
        self.assertEqual(self.stub.calls, [],
                         "unauthenticated POST must not reach the daemon")

    def test_post_with_wrong_token_rejected(self):
        status, _, _ = _post(self.port, "/api/command",
                             {"command": "ping", "args": {}},
                             headers={"X-Lmux-Token": "wrong-token"})
        self.assertIn(status, (401, 403))

    def test_post_with_valid_token_forwarded(self):
        token = webserver.LmuxAPIHandler.web_token
        self.assertTrue(token, "server must mint a per-boot token")
        status, _, data = _post(self.port, "/api/command",
                                {"command": "ping", "args": {}},
                                headers={"X-Lmux-Token": token})
        self.assertEqual(status, 200, data)
        self.assertEqual(self.stub.calls, [("ping", {})])
        self.assertEqual(json.loads(data).get("ok"), True)

    def test_post_token_in_body_accepted_no_query(self):
        token = webserver.LmuxAPIHandler.web_token
        status, _, _ = _post(self.port, "/api/command",
                             {"command": "ping", "args": {},
                              "token": token})
        self.assertEqual(status, 200)
        # query-string tokens must NOT authenticate (URL/token leak, N6 lesson)
        status, _, _ = _post(
            self.port, f"/api/command?token={token}",
            {"command": "ping", "args": {}})
        self.assertIn(status, (401, 403),
                      "token via query string must be rejected")

    def test_index_needs_sign_in_and_never_carries_the_token(self):
        """Another local user can reach the port: "/" must not hand them
        the token. Signed in, the page needs none either (the cookie
        authenticates), so it carries none."""
        token = webserver.LmuxAPIHandler.web_token
        status, _, body = _get(self.port, "/")
        self.assertEqual(status, 200)
        self.assertNotIn(token.encode(), body)
        self.assertIn(b'action="/login"', body)
        status, _, body = _get(self.port, "/",
                               headers={"Cookie": f"lmux_web={token}"})
        self.assertEqual(status, 200)
        self.assertIn(b'id="term"', body)
        self.assertNotIn(token.encode(), body)

class TestWebServerAccess(unittest.TestCase):
    """Phase 5 threat model, T1-T3: DNS rebinding, other local users,
    cross-port CSRF. Each refusal is checked where it matters: the
    daemon (stub) never sees the command."""

    def setUp(self):
        self.stub = _StubClient()
        self.httpd, self.port = _start_server(self.stub)
        self.token = webserver.LmuxAPIHandler.web_token

    def tearDown(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        webserver.LmuxAPIHandler.extra_host = None

    def _form(self, path, form, headers=None):
        body = urllib.parse.urlencode(form).encode()
        hdrs = {"Content-Type": "application/x-www-form-urlencoded",
                "Content-Length": str(len(body))}
        hdrs.update(headers or {})
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        conn.request("POST", path, body=body, headers=hdrs)
        resp = conn.getresponse()
        data = resp.read()
        h = dict(resp.getheaders())
        conn.close()
        return resp.status, h, data

    def test_dns_rebinding_host_is_refused_everywhere(self):
        evil = {"Host": f"attacker.example:{self.port}"}
        for path in ("/", "/api/workspaces", "/api/tree", "/api/events",
                     "/style.css"):
            status, _, body = _get(self.port, path, headers=evil)
            self.assertEqual(status, 421, path)
            self.assertNotIn(self.token.encode(), body)
        # Even holding the token, a rebound page cannot run a command.
        status, _, _ = _post(self.port, "/api/command",
                             {"command": "surface.send_text", "args": {}},
                             headers={**evil, "X-Lmux-Token": self.token})
        self.assertEqual(status, 421)
        self.assertEqual(self.stub.calls, [])

    def test_wrong_port_in_host_is_refused(self):
        status, _, _ = _get(self.port, "/",
                            headers={"Host": f"127.0.0.1:{self.port + 1}"})
        self.assertEqual(status, 421)

    def test_loopback_names_are_accepted(self):
        for host in (f"127.0.0.1:{self.port}", f"localhost:{self.port}",
                     f"[::1]:{self.port}"):
            status, _, _ = _get(self.port, "/api/ping", headers={"Host": host})
            self.assertEqual(status, 200, host)

    def test_api_reads_need_the_token(self):
        for path in ("/api/workspaces", "/api/tree", "/api/agents",
                     "/api/notifications"):
            status, _, _ = _get(self.port, path)
            self.assertEqual(status, 401, path)
        self.assertEqual(self.stub.calls, [])
        status, _, _ = _get(self.port, "/api/workspaces",
                            headers={"X-Lmux-Token": self.token})
        self.assertEqual(status, 200)
        status, _, _ = _get(self.port, "/api/workspaces",
                            headers={"Cookie": f"other=1; lmux_web={self.token}"})
        self.assertEqual(status, 200)

    def test_sign_in_sets_a_strict_http_only_cookie(self):
        status, _, body = self._form("/login", {"token": "nope"})
        self.assertEqual(status, 401)
        self.assertNotIn(self.token.encode(), body)
        status, hdrs, _ = self._form("/login", {"token": self.token})
        self.assertEqual(status, 303)
        cookie = hdrs.get("Set-Cookie", "")
        self.assertIn(f"lmux_web={self.token}", cookie)
        for attr in ("HttpOnly", "SameSite=Strict", "Path=/"):
            self.assertIn(attr, cookie)

    def test_cross_origin_post_is_refused_even_with_the_cookie(self):
        """Cookies are not scoped by port: a page on another localhost
        port posts with ours. Its Origin gives it away."""
        cookie = {"Cookie": f"lmux_web={self.token}"}
        status, _, _ = _post(self.port, "/api/command",
                             {"command": "ping", "args": {}},
                             headers={**cookie, "Origin": "http://127.0.0.1:9"})
        self.assertEqual(status, 403)
        self.assertEqual(self.stub.calls, [])
        status, _, _ = _post(self.port, "/api/command",
                             {"command": "ping", "args": {}},
                             headers={**cookie,
                                      "Origin": f"http://127.0.0.1:{self.port}"})
        self.assertEqual(status, 200)
        self.assertEqual(self.stub.calls, [("ping", {})])
        status, _, _ = self._form("/login", {"token": self.token},
                                  headers={"Origin": "http://evil.example"})
        self.assertEqual(status, 403)

    def test_explicit_host_is_accepted(self):
        webserver.LmuxAPIHandler.extra_host = "box.tailnet.ts.net"
        status, _, _ = _get(self.port, "/api/ping",
                            headers={"Host": f"box.tailnet.ts.net:{self.port}"})
        self.assertEqual(status, 200)




class TestWebClientPage(unittest.TestCase):
    """Phase 5.2 (THREAT-MODEL.md T6, T7): the page runs only scripts from
    this origin, cannot be framed, and loads nothing from elsewhere."""

    def setUp(self):
        self.stub = _StubClient()
        self.httpd, self.port = _start_server(self.stub)

    def tearDown(self):
        self.httpd.shutdown()
        self.httpd.server_close()

    def test_no_inline_script_or_handlers(self):
        html = INDEX.read_text()
        for tag in re.findall(r"<script\b[^>]*>", html):
            self.assertRegex(tag, r'\bsrc="(vendor/xterm/[\w.-]+\.js|app\.js)"', tag)
        self.assertNotRegex(html, r"<script\b[^>]*>\s*[^<\s]", "inline script")
        self.assertNotRegex(html, r"\son[a-z]+\s*=", "inline event handler")
        self.assertNotRegex(html, r"(src|href)=\"(https?:)?//", "nothing from another origin")

    def test_security_headers_on_every_response(self):
        for path, hdrs in (("/", {}), ("/style.css", {}), ("/api/ping", {}),
                           ("/nope", {}), ("/api/tree", {})):
            status, h, _ = _get(self.port, path, headers=hdrs)
            csp = h.get("Content-Security-Policy", "")
            self.assertEqual(csp, webserver.CSP, f"{path} ({status})")
            self.assertEqual(h.get("X-Frame-Options"), "DENY", path)
            self.assertEqual(h.get("X-Content-Type-Options"), "nosniff", path)
            # Not no-referrer: under it browsers send "Origin: null" on
            # form POSTs, and the Origin check refused the sign-in form.
            self.assertEqual(h.get("Referrer-Policy"), "same-origin", path)
        script_src = re.search(r"script-src ([^;]*)", webserver.CSP).group(1)
        self.assertEqual(script_src.strip(), "'self'", "no inline or eval'd script")
        self.assertIn("frame-ancestors 'none'", webserver.CSP)

    def test_vendored_terminal_is_served_from_here(self):
        for path, kind in (("/vendor/xterm/xterm.js", "javascript"),
                           ("/vendor/xterm/addon-fit.js", "javascript"),
                           ("/vendor/xterm/xterm.css", "css"),
                           ("/app.js", "javascript")):
            status, h, body = _get(self.port, path)
            self.assertEqual(status, 200, path)
            self.assertIn(kind, h.get("Content-Type", ""), path)
            self.assertTrue(body)
        # No clipboard or links addon is vendored (T6).
        names = sorted(p.name for p in (WEB_DIR / "vendor" / "xterm").iterdir())
        self.assertEqual(names, ["LICENSE", "README.md", "addon-fit.js", "xterm.css", "xterm.js"])

    def test_terminal_output_never_becomes_html(self):
        js = APP.read_text()
        term = js[js.index("// ── Terminal"):]
        self.assertNotIn("innerHTML", term)
        self.assertIn("term.write(b64decode(e.data))", term)


class TestListenPolicy(unittest.TestCase):
    """THREAT-MODEL.md D1/T5: loopback; beyond it only Tailscale, or an
    explicit --insecure-listen."""

    def test_policy(self):
        ok = webserver.listen_allowed
        for host in ("127.0.0.1", "localhost", "::1"):
            self.assertEqual(ok(host), (True, "loopback"), host)
        for host in ("100.101.102.103", "100.64.0.1", "fd7a:115c:a1e0::1"):
            self.assertEqual(ok(host), (True, "tailscale"), host)
        for host in ("0.0.0.0", "192.168.1.5", "10.0.0.2", "100.128.0.1", "::",
                     "box.example", "fd00::1"):
            allowed, why = ok(host)
            self.assertFalse(allowed, host)
            self.assertIn("insecure-listen", why)
            self.assertEqual(ok(host, insecure=True), (True, "insecure"), host)

    def test_main_refuses_a_lan_address(self):
        r = subprocess.run([sys.executable, str(WEB_DIR / "server.py"), "--host", "0.0.0.0",
                            "--port", "0"], capture_output=True, text=True, timeout=20)
        self.assertEqual(r.returncode, 2)
        self.assertIn("refusing to listen on 0.0.0.0", r.stderr)


def _sse_events(resp):
    """Yield (event, data) from a server-sent-events response."""
    event, data = "message", []
    while True:
        line = resp.fp.readline()
        if not line:
            return
        line = line.decode().rstrip("\r\n")
        if line.startswith(":"):
            continue
        if not line:
            if data:
                yield event, "\n".join(data)
            event, data = "message", []
        elif line.startswith("event: "):
            event = line[7:]
        elif line.startswith("data: "):
            data.append(line[6:])
        elif line == "data:":
            data.append("")


LMUX_BIN = REPO / "build" / "lmux"


@unittest.skipUnless(LMUX_BIN.exists(), "needs build/lmux")
class TestWebTerminal(unittest.TestCase):
    """A pane in the browser: the dashboard attaches to it as a stream
    (pane.attach mode "stream") next to any other view."""

    @classmethod
    def setUpClass(cls):
        import tempfile
        from daemon_client import DaemonClient
        cls.tmp = Path(tempfile.mkdtemp(prefix="lmux-webterm-"))
        cls.sock = cls.tmp / "lmux.sock"
        env = dict(os.environ, HOME=str(cls.tmp), XDG_RUNTIME_DIR=str(cls.tmp),
                   XDG_CONFIG_HOME=str(cls.tmp / "c"), XDG_DATA_HOME=str(cls.tmp / "d"),
                   SHELL="/bin/sh", PS1="$ ")
        env.pop("LMUX_HTTP_PORT", None)
        cls.daemon = subprocess.Popen([str(LMUX_BIN), "--socket", str(cls.sock), "daemon"],
                                      env=env, stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL)
        deadline = time.time() + 10
        while not cls.sock.exists() and time.time() < deadline:
            time.sleep(0.05)
        time.sleep(0.3)
        cls.client = DaemonClient(str(cls.sock))

    @classmethod
    def tearDownClass(cls):
        cls.daemon.terminate()
        cls.daemon.wait(5)
        import shutil
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self):
        self.httpd, self.port = _start_server(self.client)
        self.token = webserver.LmuxAPIHandler.web_token
        self.cookie = {"Cookie": f"lmux_web={self.token}"}

    def tearDown(self):
        self.httpd.shutdown()
        self.httpd.server_close()

    def _pane(self):
        status, _, body = _get(self.port, "/api/panes", headers=self.cookie)
        self.assertEqual(status, 200)
        panes = json.loads(body)["result"]["panes"]
        self.assertTrue(panes)
        return panes[0]["id"]

    def _open(self, pane):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        conn.request("GET", f"/api/term/stream?pane_id={pane}", headers=self.cookie)
        resp = conn.getresponse()
        self.assertEqual(resp.status, 200)
        self.assertEqual(resp.getheader("Content-Type"), "text/event-stream")
        events = _sse_events(resp)
        kind, sid = next(events)
        self.assertEqual(kind, "session")
        return conn, events, sid

    def _post(self, path, body, headers=None):
        return _post(self.port, path, body, headers={**self.cookie, **(headers or {})})

    def _until(self, events, needle, timeout=8):
        seen = b""
        deadline = time.time() + timeout
        for kind, data in events:
            if kind == "out":
                seen += base64.b64decode(data)
            if needle in seen or time.time() > deadline:
                break
        return seen

    def test_type_read_and_resize_through_the_browser(self):
        conn, events, sid = self._open(self._pane())
        try:
            status, _, _ = self._post("/api/term/input",
                                      {"session": sid, "data": base64.b64encode(
                                          b"echo WEB_$((40+2))\n").decode()})
            self.assertEqual(status, 200)
            self.assertIn(b"WEB_42", self._until(events, b"WEB_42"))
            status, _, _ = self._post("/api/term/resize", {"session": sid, "cols": 101, "rows": 33})
            self.assertEqual(status, 200)
            time.sleep(0.3)
            self._post("/api/term/input", {"session": sid, "data": base64.b64encode(
                b"stty size\n").decode()})
            self.assertIn(b"33 101", self._until(events, b"33 101"))
        finally:
            conn.close()

    def test_strangers_cannot_type(self):
        conn, events, sid = self._open(self._pane())
        frame = {"session": sid, "data": base64.b64encode(b"echo NOPE\n").decode()}
        try:
            status, _, _ = _post(self.port, "/api/term/input", frame)  # no cookie
            self.assertEqual(status, 401)
            status, _, _ = self._post("/api/term/input", frame,
                                      headers={"Origin": "http://evil.example"})
            self.assertEqual(status, 403)
            status, _, _ = self._post("/api/term/input", {**frame, "session": "guess"})
            self.assertEqual(status, 404)
            status, _, _ = _get(self.port, f"/api/term/stream?pane_id=1")  # no cookie
            self.assertEqual(status, 401)
            status, _, _ = self._post("/api/term/resize", {"session": sid, "cols": 0, "rows": 5})
            self.assertEqual(status, 400)
        finally:
            conn.close()

    def test_a_missing_pane_is_a_404_not_a_stream(self):
        status, _, _ = _get(self.port, "/api/term/stream?pane_id=987654", headers=self.cookie)
        self.assertEqual(status, 404)
        status, _, _ = _get(self.port, "/api/term/stream?pane_id=x", headers=self.cookie)
        self.assertEqual(status, 400)


LMUX = REPO / "build" / "lmux"


@unittest.skipUnless(LMUX.exists(), "needs build/lmux")
class TestLmuxWebFindsItsOwnDashboard(unittest.TestCase):
    """`lmux web` used to try web/server.py in the current directory
    first: run inside a cloned repository, it ran that repository's
    script. It only looks next to its own binary now."""

    def test_a_server_py_in_the_current_directory_is_not_run(self):
        import shutil
        import tempfile
        tmp = Path(tempfile.mkdtemp(prefix="lmux-web-cwd-"))
        self.addCleanup(shutil.rmtree, tmp, True)
        (tmp / "bin").mkdir()
        shutil.copy2(LMUX, tmp / "bin" / "lmux")  # a prefix with no dashboard
        project = tmp / "cloned-repo"
        (project / "web").mkdir(parents=True)
        marker = tmp / "planted-script-ran"
        (project / "web" / "server.py").write_text(
            f"open({str(marker)!r}, 'w').close()\n")
        r = subprocess.run([str(tmp / "bin" / "lmux"), "web", "--port", "0"],
                           cwd=project, capture_output=True, text=True, timeout=20)
        self.assertFalse(marker.exists(), "lmux web ran ./web/server.py")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("cannot find web/server.py", r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
