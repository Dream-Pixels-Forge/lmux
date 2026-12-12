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
  * Ctrl+K opens the palette: "split below" + Enter splits.

Skipped when lmux-gtk, build/lmux, Xvfb or xdotool is missing.

    python3 tests/test_gui_rs.py [-v]
    LMUX_GTK=path/to/lmux-gtk python3 tests/test_gui_rs.py
"""

import json
import os
import re
import shutil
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
        self.keys("ctrl+k")
        time.sleep(0.8)
        subprocess.run(["xdotool", "type", "--delay", "20", "split below"], env=self.env,
                       check=True)
        time.sleep(0.3)
        self.keys("Return")
        self.wait(lambda: len(self.pane_ids()) == 2, "the palette's split")
        split = next(p for p in self._panes() if p["id"] == max(self.pane_ids()))
        self.assertEqual(split["split_dir"], "v")


if __name__ == "__main__":
    unittest.main(verbosity=2)
