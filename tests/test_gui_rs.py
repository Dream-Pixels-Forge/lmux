#!/usr/bin/env python3
"""End-to-end tests of the Rust GUI (gui-rs/, lmux-gtk) under Xvfb.

A private daemon, the GUI attached to it on a virtual display, keys sent
with xdotool, and every result checked in the daemon's own state:

  * typing reaches the attached pane (pane.attach + focus);
  * Ctrl+Shift+E / D split the focused pane, even while a terminal has the
    keyboard (the GTK3 GUI lost such keys to VTE);
  * Ctrl+Shift+T / W add and close a tab, and focus comes back to a pane;
  * Ctrl+Shift+arrows move focus to the pane on that side;
  * Ctrl+Shift+X closes the focused pane;
  * Ctrl+Shift+U goes to the agent waiting on the user, in another workspace;
  * Ctrl+Shift+Z zooms the focused pane (its terminal gets the whole tab);
  * Ctrl+K opens the palette: "split below" + Enter splits;
  * the font set in the daemon's config is the terminals' font, and the
    settings dialog (Ctrl+,) saves a change through config.set;
  * a task's card shows its +/- line counts, and Ctrl+Shift+G shows its diff
    (checked by colour: the dialog draws added lines green);
  * with no daemon running, the GUI starts one (as the GTK3 GUI does);
  * startup with 10 panes stays under the 300 ms budget (release build);
  * through a link that cannot pass fds (what an SSH tunnel is), panes are
    attached as a stream; losing the link and getting it back loses no
    agent (Phase 5 acceptance, THREAT-MODEL.md T16).

Skipped when lmux-gtk, build/lmux, Xvfb or xdotool is missing.

    python3 tests/test_gui_rs.py [-v]
    LMUX_GTK=path/to/lmux-gtk python3 tests/test_gui_rs.py
    LMUX_GUI_SHOTS=DIR python3 tests/test_gui_rs.py   # keep screenshots in DIR
"""

import json
import os
import re
import shutil
import sys
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LMUX = ROOT / "build" / "lmux"


def gui_binary():
    if os.environ.get("LMUX_GTK"):
        return Path(os.environ["LMUX_GTK"])
    # The newer of the release and debug builds: a stale one would test old code.
    built = [p for p in (ROOT / "gui-rs" / "target" / k / "lmux-gtk" for k in ("release", "debug"))
             if p.exists()]
    return max(built, key=lambda p: p.stat().st_mtime) if built else None


GUI = gui_binary()
MISSING = [n for n, ok in (("lmux-gtk", GUI and GUI.exists()), ("build/lmux", LMUX.exists()),
                           ("Xvfb", shutil.which("Xvfb")), ("xdotool", shutil.which("xdotool")))
           if not ok]


@unittest.skipIf(MISSING, f"needs {', '.join(MISSING)}")
class TestRustGui(unittest.TestCase):

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="lmux-gui-rs-"))
        home = self.tmp / "home"
        (home / ".config").mkdir(parents=True)
        (home / ".local" / "share" / "lmux").mkdir(parents=True)
        self.sock = self.tmp / "lmux.sock"
        self.display = f":{90 + os.getpid() % 50}"
        self.env = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home / ".config"),
                        XDG_DATA_HOME=str(home / ".local" / "share"), XDG_RUNTIME_DIR=str(self.tmp),
                        SHELL="/bin/sh", DISPLAY=self.display, GDK_BACKEND="x11",
                        NO_AT_BRIDGE="1", PS1="$ ")
        self.env.pop("LMUX_HTTP_PORT", None)
        self.procs = []
        self.spawn(["Xvfb", self.display, "-screen", "0", "1400x900x24"])
        self.spawn([str(LMUX), "--socket", str(self.sock), "daemon"])
        self.wait(lambda: self.sock.exists(), "daemon socket")
        time.sleep(0.3)
        self.ws = self.cmd("workspace.list")["workspaces"][0]["id"]

    def tearDown(self):
        for p in reversed(self.procs):
            p.terminate()
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def spawn(self, argv):
        p = subprocess.Popen(argv, env=self.env, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        self.procs.append(p)
        return p

    def wait(self, pred, what, timeout=10.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if pred():
                return
            time.sleep(0.1)
        self.save_shot(f"timeout-{self._testMethodName}")
        self.fail(f"timed out waiting for {what}")

    def cmd(self, *args):
        r = subprocess.run([str(LMUX), "--socket", str(self.sock), "--json", *args], env=self.env,
                           capture_output=True, text=True, timeout=15)
        resp = json.loads(r.stdout)
        self.assertTrue(resp.get("ok"), resp)
        return resp.get("result", {})

    def _panes(self):
        import socket as s
        c = s.socket(s.AF_UNIX)
        c.connect(str(self.sock))
        c.sendall((json.dumps({"cmd": "pane.list",
                               "args": {"workspace_id": str(self.ws)}}) + "\n").encode())
        buf = b""
        while not buf.endswith(b"\n"):
            d = c.recv(65536)
            if not d:
                break
            buf += d
        c.close()
        return json.loads(buf)["result"]["panes"]

    def request(self, cmd, **args):
        import socket as s
        c = s.socket(s.AF_UNIX)
        c.connect(str(self.sock))
        c.sendall((json.dumps({"cmd": cmd, "args": {k: str(v) for k, v in args.items()}})
                   + "\n").encode())
        buf = b""
        while not buf.endswith(b"\n"):
            d = c.recv(65536)
            if not d:
                break
            buf += d
        c.close()
        resp = json.loads(buf)
        self.assertTrue(resp.get("ok"), resp)
        return resp.get("result", {})

    def screen(self, pane):
        return self.request("read-screen", pane_id=pane).get("text", "")

    def keys(self, *keys):
        subprocess.run(["xdotool", "key", *keys], env=self.env, check=True)

    def type(self, text):
        subprocess.run(["xdotool", "type", "--delay", "15", text], env=self.env, check=True)
        self.keys("Return")

    def start_gui(self):
        self.spawn([str(GUI), "--socket", str(self.sock)])
        self.wait(lambda: subprocess.run(["xdotool", "search", "--name", "lmux"], env=self.env,
                                         capture_output=True).returncode == 0, "the window")
        time.sleep(3.0)  # first layout, attach, focus

    def pane_ids(self):
        return sorted(p["id"] for p in self._panes())

    def screen_has(self, pane, text, timeout=5.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if text in self.screen(pane):
                return True
            time.sleep(0.2)
        return False

    def test_typing_splits_tabs_focus_and_close(self):
        self.start_gui()
        first = self.pane_ids()[0]
        # Typing reaches the attached, focused pane.
        self.type("echo TYPED-$((40+2))")
        self.assertTrue(self.screen_has(first, "TYPED-42"), self.screen(first))

        # Ctrl+Shift+E splits the focused pane below, with a terminal focused.
        self.keys("ctrl+shift+e")
        self.wait(lambda: len(self.pane_ids()) == 2, "the split")
        below = [p for p in self.pane_ids() if p != first][0]
        split = next(p for p in self._panes() if p["id"] == below)
        self.assertEqual((split["split_from"], split["split_dir"]), (first, "v"))

        # Ctrl+Shift+Down moves focus to it: typing lands there.
        time.sleep(1.0)
        self.keys("ctrl+shift+Down")
        time.sleep(0.3)
        self.type("echo BELOW-OK")
        self.assertTrue(self.screen_has(below, "BELOW-OK"), self.screen(below))
        self.assertNotIn("BELOW-OK", self.screen(first))

        # Ctrl+Shift+D splits beside.
        self.keys("ctrl+shift+d")
        self.wait(lambda: len(self.pane_ids()) == 3, "the second split")
        beside = max(self.pane_ids())
        self.assertEqual(next(p for p in self._panes() if p["id"] == beside)["split_dir"], "h")

        # A new tab, then close it: focus returns to a pane of the first tab.
        tabs = lambda: self.request("surface.list", workspace_id=self.ws)["surfaces"]
        self.keys("ctrl+shift+t")
        self.wait(lambda: len(tabs()) == 2, "the new tab")
        time.sleep(1.0)
        self.keys("ctrl+shift+w")
        self.wait(lambda: len(tabs()) == 1, "the tab to close")
        time.sleep(1.0)
        self.type("echo AFTER-TAB")
        self.assertTrue(any(self.screen_has(p, "AFTER-TAB", 3) for p in (first, below, beside)))

        # Ctrl+Shift+X closes the focused pane.
        before = self.pane_ids()
        self.keys("ctrl+shift+x")
        self.wait(lambda: len(self.pane_ids()) == len(before) - 1, "the pane to close")

    def test_follows_changes_made_elsewhere(self):
        self.start_gui()
        first = self.pane_ids()[0]
        # A split made from the CLI shows up, attached: it renders its pane.
        new = self.request("surface.split", workspace_id=self.ws, pane_id=first,
                           direction="h")["id"]
        time.sleep(1.5)
        self.request("surface.send_text", pane_id=new, text="echo FROM-CLI\n")
        self.assertTrue(self.screen_has(new, "FROM-CLI"))
        # The GUI's focus follows clicks/keys, not the daemon; but the pane
        # it shows must be live: type into the GUI and see it in a pane.
        self.type("echo GUI-STILL-LIVE")
        self.assertTrue(any(self.screen_has(p, "GUI-STILL-LIVE", 3) for p in (first, new)))

    def size(self, pane):
        """The pane's terminal size as (rows, cols), asked of the shell."""
        self.sizes = getattr(self, "sizes", 0) + 1
        tag = f"SIZE{self.sizes}="  # each reading its own: the screen keeps old ones
        self.type(f"stty size | sed 's/^/{tag}/'")
        deadline = time.time() + 5
        while time.time() < deadline:
            m = re.search(tag + r"(\d+) (\d+)", self.screen(pane))
            if m:
                return int(m.group(1)), int(m.group(2))
            time.sleep(0.2)
        self.fail(f"no size from pane {pane}: {self.screen(pane)!r}")

    def test_zoom_gives_the_pane_the_whole_tab(self):
        self.start_gui()
        first = self.pane_ids()[0]
        self.request("surface.split", workspace_id=self.ws, pane_id=first, direction="h")
        time.sleep(1.5)
        self.keys("ctrl+shift+Left")  # back to the first pane
        time.sleep(1.0)
        _, half = self.size(first)
        self.keys("ctrl+shift+z")
        time.sleep(1.0)
        _, whole = self.size(first)
        self.assertGreater(whole, half * 1.6, (half, whole))
        self.keys("ctrl+shift+z")
        time.sleep(1.0)
        _, back = self.size(first)
        self.assertLess(abs(back - half), 3, (half, back))

    def test_attention_key_goes_to_the_waiting_agent(self):
        other = self.request("workspace.create", title="Agents")["id"]
        target = next(p["id"] for p in self.request("pane.list", workspace_id=other)["panes"])
        self.start_gui()
        self.request("agent.report", state="blocked", pane_id=target, agent="claude",
                     reason="permission")
        time.sleep(1.0)
        self.keys("ctrl+shift+u")
        time.sleep(1.5)
        self.type("echo ATTENDED")
        self.assertTrue(self.screen_has(target, "ATTENDED"), self.screen(target))

    def test_palette_runs_a_command(self):
        self.start_gui()
        self.open_palette()
        subprocess.run(["xdotool", "type", "--delay", "20", "split below"], env=self.env,
                       check=True)
        time.sleep(0.3)
        self.save_shot("palette")
        self.keys("Return")
        self.wait(lambda: len(self.pane_ids()) == 2, "the palette's split")
        split = next(p for p in self._panes() if p["id"] == max(self.pane_ids()))
        self.assertEqual(split["split_dir"], "v")

    def open_palette(self):
        """Ctrl+K, then wait until the dialog is on screen before typing."""
        before = self.shot()
        self.keys("ctrl+k")
        if before is None:
            time.sleep(0.8)
            return
        box = (400, 100, 1000, 700)
        self.wait(lambda: self.shot().crop(box).tobytes() != before.crop(box).tobytes(),
                  "the palette to open")
        time.sleep(0.2)

    def save_shot(self, name):
        """With LMUX_GUI_SHOTS=DIR (CI sets it), keep the screen as DIR/name.png."""
        if os.environ.get("LMUX_GUI_SHOTS"):
            img = self.shot()
            if img is not None:
                img.save(os.path.join(os.environ["LMUX_GUI_SHOTS"], f"{name}.png"))

    def shot(self):
        """The screen, as a PIL image (None without PIL or ImageMagick)."""
        try:
            from PIL import Image
        except ImportError:
            return None
        path = self.tmp / "shot.png"
        r = subprocess.run(["import", "-window", "root", str(path)], env=self.env,
                           capture_output=True)
        return Image.open(path).convert("RGB") if r.returncode == 0 else None

    @staticmethod
    def count_near(img, rgb, box, tol=40):
        """Pixels in `box` within `tol` of colour `rgb`."""
        data = img.crop(box).tobytes()
        return sum(1 for i in range(0, len(data), 3)
                   if all(abs(data[i + k] - rgb[k]) <= tol for k in range(3)))

    def test_settings_font_and_theme(self):
        # A big font, set before the GUI starts, is what its terminals use.
        self.request("config.set", key="font_size", value="24")
        self.request("config.set", key="theme", value="dark")
        self.start_gui()
        first = self.pane_ids()[0]
        _, cols = self.size(first)
        self.assertLess(cols, 90, "a 24pt font fits far fewer than ~120 columns")

        # Ctrl+, opens the settings on the theme row: pick Light.
        self.keys("ctrl+comma")
        time.sleep(1.2)
        self.keys("Return")
        time.sleep(0.6)
        self.keys("Down", "Return")
        self.wait(lambda: self.request("config.get", key="theme").get("value") == "light",
                  "the daemon to save the theme")
        time.sleep(0.6)
        img = self.shot()
        if img is not None:
            # The sidebar's header is light now.
            r, g, b = img.getpixel((150, 120))
            self.assertGreater(r + g + b, 600, (r, g, b))
        self.keys("Escape")

    def test_task_changes_on_card_and_in_diff_view(self):
        repo = self.tmp / "repo"
        repo.mkdir()
        git = lambda *a: subprocess.run(["git", "-c", "user.email=t@t", "-c", "user.name=t", *a],
                                        cwd=repo, check=True, capture_output=True)
        git("init", "-q", "-b", "main")
        (repo / "app.txt").write_text("one\ntwo\n")
        git("add", "app.txt")
        git("commit", "-q", "-m", "start")
        git("switch", "-q", "-c", "feature")
        (repo / "app.txt").write_text("one\n" + "".join(f"added line {i}\n" for i in range(30)))
        (repo / "notes.txt").write_text("new file\n")
        self.request("task.create", name="demo", repo=repo, root=repo, branch="feature",
                     base="main", title="Demo task")
        self.start_gui()
        img = self.shot()
        green = (46, 160, 67)  # diff.rs / sidebar.rs: added lines and counts
        if img is not None:
            self.assertGreater(self.count_near(img, green, (0, 50, 285, 400)), 5,
                               "the task card shows its +N count")
        # Go to the task (palette), then Ctrl+Shift+G.
        self.open_palette()
        subprocess.run(["xdotool", "type", "--delay", "20", "demo task"], env=self.env, check=True)
        time.sleep(0.3)
        self.keys("Return")
        time.sleep(1.5)
        before = self.shot()
        self.keys("ctrl+shift+g")
        time.sleep(2.0)
        after = self.shot()
        if os.environ.get("LMUX_GUI_SHOTS") and after is not None:
            after.save(os.path.join(os.environ["LMUX_GUI_SHOTS"], "diff-view.png"))
        if before is not None and self.count_near(after, green, (300, 50, 1280, 820)) < 200:
            self.save_shot("diff-view-failed")
        if before is not None:
            body = (300, 50, 1280, 820)
            self.assertGreater(self.count_near(after, green, body),
                               self.count_near(before, green, body) + 200,
                               "the diff dialog shows added lines in green")
        # Closing it gives the keyboard back to the task's terminal.
        self.keys("Escape")
        time.sleep(0.8)
        task_pane = self.request("task.get", name="demo")["pane_id"]
        self.type("echo BACK-IN-TASK")
        self.assertTrue(self.screen_has(task_pane, "BACK-IN-TASK"), self.screen(task_pane))

    def test_starts_the_daemon_when_none_runs(self):
        # Stop the daemon setUp started; the GUI must start its own.
        daemon = self.procs.pop()
        daemon.terminate()
        daemon.wait(5)
        self.sock.unlink(missing_ok=True)
        self.env["LMUX_BIN"] = str(LMUX)
        self.start_gui()
        self.wait(lambda: self.sock.exists(), "the GUI to start a daemon")
        try:
            self.ws = self.cmd("workspace.list")["workspaces"][0]["id"]
            self.wait(lambda: self.pane_ids(), "a pane")
            first = self.pane_ids()[0]
            self.type("echo AUTOSTARTED")
            self.assertTrue(self.screen_has(first, "AUTOSTARTED"), self.screen(first))
        finally:
            # That daemon runs in its own session: stop it ourselves.
            subprocess.run(["pkill", "-f", f"{self.sock} daemon"], env=self.env)
            self.wait(lambda: subprocess.run(["pgrep", "-f", f"{self.sock} daemon"],
                                             capture_output=True).returncode != 0,
                      "the daemon to stop")

    @unittest.skipUnless((ROOT / "gui-rs/target/release/lmux-gtk").exists(), "needs a release build")
    def test_startup_with_ten_panes_is_under_300_ms(self):
        first = self.pane_ids()[0]
        pane = first
        for i in range(9):  # 10 panes, alternating directions
            pane = self.request("surface.split", workspace_id=self.ws, pane_id=pane,
                                direction="h" if i % 2 else "v")["id"]
        self.assertEqual(len(self.pane_ids()), 10)
        best = None
        for _ in range(3):  # best of three: the first run warms the page cache
            log = self.tmp / "gui.log"
            # Xvfb has no GPU: the GL renderers would compile their shaders
            # on the CPU (llvmpipe), ~100 ms a real GPU does not pay. Cairo
            # measures the app's own work: GTK start, layout, 10 attaches.
            env = dict(self.env, LMUX_GTK_TIMING="1", GSK_RENDERER="cairo")
            with open(log, "w") as err:
                p = subprocess.Popen([str(ROOT / "gui-rs/target/release/lmux-gtk"), "--socket",
                                      str(self.sock)], env=env, stdout=subprocess.DEVNULL,
                                     stderr=err)
            try:
                self.wait(lambda: "ready in" in log.read_text(), "the startup report", 15)
            finally:
                p.terminate()
                p.wait(5)
            ms = int(re.search(r"ready in (\d+) ms \((\d+) panes\)", log.read_text()).group(1))
            self.assertIn("(10 panes)", log.read_text())
            best = ms if best is None else min(best, ms)
        print(f"\n    lmux-gtk startup with 10 panes: {best} ms", file=sys.stderr)
        budget = int(os.environ.get("LMUX_GTK_STARTUP_BUDGET_MS", "300"))
        self.assertLess(best, budget)

    def start_gui_through(self, link):
        self.spawn([str(GUI), "--socket", link.path, "--stream-attach"])
        self.wait(lambda: subprocess.run(["xdotool", "search", "--name", "lmux"], env=self.env,
                                         capture_output=True).returncode == 0, "the window")
        time.sleep(3.0)

    def test_losing_the_link_loses_no_agent(self):
        link = Link(self.tmp / "link.sock", self.sock)
        link.start()
        self.addCleanup(link.cut)
        self.start_gui_through(link)
        pane = self.pane_ids()[0]
        # Typing goes through the stream attach (no fd crossed the link).
        self.type("sleep 600 & echo AGENT_PID=$!")
        self.assertTrue(self.screen_has(pane, "AGENT_PID="), self.screen(pane))
        pid = int(re.search(r"AGENT_PID=(\d+)", self.screen(pane)).group(1))

        link.cut()          # the network is lost mid-session
        time.sleep(3.0)
        self.save_shot("link-cut")
        link.start()        # and comes back

        # The window reattaches by itself; the agent never noticed.
        deadline = time.time() + 20
        while time.time() < deadline and not self.screen_has(pane, "BACK-42", 0.5):
            self.type("echo BACK-$((40+2))")
            time.sleep(1.5)
        self.assertTrue(self.screen_has(pane, "BACK-42"), self.screen(pane))
        os.kill(pid, 0)     # still running: raises if the agent was lost
        self.assertEqual(self.pane_ids(), [pane])


class Link:
    """A byte forwarder between two Unix sockets, like `ssh -L`: no fd
    passing, and cutting it drops every connection at once."""

    def __init__(self, path, target):
        self.path, self.target = str(path), str(target)
        self.conns, self.listener = [], None

    def start(self):
        import socket as s
        import threading
        Path(self.path).unlink(missing_ok=True)
        self.listener = s.socket(s.AF_UNIX)
        self.listener.bind(self.path)
        self.listener.listen(64)
        threading.Thread(target=self._accept, args=(self.listener,), daemon=True).start()

    def _accept(self, listener):
        import socket as s
        import threading
        while True:
            try:
                a, _ = listener.accept()
            except OSError:
                return
            b = s.socket(s.AF_UNIX)
            try:
                b.connect(self.target)
            except OSError:
                a.close()
                continue
            self.conns += [a, b]
            for x, y in ((a, b), (b, a)):
                threading.Thread(target=self._pipe, args=(x, y), daemon=True).start()

    @staticmethod
    def _pipe(x, y):
        import socket as s
        try:
            while True:
                d = x.recv(65536)
                if not d:
                    break
                y.sendall(d)
        except OSError:
            pass
        for z in (x, y):
            try:
                z.shutdown(s.SHUT_RDWR)
            except OSError:
                pass

    def cut(self):
        """The network goes away: the listener and every connection."""
        import socket as s
        if self.listener:
            self.listener.close()
            self.listener = None
        for c in self.conns:
            try:
                c.shutdown(s.SHUT_RDWR)
            except OSError:
                pass
            c.close()
        self.conns = []
        Path(self.path).unlink(missing_ok=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
