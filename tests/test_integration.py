#!/usr/bin/env python3
"""
test_integration.py — End-to-end integration tests for the lmux daemon.

Exercises every major command category through the Python client library
over the Unix domain socket protocol.  A single daemon instance is shared
across all tests for speed and stability; each test method creates its own
workspace for isolation.

Usage:
    python3 tests/test_integration.py          # run all tests
    python3 tests/test_integration.py -v       # verbose
    python3 tests/test_integration.py TestPing # run one class
"""

import datetime
import json
import inspect
import os
import queue
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

# Add tests/ to path so we can import lmux.py
sys.path.insert(0, str(Path(__file__).resolve().parent))

from lmux import LmuxClient, LmuxDaemon, LmuxError


# ====================================================================
# Gtk availability probe (PR #47: CI container has no Gtk typelibs).
# GUI modules (gui/companion.py, gui/auth.py, gui/agent_sessions.py)
# hard-require Gtk at import, so the tests exercising them skip
# gracefully where Gtk is absent — same precedent as the existing
# skipTest env guards for unreachable services below.
# ====================================================================

try:
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk  # noqa: F401  (probe only)
    GUI_AVAILABLE = True
except (ImportError, ValueError):
    GUI_AVAILABLE = False

_GUI_SKIP_REASON = "Gtk unavailable (no Gtk typelibs in this env)"


# ====================================================================
# Single daemon shared across all test classes.
# Uses a module-level daemon so setUpClass only starts one process.
# ====================================================================

_daemon = None
_client = None
_test_home = None


def _free_tcp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


# The shared daemon runs the optional HTTP log server on a free port
# (it is off unless asked for); isolated daemons leave it off.
HTTP_PORT = _free_tcp_port()


def _http_url(path):
    """URL on the shared daemon's HTTP log server, with its access token."""
    info = _ensure_daemon().send("http.info", {}).get("result", {})
    sep = "&" if "?" in path else "?"
    return f"http://127.0.0.1:{HTTP_PORT}{path}{sep}token={info.get('token', '')}"



def _core_source():
    """model.c plus the files split out of it (everything that includes
    model_internal.h), concatenated. Tests that inspect daemon source read
    this instead of model.c alone, so they keep working as code moves."""
    core = Path(__file__).resolve().parent.parent / "src" / "core"
    parts = [core / "model.c"]
    if (core / "model_internal.h").exists():
        parts.insert(0, core / "model_internal.h")
    parts += sorted(f for f in core.glob("*.c")
                    if f.name != "model.c"
                    and '#include "model_internal.h"' in f.read_text())
    return "\n".join(f.read_text() for f in parts)

def _ensure_daemon():
    """Start (once) the daemon shared by all test classes.

    The daemon runs against a throwaway HOME/XDG_DATA_HOME. Without this it
    reads and writes the developer's real ~/.local/share/lmux/snapshot.json,
    which makes the suite depend on whatever session happened to be saved:
    a large leftover snapshot slows startup past the client timeout, and
    restored workspaces leak into tests that assume a clean model (issue #14).
    """
    global _daemon, _client, _test_home
    if _client is None:
        _test_home = tempfile.mkdtemp(prefix="lmux-itest-home-")
        Path(_test_home, ".local", "share", "lmux").mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env["HOME"] = _test_home
        env["XDG_DATA_HOME"] = str(Path(_test_home, ".local", "share"))
        env["LMUX_HTTP_PORT"] = str(HTTP_PORT)
        sock = f"/tmp/lmux-integration-{os.getpid()}.sock"
        _daemon = LmuxDaemon(sock, env=env)
        _client = _daemon.start(timeout=60)
    return _client


_iso_seq = 0


def _isolated_client(home=None):
    """Start a private daemon with its own HOME, and return (client, daemon, home).

    Use for operations that act on the whole model (session restore, snapshot
    load) or that must not see state left behind by other tests.

    Pass `home` to reuse a previous HOME, which is how a config-persistence
    test observes state across a daemon restart.
    """
    global _iso_seq
    _iso_seq += 1
    own_home = home is None
    if own_home:
        home = tempfile.mkdtemp(prefix="lmux-iso-home-")
    home = Path(home)
    data = home / ".local" / "share"
    (data / "lmux").mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env["HOME"] = str(home)
    env["XDG_DATA_HOME"] = str(data)
    env.pop("LMUX_HTTP_PORT", None)
    # lmux_config_path() prefers XDG_CONFIG_HOME over HOME/.config; pin both so
    # an ambient XDG_CONFIG_HOME cannot leak the developer's real config in.
    env["XDG_CONFIG_HOME"] = str(home / ".config")
    # lmux_config_save() mkdir()s only one level deep, so the parent must exist
    # exactly as it does in any real $HOME.
    (home / ".config").mkdir(parents=True, exist_ok=True)
    sock = f"/tmp/lmux-iso-{os.getpid()}-{_iso_seq}.sock"
    Path(sock).unlink(missing_ok=True)
    daemon = LmuxDaemon(sock, env=env)
    return daemon.start(timeout=60), daemon, home


def _shutdown_isolated(daemon, home):
    """Stop a private daemon and remove its socket/snapshot."""
    try:
        daemon.stop()
    except Exception:  # noqa: BLE001 - teardown must not mask test failures
        pass
    try:
        Path(daemon.socket_path).unlink(missing_ok=True)
        Path(home, ".local", "share", "lmux", "snapshot.json").unlink(missing_ok=True)
    except OSError:
        pass


def _unique(prefix):
    """Globally unique workspace title."""
    return f"{prefix}-{int(time.time() * 1000) % 100000}"


# ====================================================================
# Ping & capabilities — no workspace needed
# ====================================================================

class TestPing(unittest.TestCase):
    """Daemon connectivity and capability advertisement."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_ping_ok(self):
        resp = self.c.ping()
        self.assertTrue(resp.get("ok"))
        self.assertIn("version", resp.get("result", {}))

    def test_capabilities_returns_list(self):
        resp = self.c.capabilities()
        caps = resp.get("capabilities", [])
        self.assertIsInstance(caps, list)
        self.assertGreater(len(caps), 0)

    def test_capabilities_include_core_commands(self):
        caps = self.c.capabilities().get("capabilities", [])
        for cmd in [
            "workspace.create", "workspace.list", "workspace.close",
            "surface.create", "surface.list",
            "pane.list",
            "notification.create", "notification.list",
            "snapshot.save", "snapshot.load",
            "session.save", "session.restore",
            "config.get", "config.set",
            "ping", "capabilities",
        ]:
            self.assertIn(cmd, caps, f"missing capability: {cmd}")


class TestListCommands(unittest.TestCase):
    """The `list-commands` command (M1a command registry)."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_list_commands_returns_table(self):
        resp = self.c.send("list-commands", {})
        self.assertTrue(resp.get("ok"), resp)
        commands = resp.get("result", {}).get("commands", [])
        self.assertIsInstance(commands, list)
        self.assertGreater(len(commands), 0)

    def test_list_commands_contains_core_entries(self):
        commands = self.c.send("list-commands", {}).get("result", {}).get(
            "commands", [])
        names = [c.get("name") for c in commands]
        self.assertIn("workspace.create", names)
        self.assertIn("list-commands", names)

    def test_list_commands_entries_have_summaries(self):
        commands = self.c.send("list-commands", {}).get("result", {}).get(
            "commands", [])
        for c in commands:
            self.assertIn("name", c)
            self.assertIn("summary", c)


# ====================================================================
# Workspace lifecycle
# ====================================================================

class TestWorkspaceLifecycle(unittest.TestCase):
    """Create, list, select, current, rename, close."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _create_ws(self, title=None):
        title = title or _unique("ws")
        ws = self.c.workspace_create(title)
        self.assertIn("id", ws)
        self.assertEqual(ws["title"], title)
        return ws

    def test_create_returns_id_and_title(self):
        ws = self._create_ws("my-workspace")
        self.assertIsInstance(ws["id"], int)

    def test_list_contains_created(self):
        ws = self._create_ws("list-check")
        workspaces = self.c.workspace_list()
        ids = [w["id"] for w in workspaces]
        self.assertIn(ws["id"], ids)

    def test_select_and_current(self):
        ws = self._create_ws("select-check")
        self.c.workspace_select(ws["id"])
        current = self.c.workspace_current()
        self.assertEqual(current["id"], ws["id"])

    def test_rename(self):
        ws = self._create_ws("old-name")
        self.c.workspace_rename(ws["id"], "new-name")
        workspaces = self.c.workspace_list()
        for w in workspaces:
            if w["id"] == ws["id"]:
                self.assertEqual(w["title"], "new-name")
                return
        self.fail("renamed workspace not found in list")

    def test_close_removes_workspace(self):
        ws = self._create_ws("close-check")
        ws_id = ws["id"]
        self.c.workspace_close(ws_id)
        workspaces = self.c.workspace_list()
        ids = [w["id"] for w in workspaces]
        self.assertNotIn(ws_id, ids)

    def test_create_multiple(self):
        ws1 = self._create_ws("multi-a")
        ws2 = self._create_ws("multi-b")
        self.assertNotEqual(ws1["id"], ws2["id"])
        workspaces = self.c.workspace_list()
        ids = [w["id"] for w in workspaces]
        self.assertIn(ws1["id"], ids)
        self.assertIn(ws2["id"], ids)
        self.c.workspace_close(ws1["id"])
        self.c.workspace_close(ws2["id"])


# ====================================================================
# Surface lifecycle
# ====================================================================

class TestSurfaceLifecycle(unittest.TestCase):
    """Create, list, focus, close surfaces."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _make_ws(self):
        return self.c.workspace_create(_unique("surf-ws"))

    def test_create_returns_id(self):
        ws = self._make_ws()
        surf = self.c.surface_create(ws["id"], "my-surf")
        self.assertIn("id", surf)
        self.assertEqual(surf["title"], "my-surf")
        self.c.workspace_close(ws["id"])

    def test_list_shows_surfaces(self):
        ws = self._make_ws()
        surf = self.c.surface_create(ws["id"], "list-surf")
        # surface.list scopes to a workspace; pass workspace_id explicitly
        result = self.c.send("surface.list", {"workspace_id": str(ws["id"])})
        surfaces = result.get("result", {}).get("surfaces", [])
        ids = [s["id"] for s in surfaces]
        self.assertIn(surf["id"], ids)
        self.c.workspace_close(ws["id"])

    def test_focus(self):
        ws = self._make_ws()
        surf = self.c.surface_create(ws["id"], "focus-surf")
        self.c.surface_focus(surf["id"], ws["id"])
        surfaces = self.c.send("surface.list", {"workspace_id": str(ws["id"])})
        surfaces = surfaces.get("result", {}).get("surfaces", [])
        for s in surfaces:
            if s["id"] == surf["id"]:
                self.assertTrue(s["focused"])
                break
        self.c.workspace_close(ws["id"])

    def test_close_removes_surface(self):
        ws = self._make_ws()
        surf = self.c.surface_create(ws["id"], "close-surf")
        sid = surf["id"]
        self.c.surface_close(sid, ws["id"])
        surfaces = self.c.surface_list()
        ids = [s["id"] for s in surfaces]
        self.assertNotIn(sid, ids)
        self.c.workspace_close(ws["id"])


# ====================================================================
# Pane operations
# ====================================================================

class TestPaneOperations(unittest.TestCase):
    """Split, list, focus, resize."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _make_ws(self):
        return self.c.workspace_create(_unique("pane-ws"))

    def test_initial_pane_exists(self):
        ws = self._make_ws()
        panes = self.c.pane_list()
        self.assertGreater(len(panes), 0)
        for p in panes:
            self.assertIn("id", p)
            self.assertIn("kind", p)
            self.assertIn("focused", p)
        self.c.workspace_close(ws["id"])

    def test_split_increases_pane_count(self):
        ws = self._make_ws()
        before = len(self.c.pane_list())
        self.c.surface_split("h")
        after = len(self.c.pane_list())
        self.assertGreater(after, before)
        self.c.workspace_close(ws["id"])

    def test_split_horizontal_and_vertical(self):
        ws = self._make_ws()
        self.c.surface_split("h")
        self.c.surface_split("v")
        panes = self.c.pane_list()
        self.assertGreaterEqual(len(panes), 3)
        self.c.workspace_close(ws["id"])

    def test_focus_pane(self):
        ws = self._make_ws()
        self.c.surface_split("h")
        panes = self.c.pane_list()
        target = panes[1]["id"] if len(panes) > 1 else panes[0]["id"]
        self.c.pane_focus(target)
        panes_after = self.c.pane_list()
        for p in panes_after:
            if p["id"] == target:
                self.assertTrue(p["focused"])
                break
        self.c.workspace_close(ws["id"])

    def test_resize(self):
        ws = self._make_ws()
        self.c.pane_resize("right", 80, 24)
        self.c.pane_resize("down", 0, 10)
        self.c.workspace_close(ws["id"])


# ====================================================================
# Notifications
# ====================================================================

class TestNotifications(unittest.TestCase):
    """Create, list, clear."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_create_and_list(self):
        self.c.notification_clear()
        self.c.notification_create("hello world")
        notifs = self.c.notification_list()
        self.assertGreater(len(notifs), 0)
        texts = [n["text"] for n in notifs]
        self.assertIn("hello world", texts)

    def test_notification_has_seq(self):
        self.c.notification_clear()
        self.c.notification_create("seq-test")
        notifs = self.c.notification_list()
        self.assertGreaterEqual(len(notifs), 1)
        self.assertIn("seq", notifs[0])
        self.assertIsInstance(notifs[0]["seq"], int)

    def test_clear_removes_all(self):
        self.c.notification_create("clear-test-1")
        self.c.notification_create("clear-test-2")
        self.c.notification_clear()
        notifs = self.c.notification_list()
        self.assertEqual(len(notifs), 0)

    def test_multiple_notifications_ordering(self):
        self.c.notification_clear()
        self.c.notification_create("first")
        self.c.notification_create("second")
        notifs = self.c.notification_list()
        texts = [n["text"] for n in notifs]
        self.assertEqual(texts, ["first", "second"])


# ====================================================================
# Session save / restore
# ====================================================================

class TestSession(unittest.TestCase):
    """Save and restore session state."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_save_returns_dict(self):
        ws = self.c.workspace_create(_unique("sess-save"))
        result = self.c.session_save()
        self.assertIsInstance(result, dict)
        self.c.workspace_close(ws["id"])

    def test_restore_returns_dict(self):
        # Restoring replaces the whole model and spawns a pty per restored
        # pane, so it must not run against the shared daemon: by this point the
        # shared model holds every workspace created by the earlier classes,
        # and the rebuild can outlast the client timeout (which surfaces as a
        # misleading "empty response"). A private daemon keeps the scope of
        # this operation honest.
        client, daemon, home = _isolated_client()
        try:
            ws = client.workspace_create(_unique("sess-restore"))
            client.session_save()
            result = client.session_restore()
            self.assertIsInstance(result, dict)
            # The restore that just ran rebuilt the model from the saved file,
            # so the pre-restore workspace was replaced rather than kept
            # alongside the restored copy (#8). If the close succeeds, the
            # loader is still appending.
            with self.assertRaises(LmuxError) as ctx:
                client.workspace_close(ws["id"])
            self.assertIn("not_found", str(ctx.exception),
                          f"restore should have replaced ws {ws['id']}")
        finally:
            _shutdown_isolated(daemon, home)


# ====================================================================
# Snapshot save / load
# ====================================================================

class TestSnapshot(unittest.TestCase):
    """Save and load snapshots to/from a file path."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_save_returns_path(self):
        ws = self.c.workspace_create(_unique("snap-save"))
        # #12 step 4: snapshot.save no longer accepts an arbitrary absolute
        # path — it is confined to the data root. Pass a relative name and use
        # the path the daemon returns.
        try:
            result = self.c.snapshot_save("snap-save-test.json")
            saved = result.get("path")
            self.assertTrue(saved, f"save should return a path: {result}")
            self.assertTrue(os.path.isabs(saved),
                            f"returned path should be absolute: {saved}")
            self.assertTrue(os.path.exists(saved),
                            f"snapshot should exist at {saved}")
        finally:
            self.c.workspace_close(ws["id"])

    def test_load_from_saved_file(self):
        # snapshot.load replaces the whole model, so run it on a private daemon
        # rather than the shared one that other classes are still using.
        client, daemon, home = _isolated_client()
        try:
            ws = client.workspace_create(_unique("snap-load"))
            saved = client.snapshot_save("snap-load-test.json")["path"]
            self.assertTrue(os.path.exists(saved))
            # Load the file we just saved
            result = client.snapshot_load(saved)
            self.assertIsInstance(result, dict)
            # Loading replaces the model (#8), so the workspace created above
            # no longer exists. A successful close would mean the loader is
            # still appending to the live model.
            with self.assertRaises(LmuxError) as ctx:
                client.workspace_close(ws["id"])
            self.assertIn("not_found", str(ctx.exception),
                          f"load should have replaced ws {ws['id']}")
        finally:
            snap_path = Path(home, ".local", "share", "lmux", "snap-load-test.json")
            snap_path.unlink(missing_ok=True)
            _shutdown_isolated(daemon, home)

    def test_save_default_path(self):
        ws = self.c.workspace_create(_unique("snap-default"))
        result = self.c.snapshot_save()
        self.assertIn("path", result)
        self.c.workspace_close(ws["id"])


# ====================================================================
# Config get / set
# ====================================================================

class TestConfig(unittest.TestCase):
    """Read and write configuration values."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls._orig_font = cls.c.config_get("font_family")

    def test_get_all_returns_dict(self):
        cfg = self.c.config_get()
        self.assertIsInstance(cfg, dict)
        self.assertIn("font_family", cfg)

    def test_get_single_key(self):
        result = self.c.config_get("font_family")
        self.assertIn("key", result)
        self.assertEqual(result["key"], "font_family")
        self.assertIn("value", result)

    def test_set_and_get_back(self):
        original = self._orig_font.get("value", "monospace")
        self.c.config_set("font_family", "TestMono")
        result = self.c.config_get("font_family")
        self.assertEqual(result["value"], "TestMono")
        self.c.config_set("font_family", original)

    def test_config_keys_have_expected_shape(self):
        cfg = self.c.config_get()
        for key in ["font_family", "font_size", "theme", "scrollback_lines",
                     "show_sidebar", "auto_save_session", "default_shell"]:
            self.assertIn(key, cfg, f"missing config key: {key}")


class TestLogLevelFiltering(unittest.TestCase):
    """Test log level filtering in the logs command."""

    @classmethod
    def setUpClass(cls):
        # Use an isolated daemon with a dedicated log file for clean test state
        cls.home = tempfile.mkdtemp(prefix="lmux-log-test-")
        data = Path(cls.home) / ".local" / "share"
        (data / "lmux").mkdir(parents=True, exist_ok=True)
        config_dir = Path(cls.home) / ".config"
        config_dir.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env["HOME"] = cls.home
        env["XDG_DATA_HOME"] = str(data)
        env["XDG_CONFIG_HOME"] = str(config_dir)

        cls.log_file = str(data / "lmux" / "test-logs.log")
        sock = f"/tmp/lmux-log-test-{os.getpid()}.sock"

        # Write config file with logging enabled
        config_content = json.dumps({
            "log_file": cls.log_file,
            "log_level": 0,  # DEBUG - capture all levels
            "log_json": True,
            "log_max_size_mb": 10,
            "log_max_files": 5,
        }, indent=2)
        config_path = config_dir / "lmux" / "config.json"
        config_path.parent.mkdir(parents=True, exist_ok=True)
        config_path.write_text(config_content)

        cls.daemon = LmuxDaemon(sock, env=env)
        cls.c = cls.daemon.start(timeout=60)

        # Give daemon time to initialize logging
        time.sleep(0.5)

        # Write test log entries at different levels using the daemon's logger
        cls.c.send("ping")  # generates INFO log
        cls.c.send("ping")  # generates INFO log

        # Use config.set to generate WARN level log (invalid config key might warn)
        cls.c.send("config.set", {"invalid_key_that_should_not_exist": "value"})

        # Generate ERROR by sending malformed command
        cls.c.send("nonexistent.command")

        # Give time for logs to be written
        time.sleep(0.5)

    @classmethod
    def tearDownClass(cls):
        try:
            cls.daemon.stop()
        except Exception:
            pass
        try:
            shutil.rmtree(cls.home, ignore_errors=True)
        except Exception:
            pass

    def _get_log_lines(self, level=None):
        """Helper to get log lines with optional level filter."""
        # logs() uses assert_ok which returns the result dict directly
        result = self.c.logs(level=level)
        return result.get("lines", [])

    def _count_levels(self, lines):
        """Count log lines by level from JSON log entries."""
        counts = {"debug": 0, "info": 0, "warn": 0, "error": 0}
        for line in lines:
            try:
                entry = json.loads(line)
                lvl = entry.get("level", "").lower()
                if lvl in counts:
                    counts[lvl] += 1
            except json.JSONDecodeError:
                # Legacy format: [lmux LEVEL] message
                if "[lmux DEBUG]" in line:
                    counts["debug"] += 1
                elif "[lmux INFO ]" in line:
                    counts["info"] += 1
                elif "[lmux WARN ]" in line:
                    counts["warn"] += 1
                elif "[lmux ERROR]" in line:
                    counts["error"] += 1
        return counts

    def test_logs_without_filter_returns_all_levels(self):
        """No level filter should return all log lines."""
        lines = self._get_log_lines()
        self.assertGreater(len(lines), 0, "Should have log lines")
        counts = self._count_levels(lines)
        # We expect at least some info and error logs from our setup
        self.assertGreater(counts["info"] + counts["warn"] + counts["error"], 0)

    def test_logs_level_debug_returns_all(self):
        """Level debug should return all log lines (debug < info < warn < error)."""
        lines = self._get_log_lines(level="debug")
        self.assertGreater(len(lines), 0)
        counts = self._count_levels(lines)
        total_debug = counts["debug"] + counts["info"] + counts["warn"] + counts["error"]
        self.assertEqual(len(lines), total_debug)

    def test_logs_level_info_excludes_debug(self):
        """Level info should return info, warn, error but NOT debug."""
        lines = self._get_log_lines(level="info")
        counts = self._count_levels(lines)
        # Debug lines should be filtered out
        self.assertEqual(counts["debug"], 0, "Debug lines should be filtered out at info level")
        # But info, warn, error should be present
        self.assertGreater(counts["info"] + counts["warn"] + counts["error"], 0)

    def test_logs_level_warn_excludes_debug_and_info(self):
        """Level warn should return warn, error but NOT debug or info."""
        lines = self._get_log_lines(level="warn")
        counts = self._count_levels(lines)
        self.assertEqual(counts["debug"], 0, "Debug lines should be filtered out at warn level")
        self.assertEqual(counts["info"], 0, "Info lines should be filtered out at warn level")
        # Note: test setup may not generate warn/error logs, so we only verify
        # that debug/info are filtered. If any lines returned, they must be warn/error.
        for line in lines:
            try:
                entry = json.loads(line)
                self.assertIn(entry.get("level", "").lower(), ["warn", "error"])
            except json.JSONDecodeError:
                self.assertTrue("[lmux WARN ]" in line or "[lmux ERROR]" in line)

    def test_logs_level_error_returns_only_error(self):
        """Level error should return only error lines."""
        lines = self._get_log_lines(level="error")
        counts = self._count_levels(lines)
        self.assertEqual(counts["debug"], 0)
        self.assertEqual(counts["info"], 0)
        self.assertEqual(counts["warn"], 0)
        # Error lines may or may not be present depending on test setup
        # but if any lines returned, they must all be error level
        for line in lines:
            try:
                entry = json.loads(line)
                self.assertEqual(entry.get("level", "").lower(), "error")
            except json.JSONDecodeError:
                self.assertIn("[lmux ERROR]", line)

    def test_logs_level_case_insensitive(self):
        """Level filter should be case-insensitive: INFO == info == Info."""
        lines_lower = self._get_log_lines(level="info")
        lines_upper = self._get_log_lines(level="INFO")
        lines_mixed = self._get_log_lines(level="Info")

        counts_lower = self._count_levels(lines_lower)
        counts_upper = self._count_levels(lines_upper)
        counts_mixed = self._count_levels(lines_mixed)

        # All three should have same counts (no debug lines)
        self.assertEqual(counts_lower["debug"], counts_upper["debug"])
        self.assertEqual(counts_lower["debug"], counts_mixed["debug"])
        self.assertEqual(counts_lower["info"], counts_upper["info"])
        self.assertEqual(counts_lower["info"], counts_mixed["info"])


class TestHttpLogServerSecurity(unittest.TestCase):
    """ISS-0002: the C HTTP log server must bind loopback only and serve
    valid, escaped JSON.

    Background: ``http_server.c`` bound ``INADDR_ANY`` with no auth (any
    host on the network could read daemon logs) and interpolated raw log
    lines into a JSON array (a quote/backslash/control char in any line
    breaks the response, and the ``count`` field was malformed JSON).
    The ``logs`` socket command had the same escaping/shape defect.
    """

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls.repo = Path(__file__).parent.parent
        cls.http_c = (cls.repo / "src" / "core" / "http_server.c").read_text()
        # Point the shared daemon's log file at a scratch file so the
        # HTTP tests exercise the file-backed branch deterministically.
        # N2: must live inside the throwaway data root (config.set
        # log_file is confined there).
        log_root = Path(_test_home) / ".local" / "share" / "lmux"
        cls.log_file = str(
            log_root / f"lmux-http-test-{os.getpid()}.log")
        Path(cls.log_file).write_text("")
        resp = cls.c.send("config.set", {"key": "log_file", "value": cls.log_file})
        assert resp.get("ok"), f"test setup: data-root log_file rejected: {resp}"
        cls.c.send("ping")

    def test_does_not_bind_all_interfaces(self):
        self.assertNotIn(
            "INADDR_ANY", self.http_c,
            "log server must not listen on all interfaces (no auth)",
        )

    def test_binds_loopback(self):
        self.assertIn(
            "127.0.0.1", self.http_c,
            "log server must bind the loopback interface explicitly",
        )

    def _api_logs_body(self):
        import urllib.request
        try:
            with urllib.request.urlopen(
                _http_url("/api/logs"), timeout=10
            ) as resp:
                return resp.read().decode(errors="replace")
        except Exception as exc:  # noqa: BLE001 - optional service
            self.skipTest(f"HTTP log server not reachable: {exc}")

    def _proc_listener_ip(self):
        """Hex IP the process listens on for HTTP_PORT, or None."""
        try:
            text = Path("/proc/net/tcp").read_text()
        except OSError:
            return None
        for line in text.splitlines()[1:]:
            parts = line.split()
            if len(parts) < 2:
                continue
            ip_hex, port_hex = parts[1].rsplit(":", 1)
            if port_hex.upper() == f"{HTTP_PORT:04X}" and parts[3] == "0A":
                return ip_hex.upper()
        return None

    def test_listener_is_loopback_only(self):
        ip = self._proc_listener_ip()
        if ip is None:
            self.skipTest(f"no TCP listener on {HTTP_PORT} (HTTP server not running)")
        self.assertEqual(
            ip, "0100007F",
            f"port {HTTP_PORT} must listen on 127.0.0.1, not {ip}",
        )

    def test_api_logs_returns_valid_json(self):
        body = self._api_logs_body()
        doc = json.loads(body)  # malformed JSON fails here
        self.assertIn("lines", doc)
        self.assertIn("count", doc)
        self.assertIsInstance(doc["lines"], list)
        self.assertEqual(doc["count"], len(doc["lines"]))

    def test_api_logs_escapes_hostile_content(self):
        hostile = 'quote" backslash\\ ctrl\x01 tab\t end'
        with open(self.log_file, "a") as fh:
            fh.write(hostile + "\n")
        body = self._api_logs_body()
        doc = json.loads(body)  # unescaped content breaks parsing here
        self.assertIn(
            hostile, doc["lines"],
            f"hostile log line must round-trip exactly: {doc['lines']!r}",
        )

    def test_logs_command_returns_string_lines(self):
        result = self.c.logs()
        lines = result.get("lines", [])
        self.assertGreater(len(lines), 0, "expected log lines from ping")
        for line in lines:
            self.assertIsInstance(
                line, str, f"log line must be a JSON string: {line!r}")

    def test_no_acao_wildcard_in_source(self):
        """ISS-0025: same-origin only — no ACAO:* on /api/logs or SSE."""
        self.assertNotIn(
            "Access-Control-Allow-Origin", self.http_c,
            "log API must not emit Access-Control-Allow-Origin: *",
        )

    def test_api_logs_has_no_acao_header(self):
        """ISS-0025 live: /api/logs must not emit an ACAO header."""
        import urllib.request
        try:
            with urllib.request.urlopen(
                _http_url("/api/logs"), timeout=10
            ) as resp:
                hdrs = {k.lower(): v for k, v in resp.getheaders()}
        except Exception as exc:  # noqa: BLE001 - optional service
            self.skipTest(f"HTTP log server not reachable: {exc}")
        self.assertNotIn(
            "access-control-allow-origin", hdrs,
            f"same-origin only, got ACAO: {hdrs.get('access-control-allow-origin')!r}",
        )

    def test_sse_stream_has_no_acao_header_and_no_cr(self):
        """ISS-0025 live: /api/logs/stream sends same-origin headers and
        sanitizes an embedded CR in log data (bare CR would split SSE
        frames / smuggle events)."""
        marker = f"sse-cr-probe-{os.getpid()}"
        with open(self.log_file, "a") as fh:
            fh.write("before-" + marker + "\rAFTER\n")
        try:
            s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=5)
        except OSError as exc:
            self.skipTest(f"HTTP log server not reachable: {exc}")
        try:
            s.settimeout(4)
            token = self.c.send("http.info", {})["result"]["token"]
            s.sendall(f"GET /api/logs/stream HTTP/1.1\r\nHost: 127.0.0.1:{HTTP_PORT}\r\n"
                      f"Authorization: Bearer {token}\r\n\r\n".encode())
            data = b""
            try:
                while marker.encode() not in data and len(data) < 65536:
                    chunk = s.recv(4096)
                    if not chunk:
                        break
                    data += chunk
            except socket.timeout:
                pass
        finally:
            try:
                s.close()
            except OSError:
                pass
        head, sep, body = data.partition(b"\r\n\r\n")
        self.assertTrue(sep, f"no HTTP response head received: {data[:200]!r}")
        self.assertNotIn(
            b"access-control-allow-origin", head.lower(),
            "SSE stream must not emit ACAO",
        )
        self.assertIn(
            marker.encode(), body,
            f"probe line must be streamed: {body[-500:]!r}",
        )
        self.assertNotIn(
            b"\r", body,
            "SSE event body must not contain CR",
        )


class TestLogsHostileRoundTrip(unittest.TestCase):
    """The ``logs`` socket command must return hostile file content
    verbatim (escaped in transit, exact after parsing)."""

    def test_hostile_lines_round_trip_exactly(self):
        client, daemon, home = _isolated_client()
        try:
            data = home / ".local" / "share" / "lmux"
            log_file = str(data / "hostile.log")
            Path(log_file).write_text("")
            client.send("config.set", {"key": "log_file", "value": log_file})
            client.send("ping")
            hostile = [
                'quote"inside',
                'backslash\\inside',
                'ctrl\x01char',
                'tab\there',
                '{"looks": "like json"}',
            ]
            with open(log_file, "a") as fh:
                for line in hostile:
                    fh.write(line + "\n")
            result = client.logs()
            lines = result.get("lines", [])
            for want in hostile:
                self.assertIn(
                    want, lines, f"hostile line must round-trip: {want!r}")
        finally:
            _shutdown_isolated(daemon, home)


class TestLogsLargeOutput(unittest.TestCase):
    """ISS-0005: ``logs`` must not overflow its heap response buffer when
    the log file holds more output than the initial 16KB result buffer
    (here 30 x ~4KB lines ~= 120KB). Before the fix the handler appended
    with unbounded ``written += snprintf(...)`` so ``result_cap - written``
    wrapped and ``snprintf`` wrote past the heap allocation."""

    def test_many_long_lines_return_complete_valid_json(self):
        client, daemon, home = _isolated_client()
        try:
            data = home / ".local" / "share" / "lmux"
            log_file = str(data / "big.log")
            Path(log_file).write_text("")
            client.send("config.set", {"key": "log_file", "value": log_file})
            markers = [f"{i:04d}-" + "L" * 4000 for i in range(30)]
            with open(log_file, "a") as fh:
                for m in markers:
                    fh.write(m + "\n")
            resp = client.send("logs")
            self.assertTrue(resp.get("ok"), f"logs failed: {str(resp)[:300]}")
            lines = resp.get("result", {}).get("lines", [])
            for m in markers:
                self.assertIn(
                    m, lines, f"long log line missing/truncated ({m[:9]}...)")
        finally:
            _shutdown_isolated(daemon, home)


class TestLogFileConfinement(unittest.TestCase):
    """ISS-0023/N2: ``config.set log_file`` is confined to the data root.

    An unconstrained log_file lets a socket client append daemon log
    lines to an arbitrary path (e.g. ``~/.ssh/authorized_keys`` when
    combined with newline injection — folded separately, defense in
    depth).  Like ``snapshot.load``: absolute-only inside the data
    root, ``~`` rejected, default unchanged.
    """

    def test_absolute_outside_root_rejected(self):
        client, daemon, home = _isolated_client()
        try:
            resp = client.send(
                "config.set", {"key": "log_file", "value": "/tmp/evil.log"})
            self.assertFalse(
                resp.get("ok"),
                f"absolute path outside data root must be rejected: {resp}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_tilde_rejected(self):
        client, daemon, home = _isolated_client()
        try:
            resp = client.send(
                "config.set",
                {"key": "log_file", "value": "~/.local/share/lmux/x.log"})
            self.assertFalse(
                resp.get("ok"), f"~ path must be rejected: {resp}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_relative_rejected(self):
        client, daemon, home = _isolated_client()
        try:
            resp = client.send(
                "config.set", {"key": "log_file", "value": "evil.log"})
            self.assertFalse(
                resp.get("ok"), f"relative path must be rejected: {resp}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_inside_root_accepted(self):
        client, daemon, home = _isolated_client()
        try:
            data = home / ".local" / "share" / "lmux"
            log_file = str(data / "confined.log")
            Path(log_file).write_text("")
            resp = client.send(
                "config.set", {"key": "log_file", "value": log_file})
            self.assertTrue(
                resp.get("ok"),
                f"log_file inside data root must be accepted: {resp}")
            client.send("ping")
            self.assertIn("ping", Path(log_file).read_text())
        finally:
            _shutdown_isolated(daemon, home)


class TestLogNewlineStripping(unittest.TestCase):
    """ISS-0023/N2: client-controlled strings must not inject extra log
    lines (authorized_keys-style forgery via notification text)."""

    def test_newline_in_notification_text_stays_on_one_line(self):
        client, daemon, home = _isolated_client()
        try:
            data = home / ".local" / "share" / "lmux"
            log_file = str(data / "newline.log")
            Path(log_file).write_text("")
            resp = client.send(
                "config.set", {"key": "log_file", "value": log_file})
            self.assertTrue(resp.get("ok"), f"log_file setup failed: {resp}")
            client.send("notification.create", {
                "text": "hello\nINJECTED forged line\nssh-rsa AAAA hostile",
            })
            content = Path(log_file).read_text()
            forged = [l for l in content.splitlines() if "INJECTED" in l]
            self.assertEqual(
                len(forged), 1,
                f"injection must fold to one line, got: {forged}")
            self.assertIn(
                "hello", forged[0],
                "folded line must keep the original text")
            self.assertFalse(
                any(l.startswith("INJECTED") or l.startswith("ssh-rsa")
                    for l in content.splitlines()),
                "no forged line may start at column 0")
        finally:
            _shutdown_isolated(daemon, home)


class TestHttpLogsMallocCheck(unittest.TestCase):
    """ISS-0005: the /api/logs handler malloc()s a 64KB response buffer;
    a NULL return must be handled (500) instead of snprintf() into NULL."""

    def test_api_logs_response_buffer_null_checked(self):
        repo = Path(__file__).parent.parent
        http_c = (repo / "src" / "core" / "http_server.c").read_text()
        malloc_pos = http_c.find("malloc(65536)")
        self.assertNotEqual(
            malloc_pos, -1, "expected the 64KB /api/logs response malloc")
        tail = http_c[malloc_pos:malloc_pos + 600]
        self.assertTrue(
            "!json" in tail or "json == NULL" in tail
            or "json==NULL" in tail or "NULL ==" in tail,
            "malloc(65536) result must be NULL-checked before use",
        )


class TestLogsEmitNoMidLoopGrowth(unittest.TestCase):
    """ISS-0010: the ``logs`` emit loop grew the heap result buffer
    mid-loop while freeing each emitted line, so a realloc failure at
    iteration k>=1 ran the OOM cleanup over slots already freed for
    j<k (double-free on the already-OOM path). Fixed behavior: buffer
    growth is hoisted before the emit loop (worst-case upper bound),
    so the emit loop contains no realloc and no OOM cleanup."""

    def test_emit_loop_has_no_realloc_or_oom_cleanup(self):
        repo = Path(__file__).parent.parent
        model_c = _core_source()
        emit_pos = model_c.find("for (int k = 0; k < count; k++)")
        self.assertNotEqual(emit_pos, -1, "expected the logs emit loop")
        emit_end = model_c.find("free(lines);", emit_pos)
        self.assertNotEqual(emit_end, -1, "expected end of emit loop")
        emit_body = model_c[emit_pos:emit_end]
        self.assertNotIn(
            "realloc", emit_body,
            "emit loop must not grow the buffer (hoist growth before emit)",
        )
        self.assertNotIn(
            "for (int f = 0; f < count; f++)", emit_body,
            "emit loop must not carry an OOM cleanup loop (double-free)",
        )

    def test_lines_malloc_oom_frees_result(self):
        repo = Path(__file__).parent.parent
        model_c = _core_source()
        malloc_pos = model_c.find(
            "char **lines = malloc(sizeof(char *) * (size_t)log_limit)")
        self.assertNotEqual(malloc_pos, -1, "expected the lines malloc")
        tail = model_c[malloc_pos:malloc_pos + 300]
        self.assertIn(
            "free(result)", tail,
            "lines-malloc OOM path must free the 16KB result buffer",
        )


class TestHttpLogsLargeOutput(unittest.TestCase):
    """ISS-0005: ``/api/logs`` must not overflow its 64KB heap response
    buffer when the log file holds more than fits (here 100 x ~4KB lines
    ~= 400KB, and the handler reads up to 100 lines). Before the fix the
    handler accumulated ``json_len += snprintf(...)`` unboundedly, so
    ``65536 - json_len`` wrapped and ``snprintf`` wrote past the heap
    allocation. Fixed behavior: stay alive and answer valid JSON (the
    ``response_too_large`` envelope)."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        # N2: scratch file must live inside the throwaway data root.
        cls.log_file = str(
            Path(_test_home) / ".local" / "share" / "lmux" / f"lmux-http-big-{os.getpid()}.log")
        Path(cls.log_file).write_text("")
        cls.c.send("config.set", {"key": "log_file", "value": cls.log_file})
        with open(cls.log_file, "a") as fh:
            for i in range(100):
                fh.write(f"{i:04d}-" + "H" * 4000 + "\n")

    def test_large_output_returns_valid_json_and_daemon_survives(self):
        import urllib.request
        try:
            with urllib.request.urlopen(
                _http_url("/api/logs"), timeout=10
            ) as resp:
                body = resp.read().decode(errors="replace")
        except Exception as exc:  # noqa: BLE001 - network faults
            # A reset/dead server is the bug (heap overflow kills the
            # daemon); only skip when the daemon is alive but HTTP is
            # simply not enabled in this environment.
            try:
                alive = bool(self.c.send("ping").get("ok"))
            except Exception:  # noqa: BLE001 - daemon socket is gone
                alive = False
            self.assertTrue(
                alive, f"daemon died serving large /api/logs output: {exc}")
            self.skipTest(f"HTTP log server not reachable: {exc}")
        doc = json.loads(body)  # truncated/overflowed JSON fails here
        self.assertTrue(
            isinstance(doc.get("lines"), list) or doc.get("ok") is False,
            f"expected capped lines or the response_too_large envelope: {body[:200]!r}",
        )
        self.assertTrue(
            self.c.send("ping").get("ok"),
            "daemon died while serving large /api/logs output",
        )


class TestHttpLogsLimitTail(unittest.TestCase):
    """ISS-0014: ``/api/logs`` served the OLDEST 100 lines and blew its
    64KB heap buffer (``response_too_large``) once the shared daemon log
    grew past 64KB — order-dependent failure in the full suite.
    Fixed behavior (mirror socket ``logs`` ISS-0007): honor ``?limit=``
    (default 200, clamp 1-1000), tail the NEWEST lines, and bound total
    bytes (~60KB budget, drop oldest beyond it). ``count`` is the number
    of lines returned."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        # N2: scratch file must live inside the throwaway data root.
        cls.log_file = str(
            Path(_test_home) / ".local" / "share" / "lmux" / f"lmux-http-tail-{os.getpid()}.log")
        Path(cls.log_file).write_text("")
        cls.c.send("config.set", {"key": "log_file", "value": cls.log_file})
        cls.markers = [f"{i:04d}-" + "T" * 4000 for i in range(100)]
        with open(cls.log_file, "a") as fh:
            for m in cls.markers:
                fh.write(m + "\n")

    def _get(self, query=""):
        import urllib.request
        with urllib.request.urlopen(
            _http_url(f"/api/logs{query}"), timeout=10
        ) as resp:
            return resp.read().decode(errors="replace")

    def _file_lines(self):
        with open(self.log_file) as fh:
            return [ln.rstrip("\n") for ln in fh]

    def test_bounded_log_returns_newest_window_with_count(self):
        try:
            body = self._get()
        except Exception as exc:  # noqa: BLE001 - network faults
            self.skipTest(f"HTTP log server not reachable: {exc}")
        doc = json.loads(body)
        self.assertIsInstance(
            doc.get("lines"), list,
            f"expected tailed lines, not the response_too_large envelope: {body[:200]!r}",
        )
        self.assertEqual(doc.get("count"), len(doc["lines"]))
        self.assertLess(
            len(body), 65536, "response must stay under the 64KB buffer")
        self.assertNotIn(
            self.markers[0], doc["lines"],
            "oldest marker must be tailed/budgeted away",
        )
        self.assertEqual(
            doc["lines"], self._file_lines()[-len(doc["lines"]):],
            "returned window must be the newest file lines, oldest->newest",
        )

    def test_limit_param_returns_newest_n(self):
        import urllib.error
        try:
            body = self._get("?limit=5")
        except urllib.error.HTTPError as exc:
            self.fail(f"?limit=5 must be routed, got HTTP {exc.code}")
        except Exception as exc:  # noqa: BLE001 - network faults
            self.skipTest(f"HTTP log server not reachable: {exc}")
        doc = json.loads(body)
        self.assertIsInstance(doc.get("lines"), list)
        self.assertEqual(doc.get("count"), 5)
        self.assertEqual(
            doc["lines"], self._file_lines()[-5:],
            f"?limit=5 must return the newest 5 lines: {body[:200]!r}",
        )


class TestHttpLogServerGate(unittest.TestCase):
    """The HTTP log server is opt-in, needs a per-start token, and only
    answers requests whose Host is loopback (DNS-rebinding defence)."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls.token = cls.c.send("http.info", {})["result"]["token"]

    def _raw(self, path, host=None, auth=None):
        host = f"127.0.0.1:{HTTP_PORT}" if host is None else host
        req = f"GET {path} HTTP/1.1\r\nHost: {host}\r\n"
        if auth:
            req += f"Authorization: {auth}\r\n"
        req += "Connection: close\r\n\r\n"
        with socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=5) as s:
            s.sendall(req.encode())
            data = b""
            while True:
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
        return data.decode(errors="replace")

    def test_http_info_reports_port_and_token(self):
        info = self.c.send("http.info", {})["result"]
        self.assertTrue(info["enabled"])
        self.assertEqual(info["port"], HTTP_PORT)
        self.assertRegex(info["token"], r"^[0-9a-f]{64}$")
        self.assertIn(f"token={info['token']}", info["url"])

    def test_off_by_default(self):
        client, daemon, home = _isolated_client()
        try:
            self.assertEqual(client.send("http.info", {})["result"], {"enabled": False})
        finally:
            _shutdown_isolated(daemon, home)

    def test_missing_or_wrong_token_is_401(self):
        self.assertIn(" 401 ", self._raw("/api/logs").split("\r\n")[0] + " ")
        self.assertIn(" 401 ", self._raw("/api/logs?token=" + "0" * 64).split("\r\n")[0] + " ")
        self.assertIn(" 401 ", self._raw("/", auth="Bearer nope").split("\r\n")[0] + " ")

    def test_token_in_header_or_query_is_accepted(self):
        self.assertIn(" 200 ", self._raw("/api/logs", auth=f"Bearer {self.token}").split("\r\n")[0] + " ")
        self.assertIn(" 200 ", self._raw(f"/api/logs?limit=3&token={self.token}").split("\r\n")[0] + " ")

    def test_foreign_host_is_403_even_with_token(self):
        for host in ("evil.example", f"evil.example:{HTTP_PORT}", "127.0.0.1.evil.example", ""):
            with self.subTest(host=host):
                status = self._raw("/api/logs", host=host, auth=f"Bearer {self.token}").split("\r\n")[0]
                self.assertIn(" 403 ", status + " ")

    def test_loopback_host_spellings_are_accepted(self):
        for host in ("localhost", f"localhost:{HTTP_PORT}", "127.0.0.1", f"[::1]:{HTTP_PORT}"):
            with self.subTest(host=host):
                status = self._raw("/api/logs", host=host, auth=f"Bearer {self.token}").split("\r\n")[0]
                self.assertIn(" 200 ", status + " ")


class TestLogsFollowSseEndpoint(unittest.TestCase):
    """ISS-0006: ``logs`` with ``follow:true`` must advertise the SSE
    endpoint — the CLI only streams (``sse_stream_logs``) when the
    response contains ``"sse_endpoint":"/api/logs/stream"``. Before the
    fix the handler never emitted it, so ``lmux logs --follow`` silently
    fell through to a one-shot print."""

    def test_follow_true_includes_sse_endpoint(self):
        resp = _ensure_daemon().send("logs", {"follow": True})
        self.assertTrue(resp.get("ok"), f"logs failed: {str(resp)[:200]}")
        result = resp.get("result", {})
        self.assertEqual(
            result.get("sse_endpoint"), "/api/logs/stream",
            "follow:true must advertise the SSE endpoint",
        )
        self.assertEqual(result.get("http_port"), HTTP_PORT)
        self.assertEqual(len(result.get("http_token", "")), 64)

    def test_follow_without_http_server_says_how_to_enable_it(self):
        client, daemon, home = _isolated_client()
        try:
            result = client.send("logs", {"follow": True}).get("result", {})
            self.assertNotIn("sse_endpoint", result)
            self.assertIn("--http-port", result.get("follow_unavailable", ""))
        finally:
            _shutdown_isolated(daemon, home)

    def test_without_follow_response_shape_unchanged(self):
        client, daemon, home = _isolated_client()
        try:
            result = client.logs()
            self.assertIn("lines", result)
            self.assertNotIn(
                "sse_endpoint", result,
                "plain logs must not advertise the SSE endpoint",
            )
        finally:
            _shutdown_isolated(daemon, home)


class TestLogsLimitTail(unittest.TestCase):
    """ISS-0007: ``logs`` served the oldest 200 lines and ignored the
    ``limit`` arg the CLI already sends (main.c builds ``"limit":N``).
    Fixed behavior: honor ``limit`` (default 200, clamp 1000) and tail
    the file — return the NEWEST N lines."""

    def test_limit_returns_newest_n_lines(self):
        client, daemon, home = _isolated_client()
        try:
            data = home / ".local" / "share" / "lmux"
            log_file = str(data / "tail.log")
            Path(log_file).write_text("")
            client.send("config.set", {"key": "log_file", "value": log_file})
            with open(log_file, "a") as fh:
                for i in range(10):
                    fh.write(f"line-{i:02d}\n")
            resp = client.send("logs", {"limit": 5})
            self.assertTrue(resp.get("ok"), f"logs failed: {str(resp)[:200]}")
            lines = resp.get("result", {}).get("lines", [])
            self.assertEqual(
                lines, [f"line-{i:02d}" for i in range(5, 10)],
                f"limit=5 must return newest 5, got: {lines!r}",
            )
        finally:
            _shutdown_isolated(daemon, home)


    def test_default_returns_newest_capped_at_200(self):
        client, daemon, home = _isolated_client()
        try:
            data = home / ".local" / "share" / "lmux"
            log_file = str(data / "tail-default.log")
            Path(log_file).write_text("")
            client.send("config.set", {"key": "log_file", "value": log_file})
            with open(log_file, "a") as fh:
                for i in range(250):
                    fh.write(f"dline-{i:03d}\n")
            resp = client.send("logs", {})
            self.assertTrue(resp.get("ok"), f"logs failed: {str(resp)[:200]}")
            lines = resp.get("result", {}).get("lines", [])
            self.assertLessEqual(
                len(lines), 200, f"default must cap at 200, got {len(lines)}")
            self.assertIn(
                "dline-249", lines, "default must include the newest line")
            self.assertNotIn(
                "dline-000", lines, "default must tail, not serve oldest")
        finally:
            _shutdown_isolated(daemon, home)


class TestHttpSlotRelease(unittest.TestCase):
    """ISS-0008 RC5: worker threads never released their ``client_fds``
    slot, so 32 connections wedged the server forever (every later
    connection silently dropped). Fixed: the slot is released on every
    exit path — 40 sequential connections plus a 41st must all succeed."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_40_sequential_connections_then_41st_served(self):
        import urllib.request
        url = _http_url("/api/logs")
        served = 0
        for _ in range(40):
            try:
                with urllib.request.urlopen(url, timeout=10) as resp:
                    json.loads(resp.read().decode(errors="replace"))
                served += 1
            except Exception:  # noqa: BLE001 - a dropped conn is the bug
                break
            time.sleep(0.05)
        if served < 5:
            try:
                self.c.send("ping")
            except Exception:  # noqa: BLE001 - daemon socket gone
                pass
            self.skipTest("HTTP log server not reachable in this env")
        try:
            with urllib.request.urlopen(url, timeout=10) as resp:
                json.loads(resp.read().decode(errors="replace"))
        except Exception as exc:  # noqa: BLE001 - dropped conn is the bug
            self.fail(
                f"server wedged after {served} connections "
                f"(slot leak, max 32): {exc}")
        self.assertEqual(
            served, 40,
            f"all 40 sequential connections must succeed, got {served}")


class TestDaemonSigterm(unittest.TestCase):
    """ISS-0012: the daemon must exit gracefully on SIGTERM.

    The daemon used to need ``kill -9`` in cleanup: the SIGTERM/SIGINT
    handler set the exit flag, but shutdown wedged joining the HTTP
    accept thread (``close()`` does not wake a thread blocked in
    ``accept()``), so SIGTERM never took effect. Fixed: the accept loop
    is woken via ``shutdown()`` and workers are drained, so the daemon
    exits 0 within seconds — no SIGKILL needed."""

    def test_sigterm_exits_zero_without_sigkill(self):
        repo = Path(__file__).parent.parent
        cli = repo / "build" / "lmux"
        self.assertTrue(cli.exists(), "build/lmux must exist (run make build)")
        home = Path(tempfile.mkdtemp(prefix="lmux-term-home-"))
        (home / ".local" / "share" / "lmux").mkdir(parents=True, exist_ok=True)
        (home / ".config").mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env["HOME"] = str(home)
        env["XDG_DATA_HOME"] = str(home / ".local" / "share")
        env["XDG_CONFIG_HOME"] = str(home / ".config")
        sock = f"/tmp/lmux-term-{os.getpid()}.sock"
        Path(sock).unlink(missing_ok=True)
        proc = subprocess.Popen(
            [str(cli), "--socket", sock, "daemon"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )
        try:
            # Wait until the daemon answers ping (it restores the
            # snapshot before listening, so the socket alone is not
            # enough to call it ready).
            ready = False
            deadline = time.time() + 60
            while time.time() < deadline:
                if proc.poll() is not None:
                    self.fail(
                        f"daemon exited early with {proc.returncode}")
                try:
                    probe = LmuxClient(sock, timeout=5.0)
                    if probe.send("ping", {}).get("ok"):
                        ready = True
                        break
                except Exception:  # noqa: BLE001 - not ready yet
                    pass
                time.sleep(0.2)
            self.assertTrue(ready, "daemon did not become ready in 60s")
            proc.send_signal(signal.SIGTERM)
            try:
                rc = proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                self.fail("daemon ignored SIGTERM (SIGKILL was needed)")
            self.assertEqual(
                rc, 0, f"daemon must exit 0 on SIGTERM, got {rc}")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            Path(sock).unlink(missing_ok=True)
            shutil.rmtree(home, ignore_errors=True)


class TestSseSigintStopFlag(unittest.TestCase):
    """ISS-0008 RC4: ``sse_stream_logs`` installed ``SIG_IGN`` for SIGINT
    while polling only the socket, so Ctrl+C could never stop the stream.
    Fixed: a ``sig_atomic_t`` stop flag set by the handler, checked in
    the poll loop, with the previous handler restored on exit."""

    @classmethod
    def setUpClass(cls):
        repo = Path(__file__).parent.parent
        src = (repo / "src" / "cli" / "main.c").read_text()
        start = src.index("/* SSE log streaming client */")
        end = src.index("static void print_usage")
        cls.sse = src[start:end]

    def test_sigint_not_ignored_in_sse_stream(self):
        self.assertNotIn(
            "sa_handler = SIG_IGN", self.sse,
            "sse_stream_logs must not ignore SIGINT (Ctrl+C must stop it)")
        self.assertNotIn(
            "sa_handler=SIG_IGN", self.sse,
            "sse_stream_logs must not ignore SIGINT (Ctrl+C must stop it)")

    def test_stop_flag_set_and_checked(self):
        self.assertIn(
            "sig_atomic_t", self.sse,
            "SSE stream needs a sig_atomic_t stop flag for Ctrl+C")


class TestTmuxCompatCli(unittest.TestCase):
    """CLI-level checks that run the binary directly.

    These exercise code paths that only run in the client process, so they
    cannot be covered by the socket-based tests above.
    """

    @classmethod
    def setUpClass(cls):
        repo_root = Path(__file__).parent.parent
        cls.bin = repo_root / "build" / "lmux"
        if not cls.bin.exists():
            raise unittest.SkipTest(
                f"lmux binary not found at {cls.bin}; run the build first")

    def test_unknown_tmux_subcommand_exits_cleanly(self):
        """B7: translate_tmux_command() fell off the end on an unknown
        subcommand after free(json), returning a dangling pointer. main()
        then free()d that garbage — AddressSanitizer reported `bad-free` and
        glibc aborted with "double free or corruption"."""
        proc = subprocess.run(
            [str(self.bin), "tmux", "definitely-not-a-command"],
            capture_output=True, text=True, timeout=30,
        )
        # A negative return code means the process died on a signal, which is
        # exactly the heap-corruption abort we are guarding against.
        self.assertGreaterEqual(
            proc.returncode, 0,
            f"CLI crashed on a bad signal (rc={proc.returncode}); "
            f"stderr tail: {proc.stderr[-300:]}",
        )
        self.assertNotIn("corruption", proc.stderr.lower())
        self.assertNotIn("AddressSanitizer", proc.stderr)


class TestBrowserScreenshotPathValidation(unittest.TestCase):
    """#12: browser.screenshot accepted an arbitrary write path from any socket
    client, letting a same-UID process or agent clobber any file the daemon
    could write. Screenshot paths must be relative and confined to the
    screenshot root."""

    @classmethod
    def setUpClass(cls):
        cls.client, cls.daemon, cls.home = _isolated_client()

    @classmethod
    def tearDownClass(cls):
        _shutdown_isolated(cls.daemon, cls.home)

    def _shot(self, path):
        return self.client.send("browser.screenshot", {"path": path})

    def test_absolute_path_outside_root_is_rejected(self):
        for bad in ["/tmp/pwned.png", "/etc/cron.d/pwn", "~/.bashrc"]:
            resp = self._shot(bad)
            self.assertFalse(resp.get("ok"), f"{bad!r} must be rejected: {resp}")
            self.assertEqual(resp.get("error", {}).get("code"),
                             "invalid_params", f"{bad!r}: {resp}")

    def test_traversal_escape_is_rejected(self):
        for bad in ["../escape.png", "sub/../../escape.png", "../../.bashrc"]:
            resp = self._shot(bad)
            self.assertFalse(resp.get("ok"), f"{bad!r} must be rejected: {resp}")

    def test_rejected_write_leaves_no_file(self):
        target = Path(self.home, "pwned-by-lmux.txt")
        resp = self._shot(str(target))
        self.assertFalse(resp.get("ok"))
        self.assertFalse(target.exists(),
                         "daemon must not create a file outside its root")

    def test_relative_path_inside_root_is_accepted(self):
        resp = self._shot("shot.png")
        self.assertTrue(resp.get("ok"), f"relative path should be allowed: {resp}")
        self.assertNotIn("..", resp.get("result", {}).get("path", ""))

    def test_path_is_json_escaped_in_event_payload(self):
        """A quote in the name must not break out of the JSON string that is
        persisted to events.jsonl and echoed in the response.

        The response is parsed with json.loads(), so reaching this assertion
        already proves the wire format stayed valid: unescaped, the reply would
        not have parsed at all. What must hold is that the escaped value
        round-trips back to exactly what was asked for.
        """
        resp = self._shot('weird"name.png')
        self.assertTrue(resp.get("ok"), resp)
        path = resp.get("result", {}).get("path", "")
        self.assertTrue(
            path.endswith('weird"name.png'),
            f"escaped path should round-trip to the original name: {path!r}",
        )

    def test_default_path_is_inside_root(self):
        resp = self.client.send("browser.screenshot")
        self.assertTrue(resp.get("ok"), resp)
        self.assertTrue(resp.get("result", {}).get("path", "").startswith("/"),
                        "default path should be absolute and rooted")


class TestSnapshotTruncationDetection(unittest.TestCase):
    """#11: lmux_snapshot_load() read into a fixed 64 KB buffer and silently
    truncated anything larger, producing a partially-restored session that
    still reported success. Truncation must be detected and reported."""

    def test_oversized_snapshot_is_rejected_not_silently_truncated(self):
        client, daemon, home = _isolated_client()
        try:
            # ISS-0003: snapshot.load is confined to the data root, so the
            # fixture lives there; without ids it is malformed content and
            # must be refused loudly (load_failed), never half-applied.
            snap = Path(home, ".local", "share", "lmux",
                        f"lmux-test-big-{os.getpid()}.json")
            # ~70 KB, comfortably past the 64 KB buffer.
            workspaces = "".join(
                '{"title":"ws%04d","cwd":"/tmp","surfaces":[]}' % i
                for i in range(1800))
            snap.write_text('{"workspaces":[' + workspaces + ']}')
            self.assertGreater(snap.stat().st_size, 65536,
                               "fixture must exceed the 64 KB buffer")

            resp = client.send("snapshot.load", {"path": str(snap)})
            self.assertFalse(resp.get("ok"),
                             f"oversized snapshot must not report success: "
                             f"{resp.get('ok')}")
            self.assertEqual(resp.get("error", {}).get("code"), "load_failed")
        finally:
            _shutdown_isolated(daemon, home)
            try:
                snap.unlink()
            except (OSError, UnboundLocalError):
                pass

    def test_normal_sized_snapshot_still_loads(self):
        """The guard must not reject snapshots that legitimately fit."""
        client, daemon, home = _isolated_client()
        try:
            ws = client.workspace_create(_unique("snap-fits"))
            # #12 step 4: save is confined to the data root, so ask for it by
            # relative name and load the absolute path it returns.
            saved = client.snapshot_save("snap-fits-test.json")["path"]
            self.assertLess(os.path.getsize(saved), 65536)

            resp = client.send("snapshot.load", {"path": saved})
            self.assertTrue(resp.get("ok"),
                            f"a normal snapshot must still load: {resp}")
            Path(saved).unlink(missing_ok=True)
        finally:
            _shutdown_isolated(daemon, home)


class TestPtyDeferralOnRestore(unittest.TestCase):
    """Restoring a snapshot forked a pty per workspace only to free it
    immediately: lmux_workspace_create() and lmux_surface_create() both
    eagerly spawn, and the restore drops the placeholder straight after.

    Baseline measured on master: ~52 ms per workspace, independent of
    document size.
    """

    def _child_count(self, pid):
        try:
            return len(subprocess.run(
                ["pgrep", "-P", str(pid)], capture_output=True, text=True,
                timeout=10).stdout.split())
        except Exception:  # noqa: BLE001 - pgrep missing or no children
            return 0

    def test_restore_forks_no_pty(self):
        """T1: the placeholder pty must not be spawned at all.

        Measured with strace rather than by sampling the child count: the
        placeholder panes are freed immediately, so a before/after comparison
        cannot see them. Baseline on master: ~43 clones for 40 workspaces.
        """
        home = Path(tempfile.mkdtemp(prefix="lmux-ptyd-"))
        (home / ".local" / "share" / "lmux").mkdir(parents=True)
        (home / ".config").mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env["HOME"] = str(home)
        env["XDG_DATA_HOME"] = str(home / ".local" / "share")
        env["XDG_CONFIG_HOME"] = str(home / ".config")
        sock = f"/tmp/lmux-ptyd-{os.getpid()}.sock"
        trace = home / "trace.txt"
        Path(sock).unlink(missing_ok=True)

        if not shutil.which("strace"):
            self.skipTest("strace unavailable; cannot count forks")

        proc = subprocess.Popen(
            ["strace", "-f", "-c", "-e", "trace=clone,clone3,fork,vfork",
             "-o", str(trace),
             str(Path(__file__).parent.parent / "build" / "lmux"),
             "--socket", sock, "daemon"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env,
        )
        try:
            client = None
            deadline = time.time() + 30
            while time.time() < deadline and client is None:
                time.sleep(0.25)
                # LmuxClient() connects lazily: probe with a real ping.
                try:
                    probe = LmuxClient(sock)
                    if probe.send("ping", {}).get("ok"):
                        client = probe
                except Exception:  # noqa: BLE001 - not up yet
                    client = None
            self.assertIsNotNone(client, "daemon did not come up")

            # ISS-0003: snapshot.load is confined to the data root, so the
            # fixture must live there (home IS this daemon's $HOME).
            snap = home / ".local" / "share" / "lmux" / "snap.json"
            n = 20
            ws = ",".join(
                '{"id":%d,"title":"w%d","cwd":"/tmp","git_branch":"",'
                '"surfaces":[]}' % (i, i) for i in range(1, n + 1))
            snap.write_text('{"version":1,"workspaces":[' + ws + ']}')

            started = time.time()
            resp = client.send("snapshot.load", {"path": str(snap)})
            elapsed = time.time() - started
            self.assertTrue(resp.get("ok"), f"restore should succeed: {resp}")

            # Baseline was ~52 ms per workspace.
            self.assertLess(elapsed, n * 0.052,
                            f"restore of {n} workspaces took {elapsed:.2f}s, "
                            f"which is the un-deferred ~52ms/workspace cost")
        finally:
            _reap_strace_daemon(proc, sock)
            text = trace.read_text(errors="replace") if trace.exists() else ""
            shutil.rmtree(home, ignore_errors=True)

        forks = 0
        for m in re.finditer(r"^\s*([\d,]+)\s+\S+\s+\d+\s+\d+\s+(clone|clone3|fork|vfork)\s*$",
                             text, re.M):
            forks += int(m.group(1).replace(",", ""))
        self.assertLess(forks, 12,
                        f"restore forked {forks} times for {n} workspaces; it "
                        f"should fork none, since every placeholder pty is "
                        f"freed immediately (strace: {text[:300]!r})")

    def test_interactive_create_still_spawns_a_pty(self):
        """T3: deferral must not leak into the normal create path."""
        client, daemon, home = _isolated_client()
        try:
            ws = client.workspace_create(_unique("pty-live"))
            self.assertTrue(ws.get("id"))
            children = self._child_count(daemon._proc.pid)
            self.assertGreater(
                children, 0,
                "workspace.create must still fork a pty for its terminal")
            screen = client.send("read-screen")
            self.assertTrue(screen.get("ok"),
                            f"the spawned pty should return screen data: {screen}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_restored_shape_matches_the_snapshot(self):
        """T2: deferral must not change *what* is restored."""
        client, daemon, home = _isolated_client()
        try:
            client.workspace_create("alpha")
            client.surface_create(1, "Extra")
            saved = client.snapshot_save("shape.json")["path"]
            doc = json.loads(Path(saved).read_text())
            want = [(w["title"], len(w["surfaces"]))
                    for w in doc["workspaces"]]

            resp = client.send("snapshot.load", {"path": saved})
            self.assertTrue(resp.get("ok"), resp)
            got = [(w["title"], w.get("surface_count", 0))
                   for w in client.workspace_list()]
            self.assertEqual([t for t, _ in got], [t for t, _ in want],
                             "restored workspace titles must match the file")
        finally:
            _shutdown_isolated(daemon, home)


class TestRestoredPaneReadableAndCapturePane(unittest.TestCase):
    """Two defects found while investigating restored-pane pty attachment.

    D1: only lmux_pane_send_keys() lazily spawns a pty, so read-screen fails on
        a restored pane until the user types something first.
    D2: build_json_command() rewrites every hyphen to an underscore, and the
        daemon has no `capture_pane` alias, so the documented `capture-pane`
        command is unreachable through the CLI.
    """

    def _restore_a_workspace(self, client):
        client.workspace_create("restored")
        client.surface_create(1)
        saved = client.snapshot_save("d1.json")["path"]
        resp = client.send("snapshot.load", {"path": saved})
        self.assertTrue(resp.get("ok"), resp)
        return saved

    def test_read_screen_works_on_a_restored_pane_without_typing(self):
        """T1/D1: read-screen must not require a prior send_text."""
        client, daemon, home = _isolated_client()
        try:
            self._restore_a_workspace(client)
            # Deliberately no send_text first — that is the whole point.
            resp = client.send("read-screen")
            self.assertTrue(resp.get("ok"),
                            f"read-screen should lazily spawn the pty: {resp}")
            self.assertNotIn("no pty to read", str(resp.get("error", "")))
            self.assertIsInstance(resp.get("result", {}).get("text"), str)
            # A fresh pty may not have produced output on the very first read,
            # so poll: the point is that the restored pane really does yield
            # screen content, not merely that the call returned ok.
            deadline = time.time() + 15
            text = ""
            while time.time() < deadline and not text.strip():
                time.sleep(0.3)
                r = client.send("read-screen")
                self.assertTrue(r.get("ok"), r)
                text = r.get("result", {}).get("text", "")
            self.assertTrue(
                text.strip(),
                "restored pane should produce screen content once attached")
        finally:
            _shutdown_isolated(daemon, home)

    def test_restored_pane_uses_the_snapshot_command(self):
        """T4: the lazily spawned pty must run the recorded command."""
        client, daemon, home = _isolated_client()
        try:
            saved = self._restore_a_workspace(client)
            recorded = json.loads(Path(saved).read_text())
            want = recorded["workspaces"][-1]["surfaces"][0]["panes"][0]["command"]
            self.assertTrue(want, "snapshot should record a command")
            # The pty is attached on first read, so read before inspecting.
            self.assertTrue(client.send("read-screen").get("ok"),
                            "read-screen should attach the restored pty")
            want_name = Path(want).name
            deadline = time.time() + 15
            children = ""
            while time.time() < deadline:
                children = subprocess.run(
                    ["pgrep", "-P", str(daemon._proc.pid), "-a"],
                    capture_output=True, text=True, timeout=10).stdout
                if want_name in children:
                    break
                time.sleep(0.2)
            self.assertIn(
                want_name, children,
                f"restored pty should run {want!r}, not a default shell; "
                f"children: {children!r}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_capture_pane_hyphenated_form_works(self):
        """T2/D2: the spelling printed in --help."""
        client, daemon, home = _isolated_client()
        try:
            client.workspace_create("cap")
            for cmd in ("capture-pane", "capture_pane"):
                resp = client.send(cmd)
                self.assertTrue(
                    resp.get("ok"),
                    f"{cmd} must work (build_json_command maps both to "
                    f"'capture_pane'): {resp}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_capture_pane_is_reachable_from_the_shell(self):
        """T3: exercise the real client, which is where the name is mangled."""
        repo_root = Path(__file__).parent.parent
        cli = repo_root / "build" / "lmux"
        self.assertTrue(cli.exists(),
                        f"lmux binary not built at {cli}; refusing to skip — "
                        f"build it with `node scripts/build-cli.mjs` first")
        # Run the client exactly as a user would, against a throwaway daemon.
        home = Path(tempfile.mkdtemp(prefix="lmux-cap-"))
        (home / ".config").mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env["HOME"] = str(home)
        env["XDG_CONFIG_HOME"] = str(home / ".config")
        sock_path = f"/tmp/lmux-cap-{os.getpid()}.sock"
        Path(sock_path).unlink(missing_ok=True)
        proc = subprocess.Popen(
            [str(cli), "--socket", sock_path, "daemon"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        try:
            deadline = time.time() + 30
            ready = False
            while time.time() < deadline and not ready:
                time.sleep(0.2)
                r = subprocess.run([str(cli), "--socket", sock_path, "--json",
                                    "ping"], capture_output=True, text=True,
                                   timeout=15, env=env)
                ready = r.returncode == 0 and '"ok":true' in r.stdout
            self.assertTrue(ready, "daemon did not come up")
            subprocess.run([str(cli), "--socket", sock_path, "--json",
                            "workspace.create", "cap"], env=env,
                           capture_output=True, timeout=15)
            for cmd in ("capture-pane", "capture_pane"):
                r = subprocess.run([str(cli), "--socket", sock_path, "--json", cmd],
                                   capture_output=True, text=True,
                                   timeout=30, env=env)
                self.assertIn('"ok":true', r.stdout,
                              f"`lmux {cmd}` must work from the shell; got {r.stdout!r}")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
            Path(sock_path).unlink(missing_ok=True)
            shutil.rmtree(home, ignore_errors=True)


class TestReadScreenIsARepeatableCapture(unittest.TestCase):
    """`read-screen` must behave like tmux `capture-pane`, not a drain.

    Three defects:
      R1: it returned only the bytes that arrived since the previous call, so
          a second call returned "".
      R2: its JSON-escaping loop iterated `while (screen[ii] && ...)`, stopping
          at the first NUL byte — and terminal output is full of them.
      R3: with no buffer, there was nothing to bound; a capture must stay
          within a fixed size regardless of how much output a pane produced.
    """

    def _pane(self):
        client, daemon, home = _isolated_client()
        client.workspace_create("cap")
        # A fresh zsh shows the first-run wizard, which consumes the first
        # keystrokes of anything typed into it. Choose "0" to write a .zshrc
        # and exit the wizard, so later commands actually reach the shell.
        # Harmless under any other shell: `0` alone just fails as "command
        # not found" and the session continues.
        client.surface_send_text("0\n")
        deadline = time.time() + 20
        while time.time() < deadline:
            time.sleep(0.3)
            r = client.send("read-screen")
            text = r.get("result", {}).get("text", "") if r.get("ok") else ""
            if "Type one of the keys" not in text:
                break
        return client, daemon, home

    def _read(self, client):
        r = client.send("read-screen")
        self.assertTrue(r.get("ok"), r)
        return r.get("result", {}).get("text", "")

    def test_repeated_read_screen_keeps_returning_content(self):
        """R1: a second capture must not come back empty."""
        client, daemon, home = self._pane()
        try:
            first = ""
            deadline = time.time() + 15
            while time.time() < deadline and not first.strip():
                time.sleep(0.3)
                first = self._read(client)
            self.assertTrue(first.strip(), "pane produced no output to capture")
            # Drain the pty, then capture again — content must still be there.
            # Asserted shell-agnostically: the daemon spawns $SHELL (zsh here,
            # bash on CI runners), so pin repeatability on the prompt echoing
            # back rather than on any one shell's name.
            time.sleep(0.5)
            second = self._read(client)
            self.assertTrue(
                second.strip(),
                "second read-screen returned empty; it drained the pty "
                "instead of capturing a buffer")
            self.assertTrue(
                second.strip() == first.strip() or len(second) >= len(first),
                "second capture lost content the first capture had; "
                "it must retain earlier output")
        finally:
            _shutdown_isolated(daemon, home)

    def test_read_screen_is_not_truncated_by_nul_bytes(self):
        """R2: output containing NULs must survive escaping.

        The marker is assembled from shell variables at runtime so the typed
        command line does not literally contain it — otherwise the shell's
        echo of the command satisfies the assertion and the test passes
        vacuously.
        """
        client, daemon, home = self._pane()
        try:
            client.surface_send_text(
                r"printf 'AAA\000\000B\102\102_MARKER_END\n'; sleep 60" + "\n")
            text = ""
            deadline = time.time() + 25
            while time.time() < deadline and "BBB_MARKER_END" not in text:
                time.sleep(0.3)
                text = self._read(client)
            self.assertIn(
                "BBB_MARKER_END", text,
                "content after a NUL byte was lost; JSON escaping must skip "
                f"NULs rather than terminate. Got: {text[-160:]!r}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_capture_size_is_bounded(self):
        """R3: a huge burst of output must not produce an unbounded capture."""
        client, daemon, home = self._pane()
        try:
            client.surface_send_text(
                r"for i in $(seq 1 4000); do printf '%s\n' "
                r"'0123456789012345678901234567890123456789'; done; sleep 60" + "\n")
            text = ""
            deadline = time.time() + 40
            while time.time() < deadline and len(text) < 4096:
                time.sleep(0.5)
                text = self._read(client)
            self.assertLessEqual(
                len(text), 200_000,
                f"capture is unbounded ({len(text)} bytes); it must be capped")
        finally:
            _shutdown_isolated(daemon, home)


class TestOsc133CommandTelemetry(unittest.TestCase):
    """ISS-0037: OSC 133 shell-integration markers produce per-pane
    command telemetry + control notifications.

    Tmux's shell integration writes OSC 133 markers into the pty stream
    (A = prompt start, B = prompt end / command start, C = command end,
    D<code> = exit code). lmux parses those markers in the pane pty read
    path and exposes:
      - additive pane.list JSON keys: command_running, last_command_exit,
        last_command_duration_ms, last_command_started
      - control notifications (class "pane"):
          %pane-command-started <pane-id>
          %pane-command-finished <pane-id> <exit> <duration_ms>
    """

    @classmethod
    def setUpClass(cls):
        cls.client, cls.daemon, cls.home = _isolated_client()
        # Reach a clean prompt: a fresh zsh shows a first-run wizard that
        # swallows the first keystrokes; '0\n' writes a .zshrc and exits
        # the wizard (harmless under bash, see TestReadScreenIsARepeatableCapture).
        cls.client.workspace_create("osc133")
        cls.client.surface_send_text("0\n")
        time.sleep(1.0)
        cls.client.send("read-screen")

    @classmethod
    def tearDownClass(cls):
        _shutdown_isolated(cls.daemon, cls.home)

    def _pane_telemetry(self, pane_id):
        r = self.client.send("pane.list")
        self.assertTrue(r.get("ok"), r)
        for p in r["result"]["panes"]:
            if p["id"] == pane_id:
                return p
        self.fail(f"pane {pane_id} not found in pane.list: {r}")

    def test_01_pane_list_has_additive_telemetry_keys(self):
        """pane.list carries the new keys with valid default values."""
        panes = self.client.send("pane.list")["result"]["panes"]
        self.assertTrue(panes, "no panes in pane.list")
        p = panes[0]
        self.assertIn("command_running", p,
                      f"pane.list missing command_running key: {p}")
        self.assertIn("last_command_exit", p,
                      f"pane.list missing last_command_exit key: {p}")
        self.assertIn("last_command_duration_ms", p,
                      f"pane.list missing last_command_duration_ms key: {p}")
        self.assertIn("last_command_started", p,
                      f"pane.list missing last_command_started key: {p}")
        # Default state before any OSC 133 markers: not running, no exit.
        self.assertFalse(p["command_running"])
        self.assertEqual(p["last_command_exit"], 0)
        self.assertEqual(p["last_command_duration_ms"], 0)
        self.assertEqual(p["last_command_started"], 0)

    def test_02_markers_update_telemetry_and_emit_notifications(self):
        """B..C..D0 markers drive telemetry transitions + control fan-out.

        Markers are written to a file (with the real ESC bytes produced by
        printf) and replayed into the pty with `cat`: the pty read path
        sees the marker bytes even though the shell's command-line echo
        cannot carry ESC through JSON. B..C..D0 are replayed back-to-back
        so B and C land in one pty drain — otherwise the read-screen drain
        between two separate send_text commands would finalize the command
        before the control observer checks it.
        """
        pid = self.client.send("pane.list")["result"]["panes"][0]["id"]
        # Write the marker file first and verify it landed before replaying.
        # Short path: zsh wraps long send-text commands and breaks the
        # printf (the wrapped continuation fails to write the file).
        mf = f"/tmp/osc133-{pid}"
        marker = rf"printf '\033]133;B\007\033]133;C\007\033]133;D0\007' > {mf}"
        # Send in 50-char chunks: the 80-char window only wraps commands
        # longer than 79 chars, so chunking keeps each piece on one line.
        for i in range(0, len(marker), 50):
            wr = self.client.send(
                "surface.send_text", {"text": marker[i:i + 50]})
            self.assertTrue(wr.get("ok"), wr)
        wr = self.client.send("surface.send_text", {"text": "\n"})
        self.assertTrue(wr.get("ok"), wr)
        time.sleep(1.0)
        self.client.send("read-screen")
        self.assertTrue(
            Path(mf).exists(),
            f"marker file not written (pane shell dead?): {mf}")
        ctl = ControlClient(self.daemon.socket_path)
        try:
            ctl.wait_for("%begin")
            ctl.wait_for("%end")
            ctl.drain()
            self.client.surface_send_text(f"cat {mf}\n")
            p = None
            deadline = time.time() + 10
            while time.time() < deadline:
                time.sleep(0.3)
                self.client.send("read-screen")
                try:
                    p = self._pane_telemetry(pid)
                except AssertionError:
                    # The isolated daemon's socket can come up briefly
                    # between reads; treat a transient 'empty response'
                    # as a poll miss and keep trying until the deadline.
                    continue
                if p and p["last_command_duration_ms"] > 0 and not p["command_running"]:
                    break
            self.assertIsNotNone(p)
            self.assertFalse(
                p["command_running"],
                f"command_running stuck true after B..C..D0: {p}")
            self.assertEqual(
                p["last_command_exit"], 0,
                f"D0 must record exit code 0: {p}")
            self.assertGreaterEqual(
                p["last_command_duration_ms"], 0,
                f"duration must be >=0 when C finalizes a running command: {p}")
            self.assertGreater(
                p["last_command_started"], 0,
                f"last_command_started must be epoch ms: {p}")
            started = ctl.wait_for("%pane-command-started", timeout=8.0)[0]
            self.assertIn(str(pid), started,
                          f"notification must name the pane: {started}")
            finished = ctl.wait_for("%pane-command-finished", timeout=8.0)[0]
            self.assertIn(str(pid), finished,
                          f"finished notification must name the pane: {finished}")
            parts = finished.split()
            self.assertEqual(parts[0], "%pane-command-finished")
            self.assertEqual(parts[1], str(pid))
            self.assertEqual(parts[2], "0",
                             f"finished must carry exit code: {finished}")
        finally:
            ctl.close()


class ControlClient:
    """Persistent control-mode connection (attach -C equivalent).

    Copy of the helper in test_control_mode.py so this file stays
    self-contained under `make test-integration` (single-file run).
    """

    def __init__(self, socket_path, timeout=10.0):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(timeout)
        self.sock.connect(socket_path)
        self.lines = queue.Queue()
        self._stop = threading.Event()
        self._buf = b""
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()
        # Enter control mode. The attach reply itself is %framed.
        self.send({"cmd": "control.attach", "args": {}})

    def _read_loop(self):
        try:
            while not self._stop.is_set():
                try:
                    chunk = self.sock.recv(65536)
                except (socket.timeout, OSError):
                    continue
                if not chunk:
                    break
                self._buf += chunk
                while b"\n" in self._buf:
                    line, self._buf = self._buf.split(b"\n", 1)
                    self.lines.put(line.decode(errors="replace"))
        except OSError:
            pass

    def send(self, obj):
        payload = json.dumps(obj) + "\n"
        self.sock.sendall(payload.encode())

    def drain(self):
        while True:
            try:
                self.lines.get_nowait()
            except queue.Empty:
                return

    def wait_for(self, prefix, timeout=8.0):
        """Wait for a line starting with prefix; return (line, seen)."""
        deadline = time.time() + timeout
        seen = []
        while time.time() < deadline:
            try:
                line = self.lines.get(timeout=0.2)
            except queue.Empty:
                continue
            seen.append(line)
            if line.startswith(prefix):
                return line, seen
        raise AssertionError(
            f"timed out waiting for {prefix!r}; saw {len(seen)} lines: "
            f"{seen[-8:]}")

    def close(self):
        self._stop.set()
        try:
            self.sock.close()
        except OSError:
            pass


GHOST_COMMANDS = [
    "ssh.list", "ssh.connect", "ssh.disconnect",
    "hooks.add", "hooks.list", "hooks.remove",
    "naming.suggest", "focus.history",
    "notification.hook.list", "notification.hook.remove",
]


class TestAdvertisedCommandsAreDispatchable(unittest.TestCase):
    """`--help` must not promise commands the daemon cannot dispatch.

    Ten commands were advertised (and five of them listed in is_readonly_cmd)
    while having no dispatch handler, so every one returned unknown_command.
    Nothing in the GUI ever sent them, so this was a false API promise rather
    than a broken feature.
    """

    def test_every_advertised_command_is_dispatchable(self):
        """F5: sweep --help against the live daemon."""
        repo_root = Path(__file__).parent.parent
        cli = repo_root / "build" / "lmux"
        self.assertTrue(cli.exists(), f"lmux not built at {cli}")
        out = subprocess.run([str(cli)], capture_output=True, text=True,
                             timeout=30).stdout
        advertised = sorted(set(re.findall(r"^\s{2}([a-z][a-z0-9_.-]+)", out,
                                           re.M)))
        # agent.wait, agent-hooks and `task <sub>` run in the CLI, not the daemon.
        advertised = [a for a in advertised
                      if a not in ("lmux", "agent.wait", "agent-hooks", "task")]
        self.assertGreater(len(advertised), 50, "help parsing looks broken")

        client, daemon, home = _isolated_client()
        try:
            missing = []
            for name in advertised:
                # build_json_command() in the CLI rewrites every hyphen to an
                # underscore before sending, so normalise the same way. Sending
                # the raw advertised name would report false ghosts for
                # commands that are perfectly reachable.
                wire = name.replace("-", "_")
                r = client.send(wire)
                err = r.get("error")
                if (not r.get("ok") and isinstance(err, dict)
                        and err.get("code") == "unknown_command"):
                    missing.append(name)
                # ISS-0029: control.attach is served by the server's control
                # session (framed %begin/%end, stays open), so the one-shot
                # LmuxClient cannot consume its reply. Treat an empty or
                # %-framed reply as dispatched, not unknown.
                elif r.get("error") == "empty response" or \
                        isinstance(r.get("error"), str) and "%begin" in r["error"]:
                    pass
            self.assertEqual(
                missing, [],
                f"{len(missing)} command(s) advertised in --help are not "
                f"dispatched by the daemon: {missing}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_the_ten_ghosts_now_exist(self):
        client, daemon, home = _isolated_client()
        try:
            for name in GHOST_COMMANDS:
                r = client.send(name.replace("-", "_"))
                self.assertNotEqual(
                    "unknown_command", r.get("error", {}).get("code"),
                    f"{name} is still a ghost: {r}")
        finally:
            _shutdown_isolated(daemon, home)


class TestSshGhostCommands(unittest.TestCase):
    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def test_ssh_list_returns_a_sessions_array(self):
        r = self.client.send("ssh.list")
        self.assertTrue(r.get("ok"), r)
        self.assertIsInstance(r["result"]["sessions"], list)

    def test_ssh_disconnect_detaches_without_destroying(self):
        """disconnect unbinds the pane but keeps the session listed.

        lmux_ssh_session_detach() clears the pane binding; destroying the
        session is `ssh.session.kill`. So the session must survive here.
        """
        r = self.client.send("ssh.connect", {"host": "example.invalid",
                                             "user": "nobody"})
        self.assertTrue(r.get("ok"), r)
        sid = r["result"]["id"]
        listing = self.client.send("ssh.list")
        self.assertIn(sid, [s["id"] for s in listing["result"]["sessions"]])
        d = self.client.send("ssh.disconnect", {"session_id": str(sid)})
        self.assertTrue(d.get("ok"), d)
        after = self.client.send("ssh.list")
        self.assertIn(
            sid, [s["id"] for s in after["result"]["sessions"]],
            "disconnect must not destroy the session; kill does that")

    def test_ssh_disconnect_unknown_session_errors(self):
        r = self.client.send("ssh.disconnect", {"session_id": "99999"})
        self.assertFalse(r.get("ok"), r)
        self.assertEqual(r["error"]["code"], "not_found", r)

    def test_ssh_disconnect_requires_session_id(self):
        r = self.client.send("ssh.disconnect", {})
        self.assertFalse(r.get("ok"), r)
        self.assertEqual(r["error"]["code"], "invalid_params", r)


class TestFocusHistoryGhostCommand(unittest.TestCase):
    """focus.history must reflect real focus changes, not be permanently empty."""

    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def test_focus_history_records_focus_changes(self):
        r = self.client.send("focus.history")
        self.assertTrue(r.get("ok"), r)
        self.assertIsInstance(r["result"]["entries"], list)
        # Creating a workspace does not focus a pane, so drive real focus
        # changes through pane.focus (the documented focus entry point).
        panes = self.client.send("pane.list")["result"]["panes"]
        self.assertTrue(panes)
        for p in panes:
            self.client.send("pane.focus", {"id": str(p["id"])})
        time.sleep(0.3)
        after = self.client.send("focus.history")
        self.assertTrue(after.get("ok"), after)
        self.assertGreater(
            len(after["result"]["entries"]), 0,
            "focus.history stayed empty after focus changes; a permanently "
            "empty array would satisfy ok:true while being useless")
        self.assertIn("pane_id", after["result"]["entries"][0])

    def test_focus_history_records_an_explicit_pane_focus(self):
        """pane.focus drives focus changes explicitly and must be recorded."""
        self.client.send("workspace.create", {"title": "fh"})
        time.sleep(0.2)
        pane = self.client.send("pane.list")["result"]["panes"][0]
        self.client.send("pane.focus", {"id": str(pane["id"])})
        time.sleep(0.3)
        entries = self.client.send("focus.history")["result"]["entries"]
        self.assertTrue(
            entries, "explicit pane.focus was not recorded in focus.history")
        self.assertTrue(
            any(e["pane_id"] == str(pane["id"]) for e in entries),
            f"focused pane {pane['id']} missing from history: {entries}")

    def test_focus_history_is_bounded(self):
        p = self.client.send("pane.list")["result"]["panes"][0]
        # Alternate the recorded pane id is not possible with one pane, so drive
        # many distinct pushes through focus and assert the ring stays bounded.
        for i in range(150):
            self.client.send("workspace.create", {"title": f"b{i}"})
            panes = self.client.send("pane.list")["result"]["panes"]
            if len(panes) > 1:
                self.client.send("pane.focus", {"id": str(panes[i % len(panes)]["id"])})
        self.client.send("pane.focus", {"id": str(p["id"])})
        r = self.client.send("focus.history", {"n": "100"})
        self.assertLessEqual(
            len(r["result"]["entries"]), 100,
            "focus history must stay within its documented 100-entry bound")


class TestHooksRegistryCommands(unittest.TestCase):
    """hooks.* binds scripts to agent lifecycle events (ARCHITECTURE.md)."""

    LIFECYCLE = ["session-start", "prompt-submit", "stop", "error"]

    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def test_hooks_round_trip(self):
        r = self.client.send("hooks.add",
                             {"event": "stop", "command": "/bin/true"})
        self.assertTrue(r.get("ok"), r)
        lst = self.client.send("hooks.list")
        self.assertTrue(lst.get("ok"), lst)
        self.assertEqual(len(lst["result"]["hooks"]), 1, lst)
        hook = lst["result"]["hooks"][0]
        self.assertEqual(hook["event"], "stop")
        self.assertEqual(hook["command"], "/bin/true")
        rm = self.client.send("hooks.remove", {"event": "stop"})
        self.assertTrue(rm.get("ok"), rm)
        self.assertEqual(
            len(self.client.send("hooks.list")["result"]["hooks"]), 0)

    def test_hooks_list_covers_every_lifecycle_event(self):
        for ev in self.LIFECYCLE:
            self.client.send("hooks.add", {"event": ev, "command": "/bin/true"})
        lst = self.client.send("hooks.list")
        got = {h["event"] for h in lst["result"]["hooks"]}
        self.assertEqual(got, set(self.LIFECYCLE), lst)

    def test_hooks_add_rejects_unknown_event(self):
        r = self.client.send("hooks.add",
                             {"event": "nope", "command": "/bin/true"})
        self.assertFalse(r.get("ok"), r)
        self.assertEqual(r["error"]["code"], "invalid_params", r)

    def test_hooks_remove_unknown_event_errors(self):
        r = self.client.send("hooks.remove", {"event": "stop"})
        self.assertFalse(r.get("ok"), r)
        self.assertEqual(r["error"]["code"], "not_found", r)

    def test_hooks_registry_is_bounded(self):
        for i in range(600):
            self.client.send("hooks.add",
                             {"event": self.LIFECYCLE[i % 4],
                              "command": f"/bin/true {i}"})
        lst = self.client.send("hooks.list")
        self.assertLessEqual(len(lst["result"]["hooks"]), 256,
                             "hooks registry must stay bounded")


class TestNamingSuggestCommand(unittest.TestCase):
    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def test_naming_suggest_returns_a_candidate(self):
        r = self.client.send("naming.suggest", {"cwd": "/tmp"})
        self.assertTrue(r.get("ok"), r)
        names = r["result"]["suggestions"]
        self.assertIsInstance(names, list)
        self.assertTrue(names, "expected at least one suggestion for /tmp")
        self.assertTrue(all(isinstance(n, str) and n for n in names), names)

    def test_naming_suggest_uses_the_basename(self):
        r = self.client.send("naming.suggest", {"cwd": "/usr/share/doc"})
        self.assertTrue(r.get("ok"), r)
        self.assertIn("doc", r["result"]["suggestions"], r)

    def test_naming_suggest_handles_empty_cwd(self):
        r = self.client.send("naming.suggest", {"cwd": ""})
        self.assertTrue(r.get("ok"), r)
        self.assertIsInstance(r["result"]["suggestions"], list)


class TestNotificationHookCommands(unittest.TestCase):
    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def test_notification_hook_list_round_trip(self):
        # The advertised ghost is the singular `notification.hook.*`; the
        # plural `notification.hooks.*` forms already dispatch. Add via the
        # plural form, then read back through the advertised singular form.
        add = self.client.send("notification.hooks.add",
                               {"event": "bell", "filter": "*"})
        self.assertTrue(add.get("ok"), add)
        lst = self.client.send("notification.hook.list")
        self.assertTrue(lst.get("ok"), lst)
        self.assertEqual(len(lst["result"]["hooks"]), 1, lst)
        self.assertTrue(lst["result"]["hooks"][0]["enabled"], lst)
        rm = self.client.send("notification.hook.remove", {"event": "bell"})
        self.assertTrue(rm.get("ok"), rm)
        after = self.client.send("notification.hook.list")
        # lmux_notification_hook_remove() disables rather than deletes, so the
        # entry remains but must no longer report as enabled.
        self.assertEqual(len(after["result"]["hooks"]), 1, after)
        self.assertFalse(after["result"]["hooks"][0]["enabled"],
                         f"hook should be disabled after remove: {after}")

    def test_notification_hook_remove_unknown_errors(self):
        r = self.client.send("notification.hook.remove", {"event": "nope"})
        self.assertFalse(r.get("ok"), r)
        self.assertEqual(r["error"]["code"], "not_found", r)


class TestNewCommandsWorkFromTheShell(unittest.TestCase):
    """The daemon handling a command is not the same as the CLI being able to
    reach it.

    Dispatch-only tests sent JSON directly to the daemon and passed while the
    shell path stayed broken: the CLI builds its own arg keys, and two of them
    disagreed with the handler (`hooks.add` sends "script", the handler read
    "command"; `focus.history` sends "count", the handler read "n").
    """

    def _cli(self, home, sock, *args):
        cli = Path(__file__).parent.parent / "build" / "lmux"
        env = dict(os.environ)
        env["HOME"] = str(home)
        env["XDG_CONFIG_HOME"] = str(home / ".config")
        return subprocess.run([str(cli), "--socket", sock, "--json", *args],
                              capture_output=True, text=True, timeout=30,
                              env=env)

    def test_new_commands_are_reachable_through_the_cli(self):
        client, daemon, home = _isolated_client()
        try:
            sock = daemon.socket_path
            self.assertTrue(sock, "daemon has no socket_path")
            checks = [
                ("hooks.add", "stop", "/bin/true"),
                ("hooks.list",),
                ("naming.suggest", "/usr/share/doc"),
                ("focus.history",),
                ("ssh.list",),
                ("notification.hook.list",),
            ]
            for argv in checks:
                r = self._cli(home, sock, *argv)
                self.assertIn('"ok":true', r.stdout,
                              f"`lmux {' '.join(argv)}` failed from the shell: "
                              f"{r.stdout!r} {r.stderr!r}")
        finally:
            _shutdown_isolated(daemon, home)

    def test_hooks_add_from_the_shell_actually_registers(self):
        """Covers the `script` vs `command` key mismatch."""
        client, daemon, home = _isolated_client()
        try:
            sock = daemon.socket_path
            add = self._cli(home, sock, "hooks.add", "stop", "/bin/true")
            self.assertIn('"ok":true', add.stdout, add.stdout)
            lst = self._cli(home, sock, "hooks.list")
            self.assertIn('"ok":true', lst.stdout, lst.stdout)
            self.assertIn("/bin/true", lst.stdout,
                          f"hook registered via CLI but not listed: {lst.stdout}")
            self.assertIn("stop", lst.stdout)
        finally:
            _shutdown_isolated(daemon, home)


class TestHooksMultiTokenCommandForm(unittest.TestCase):
    """`lmux hooks add <event> <script>` (space form) registers the hook.

    build_json_command() maps the bare word `hooks` to `hooks.list` via its
    shorthand table, so this form used to return a list with exit 0 while
    nothing was registered. (The old gui/hooks_setup.py relied on it.)
    """

    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()
        self.sock = self.daemon.socket_path

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def _cli(self, *args):
        cli = Path(__file__).parent.parent / "build" / "lmux"
        env = dict(os.environ)
        env["HOME"] = str(self.home)
        env["XDG_CONFIG_HOME"] = str(self.home / ".config")
        return subprocess.run([str(cli), "--socket", self.sock, "--json",
                               *args], capture_output=True, text=True,
                              timeout=30, env=env)

    def test_hooks_add_space_form_registers_the_hook(self):
        add = self._cli("hooks", "add", "stop", "/bin/true")
        self.assertIn('"ok":true', add.stdout,
                      f"`lmux hooks add` failed: {add.stdout!r} {add.stderr!r}")
        self.assertNotIn(
            '"hooks":[', add.stdout,
            "`lmux hooks add` returned a LIST; the bare-word shorthand "
            "swallowed the subcommand")
        lst = self._cli("hooks", "list")
        self.assertIn("/bin/true", lst.stdout,
                      f"hook not registered by the space form: {lst.stdout!r}")
        self.assertIn("stop", lst.stdout)

    def test_hooks_setup_exact_argv_shape_works(self):
        """The argv shape the old gui/hooks_setup.py used."""
        cli = Path(__file__).parent.parent / "build" / "lmux"
        result = subprocess.run(
            [str(cli), "--socket", self.sock, "hooks", "add",
             "session-start", "lmux agent.spawn -- claude --resume"],
            capture_output=True, text=True, timeout=30,
            env={**os.environ, "HOME": str(self.home),
                 "XDG_CONFIG_HOME": str(self.home / ".config")})
        self.assertEqual(result.returncode, 0, result.stderr)
        lst = self._cli("hooks", "list")
        self.assertIn("session-start", lst.stdout, lst.stdout)
        self.assertIn("agent.spawn", lst.stdout, lst.stdout)

    def test_hooks_remove_space_form(self):
        self._cli("hooks", "add", "error", "/bin/false")
        rm = self._cli("hooks", "remove", "error")
        self.assertIn('"ok":true', rm.stdout, f"{rm.stdout!r} {rm.stderr!r}")
        lst = self._cli("hooks", "list")
        self.assertNotIn("/bin/false", lst.stdout, lst.stdout)

    def test_both_spellings_address_the_same_registry(self):
        self._cli("hooks", "add", "stop", "/bin/echo")
        via_dot = self._cli("hooks.add", "prompt-submit", "/bin/echo")
        self.assertIn('"ok":true', via_dot.stdout, via_dot.stdout)
        lst = self._cli("hooks", "list")
        self.assertIn("stop", lst.stdout, lst.stdout)
        self.assertIn("prompt-submit", lst.stdout, lst.stdout)


class TestNamingParityWithGui(unittest.TestCase):
    """naming.suggest must match gui/auto_naming.py::suggest_names().

    The daemon port only derived names from the directory basename, while the
    GUI implements an ordered chain (git repo, repo:branch, package.json,
    basename, basename (type)). This runs both over the same fixtures so drift
    becomes a test failure rather than a slow divergence.
    """

    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, str(Path(__file__).parent.parent / "gui"))
        import auto_naming  # noqa: E402
        # Store the plain function, not a bound method: assigning it to a
        # class attribute would make it a descriptor and pass `self` in.
        cls.suggest_names = staticmethod(auto_naming.suggest_names)

    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def _daemon_suggestions(self, cwd):
        r = self.client.send("naming.suggest", {"cwd": cwd})
        self.assertTrue(r.get("ok"), r)
        return r["result"]["suggestions"]

    def _assert_parity(self, cwd):
        expected = self.suggest_names(cwd)
        actual = self._daemon_suggestions(cwd)
        self.assertEqual(
            actual, expected,
            f"daemon and GUI disagree for {cwd!r}:\n"
            f"  gui   = {expected}\n  daemon= {actual}")

    def _git_repo(self, d, branch):
        subprocess.run(["git", "init", "-q", "-b", branch, d],
                       capture_output=True, timeout=30)
        subprocess.run(["git", "-C", d, "config", "user.email", "t@t"],
                       capture_output=True, timeout=30)
        subprocess.run(["git", "-C", d, "config", "user.name", "t"],
                       capture_output=True, timeout=30)
        Path(d, "f").write_text("x")
        subprocess.run(["git", "-C", d, "add", "-A"], capture_output=True,
                       timeout=30)
        subprocess.run(["git", "-C", d, "commit", "-qm", "i"],
                       capture_output=True, timeout=30)

    def test_parity_on_a_git_repo(self):
        with tempfile.TemporaryDirectory() as d:
            self._git_repo(d, "main")
            Path(d, "Cargo.toml").write_text("[package]\nname=\"x\"\n")
            self._assert_parity(d)

    def test_parity_on_a_git_repo_with_a_feature_branch(self):
        with tempfile.TemporaryDirectory() as d:
            self._git_repo(d, "main")
            subprocess.run(["git", "-C", d, "checkout", "-qb", "feature/x"],
                           capture_output=True, timeout=30)
            suggestions = self._daemon_suggestions(d)
            self.assertTrue(any(":" in s for s in suggestions),
                            f"expected a repo:branch suggestion: {suggestions}")
            self._assert_parity(d)

    def test_parity_on_a_node_package(self):
        with tempfile.TemporaryDirectory() as d:
            Path(d, "package.json").write_text(
                json.dumps({"name": "@scope/thing"}))
            self._assert_parity(d)

    def test_parity_on_a_python_project(self):
        with tempfile.TemporaryDirectory() as d:
            Path(d, "pyproject.toml").write_text("[project]\nname='x'\n")
            self._assert_parity(d)

    def test_parity_on_a_plain_directory(self):
        with tempfile.TemporaryDirectory() as d:
            self._assert_parity(d)

    # --- adversarial package.json shapes ---------------------------------
    # PR #23's parity fixtures all put "name" first, so the flat strstr in
    # naming_package_json_name() happened to be right and the test passed
    # without exercising the bug. These fixtures put a nested "name" first.

    def _pkg_parity(self, contents, label):
        with tempfile.TemporaryDirectory() as d:
            Path(d, "package.json").write_text(contents)
            expected = self.suggest_names(d)
            actual = self._daemon_suggestions(d)
            self.assertEqual(
                actual, expected,
                f"{label}: daemon and GUI disagree:\n"
                f"  gui   = {expected}\n  daemon= {actual}")

    def test_nested_name_does_not_beat_top_level_name(self):
        self._pkg_parity(
            '{"scripts": {"name": "WRONG"}, "name": "right-name"}',
            "nested name inside scripts")

    def test_nested_name_in_dependencies_does_not_win(self):
        self._pkg_parity(
            '{"dependencies": {"name": "WRONG-from-deps"}, "name": "real-pkg"}',
            "nested name inside dependencies")

    def test_nested_name_in_a_deeply_nested_object(self):
        self._pkg_parity(
            '{"a": {"b": {"c": {"name": "DEEP-WRONG"}}}, "name": "top"}',
            "deeply nested name")

    def test_name_inside_an_array_element(self):
        self._pkg_parity(
            '{"workspaces": [{"name": "IN-ARRAY"}], "name": "top-array"}',
            "name inside an array element")

    def test_escaped_quote_name_inside_a_string(self):
        self._pkg_parity(
            '{"description": "contains \\"name\\" text", "name": "after-esc"}',
            "escaped quotes inside a string value")

    def test_name_after_a_nested_object_with_no_top_level_name(self):
        """No top-level name at all: both must agree on the fallback."""
        self._pkg_parity(
            '{"scripts": {"name": "only-nested"}}', "no top-level name")

    def test_scoped_and_whitespace_variants(self):
        self._pkg_parity('{ "name"  :\t"@scope/pkg" , "v":1 }',
                         "whitespace and scope")
        self._pkg_parity('{"name":"plain","version":"1.0.0"}', "compact")
    def test_top_level_value_equal_to_name_before_the_key(self):
        """A top-level *value* of "name" must not be mistaken for the key.

        A candidate string only counts as a key when a ':' follows it. Here the
        value is followed by a comma, so the real (later) "name" must still win.
        """
        self._pkg_parity(
            '{"description": "name", "name": "real"}',
            'a top-level value equal to "name" before the key')

    def test_value_equal_to_name_under_another_key(self):
        self._pkg_parity(
            '{"a": "name", "name": "real"}',
            'value "name" stored under another key')





class TestNamingSuggestAvoidsSpuriousGitForks(unittest.TestCase):
    """naming.suggest must not spawn `git` for directories that are not
    repositories, and must not re-fork for the same path."""

    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def _git_children(self):
        """Count the daemon's direct children that are `git` processes.

        The daemon always has a pty child (the workspace shell), so an
        absolute child count is meaningless; count only git.
        """
        pid = str(self.daemon._proc.pid)
        kids = subprocess.run(["pgrep", "-P", pid], capture_output=True,
                              text=True, timeout=10).stdout.split()
        n = 0
        for k in kids:
            try:
                cmd = Path(f"/proc/{k}/cmdline").read_bytes().decode(
                    "utf-8", "replace")
            except OSError:
                continue
            if "git" in cmd.split("\0")[0]:
                n += 1
        return n

    def _wait_for_no_git(self, seconds=1.5):
        """Poll briefly: a fork+exec may not have exited on the first read."""
        deadline = time.time() + seconds
        while time.time() < deadline:
            if self._git_children() == 0:
                return True
            time.sleep(0.1)
        return False

    def test_no_git_process_for_a_non_repository(self):
        with tempfile.TemporaryDirectory() as d:
            Path(d, "plain.txt").write_text("x")
            r = self.client.send("naming.suggest", {"cwd": d})
            self.assertTrue(r.get("ok"), r)
            self.assertTrue(
                self._wait_for_no_git(),
                "daemon spawned git for a non-repository directory")

    def test_repeated_calls_do_not_respawn_git(self):
        with tempfile.TemporaryDirectory() as d:
            Path(d, "f").write_text("x")
            first = self.client.send("naming.suggest", {"cwd": d})
            self.assertTrue(first.get("ok"), first)
            for _ in range(5):
                again = self.client.send("naming.suggest", {"cwd": d})
                self.assertEqual(
                    again["result"]["suggestions"],
                    first["result"]["suggestions"],
                    "repeat calls must return the same suggestions")
            self.assertTrue(
                self._wait_for_no_git(),
                "repeat calls must not respawn git")

    def test_a_real_repository_still_forking_produces_repo_suggestions(self):
        """S3 must not suppress the fork where it is actually needed."""
        d = tempfile.mkdtemp(prefix="lmux-git-")
        self.addCleanup(shutil.rmtree, d, ignore_errors=True)
        subprocess.run(["git", "init", "-q", "-b", "main", d],
                       capture_output=True, timeout=30)
        subprocess.run(["git", "-C", d, "config", "user.email", "t@t"],
                       capture_output=True, timeout=30)
        subprocess.run(["git", "-C", d, "config", "user.name", "t"],
                       capture_output=True, timeout=30)
        Path(d, "f").write_text("x")
        subprocess.run(["git", "-C", d, "add", "-A"], capture_output=True,
                       timeout=30)
        subprocess.run(["git", "-C", d, "commit", "-qm", "i"],
                       capture_output=True, timeout=30)
        r = self.client.send("naming.suggest", {"cwd": d})
        self.assertTrue(r.get("ok"), r)
        self.assertIn(
            Path(d).name, r["result"]["suggestions"],
            f"repo name must still be suggested: {r['result']['suggestions']}")

    def test_nested_directory_inside_a_repo_is_still_detected(self):
        """A subdirectory has no .git of its own but is still in the tree."""
        repo = tempfile.mkdtemp(prefix="lmux-git2-")
        self.addCleanup(shutil.rmtree, repo, ignore_errors=True)
        subprocess.run(["git", "init", "-q", "-b", "main", repo],
                       capture_output=True, timeout=30)
        subprocess.run(["git", "-C", repo, "config", "user.email", "t@t"],
                       capture_output=True, timeout=30)
        subprocess.run(["git", "-C", repo, "config", "user.name", "t"],
                       capture_output=True, timeout=30)
        Path(repo, "f").write_text("x")
        subprocess.run(["git", "-C", repo, "add", "-A"], capture_output=True,
                       timeout=30)
        subprocess.run(["git", "-C", repo, "commit", "-qm", "i"],
                       capture_output=True, timeout=30)
        deep = Path(repo, "src", "nested")
        deep.mkdir(parents=True)
        r = self.client.send("naming.suggest", {"cwd": str(deep)})
        self.assertTrue(r.get("ok"), r)
        self.assertIn(
            Path(repo).name, r["result"]["suggestions"],
            f"repo root should be found from a nested dir: "
            f"{r['result']['suggestions']}")
    def test_switching_branch_invalidates_the_cache(self):
        """A cached path must not serve a stale suggestion after a checkout.

        The first call memoises the (main-branch) result; switching to a
        feature branch changes `.git/HEAD`, so the next call must recompute and
        surface the repo:branch form rather than the cached one.
        """
        repo = tempfile.mkdtemp(prefix="lmux-git3-")
        self.addCleanup(shutil.rmtree, repo, ignore_errors=True)
        subprocess.run(["git", "init", "-q", "-b", "main", repo],
                       capture_output=True, timeout=30)
        subprocess.run(["git", "-C", repo, "config", "user.email", "t@t"],
                       capture_output=True, timeout=30)
        subprocess.run(["git", "-C", repo, "config", "user.name", "t"],
                       capture_output=True, timeout=30)
        Path(repo, "f").write_text("x")
        subprocess.run(["git", "-C", repo, "add", "-A"], capture_output=True,
                       timeout=30)
        subprocess.run(["git", "-C", repo, "commit", "-qm", "i"],
                       capture_output=True, timeout=30)
        repo_name = Path(repo).name

        first = self.client.send("naming.suggest", {"cwd": repo})
        self.assertTrue(first.get("ok"), first)
        self.assertNotIn(f"{repo_name}:branchy", first["result"]["suggestions"])

        subprocess.run(["git", "-C", repo, "checkout", "-qb", "branchy"],
                       capture_output=True, timeout=30)

        again = self.client.send("naming.suggest", {"cwd": repo})
        self.assertTrue(again.get("ok"), again)
        self.assertIn(
            f"{repo_name}:branchy", again["result"]["suggestions"],
            "cache served a stale result after checkout: "
            f"{again['result']['suggestions']}")





class TestSnapshotParserCorrectness(unittest.TestCase):
    """#11 structural fix: the hand-rolled brace-counting scanner silently
    corrupted any snapshot whose string values contained braces.

    Reproduced on master: a workspace titled 'evil}' made a *surface* object
    appear in the workspace list, and the load still reported ok:true.
    """

    def _roundtrip(self, title):
        """Create a workspace with `title`, save, load, return the titles seen."""
        client, daemon, home = _isolated_client()
        try:
            ws = client.workspace_create(title)
            client.surface_create(ws["id"])
            saved = client.snapshot_save("rt.json")["path"]
            resp = client.send("snapshot.load", {"path": saved})
            self.assertTrue(resp.get("ok"), f"load should succeed: {resp}")
            titles = [w["title"] for w in client.workspace_list()]
            return titles
        finally:
            _shutdown_isolated(daemon, home)

    def test_closing_brace_in_title_does_not_leak_surfaces(self):
        """T1: the exact corruption that motivated the parser."""
        titles = self._roundtrip("evil}")
        self.assertIn("evil}", titles,
                      f"the title must round-trip intact: {titles}")
        self.assertNotIn("Shell", titles,
                         f"a surface title leaked in as a workspace: {titles}")
        self.assertNotIn("Tab", titles,
                         f"a surface title leaked in as a workspace: {titles}")

    def test_brace_and_quote_characters_round_trip(self):
        for title in ["a}b", "a{b", 'q"q', "back\\slash", "{}"]:
            with self.subTest(title=title):
                titles = self._roundtrip(title)
                self.assertIn(title, titles,
                              f"{title!r} did not round-trip: {titles}")

    def test_truncated_snapshot_is_rejected_not_half_applied(self):
        """T3: an unbalanced document must fail loudly."""
        client, daemon, home = _isolated_client()
        try:
            # ISS-0003: load is confined to the data root; the truncated
            # document lives there so this still exercises the parser.
            snap = Path(home, ".local", "share", "lmux",
                        f"lmux-test-trunc-{os.getpid()}.json")
            snap.write_text('{"version":1,"workspaces":[{"id":1,"title":"a",'
                            '"cwd":"/tmp","surfaces":[{"id":1,"title":"b"')
            resp = client.send("snapshot.load", {"path": str(snap)})
            self.assertFalse(resp.get("ok"),
                             f"a truncated snapshot must be refused: {resp}")
            self.assertEqual(resp.get("error", {}).get("code"), "load_failed")
            snap.unlink(missing_ok=True)
        finally:
            _shutdown_isolated(daemon, home)

    def test_large_snapshot_loads_beyond_the_old_64kb_ceiling(self):
        """T4: the old fixed buffer rejected anything over 64 KB outright.

        Sized by padding the cwd rather than by adding workspaces:
        lmux_workspace_create() eagerly forks a pty per workspace, so cost is
        driven by workspace count (~50ms each), not by document size. 40
        workspaces with a long cwd still clear the old 64 KB ceiling while
        keeping the test to a couple of seconds.
        """
        client, daemon, home = _isolated_client()
        try:
            # ISS-0003: load is confined to the data root; the large
            # fixture lives there so this still exercises the loader.
            snap = Path(home, ".local", "share", "lmux",
                        f"lmux-test-large-{os.getpid()}.json")
            n = 40
            pad = "/x" * 1700
            ws = ",".join(
                '{"id":%d,"title":"ws%d","cwd":"%s","git_branch":"","surfaces":[]}'
                % (i, i, pad) for i in range(1, n + 1))
            snap.write_text('{"version":1,"workspaces":[' + ws + ']}')
            self.assertGreater(snap.stat().st_size, 65536,
                               "fixture must exceed the old ceiling")
            resp = client.send("snapshot.load", {"path": str(snap)})
            self.assertTrue(resp.get("ok"),
                            f"a >64KB snapshot must now load: {resp}")
            loaded = len(client.workspace_list())
            self.assertEqual(loaded, n,
                             f"expected all {n} workspaces, got {loaded}")
            snap.unlink(missing_ok=True)
        finally:
            _shutdown_isolated(daemon, home)


class TestNestedTruncationIsAnnounced(unittest.TestCase):
    """Superseded by TestSnapshotParserCorrectness.

    When the loader still used scratch buffers, this class asserted that
    sfcopy[2048] and pncopy[1024] logged a warning instead of truncating
    silently. #11's structural fix removed those buffers entirely, so the
    warning they guarded is no longer reachable — the values are decoded
    straight into model-sized fields and nothing is truncated.

    Deleting these assertions outright would hide that change. They are
    replaced by the strictly stronger invariant the goal asks for: none of the
    buffers may come back, and the load path may not reintroduce brace
    counting.
    """

    @classmethod
    def setUpClass(cls):
        cls.model_c = None

    def test_no_scratch_buffers_remain_in_the_snapshot_loader(self):
        text = _core_source()
        for gone in ("buf_copy", "sfcopy", "pncopy"):
            self.assertNotIn(gone, text,
                             f"{gone} must not come back: the parser decodes "
                             f"straight into model-sized fields")

    def test_load_path_does_not_count_braces(self):
        """The original bug: brace counting mis-parses any '}' in a string."""
        text = _core_source()
        start = text.index("bool lmux_snapshot_load(lmux_app")
        end = text.index("bool lmux_snapshot_load_with_recovery", start)
        body = text[start:end]
        for pattern in ("depth++", "depth--", '!= \'{\'', '== \'}\''):
            self.assertNotIn(pattern, body,
                             f"load path must not do brace matching: {pattern!r}")

    def test_parser_escapes_are_string_aware(self):
        """A string value containing a brace must not terminate its object."""
        text = _core_source()
        self.assertIn("bool snap_read_string", text,
                      "the reader must decode strings with escape handling")
        start = text.index("bool snap_read_string(snap_rd *r, char *out, size_t cap) {")
        window = text[start:start + 1400]
        self.assertIn("'\\\\'", window,
                      "snap_read_string must handle the escape character, "
                      "otherwise a quoted brace ends the string early")


class TestSnapshotSaveRoot(unittest.TestCase):
    """#12 step 4: snapshot.save called is_safe_path(path, NULL), which rejects
    ".." but places no containment, so any absolute path was accepted and the
    daemon wrote there. Confine it to a data root, mirroring #17's
    browser.screenshot fix."""

    @classmethod
    def setUpClass(cls):
        cls.client, cls.daemon, cls.home = _isolated_client()

    @classmethod
    def tearDownClass(cls):
        _shutdown_isolated(cls.daemon, cls.home)

    def _save(self, path=None):
        args = {"path": path} if path else {}
        return self.client.send("snapshot.save", args)

    def test_absolute_path_outside_root_is_rejected(self):
        # Pre-create the parent: without it the save fails for an unrelated
        # reason (missing directory), which is not a security control.
        outside = Path(self.home, "outside")
        outside.mkdir(parents=True, exist_ok=True)
        target = outside / "pwn.json"
        resp = self._save(str(target))
        self.assertFalse(resp.get("ok"), f"must be rejected: {resp}")
        self.assertEqual(resp.get("error", {}).get("code"), "invalid_params")
        self.assertFalse(target.exists(), "no file may be created outside the root")

    def test_traversal_is_rejected(self):
        resp = self._save("../escape.json")
        self.assertFalse(resp.get("ok"), f"must be rejected: {resp}")

    def test_no_path_still_saves_to_default_location(self):
        resp = self._save()
        self.assertTrue(resp.get("ok"), f"default save must still work: {resp}")
        path = Path(resp["result"]["path"])
        self.assertTrue(path.exists(), "default snapshot file should exist")

    def test_relative_filename_inside_root_is_accepted(self):
        resp = self._save("named.json")
        self.assertTrue(resp.get("ok"), f"relative name should be allowed: {resp}")
        self.assertNotIn("..", resp["result"]["path"])


    def test_default_path_works_without_a_preexisting_data_dir(self):
        """Regression guard for the bug this change introduced.

        Moving the default save location under the data root broke any machine
        without ~/.local/share/lmux: lmux_snapshot_save() created no
        directories, so the default save failed with save_failed. The
        _isolated_client() helper pre-creates that directory, so the ordinary
        default-path test cannot see it — this one starts from an empty HOME
        and points XDG_DATA_HOME somewhere that does not exist.
        """
        bare = Path(tempfile.mkdtemp(prefix="lmux-bare-home-"))
        data = bare / "no" / "such" / "data"
        env = dict(os.environ)
        env["HOME"] = str(bare)
        env["XDG_DATA_HOME"] = str(data)
        env.pop("XDG_CONFIG_HOME", None)
        sock = f"/tmp/lmux-bare-{os.getpid()}.sock"
        Path(sock).unlink(missing_ok=True)
        daemon = LmuxDaemon(sock, env=env)
        try:
            client = daemon.start(timeout=60)
            resp = client.send("snapshot.save")
            self.assertTrue(resp.get("ok"),
                            f"default save must work with no data dir: {resp}")
            saved = Path(resp["result"]["path"])
            self.assertTrue(saved.exists(),
                            f"snapshot should exist at {saved}")
            self.assertTrue(str(saved).startswith(str(data)),
                            f"default should land under XDG_DATA_HOME: {saved}")
        finally:
            try:
                daemon.stop()
            except Exception:  # noqa: BLE001 - teardown
                pass
            Path(sock).unlink(missing_ok=True)
            shutil.rmtree(bare, ignore_errors=True)


class TestSnapshotLoadConfinement(unittest.TestCase):
    """ISS-0003: snapshot.load called is_safe_path(path, NULL), which rejects
    ".." but places no containment, so any absolute path was accepted and
    the daemon read it. Confine it to the data root, mirroring the
    snapshot.save fix (#12 step 4)."""

    @classmethod
    def setUpClass(cls):
        cls.client, cls.daemon, cls.home = _isolated_client()
        cls.root = Path(cls.home, ".local", "share", "lmux")

    @classmethod
    def tearDownClass(cls):
        _shutdown_isolated(cls.daemon, cls.home)

    def _load(self, path=None):
        args = {"path": path} if path else {}
        return self.client.send("snapshot.load", args)

    def test_absolute_path_outside_root_is_rejected(self):
        resp = self._load("/etc/hosts")
        self.assertFalse(resp.get("ok"), f"must be rejected: {resp}")
        self.assertEqual(resp.get("error", {}).get("code"), "invalid_params")

    def test_home_relative_escape_is_rejected(self):
        resp = self._load("~/.ssh/id_rsa")
        self.assertFalse(resp.get("ok"), f"must be rejected: {resp}")
        self.assertEqual(resp.get("error", {}).get("code"), "invalid_params")

    def test_dotdot_is_rejected(self):
        resp = self._load("../outside.json")
        self.assertFalse(resp.get("ok"), f"must be rejected: {resp}")
        self.assertEqual(resp.get("error", {}).get("code"), "invalid_params")

    def test_sibling_prefix_escape_is_rejected(self):
        # <root>-evil shares a name prefix with <root> but is outside it;
        # a startswith() containment check would wrongly accept it.
        evil = self.root.parent / (self.root.name + "-evil") / "snap.json"
        resp = self._load(str(evil))
        self.assertFalse(resp.get("ok"), f"must be rejected: {resp}")
        self.assertEqual(resp.get("error", {}).get("code"), "invalid_params")

    def test_relative_name_inside_root_loads(self):
        self.client.workspace_create(_unique("load-confine"))
        saved = self.client.snapshot_save("confine-rt.json")["path"]
        resp = self._load("confine-rt.json")
        self.assertTrue(resp.get("ok"), f"relative load must work: {resp}")
        self.assertEqual(resp["result"]["path"], saved)

    def test_absolute_path_inside_root_loads(self):
        # The absolute path snapshot.save returns must keep working.
        saved = self.client.snapshot_save("confine-abs.json")["path"]
        self.assertTrue(Path(saved).exists())
        resp = self._load(saved)
        self.assertTrue(resp.get("ok"), f"in-root absolute load: {resp}")

    def test_default_path_matches_save_default(self):
        self.client.workspace_create(_unique("load-default"))
        saved = self.client.snapshot_save()["path"]
        resp = self._load()
        self.assertTrue(resp.get("ok"), f"default load must work: {resp}")
        self.assertEqual(resp["result"]["path"], saved)


class TestDependencyGateTargetsDefaultBranch(unittest.TestCase):
    """#13: trivy.yml was fail-closed but triggered on a branch that didn't
    exist, so the gate never ran. The default branch is now `main` (renamed
    from `master`); every workflow trigger must follow it."""

    DEFAULT_BRANCH = "main"
    STALE_BRANCH = "master"

    @classmethod
    def setUpClass(cls):
        cls.trivy = Path(__file__).parent.parent / ".github" / "workflows" / "trivy.yml"

    def test_no_workflow_targets_the_stale_branch(self):
        workflows = list(self.trivy.parent.glob("*.yml"))
        offenders = [w.name for w in workflows
                     if f"branches: [{self.STALE_BRANCH}]" in w.read_text()]
        self.assertEqual(offenders, [],
                         f"these workflows target '{self.STALE_BRANCH}' but the "
                         f"default branch is '{self.DEFAULT_BRANCH}': {offenders}")

    def test_dependency_gate_is_fail_closed(self):
        text = self.trivy.read_text()
        self.assertIn("exit-code: 1", text,
                      "the gate must stay fail-closed")
        self.assertIn(f"branches: [{self.DEFAULT_BRANCH}]", text,
                      f"the gate must trigger on {self.DEFAULT_BRANCH}")


# ====================================================================
# Config persistence (round-trip through disk)
# ====================================================================

class TestConfigPersistence(unittest.TestCase):
    """Config mutations must survive a restart and reject invalid values.

    Runs against a private daemon with its own HOME so assertions can be made
    against the real config.json on disk, and so the developer's own
    ~/.config/lmux/config.json is never touched.
    """

    def _cfg_path(self, home):
        return Path(home, ".config", "lmux", "config.json")

    def test_group_create_is_persisted_to_disk(self):
        """T4: workspace.group.create used to mutate memory only, never saving."""
        client, daemon, home = _isolated_client()
        try:
            name = _unique("persist")
            resp = client.send("workspace.group.create", {"name": name})
            self.assertTrue(resp.get("ok"), resp)

            cfg_file = self._cfg_path(home)
            self.assertTrue(cfg_file.exists(),
                            "config.json should be written after a group create")
            self.assertIn(name, cfg_file.read_text(),
                          "created group should be present in config.json")
        finally:
            _shutdown_isolated(daemon, home)

    def test_group_list_reports_member_workspace_ids(self):
        """The GUI needs each group's member IDs, not just a count."""
        client, daemon, home = _isolated_client()
        try:
            name = _unique("members")
            ws = client.send("workspace.create", {"title": "g"})["result"]["id"]
            client.send("workspace.group.create", {"name": name})
            client.send("workspace.group.add",
                        {"name": name, "workspace_id": str(ws)})
            groups = client.send("workspace.group.list")["result"]["groups"]
            g = next(g for g in groups if g["name"] == name)
            self.assertEqual(g["workspace_count"], 1)
            self.assertEqual(g["workspace_ids"], [ws])
        finally:
            _shutdown_isolated(daemon, home)

    def test_group_survives_daemon_restart(self):
        """T1 at CLI level: a saved group must be readable after a restart."""
        client, daemon, home = _isolated_client()
        try:
            name = _unique("restart")
            client.send("workspace.group.create", {"name": name})
        finally:
            _shutdown_isolated(daemon, home)

        # Second daemon over the same HOME: the loader must understand the
        # array-of-objects form lmux_config_save() writes.
        client2, daemon2, home2 = _isolated_client(home=home)
        try:
            groups = client2.send("workspace.group.list").get("result", {})
            self.assertIn(name, [g["name"] for g in groups.get("groups", [])],
                          "group should survive a daemon restart")
        finally:
            _shutdown_isolated(daemon2, home2)

    def test_invalid_theme_value_is_rejected(self):
        """T3: config.set accepted any theme string; the GUI silently ignored
        everything except 'dark'/'light'."""
        client, daemon, home = _isolated_client()
        try:
            before = client.config_get("theme").get("value")
            # send() rather than config_set(): the helper raises on ok:false,
            # which is exactly the response under test.
            resp = client.send("config.set", {"key": "theme", "value": "Bogus"})
            self.assertFalse(resp.get("ok"),
                             f"invalid theme value should be rejected: {resp}")
            self.assertEqual(resp.get("error", {}).get("code"), "invalid_params")
            self.assertEqual(client.config_get("theme").get("value"), before,
                             "rejected value must not change the setting")
        finally:
            _shutdown_isolated(daemon, home)

    def test_valid_theme_values_are_accepted(self):
        client, daemon, home = _isolated_client()
        try:
            original = client.config_get("theme").get("value", "dark")
            for value in ("dark", "light"):
                resp = client.send("config.set", {"key": "theme", "value": value})
                self.assertTrue(resp.get("ok"), f"{value} should be accepted: {resp}")
                self.assertEqual(client.config_get("theme").get("value"), value)
            client.send("config.set", {"key": "theme", "value": original})
        finally:
            _shutdown_isolated(daemon, home)


# ====================================================================
# Agent spawn / list / stop
# ====================================================================

class TestAgent(unittest.TestCase):
    """Spawn, list, and stop agent processes."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_spawn_returns_agent_info(self):
        ws = self.c.workspace_create(_unique("agent-spawn"))
        result = self.c.agent_spawn("test-agent", "sleep 60", ws["id"])
        self.assertIn("id", result)
        self.assertEqual(result["name"], "test-agent")
        self.assertIn("pid", result)
        self.assertGreater(result["pid"], 0)
        self.c.agent_stop(result["id"])
        self.c.workspace_close(ws["id"])

    def test_list_shows_agents(self):
        ws = self.c.workspace_create(_unique("agent-list"))
        agent = self.c.agent_spawn("list-agent", "sleep 60", ws["id"])
        agents = self.c.agent_list()
        ids = [a["id"] for a in agents]
        self.assertIn(agent["id"], ids)
        self.c.agent_stop(agent["id"])
        self.c.workspace_close(ws["id"])

    def test_stop_removes_agent(self):
        ws = self.c.workspace_create(_unique("agent-stop"))
        agent = self.c.agent_spawn("stop-agent", "sleep 60", ws["id"])
        aid = agent["id"]
        self.c.agent_stop(aid)
        self.c.workspace_close(ws["id"])


# ====================================================================
# Tree hierarchy
# ====================================================================

class TestTree(unittest.TestCase):
    """Workspace/surface/pane hierarchy output."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_tree_returns_windows(self):
        tree = self.c.tree()
        self.assertIn("windows", tree)
        self.assertIsInstance(tree["windows"], list)
        self.assertGreater(len(tree["windows"]), 0)

    def test_tree_includes_created_workspace(self):
        ws = self.c.workspace_create(_unique("tree-ws"))
        tree = self.c.tree()
        all_ws_ids = []
        for win in tree.get("windows", []):
            for w in win.get("workspaces", []):
                all_ws_ids.append(w["id"])
        self.assertIn(ws["id"], all_ws_ids)
        self.c.workspace_close(ws["id"])

    def test_tree_hierarchy_depth(self):
        ws = self.c.workspace_create(_unique("tree-deep"))
        self.c.surface_create(ws["id"], "surf-a")
        self.c.surface_split("h")
        tree = self.c.tree()
        found = False
        for win in tree.get("windows", []):
            for w in win.get("workspaces", []):
                if w["id"] == ws["id"]:
                    found = True
                    self.assertIn("surfaces", w)
                    self.assertGreater(len(w["surfaces"]), 0)
                    for s in w["surfaces"]:
                        self.assertIn("panes", s)
                    break
        self.assertTrue(found, "workspace not found in tree")
        self.c.workspace_close(ws["id"])


# ====================================================================
# Display message
# ====================================================================

class TestDisplayMessage(unittest.TestCase):
    """Echo a message back from the daemon."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_echo_returns_message(self):
        result = self.c.display_message("hello from test")
        self.assertEqual(result.get("message"), "hello from test")

    def test_echo_empty_string(self):
        result = self.c.display_message("")
        self.assertEqual(result.get("message"), "")

    def test_echo_special_characters(self):
        msg = 'line1\nline2\ttab"quote\\slash'
        result = self.c.display_message(msg)
        self.assertEqual(result.get("message"), msg)


# ====================================================================
# Error handling
# ====================================================================

class TestErrorHandling(unittest.TestCase):
    """Commands with bad arguments return proper errors."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_invalid_workspace_close(self):
        resp = self.c.send("workspace.close", {"id": "99999"})
        self.assertFalse(resp.get("ok", True))

    def test_invalid_surface_focus(self):
        resp = self.c.send("surface.focus", {"id": "99999"})
        self.assertFalse(resp.get("ok", True))

    def test_error_response_has_code_and_message(self):
        resp = self.c.send("workspace.close", {"id": "99999"})
        error = resp.get("error", {})
        if isinstance(error, dict):
            self.assertIn("code", error)
            self.assertIn("message", error)
        else:
            # error is a plain string — still a valid error response
            self.assertIsInstance(error, str)
            self.assertGreater(len(error), 0)


# ====================================================================
# Surface split + send text
# ====================================================================

class TestSurfaceSplitAndSendText(unittest.TestCase):
    """Surface split command and send_text."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_surface_split_horizontal(self):
        ws = self.c.workspace_create(_unique("split-h"))
        before = len(self.c.pane_list())
        self.c.surface_split("h")
        after = len(self.c.pane_list())
        self.assertEqual(after, before + 1)
        self.c.workspace_close(ws["id"])

    def test_surface_split_vertical(self):
        ws = self.c.workspace_create(_unique("split-v"))
        before = len(self.c.pane_list())
        self.c.surface_split("v")
        after = len(self.c.pane_list())
        self.assertEqual(after, before + 1)
        self.c.workspace_close(ws["id"])

    def test_send_text_does_not_raise(self):
        ws = self.c.workspace_create(_unique("sendtext"))
        try:
            self.c.surface_send_text("echo hello\n")
        except LmuxError:
            pass  # acceptable if pty not ready
        self.c.workspace_close(ws["id"])


# ====================================================================
# Workspace reorder
# ====================================================================

class TestWorkspaceReorder(unittest.TestCase):
    """Reorder workspaces in the list."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_reorder_does_not_raise(self):
        ws1 = self.c.workspace_create(_unique("reorder-a"))
        ws2 = self.c.workspace_create(_unique("reorder-b"))
        self.c.workspace_reorder(0, 1)
        self.c.workspace_close(ws1["id"])
        self.c.workspace_close(ws2["id"])


# ====================================================================
# Workspace refresh
# ====================================================================

class TestWorkspaceRefresh(unittest.TestCase):
    """Refresh workspace metadata (git branch, ports, etc.)."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_refresh_does_not_raise(self):
        ws = self.c.workspace_create(_unique("refresh"))
        resp = self.c.send("workspace.refresh", {"id": str(ws["id"])})
        self.assertTrue(resp.get("ok"))
        self.c.workspace_close(ws["id"])


# ====================================================================
# Multi-workspace integration scenario
# ====================================================================

class TestMultiWorkspaceScenario(unittest.TestCase):
    """End-to-end workflow: create multiple workspaces with surfaces
    and panes, switch between them, verify isolation."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_full_workflow(self):
        c = self.c

        ws_a = c.workspace_create(_unique("workflow-a"))
        ws_b = c.workspace_create(_unique("workflow-b"))

        surf = c.surface_create(ws_a["id"], "extra-surf")

        c.surface_split("h")

        c.workspace_select(ws_b["id"])
        current = c.workspace_current()
        self.assertEqual(current["id"], ws_b["id"])

        c.workspace_select(ws_a["id"])
        current = c.workspace_current()
        self.assertEqual(current["id"], ws_a["id"])

        c.workspace_rename(ws_a["id"], "renamed-a")
        wl = c.workspace_list()
        for w in wl:
            if w["id"] == ws_a["id"]:
                self.assertEqual(w["title"], "renamed-a")

        c.workspace_close(ws_b["id"])
        wl = c.workspace_list()
        ids = [w["id"] for w in wl]
        self.assertNotIn(ws_b["id"], ids)
        self.assertIn(ws_a["id"], ids)

        c.workspace_close(ws_a["id"])


# ====================================================================
# Notification workspace association
# ====================================================================

class TestNotificationWorkspaceAssoc(unittest.TestCase):
    """Notifications can reference workspace context."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_notification_has_workspace_id(self):
        self.c.notification_clear()
        ws = self.c.workspace_create(_unique("notif-ws"))
        self.c.notification_create("ws-notif")
        notifs = self.c.notification_list()
        self.assertGreater(len(notifs), 0)
        self.assertIn("workspace_id", notifs[0])
        self.c.workspace_close(ws["id"])


class TestNotificationAttribution(unittest.TestCase):
    """cmux-style agent alerts: a notification raised from inside a pane is
    tied to that pane and its workspace, the sidebar can see which workspace
    needs attention, and opening the workspace clears it.

    Before: the CLI sent no workspace/pane, workspace.list carried no unread
    or waiting state, and `notification.ring.add <pane>` lost its argument,
    so an agent's alert never reached the GUI.
    """

    def setUp(self):
        self.c, self.daemon, self.home = _isolated_client()
        self.cli = Path(__file__).parent.parent / "build" / "lmux"

    def tearDown(self):
        _shutdown_isolated(self.daemon, self.home)

    def _ws_with_pane(self, title):
        ws = self.c.workspace_create(_unique(title))["id"]
        panes = self.c.assert_ok("pane.list", {"workspace_id": str(ws)})["panes"]
        return ws, panes[0]["id"]

    def _ws_state(self, ws_id):
        wss = self.c.assert_ok("workspace.list")["workspaces"]
        return next(w for w in wss if w["id"] == ws_id)

    def _run_in_pane(self, pane_id, ws_id, *args):
        env = dict(os.environ)
        env.update({"LMUX_SOCKET_PATH": self.c.socket_path,
                    "LMUX_PANE_ID": str(pane_id),
                    "LMUX_WORKSPACE_ID": str(ws_id)})
        return subprocess.run([str(self.cli), *args], env=env,
                              capture_output=True, text=True, timeout=15)

    def test_pane_id_resolves_owning_workspace(self):
        ws, pane = self._ws_with_pane("attr")
        self.c.assert_ok("notification.create",
                         {"text": "needs input", "pane_id": str(pane)})
        n = self.c.notification_list()[-1]
        self.assertEqual(n["workspace_id"], str(ws))
        self.assertEqual(n["pane_id"], pane)

    def test_workspace_list_reports_unread_waiting_and_last_message(self):
        ws, pane = self._ws_with_pane("unread")
        before = self._ws_state(ws)
        self.assertFalse(before["unread"])
        self.assertFalse(before["waiting"])
        self.c.assert_ok("notification.create", {
            "text": "Agent \"done\"", "pane_id": str(pane), "waiting": True})
        after = self._ws_state(ws)
        self.assertTrue(after["unread"])
        self.assertTrue(after["waiting"])
        self.assertEqual(after["last_notify"], 'Agent "done"')

    def test_mark_read_by_workspace_clears_only_that_workspace(self):
        ws_a, pane_a = self._ws_with_pane("a")
        ws_b, pane_b = self._ws_with_pane("b")
        for p in (pane_a, pane_b):
            self.c.assert_ok("notification.create",
                             {"text": "wait", "pane_id": str(p), "waiting": True})
        self.c.assert_ok("notification.mark_read", {"workspace_id": str(ws_a)})
        a, b = self._ws_state(ws_a), self._ws_state(ws_b)
        self.assertFalse(a["unread"])
        self.assertFalse(a["waiting"], "A's own waits are cleared")
        self.assertTrue(b["unread"], "B is untouched")
        self.assertTrue(b["waiting"], "B's wait must not leak into A or vice versa")

    def test_created_event_carries_workspace_and_pane(self):
        ws, pane = self._ws_with_pane("evt")
        tap = _EventTap(self.c.socket_path)
        try:
            self.c.assert_ok("notification.create",
                             {"text": "hi", "pane_id": str(pane)})
            data = tap.wait_for("notification.created")
        finally:
            tap.close()
        self.assertIsNotNone(data, "no notification.created event")
        self.assertEqual(str(data.get("workspace_id")), str(ws))
        self.assertEqual(data.get("pane_id"), pane)

    def test_cli_inside_pane_attributes_notification(self):
        ws, pane = self._ws_with_pane("cli")
        r = self._run_in_pane(pane, ws, "notification.create", "from agent")
        self.assertEqual(r.returncode, 0, r.stderr)
        n = self.c.notification_list()[-1]
        self.assertEqual(n["text"], "from agent")
        self.assertEqual(n["workspace_id"], str(ws))
        self.assertEqual(n["pane_id"], pane)

    def test_cli_ring_add_takes_pane_argument_and_env_default(self):
        ws, pane = self._ws_with_pane("ring")
        r = self._run_in_pane(pane, ws, "notification.ring.add", str(pane), "waiting")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.c.assert_ok("notification.ring.clear", {"pane_id": str(pane)})
        r = self._run_in_pane(pane, ws, "notification.ring.add")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        rings = self.c.assert_ok("notification.ring.list")
        self.assertEqual(rings["count"], 1)

    def test_cli_notification_list_prints_messages(self):
        ws, pane = self._ws_with_pane("print")
        self.c.assert_ok("notification.create",
                         {"text": "visible text", "pane_id": str(pane)})
        r = self._run_in_pane(pane, ws, "notification.list")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("visible text", r.stdout)


# ====================================================================
# Auto-naming rules
# ====================================================================

class TestAutoNaming(unittest.TestCase):
    """Test auto-naming module rules."""

    def test_import(self):
        """Auto-naming module can be imported."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from auto_naming import suggest_names, AutoNamer
        self.assertTrue(callable(suggest_names))

    def test_suggest_names_returns_list(self):
        """suggest_names returns a list."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from auto_naming import suggest_names
        result = suggest_names(os.path.expanduser("~"))
        self.assertIsInstance(result, list)

    def test_suggest_names_invalid_dir(self):
        """suggest_names returns empty list for invalid directory."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from auto_naming import suggest_names
        result = suggest_names("/nonexistent/path/xyz")
        self.assertEqual(result, [])

    def test_auto_namer_pick_best(self):
        """AutoNamer.pick_best returns a name or None."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from auto_naming import AutoNamer
        namer = AutoNamer()
        result = namer.pick_best(os.path.expanduser("~"))
        # Should return a string or None
        self.assertTrue(result is None or isinstance(result, str))

    def test_auto_namer_suggest(self):
        """AutoNamer.suggest returns a list."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from auto_naming import AutoNamer
        namer = AutoNamer()
        result = namer.suggest(os.path.expanduser("~"))
        self.assertIsInstance(result, list)


# ====================================================================
# Focus history push/recent
# ====================================================================

class TestFocusHistory(unittest.TestCase):
    """Test focus history tracking module."""

    def test_import(self):
        """FocusHistory module can be imported."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from focus_history import FocusHistory
        self.assertTrue(callable(FocusHistory))

    def test_push_and_recent(self):
        """Push entries and retrieve recent ones."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from focus_history import FocusHistory
        h = FocusHistory(max_size=10)
        h.push(pane_id="1", workspace_id="ws-1")
        h.push(pane_id="2", workspace_id="ws-1")
        h.push(pane_id="3", workspace_id="ws-2")
        recent = h.recent(5)
        self.assertEqual(len(recent), 3)
        # Most recent first
        self.assertEqual(recent[0]["pane_id"], "3")
        self.assertEqual(recent[1]["pane_id"], "2")
        self.assertEqual(recent[2]["pane_id"], "1")

    def test_deduplication(self):
        """Consecutive same-pane focuses are deduplicated."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from focus_history import FocusHistory
        h = FocusHistory()
        h.push(pane_id="1", workspace_id="ws-1")
        h.push(pane_id="1", workspace_id="ws-1")
        h.push(pane_id="1", workspace_id="ws-1")
        self.assertEqual(h.count(), 1)

    def test_previous(self):
        """previous() returns the last different pane."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from focus_history import FocusHistory
        h = FocusHistory()
        h.push(pane_id="1", workspace_id="ws-1")
        h.push(pane_id="2", workspace_id="ws-1")
        h.push(pane_id="3", workspace_id="ws-1")
        prev = h.previous(current_pane_id="3")
        self.assertEqual(prev["pane_id"], "2")

    def test_clear(self):
        """clear() removes all entries."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from focus_history import FocusHistory
        h = FocusHistory()
        h.push(pane_id="1", workspace_id="ws-1")
        h.push(pane_id="2", workspace_id="ws-1")
        h.clear()
        self.assertEqual(h.count(), 0)
        self.assertEqual(h.recent(5), [])

    def test_max_size(self):
        """History is bounded by max_size."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from focus_history import FocusHistory
        h = FocusHistory(max_size=3)
        for i in range(10):
            h.push(pane_id=str(i), workspace_id="ws-1")
        self.assertEqual(h.count(), 3)
        recent = h.recent(10)
        self.assertEqual(len(recent), 3)


# ====================================================================
# Hook registry emit/handle
# ====================================================================

class TestHookRegistry(unittest.TestCase):
    """Test agent hooks registry module."""

    def test_import(self):
        """HookRegistry module can be imported."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from agent_hooks import HookRegistry, HOOK_EVENTS
        self.assertTrue(callable(HookRegistry))
        self.assertIn("workspace_created", HOOK_EVENTS)

    def test_register_and_list(self):
        """Register hooks and list them."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from agent_hooks import HookRegistry
        r = HookRegistry()
        self.assertTrue(r.register("workspace_created", "/tmp/test_hook.sh"))
        hooks = r.list_hooks()
        self.assertIn("workspace_created", hooks)
        self.assertIn("/tmp/test_hook.sh", hooks["workspace_created"])

    def test_register_unknown_event(self):
        """Registering an unknown event returns False."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from agent_hooks import HookRegistry
        r = HookRegistry()
        self.assertFalse(r.register("nonexistent_event", "/tmp/test.sh"))

    def test_unregister(self):
        """Unregister a hook."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from agent_hooks import HookRegistry
        r = HookRegistry()
        r.register("workspace_created", "/tmp/test_hook.sh")
        self.assertTrue(r.unregister("workspace_created", "/tmp/test_hook.sh"))
        hooks = r.list_hooks()
        self.assertNotIn("workspace_created", hooks)

    def test_emit_records_recent(self):
        """Emitting events records them in recent_events."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from agent_hooks import HookRegistry
        r = HookRegistry()
        r.emit("workspace_created", workspace_id="test-123")
        recent = r.recent_events(5)
        self.assertEqual(len(recent), 1)
        self.assertEqual(recent[0]["event"], "workspace_created")

    def test_emit_nonexistent_event(self):
        """Emitting a nonexistent event does not crash."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from agent_hooks import HookRegistry
        r = HookRegistry()
        # Should not raise
        r.emit("nonexistent_event", data="test")

    def test_duplicate_registration(self):
        """Registering the same hook twice does not duplicate."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from agent_hooks import HookRegistry
        r = HookRegistry()
        r.register("workspace_created", "/tmp/test_hook.sh")
        r.register("workspace_created", "/tmp/test_hook.sh")
        hooks = r.list_hooks()
        self.assertEqual(len(hooks["workspace_created"]), 1)


# ====================================================================
# SSH client (mock subprocess)
# ====================================================================

class TestSSHClient(unittest.TestCase):
    """Test SSH client module."""

    def test_import(self):
        """SSHClient and SSHHost modules can be imported."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHClient, SSHHost
        self.assertTrue(callable(SSHClient))
        self.assertTrue(callable(SSHHost))

    def test_ssh_host_creation(self):
        """SSHHost can be created with host and port."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHHost
        host = SSHHost(host="example.com", port=22, user="admin")
        self.assertEqual(host.host, "example.com")
        self.assertEqual(host.port, 22)
        self.assertEqual(host.user, "admin")

    def test_ssh_host_uri(self):
        """SSHHost.ssh_uri returns user@host or host."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHHost
        host1 = SSHHost(host="example.com", user="admin")
        self.assertEqual(host1.ssh_uri, "admin@example.com")
        host2 = SSHHost(host="example.com")
        self.assertEqual(host2.ssh_uri, "example.com")

    def test_ssh_host_to_dict(self):
        """SSHHost.to_dict returns expected fields."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHHost
        host = SSHHost(host="example.com", port=22, user="admin")
        d = host.to_dict()
        self.assertEqual(d["host"], "example.com")
        self.assertEqual(d["port"], 22)
        self.assertEqual(d["user"], "admin")

    def test_ssh_host_from_dict(self):
        """SSHHost.from_dict recreates from dict."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHHost
        d = {"host": "example.com", "port": 2222, "user": "test"}
        host = SSHHost.from_dict(d)
        self.assertEqual(host.host, "example.com")
        self.assertEqual(host.port, 2222)
        self.assertEqual(host.user, "test")

    def test_ssh_client_init(self):
        """SSHClient can be instantiated without args."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHClient
        client = SSHClient()
        self.assertIsNotNone(client)

    def test_disconnect_nonexistent(self):
        """disconnect() returns False for unknown session."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHClient
        client = SSHClient()
        self.assertFalse(client.disconnect("nonexistent"))

    def test_list_sessions_empty(self):
        """list_sessions returns empty list when no sessions."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHClient
        client = SSHClient()
        self.assertEqual(client.list_sessions(), [])

    def test_cleanup_all_empty(self):
        """cleanup_all() returns 0 when no sessions."""
        import sys
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "gui"))
        from ssh_client import SSHClient
        client = SSHClient()
        self.assertEqual(client.cleanup_all(), 0)

# ====================================================================
# Tmux compatibility layer
# ====================================================================

class TestTmuxCompat(unittest.TestCase):
    """Test tmux command translation to lmux commands."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_tmux_new_session(self):
        """tmux new-session -s <name> creates a workspace."""
        name = _unique("tmux-ws")
        result = self.c.send("workspace.create", {"title": name})
        self.assertTrue(result.get("ok"))
        ws = result.get("result", {})
        self.assertIn("id", ws)
        self.assertEqual(ws["title"], name)
        self.c.workspace_close(ws["id"])

    def test_tmux_list_sessions(self):
        """tmux list-sessions lists workspaces."""
        result = self.c.send("workspace.list")
        self.assertTrue(result.get("ok"))
        ws_list = result.get("result", {}).get("workspaces", [])
        self.assertIsInstance(ws_list, list)

    def test_tmux_split_window(self):
        """tmux split-window -h creates a horizontal split."""
        ws = self.c.workspace_create(_unique("tmux-split"))
        before = len(self.c.pane_list())
        self.c.surface_split("h")
        after = len(self.c.pane_list())
        self.assertEqual(after, before + 1)
        self.c.workspace_close(ws["id"])

    def test_tmux_split_window_vertical(self):
        """tmux split-window -v creates a vertical split."""
        ws = self.c.workspace_create(_unique("tmux-split-v"))
        before = len(self.c.pane_list())
        self.c.surface_split("v")
        after = len(self.c.pane_list())
        self.assertEqual(after, before + 1)
        self.c.workspace_close(ws["id"])

    def test_tmux_select_pane(self):
        """tmux select-pane -t <target> focuses a pane."""
        ws = self.c.workspace_create(_unique("tmux-selpane"))
        self.c.surface_split("h")
        panes = self.c.pane_list()
        target = panes[1]["id"] if len(panes) > 1 else panes[0]["id"]
        self.c.pane_focus(target)
        panes_after = self.c.pane_list()
        for p in panes_after:
            if p["id"] == target:
                self.assertTrue(p["focused"])
                break
        self.c.workspace_close(ws["id"])

    def test_tmux_select_window(self):
        """tmux select-window -t <target> selects a workspace."""
        ws1 = self.c.workspace_create(_unique("tmux-selwin-a"))
        ws2 = self.c.workspace_create(_unique("tmux-selwin-b"))
        self.c.workspace_select(ws2["id"])
        current = self.c.workspace_current()
        self.assertEqual(current["id"], ws2["id"])
        self.c.workspace_close(ws1["id"])
        self.c.workspace_close(ws2["id"])

    def test_tmux_rename_session(self):
        """tmux rename-session -t <old> <new> renames a workspace."""
        ws = self.c.workspace_create(_unique("tmux-rename"))
        new_name = _unique("tmux-rename-new")
        self.c.workspace_rename(ws["id"], new_name)
        workspaces = self.c.workspace_list()
        for w in workspaces:
            if w["id"] == ws["id"]:
                self.assertEqual(w["title"], new_name)
                break
        self.c.workspace_close(ws["id"])

    def test_tmux_send_keys(self):
        """tmux send-keys sends text to a surface."""
        ws = self.c.workspace_create(_unique("tmux-sendkeys"))
        try:
            self.c.surface_send_text("echo tmux-sendkeys\n")
        except LmuxError:
            pass  # acceptable if pty not ready
        self.c.workspace_close(ws["id"])

    def test_tmux_kill_session(self):
        """tmux kill-session -t <target> closes a workspace."""
        ws = self.c.workspace_create(_unique("tmux-kill"))
        ws_id = ws["id"]
        self.c.workspace_close(ws_id)
        workspaces = self.c.workspace_list()
        ids = [w["id"] for w in workspaces]
        self.assertNotIn(ws_id, ids)

    def test_tmux_list_panes(self):
        """tmux list-panes lists surfaces in a workspace."""
        ws = self.c.workspace_create(_unique("tmux-lspanes"))
        result = self.c.send("surface.list", {"workspace_id": str(ws["id"])})
        self.assertTrue(result.get("ok"))
        surfaces = result.get("result", {}).get("surfaces", [])
        self.assertIsInstance(surfaces, list)
        self.assertGreater(len(surfaces), 0)
        self.c.workspace_close(ws["id"])

    def test_tmux_full_workflow(self):
        """Full tmux workflow: create, split, focus, rename, close."""
        # Create workspace
        name = _unique("tmux-full")
        ws = self.c.workspace_create(name)
        self.assertIn("id", ws)

        # Split horizontally
        self.c.surface_split("h")
        panes = self.c.pane_list()
        self.assertGreater(len(panes), 1)

        # Focus second pane
        self.c.pane_focus(panes[1]["id"])
        panes_after = self.c.pane_list()
        focused = [p for p in panes_after if p["focused"]]
        self.assertEqual(len(focused), 1)

        # Rename
        new_name = _unique("tmux-full-renamed")
        self.c.workspace_rename(ws["id"], new_name)
        workspaces = self.c.workspace_list()
        for w in workspaces:
            if w["id"] == ws["id"]:
                self.assertEqual(w["title"], new_name)
                break

        # List sessions
        all_ws = self.c.workspace_list()
        self.assertGreater(len(all_ws), 0)

        # Close
        self.c.workspace_close(ws["id"])
        all_ws_after = self.c.workspace_list()
        ids = [w["id"] for w in all_ws_after]
        self.assertNotIn(ws["id"], ids)


# ====================================================================
# Copy mode (Vi-style text selection)
# ====================================================================

class TestCopyMode(unittest.TestCase):
    """Test Vi-style copy mode: enter/exit, movement, selection, yank, paste."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _make_ws_with_pane(self):
        ws = self.c.workspace_create(_unique("copy-ws"))
        return ws

    def test_enter_exit_copy_mode(self):
        """Enter copy mode, verify active, exit, verify inactive."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        # Enter copy mode
        res = self.c.pane_copy_mode_enter(ws_id=ws_id)
        self.assertTrue(res["active"])
        self.assertIn("pane_id", res)

        # Exit copy mode
        res = self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.assertTrue(res["was_active"])
        self.c.workspace_close(ws["id"])

    def test_exit_without_enter(self):
        """Exit copy mode when not active should report was_active=false."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        # Ensure copy mode is not active (fresh pane)
        res = self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.assertFalse(res["was_active"])
        self.c.workspace_close(ws["id"])

    def test_movement_keys(self):
        """Test Vi movement keys (h, j, k, l)."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Start at (0, 0)
        res = self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.assertEqual(res["row"], 0)
        self.assertEqual(res["col"], 1)

        res = self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.assertEqual(res["col"], 2)

        res = self.c.pane_copy_mode_move("j", ws_id=ws_id)
        self.assertEqual(res["row"], 1)
        self.assertEqual(res["col"], 2)

        res = self.c.pane_copy_mode_move("k", ws_id=ws_id)
        self.assertEqual(res["row"], 0)

        res = self.c.pane_copy_mode_move("h", ws_id=ws_id)
        self.assertEqual(res["col"], 1)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_movement_word_jump(self):
        """Test w/b word jumps."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        res = self.c.pane_copy_mode_move("w", ws_id=ws_id)
        self.assertEqual(res["col"], 5)

        res = self.c.pane_copy_mode_move("b", ws_id=ws_id)
        self.assertEqual(res["col"], 0)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_movement_line_start_end(self):
        """Test 0 and $ for line start/end."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Move somewhere
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)

        # $ goes to end
        res = self.c.pane_copy_mode_move("$", ws_id=ws_id)
        self.assertEqual(res["col"], 9999)

        # 0 goes to start
        res = self.c.pane_copy_mode_move("0", ws_id=ws_id)
        self.assertEqual(res["col"], 0)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_movement_document_start_end(self):
        """Test gg and G for document start/end."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Move somewhere
        self.c.pane_copy_mode_move("j", ws_id=ws_id)
        self.c.pane_copy_mode_move("j", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)

        # G goes to bottom
        res = self.c.pane_copy_mode_move("G", ws_id=ws_id)
        self.assertEqual(res["row"], 9999)

        # gg goes to top
        res = self.c.pane_copy_mode_move("gg", ws_id=ws_id)
        self.assertEqual(res["row"], 0)
        self.assertEqual(res["col"], 0)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_movement_clamp_at_zero(self):
        """Movement should clamp at (0,0), not go negative."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Already at (0,0)
        res = self.c.pane_copy_mode_move("h", ws_id=ws_id)
        self.assertEqual(res["col"], 0)
        self.assertEqual(res["row"], 0)

        res = self.c.pane_copy_mode_move("k", ws_id=ws_id)
        self.assertEqual(res["row"], 0)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_select_start_end(self):
        """Test visual selection (v to start, move, v to end)."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Move to position
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)

        # Start selection
        res = self.c.pane_copy_mode_select_start(ws_id=ws_id)
        self.assertTrue(res["selecting"])
        self.assertEqual(res["start_row"], 0)
        self.assertEqual(res["start_col"], 2)

        # Move cursor
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("j", ws_id=ws_id)

        # End selection
        res = self.c.pane_copy_mode_select_end(ws_id=ws_id)
        self.assertFalse(res["selecting"])
        self.assertEqual(res["start_row"], 0)
        self.assertEqual(res["start_col"], 2)
        self.assertEqual(res["end_row"], 1)
        self.assertEqual(res["end_col"], 4)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_yank(self):
        """Test yank copies selected text to clipboard."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Select region
        self.c.pane_copy_mode_select_start(ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_select_end(ws_id=ws_id)

        # Yank
        res = self.c.pane_copy_mode_yank(ws_id=ws_id)
        self.assertTrue(res["yanked"])
        self.assertIn("len", res)
        self.assertGreater(res["len"], 0)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_paste(self):
        """Test paste reads from clipboard."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Yank something first
        self.c.pane_copy_mode_select_start(ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_select_end(ws_id=ws_id)
        self.c.pane_copy_mode_yank(ws_id=ws_id)

        # Paste
        res = self.c.pane_copy_mode_paste(ws_id=ws_id)
        self.assertTrue(res["pasted"])
        self.assertGreater(res["len"], 0)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_move_without_copy_mode_fails(self):
        """Movement when copy mode is not active should fail."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        resp = self.c.send("pane.copy_mode.move", {"key": "l", "workspace_id": str(ws_id)})
        self.assertFalse(resp.get("ok", True))
        error = resp.get("error", {})
        self.assertEqual(error.get("code"), "invalid_state")
        self.c.workspace_close(ws["id"])

    def test_invalid_key_fails(self):
        """Unknown key should fail."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)
        resp = self.c.send("pane.copy_mode.move", {"key": "x", "workspace_id": str(ws_id)})
        self.assertFalse(resp.get("ok", True))
        error = resp.get("error", {})
        self.assertEqual(error.get("code"), "invalid_params")
        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    # ── Extended copy mode tests (ISS-0032) ────────────────────────

    def test_movement_screen_position(self):
        """Test H/M/L for top/middle/bottom of screen."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # H - top of screen (row 0)
        res = self.c.pane_copy_mode_move("H", ws_id=ws_id)
        self.assertEqual(res["row"], 0)

        # Move down
        for _ in range(10):
            self.c.pane_copy_mode_move("j", ws_id=ws_id)

        # M - middle of screen
        res = self.c.pane_copy_mode_move("M", ws_id=ws_id)
        self.assertGreaterEqual(res["row"], 5)
        self.assertLessEqual(res["row"], 15)

        # L - bottom of screen
        res = self.c.pane_copy_mode_move("L", ws_id=ws_id)
        self.assertGreaterEqual(res["row"], 20)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_search_forward_backward(self):
        """Test / (forward) and ? (backward) search."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Search forward for "test"
        res = self.c.pane_copy_mode_search("test", ws_id=ws_id)
        self.assertIn("matches", res)

        # Search backward for "test"
        res = self.c.pane_copy_mode_search("test", backward=True, ws_id=ws_id)
        self.assertIn("matches", res)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_search_next_prev(self):
        """Test n/N for next/previous search match."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Search for something
        self.c.pane_copy_mode_search("test", ws_id=ws_id)

        # Next match
        res = self.c.pane_copy_mode_search_next(ws_id=ws_id)
        self.assertIn("row", res)

        # Previous match
        res = self.c.pane_copy_mode_search_prev(ws_id=ws_id)
        self.assertIn("row", res)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_goto_line(self):
        """Test : (goto-line) command."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Go to line 10
        res = self.c.pane_copy_mode_goto_line(10, ws_id=ws_id)
        self.assertEqual(res["row"], 10)

        # Go to line 0
        res = self.c.pane_copy_mode_goto_line(0, ws_id=ws_id)
        self.assertEqual(res["row"], 0)

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_rectangle_toggle(self):
        """Test v/V for rectangle selection toggle."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Start selection
        self.c.pane_copy_mode_select_start(ws_id=ws_id)

        # Toggle rectangle mode
        res = self.c.pane_copy_mode_rectangle_toggle(ws_id=ws_id)
        self.assertTrue(res.get("rectangle", False))

        # Toggle back
        res = self.c.pane_copy_mode_rectangle_toggle(ws_id=ws_id)
        self.assertFalse(res.get("rectangle", False))

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_copy_pipe(self):
        """Test y (copy-pipe) to external command."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Select region
        self.c.pane_copy_mode_select_start(ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_select_end(ws_id=ws_id)

        # Copy to external command
        res = self.c.pane_copy_mode_copy_pipe("cat > /tmp/test_copy.txt", ws_id=ws_id)
        self.assertTrue(res.get("piped", False))

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_select_space_enter(self):
        """Test Space (begin selection) and Enter (copy selection)."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Move cursor
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)

        # Space begins selection
        res = self.c.pane_copy_mode_select_space(ws_id=ws_id)
        self.assertTrue(res.get("selecting", False))

        # Move to extend selection
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)

        # Enter copies selection
        res = self.c.pane_copy_mode_copy_selection(ws_id=ws_id)
        self.assertTrue(res.get("copied", False))

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_copy_selection_and_cancel(self):
        """Test Space+Enter (copy selection and cancel copy mode)."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        self.c.pane_copy_mode_enter(ws_id=ws_id)

        # Move cursor
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)

        # Space begins selection
        self.c.pane_copy_mode_select_space(ws_id=ws_id)

        # Move to extend selection
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)

        # Copy selection and cancel (Space+Enter equivalent)
        res = self.c.pane_copy_mode_copy_selection_and_cancel(ws_id=ws_id)
        self.assertTrue(res.get("copied", False))
        self.assertTrue(res.get("exited", False))

        # Verify copy mode is exited
        # Try to move - should fail
        resp = self.c.send("pane.copy_mode.move", {"key": "l", "workspace_id": str(ws_id)})
        self.assertFalse(resp.get("ok", True))

        self.c.workspace_close(ws["id"])

    def test_format_variables(self):
        """Test #{copy_mode}, #{copy_cursor_row}, #{copy_cursor_col} format variables."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]

        # Before copy mode
        fmt = self.c.send("format", {"template": "#{copy_mode} #{copy_cursor_row} #{copy_cursor_col}", "workspace_id": str(ws_id)})
        self.assertEqual(fmt["result"]["formatted"], "0 0 0")

        # Enter copy mode
        self.c.pane_copy_mode_enter(ws_id=ws_id)
        fmt = self.c.send("format", {"template": "#{copy_mode} #{copy_cursor_row} #{copy_cursor_col}", "workspace_id": str(ws_id)})
        self.assertEqual(fmt["result"]["formatted"], "1 0 0")

        # Move cursor
        self.c.pane_copy_mode_move("j", ws_id=ws_id)
        self.c.pane_copy_mode_move("j", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        fmt = self.c.send("format", {"template": "#{copy_mode} #{copy_cursor_row} #{copy_cursor_col}", "workspace_id": str(ws_id)})
        self.assertEqual(fmt["result"]["formatted"], "1 2 2")

        self.c.pane_copy_mode_exit(ws_id=ws_id)
        fmt = self.c.send("format", {"template": "#{copy_mode} #{copy_cursor_row} #{copy_cursor_col}", "workspace_id": str(ws_id)})
        self.assertEqual(fmt["result"]["formatted"], "0 2 2")

        self.c.workspace_close(ws["id"])

    def test_notifications_copy_mode_changed(self):
        """Test %copy-mode-changed notification."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        # TODO: Implement notification capture
        self.c.pane_copy_mode_enter(ws_id=ws_id)
        # Would check for %copy-mode-changed notification
        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])

    def test_notifications_selection_changed(self):
        """Test %selection-changed notification."""
        ws = self._make_ws_with_pane()
        ws_id = ws["id"]
        # TODO: Implement notification capture
        self.c.pane_copy_mode_enter(ws_id=ws_id)
        self.c.pane_copy_mode_select_start(ws_id=ws_id)
        self.c.pane_copy_mode_move("l", ws_id=ws_id)
        self.c.pane_copy_mode_select_end(ws_id=ws_id)
        # Would check for %selection-changed notification
        self.c.pane_copy_mode_exit(ws_id=ws_id)
        self.c.workspace_close(ws["id"])


# ====================================================================
# File Explorer
# ====================================================================

class TestFileExplorer(unittest.TestCase):
    """File explorer operations: open, navigate, list, filter, sort, etc."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def setUp(self):
        """Create a temp directory structure for testing."""
        self.test_dir = tempfile.mkdtemp(prefix="lmux-test-fe-")
        # Create some test files and directories
        os.makedirs(os.path.join(self.test_dir, "subdir1"))
        os.makedirs(os.path.join(self.test_dir, "subdir2"))
        with open(os.path.join(self.test_dir, "file1.txt"), "w") as f:
            f.write("hello")
        with open(os.path.join(self.test_dir, "file2.py"), "w") as f:
            f.write("print('hi')")
        with open(os.path.join(self.test_dir, "file3.txt"), "w") as f:
            f.write("world")
        with open(os.path.join(self.test_dir, "subdir1", "nested.txt"), "w") as f:
            f.write("nested")

    def tearDown(self):
        """Clean up test directory."""
        import shutil
        shutil.rmtree(self.test_dir, ignore_errors=True)
        # Close file explorer if open
        try:
            self.c.file_explorer_close()
        except Exception:
            pass

    def test_open_at_path(self):
        """Open file explorer at a specific path."""
        res = self.c.file_explorer_open(self.test_dir)
        self.assertIn("path", res)
        self.assertIn("count", res)
        self.assertGreater(res["count"], 0)

    def test_open_default_path(self):
        """Open file explorer without path defaults to cwd."""
        res = self.c.file_explorer_open()
        self.assertIn("path", res)

    def test_navigate_to_directory(self):
        """Navigate to a subdirectory."""
        self.c.file_explorer_open(self.test_dir)
        subdir = os.path.join(self.test_dir, "subdir1")
        res = self.c.file_explorer_navigate(subdir)
        self.assertEqual(res["path"], subdir)
        self.assertEqual(res["count"], 1)  # only nested.txt

    def test_navigate_invalid_path(self):
        """Navigate to non-existent path should fail."""
        self.c.file_explorer_open(self.test_dir)
        resp = self.c.send("file_explorer.navigate", {"path": "/nonexistent/path/12345"})
        self.assertFalse(resp.get("ok", True))

    def test_list_entries(self):
        """List entries in current directory."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_list()
        self.assertIn("entries", res)
        self.assertIn("count", res)
        # Should have 5 entries: subdir1, subdir2, file1.txt, file2.py, file3.txt
        self.assertEqual(res["count"], 5)
        # Check entry structure
        entry = res["entries"][0]
        self.assertIn("name", entry)
        self.assertIn("path", entry)
        self.assertIn("is_dir", entry)
        self.assertIn("size", entry)
        self.assertIn("mtime", entry)

    def test_filter_entries(self):
        """Filter entries by name substring."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_filter("file")
        self.assertIn("count", res)
        # Should match file1.txt, file2.py, file3.txt
        self.assertEqual(res["count"], 3)

    def test_clear_filter(self):
        """Clear filter shows all entries."""
        self.c.file_explorer_open(self.test_dir)
        self.c.file_explorer_filter("file")
        res = self.c.file_explorer_filter("")
        self.assertEqual(res["count"], 5)

    def test_sort_by_name(self):
        """Sort entries by name."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_sort("name")
        self.assertEqual(res["sort_mode"], 0)

    def test_sort_by_size(self):
        """Sort entries by size."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_sort("size")
        self.assertEqual(res["sort_mode"], 1)

    def test_sort_by_time(self):
        """Sort entries by modification time."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_sort("time")
        self.assertEqual(res["sort_mode"], 2)

    def test_sort_invalid_mode(self):
        """Invalid sort mode should fail."""
        self.c.file_explorer_open(self.test_dir)
        resp = self.c.send("file_explorer.sort", {"mode": "invalid"})
        self.assertFalse(resp.get("ok", True))

    def test_open_file_returns_file_info(self):
        """Opening a file returns file info."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_open_file("file1.txt")
        self.assertEqual(res["type"], "file")
        self.assertEqual(res["name"], "file1.txt")
        self.assertIn("size", res)

    def test_open_directory_navigates(self):
        """Opening a directory navigates into it."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_open_file("subdir1")
        self.assertEqual(res["type"], "directory")
        self.assertEqual(res["count"], 1)  # only nested.txt

    def test_open_nonexistent_fails(self):
        """Opening non-existent entry should fail."""
        self.c.file_explorer_open(self.test_dir)
        resp = self.c.send("file_explorer.open_file", {"name": "nonexistent"})
        self.assertFalse(resp.get("ok", True))

    def test_create_directory(self):
        """Create a new directory."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_create_dir("newdir")
        self.assertEqual(res["name"], "newdir")
        self.assertTrue(os.path.isdir(os.path.join(self.test_dir, "newdir")))

    def test_create_dir_no_name_fails(self):
        """Creating directory without name should fail."""
        self.c.file_explorer_open(self.test_dir)
        resp = self.c.send("file_explorer.create_dir", {})
        self.assertFalse(resp.get("ok", True))

    def test_delete_file(self):
        """Delete a file."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_delete("file1.txt")
        self.assertEqual(res["name"], "file1.txt")
        self.assertFalse(os.path.exists(os.path.join(self.test_dir, "file1.txt")))

    def test_delete_directory(self):
        """Delete an empty directory."""
        self.c.file_explorer_open(self.test_dir)
        # Create a dir to delete
        new_dir = os.path.join(self.test_dir, "to_delete")
        os.makedirs(new_dir)
        self.assertTrue(os.path.isdir(new_dir))
        # Refresh to pick up the new directory
        self.c.file_explorer_refresh()
        # Verify the entry is in the list
        listing = self.c.file_explorer_list()
        names = [e["name"] for e in listing["entries"]]
        self.assertIn("to_delete", names, f"to_delete not found in {names}")
        # Verify the entry details
        to_del_entry = [e for e in listing["entries"] if e["name"] == "to_delete"][0]
        self.assertTrue(to_del_entry["is_dir"], f"to_delete is_dir={to_del_entry['is_dir']}")
        self.assertTrue(os.path.isdir(to_del_entry["path"]), f"path {to_del_entry['path']} is not a dir")
        res = self.c.file_explorer_delete("to_delete")
        self.assertEqual(res["name"], "to_delete")
        self.assertFalse(os.path.exists(new_dir))

    def test_delete_nonexistent_fails(self):
        """Deleting non-existent entry should fail."""
        self.c.file_explorer_open(self.test_dir)
        resp = self.c.send("file_explorer.delete", {"name": "nonexistent"})
        self.assertFalse(resp.get("ok", True))

    def test_rename_file(self):
        """Rename a file."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_rename("file1.txt", "renamed.txt")
        self.assertEqual(res["old_name"], "file1.txt")
        self.assertEqual(res["new_name"], "renamed.txt")
        self.assertFalse(os.path.exists(os.path.join(self.test_dir, "file1.txt")))
        self.assertTrue(os.path.exists(os.path.join(self.test_dir, "renamed.txt")))

    def test_rename_nonexistent_fails(self):
        """Renaming non-existent entry should fail."""
        self.c.file_explorer_open(self.test_dir)
        resp = self.c.send("file_explorer.rename", {"old_name": "nonexistent", "new_name": "new"})
        self.assertFalse(resp.get("ok", True))

    def test_search_entries(self):
        """Search entries by query."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_search("file")
        self.assertIn("matches", res)
        self.assertEqual(res["count"], 3)

    def test_search_no_results(self):
        """Search with no matches returns empty."""
        self.c.file_explorer_open(self.test_dir)
        res = self.c.file_explorer_search("zzz")
        self.assertEqual(res["count"], 0)
        self.assertEqual(res["matches"], [])

    def test_refresh_directory(self):
        """Refresh re-scans the directory."""
        self.c.file_explorer_open(self.test_dir)
        initial_count = self.c.file_explorer_list()["count"]
        # Add a new file
        with open(os.path.join(self.test_dir, "newfile.txt"), "w") as f:
            f.write("new")
        res = self.c.file_explorer_refresh()
        self.assertEqual(res["count"], initial_count + 1)

    def test_close_explorer(self):
        """Close file explorer."""
        self.c.file_explorer_open(self.test_dir)
        self.c.file_explorer_close()
        resp = self.c.send("file_explorer.list")
        self.assertFalse(resp.get("ok", True))

    def test_operations_when_closed_fail(self):
        """Operations when explorer is closed should fail."""
        # Ensure explorer is closed
        self.c.file_explorer_close()
        resp = self.c.send("file_explorer.list")
        self.assertFalse(resp.get("ok", True))
        resp = self.c.send("file_explorer.navigate", {"path": self.test_dir})
        self.assertFalse(resp.get("ok", True))
        resp = self.c.send("file_explorer.refresh")
        self.assertFalse(resp.get("ok", True))


# ====================================================================
# Canvas layout
# ====================================================================

class TestCanvasLayout(unittest.TestCase):
    """Canvas mode: enable, move, resize, z-order, get/set layout."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _create_ws(self, title=None):
        title = title or _unique("canvas-ws")
        ws = self.c.workspace_create(title)
        self.assertIn("id", ws)
        return ws["id"]

    def _create_surface(self, ws_id, title=None):
        title = title or _unique("canvas-surf")
        surf = self.c.surface_create(ws_id, title)
        self.assertIn("id", surf)
        return surf["id"]

    def _create_pane(self, surf_id):
        # Create a pane by splitting the surface
        pane = self.c.surface_split("h")
        self.assertIn("id", pane)
        return pane["id"]

    def test_canvas_enable_disable(self):
        """Enable and disable canvas mode."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)
        self._create_pane(surf_id)

        # Enable canvas mode
        resp = self.c.send("surface.canvas.enable", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)
        self.assertTrue(resp["result"]["canvas_mode"])

        # Disable canvas mode
        resp = self.c.send("surface.canvas.disable", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)
        self.assertFalse(resp["result"]["canvas_mode"])

    def test_canvas_move_pane(self):
        """Move a pane on the canvas."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)
        self._create_pane(surf_id)

        # Enable canvas mode
        resp = self.c.send("surface.canvas.enable", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)

        # Move pane 0
        resp = self.c.send("surface.canvas.move_pane", {
            "surface_id": surf_id,
            "pane_index": "0",
            "x": "100",
            "y": "200"
        })
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["x"], 100)
        self.assertEqual(resp["result"]["y"], 200)

    def test_canvas_resize_pane(self):
        """Resize a pane on the canvas."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)
        self._create_pane(surf_id)

        # Enable canvas mode
        resp = self.c.send("surface.canvas.enable", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)

        # Resize pane 0
        resp = self.c.send("surface.canvas.resize_pane", {
            "surface_id": surf_id,
            "pane_index": "0",
            "w": "640",
            "h": "480"
        })
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["w"], 640)
        self.assertEqual(resp["result"]["h"], 480)

    def test_canvas_set_z(self):
        """Set z-order of a pane on the canvas."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)
        self._create_pane(surf_id)

        # Enable canvas mode
        resp = self.c.send("surface.canvas.enable", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)

        # Set z-order of pane 0
        resp = self.c.send("surface.canvas.set_z", {
            "surface_id": surf_id,
            "pane_index": "0",
            "z": "5"
        })
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["z"], 5)

    def test_canvas_get_layout(self):
        """Get canvas layout."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)
        self._create_pane(surf_id)

        # Enable canvas mode
        resp = self.c.send("surface.canvas.enable", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)

        # Get layout
        resp = self.c.send("surface.canvas.get_layout", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)
        self.assertTrue(resp["result"]["canvas_mode"])
        self.assertEqual(resp["result"]["pane_count"], 3)
        self.assertIn("panes", resp["result"])
        self.assertEqual(len(resp["result"]["panes"]), 3)

    def test_canvas_set_layout(self):
        """Set canvas layout with custom positions."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)
        self._create_pane(surf_id)

        # Set layout with custom positions
        resp = self.c.send("surface.canvas.set_layout", {
            "surface_id": surf_id,
            "panes": [
                {"x": "0", "y": "0", "w": "400", "h": "300", "z": "1"},
                {"x": "400", "y": "0", "w": "400", "h": "300", "z": "0"}
            ]
        })
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["pane_count"], 2)

        # Verify layout
        resp = self.c.send("surface.canvas.get_layout", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)
        self.assertTrue(resp["result"]["canvas_mode"])
        self.assertEqual(resp["result"]["pane_count"], 2)
        self.assertEqual(resp["result"]["panes"][0]["x"], 0)
        self.assertEqual(resp["result"]["panes"][0]["y"], 0)
        self.assertEqual(resp["result"]["panes"][0]["w"], 400)
        self.assertEqual(resp["result"]["panes"][0]["h"], 300)
        self.assertEqual(resp["result"]["panes"][0]["z"], 1)
        self.assertEqual(resp["result"]["panes"][1]["x"], 400)
        self.assertEqual(resp["result"]["panes"][1]["y"], 0)

    def test_canvas_errors(self):
        """Canvas commands fail when canvas mode is disabled."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)

        # Try to move pane without enabling canvas mode
        resp = self.c.send("surface.canvas.move_pane", {
            "surface_id": surf_id,
            "pane_index": 0,
            "x": 100,
            "y": 200
        })
        self.assertFalse(resp.get("ok", True))
        self.assertIn("canvas mode not enabled", resp.get("error", {}).get("message", ""))

    def test_canvas_invalid_pane_index(self):
        """Canvas commands fail with invalid pane index."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)

        # Enable canvas mode
        resp = self.c.send("surface.canvas.enable", {"surface_id": surf_id})
        self.assertTrue(resp.get("ok"), resp)

        # Try to move invalid pane index
        resp = self.c.send("surface.canvas.move_pane", {
            "surface_id": surf_id,
            "pane_index": "999",
            "x": "100",
            "y": "200"
        })
        self.assertFalse(resp.get("ok", True))
        self.assertIn("invalid pane_index", resp.get("error", {}).get("message", ""))


# ====================================================================
# Find in Terminal (GOAL-7.1)
# ====================================================================

class TestSearchInTerminal(unittest.TestCase):
    """Search across pane output — find in terminal functionality."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _create_ws(self, title=None):
        t = title or _unique("search-ws")
        ws = self.c.workspace_create(t)
        self.assertIn("id", ws)
        return ws["id"]

    def _create_surface(self, ws_id, title=None):
        t = title or _unique("search-surf")
        surf = self.c.surface_create(ws_id, t)
        self.assertIn("id", surf)
        return surf["id"]

    def _create_pane(self, surf_id):
        pane = self.c.surface_split(surf_id)
        self.assertIn("id", pane)
        return pane["id"]

    def test_search_start(self):
        """Start search in focused pane."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        resp = self.c.send("search.start", {"query": "hello"})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("pane_id", resp.get("result", {}))
        self.assertIn("query", resp.get("result", {}))
        self.assertEqual(resp["result"]["query"], "hello")
        self.assertTrue(resp["result"]["active"])

    def test_search_start_no_pane(self):
        """Search fails when query is empty."""
        # Cancel any existing search first
        self.c.send("search.cancel", {})

        resp = self.c.send("search.start", {"query": ""})
        self.assertFalse(resp.get("ok", True))
        self.assertIn("missing query", resp.get("error", {}).get("message", ""))

    def test_search_next(self):
        """Navigate to next match."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        # Start search
        resp = self.c.send("search.start", {"query": "test"})
        self.assertTrue(resp.get("ok"), resp)

        # Next match
        resp = self.c.send("search.next", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("match_index", resp.get("result", {}))

    def test_search_prev(self):
        """Navigate to previous match."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        # Start search
        resp = self.c.send("search.start", {"query": "test"})
        self.assertTrue(resp.get("ok"), resp)

        # Previous match
        resp = self.c.send("search.prev", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("match_index", resp.get("result", {}))

    def test_search_cancel(self):
        """Cancel search mode."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        # Start search
        resp = self.c.send("search.start", {"query": "test"})
        self.assertTrue(resp.get("ok"), resp)

        # Cancel search
        resp = self.c.send("search.cancel", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertFalse(resp["result"]["active"])

    def test_search_status(self):
        """Get search status."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        # Start search
        resp = self.c.send("search.start", {"query": "pattern"})
        self.assertTrue(resp.get("ok"), resp)

        # Get status
        resp = self.c.send("search.status", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertTrue(resp["result"]["active"])
        self.assertEqual(resp["result"]["query"], "pattern")
        self.assertIn("match_count", resp.get("result", {}))
        self.assertIn("current_match", resp.get("result", {}))

    def test_search_status_inactive(self):
        """Search status when no search is active."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        # Cancel any existing search first
        self.c.send("search.cancel", {})

        resp = self.c.send("search.status", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertFalse(resp["result"]["active"])

    def test_search_next_no_active(self):
        """Search next fails when no search is active."""
        # Create fresh workspace to ensure no previous search state
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        # Cancel any existing search first
        self.c.send("search.cancel", {})

        resp = self.c.send("search.next", {})
        self.assertFalse(resp.get("ok", True))
        self.assertIn("no active search", resp.get("error", {}).get("message", ""))

    def test_search_prev_no_active(self):
        """Search prev fails when no search is active."""
        # Create fresh workspace to ensure no previous search state
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        # Cancel any existing search first
        self.c.send("search.cancel", {})

        resp = self.c.send("search.prev", {})
        self.assertFalse(resp.get("ok", True))
        self.assertIn("no active search", resp.get("error", {}).get("message", ""))

    def test_search_case_insensitive(self):
        """Search is case insensitive by default."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        resp = self.c.send("search.start", {"query": "Hello", "case_sensitive": False})
        self.assertTrue(resp.get("ok"), resp)
        self.assertFalse(resp["result"]["case_sensitive"])

    def test_search_case_sensitive(self):
        """Search can be case sensitive."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        resp = self.c.send("search.start", {"query": "Hello", "case_sensitive": True})
        self.assertTrue(resp.get("ok"), resp)
        self.assertTrue(resp["result"]["case_sensitive"])

    def test_search_whole_words(self):
        """Search can match whole words only."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        resp = self.c.send("search.start", {"query": "test", "whole_words": True})
        self.assertTrue(resp.get("ok"), resp)
        self.assertTrue(resp["result"]["whole_words"])

    def test_search_regex(self):
        """Search can use regex patterns."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        resp = self.c.send("search.start", {"query": "test.*pattern", "regex": True})
        self.assertTrue(resp.get("ok"), resp)
        self.assertTrue(resp["result"]["regex"])

    def test_search_in_all_panes(self):
        """Search can target all panes in workspace."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        self._create_pane(surf_id)
        self._create_pane(surf_id)

        resp = self.c.send("search.start", {"query": "test", "scope": "all"})
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["scope"], "all")

    def test_search_in_current_pane(self):
        """Search can target only current pane."""
        ws_id = self._create_ws()
        surf_id = self._create_surface(ws_id)
        pane_id = self._create_pane(surf_id)

        resp = self.c.send("search.start", {"query": "test", "scope": "current"})
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["scope"], "current")


# ====================================================================
# Entry point
# ====================================================================
# Browser Import — import bookmarks/history into feed panels
# ====================================================================

class TestBrowserImport(unittest.TestCase):
    """Import browser bookmarks/history into feed panels."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _create_ws(self, title=None):
        t = title or _unique("bimport-ws")
        ws = self.c.workspace_create(t)
        self.assertIn("id", ws)
        return ws["id"]

    def test_import_bookmarks(self):
        """Import bookmarks from a JSON file."""
        ws_id = self._create_ws()
        import json, tempfile
        bookmarks = [
            {"title": "GitHub", "url": "https://github.com", "folder": "Dev"},
            {"title": "Hacker News", "url": "https://news.ycombinator.com", "folder": "News"},
            {"title": "Stack Overflow", "url": "https://stackoverflow.com", "folder": "Dev"},
        ]
        with tempfile.NamedTemporaryFile(mode='w', suffix='.json', delete=False) as f:
            json.dump(bookmarks, f)
            tmppath = f.name
        try:
            resp = self.c.send("browser.import", {
                "workspace_id": ws_id,
                "source": "json",
                "path": tmppath
            })
            self.assertTrue(resp.get("ok"), resp)
            self.assertIn("count", resp.get("result", {}))
            self.assertEqual(resp["result"]["count"], 3)
        finally:
            os.unlink(tmppath)

    def test_import_invalid_source(self):
        """Import with unknown source type fails."""
        resp = self.c.send("browser.import", {
            "source": "nonexistent_source",
            "path": "/tmp/nothing.json"
        })
        self.assertFalse(resp.get("ok", True))
        self.assertIn("error", resp)

    def test_import_missing_path(self):
        """Import with missing path fails."""
        resp = self.c.send("browser.import", {
            "source": "json"
        })
        self.assertFalse(resp.get("ok", True))
        self.assertIn("error", resp)

    def test_import_empty_bookmarks(self):
        """Import empty bookmarks file succeeds with count=0."""
        import json, tempfile
        with tempfile.NamedTemporaryFile(mode='w', suffix='.json', delete=False) as f:
            json.dump([], f)
            tmppath = f.name
        try:
            resp = self.c.send("browser.import", {
                "source": "json",
                "path": tmppath
            })
            self.assertTrue(resp.get("ok"), resp)
            self.assertEqual(resp["result"]["count"], 0)
        finally:
            os.unlink(tmppath)

    def test_import_creates_feed_panel(self):
        """Import creates a feed panel with entries."""
        ws_id = self._create_ws()
        import json, tempfile
        bookmarks = [
            {"title": "Example", "url": "https://example.com", "folder": "Test"},
        ]
        with tempfile.NamedTemporaryFile(mode='w', suffix='.json', delete=False) as f:
            json.dump(bookmarks, f)
            tmppath = f.name
        try:
            resp = self.c.send("browser.import", {
                "workspace_id": ws_id,
                "source": "json",
                "path": tmppath
            })
            self.assertTrue(resp.get("ok"), resp)
            panel_id = resp["result"].get("panel_id")
            self.assertIsNotNone(panel_id)

            # Verify feed panel exists
            panels = self.c.send("feed.panel.list", {"workspace_id": ws_id})
            self.assertTrue(panels.get("ok"), panels)
            panel_ids = [p["id"] for p in panels.get("result", {}).get("panels", [])]
            self.assertIn(panel_id, panel_ids)
        finally:
            os.unlink(tmppath)

    def test_import_chrome_bookmarks(self):
        """Import from Chrome bookmarks path."""
        import json, tempfile
        chrome_bookmarks = {
            "roots": {
                "bookmark_bar": {
                    "children": [
                        {"name": "GitHub", "url": "https://github.com", "type": "url"},
                        {"name": "Dev Folder", "type": "folder", "children": [
                            {"name": "Stack Overflow", "url": "https://stackoverflow.com", "type": "url"},
                        ]}
                    ]
                }
            }
        }
        with tempfile.NamedTemporaryFile(mode='w', suffix='.json', delete=False) as f:
            json.dump(chrome_bookmarks, f)
            tmppath = f.name
        try:
            resp = self.c.send("browser.import", {
                "source": "chrome",
                "path": tmppath
            })
            self.assertTrue(resp.get("ok"), resp)
            self.assertGreaterEqual(resp["result"]["count"], 2)
        finally:
            os.unlink(tmppath)


# ====================================================================
# Removed commands — simulated features cut in Phase 0
# ====================================================================

REMOVED_COMMANDS = [
    "weather.get", "weather.set_location", "weather.refresh",
    "cloud.vms.list", "cloud.vms.create", "cloud.vms.destroy", "cloud.vms.ssh",
    "companion.register", "companion.status", "companion.notify",
    "companion.unregister",
    "team.create", "team.add", "team.remove", "team.list", "team.dispatch",
    "team.delete",
    "auth", "auth_status", "auth.login", "auth_login", "auth.logout",
    "auth_logout",
    "calendar.import", "calendar.today", "calendar.upcoming",
    "email.import", "email.list", "email.search",
]


class TestRemovedCommands(unittest.TestCase):
    """Commands that faked success (or moved to lmux-feeds) fail loudly."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_each_removed_command_answers_removed(self):
        for cmd in REMOVED_COMMANDS:
            with self.subTest(cmd=cmd):
                resp = self.c.send(cmd, {"location": "x", "name": "x",
                                         "provider": "gcp", "team_id": "t",
                                         "task": "t", "path": "/dev/null"})
                self.assertFalse(resp.get("ok", True), resp)
                err = resp.get("error", {})
                self.assertEqual(err.get("code"), "removed", resp)
                self.assertIn("CHANGELOG.md", err.get("message", ""))

    def test_calendar_and_email_point_to_the_extension(self):
        for cmd in ("calendar.import", "email.search"):
            msg = self.c.send(cmd, {}).get("error", {}).get("message", "")
            self.assertIn("lmux-feeds", msg)

    def test_removed_commands_are_not_advertised(self):
        names = {c.get("name") for c in self.c.send("list-commands", {})
                 .get("result", {}).get("commands", [])}
        self.assertFalse(names & set(REMOVED_COMMANDS), names & set(REMOVED_COMMANDS))
        listing = json.dumps(self.c.send("help", {}))
        for cmd in ("weather.get", "cloud.vms.create", "team.dispatch",
                    "companion.notify", "calendar.import", "email.list"):
            self.assertNotIn(cmd, listing)

    def test_similar_live_commands_still_work(self):
        """Prefix matching must not catch neighbours such as feed.* or agent.*."""
        self.assertTrue(self.c.send("feed.panel.list", {}).get("ok"))
        self.assertTrue(self.c.send("agent.list", {}).get("ok"))
        self.assertTrue(self.c.send("clipboard.list", {}).get("ok"))


# ====================================================================
# lmux-feeds — the optional calendar/email extension (extensions/feeds)
# ====================================================================

def _load_feeds_module():
    import importlib.util
    path = Path(__file__).resolve().parent.parent / "extensions" / "feeds" / "lmux_feeds.py"
    spec = importlib.util.spec_from_file_location("lmux_feeds", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod, path


class TestFeedsExtension(unittest.TestCase):
    """calendar/email moved out of the daemon into extensions/feeds."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls.feeds, cls.script = _load_feeds_module()
        cls.d = cls.feeds.Daemon(cls.c.socket_path)

    def setUp(self):
        # Panels are shared by title; start every test from empty ones.
        for p in self.c.send("feed.panel.list", {}).get("result", {}).get("panels", []):
            if (p.get("title"), p.get("filter")) in (("Calendar", "event"), ("Email", "message")):
                self.c.send("feed.panel.clear", {"panel_id": str(p["id"])})

    def _tmp(self, text, suffix):
        f = tempfile.NamedTemporaryFile("w", suffix=suffix, delete=False, encoding="utf-8")
        f.write(text)
        f.close()
        self.addCleanup(os.unlink, f.name)
        return f.name

    def _ics(self, *events):
        body = "".join(
            "BEGIN:VEVENT\r\n" + "".join(f"{k}:{v}\r\n" for k, v in ev) + "END:VEVENT\r\n"
            for ev in events)
        return self._tmp("BEGIN:VCALENDAR\r\nVERSION:2.0\r\n" + body + "END:VCALENDAR\r\n", ".ics")

    def test_feed_entry_list_returns_entries(self):
        pid = self.c.send("feed.panel.create", {"title": "probe", "filter": "x"})["result"]["panel_id"]
        self.c.send("feed.entry.add", {"panel_id": str(pid), "text": 'a "quoted" line'})
        res = self.c.send("feed.entry.list", {"panel_id": str(pid)})["result"]
        self.assertEqual(res["count"], 1)
        self.assertEqual(res["entries"][0]["text"], 'a "quoted" line')

    def test_calendar_import_today_and_upcoming(self):
        today = datetime.date.today()
        def day(n, t="T090000"):
            return (today + datetime.timedelta(days=n)).strftime("%Y%m%d") + t
        path = self._ics(
            [("SUMMARY", "Standup"), ("DTSTART", day(0))],
            [("SUMMARY", "Review"), ("DTSTART", day(3))],
            [("SUMMARY", "Offsite"), ("DTSTART;VALUE=DATE", day(30, ""))],
            [("SUMMARY", "Long ago"), ("DTSTART", day(-10))],
        )
        res = self.feeds.calendar_import(self.d, path)
        self.assertEqual(res["count"], 4)
        today_events = self.feeds.calendar_query(self.d, 1)
        self.assertEqual([e.split("] ", 1)[1] for e in today_events], ["Standup"])
        week = self.feeds.calendar_query(self.d, 7)
        self.assertEqual([e.split("] ", 1)[1] for e in week], ["Standup", "Review"])
        self.assertEqual(len(self.feeds.calendar_query(self.d, 31)), 3)

    def test_calendar_folded_lines_and_escapes(self):
        path = self._tmp(
            "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nSUMMARY:Plan\\, then\r\n  ship\r\n"
            "DTSTART;TZID=Europe/Paris:20261224T183000\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n", ".ics")
        self.feeds.calendar_import(self.d, path)
        lines = self.feeds.panel_entries(self.d, "Calendar", "event")
        self.assertEqual(lines, ["[2026-12-24 18:30] Plan, then ship"])

    def test_reimport_reuses_the_panel(self):
        path = self._ics([("SUMMARY", "One"), ("DTSTART", "20270101T100000")])
        a = self.feeds.calendar_import(self.d, path)["panel_id"]
        b = self.feeds.calendar_import(self.d, path)["panel_id"]
        self.assertEqual(a, b)

    def test_email_import_list_search(self):
        mbox = (
            "From alice@example.com Mon Sep  7 10:00:00 2026\n"
            "From: Alice <alice@example.com>\n"
            "Subject: =?utf-8?q?Caf=C3=A9_plans?=\n"
            "Date: Mon, 07 Sep 2026 10:00:00 +0000\n\nbody one\n\n"
            "From bob@example.com Mon Sep  7 11:00:00 2026\n"
            "From: bob@example.com\nSubject: Deploy READY\n\nbody two\n"
        )
        res = self.feeds.email_import(self.d, self._tmp(mbox, ".mbox"))
        self.assertEqual(res["count"], 2)
        listing = self.feeds.panel_entries(self.d, "Email", "message")
        self.assertEqual(len(listing), 2)
        self.assertIn("Café plans", listing[0])
        hits = self.feeds.email_search(self.d, "deploy ready")
        self.assertEqual(len(hits), 1)
        self.assertIn("bob@example.com", hits[0])

    def test_missing_file_is_an_error(self):
        with self.assertRaises(self.feeds.FeedsError):
            self.feeds.calendar_import(self.d, "/tmp/no-such-file-lmux.ics")

    def test_cli_json_output(self):
        path = self._ics([("SUMMARY", "CLI event"),
                          ("DTSTART", datetime.date.today().strftime("%Y%m%d") + "T120000")])
        run = lambda *a: subprocess.run(
            [sys.executable, str(self.script), "--socket", self.c.socket_path, "--json", *a],
            capture_output=True, text=True, timeout=30)
        imp = run("calendar", "import", path)
        self.assertEqual(imp.returncode, 0, imp.stderr)
        self.assertEqual(json.loads(imp.stdout)["count"], 1)
        today = run("calendar", "today")
        self.assertEqual(today.returncode, 0, today.stderr)
        self.assertTrue(any("CLI event" in e for e in json.loads(today.stdout)["events"]))
        bad = run("calendar", "import", "/tmp/no-such-file-lmux.ics")
        self.assertEqual(bad.returncode, 1)
        self.assertIn("cannot open", bad.stderr)


# ====================================================================
# Phase 0 — long escaped values and the CLI's socket owner check
# ====================================================================

class TestProtocolV2(unittest.TestCase):
    """Opt-in v2 framing ("v" + "id" echoed first) and the hello handshake.
    v1 requests must get exactly the replies they always did."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _raw(self, req):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(10)
            s.connect(self.c.socket_path)
            s.sendall((req if isinstance(req, str) else json.dumps(req)).encode() + b"\n")
            data = b""
            while True:
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
        return data.decode().strip()

    def test_hello_negotiates(self):
        r = json.loads(self._raw({"cmd": "hello", "args": {"versions": [1, 2]}}))
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["result"]["protocol"], 2)
        self.assertEqual(r["result"]["versions"], [1, 2])
        self.assertIn("request-id", r["result"]["capabilities"])
        self.assertGreater(r["result"]["commands"], 100)
        r1 = json.loads(self._raw({"cmd": "hello", "args": {"versions": [1]}}))
        self.assertEqual(r1["result"]["protocol"], 1)
        bad = json.loads(self._raw({"cmd": "hello", "args": {"versions": [7, 12]}}))
        self.assertEqual(bad["error"]["code"], "unsupported_version")

    def test_v2_reply_puts_v_and_id_first(self):
        raw = self._raw({"v": 2, "id": "req-7", "cmd": "ping", "args": {}})
        self.assertTrue(raw.startswith('{"v":2,"id":"req-7",'), raw)
        r = json.loads(raw)
        self.assertTrue(r["ok"])
        n = json.loads(self._raw({"v": 2, "id": 42, "cmd": "workspace.list", "args": {}}))
        self.assertEqual((n["v"], n["id"]), (2, 42))
        q = json.loads(self._raw({"v": 2, "id": "a\"b\\c", "cmd": "ping", "args": {}}))
        self.assertEqual(q["id"], "a\"b\\c")

    def test_v2_errors_keep_the_id(self):
        r = json.loads(self._raw({"v": 2, "id": "e1", "cmd": "no.such.command", "args": {}}))
        self.assertEqual((r["v"], r["id"], r["ok"]), (2, "e1", False))
        self.assertEqual(r["error"]["code"], "unknown_command")

    def test_bad_version_and_id(self):
        r = json.loads(self._raw({"v": 9, "id": "x", "cmd": "ping", "args": {}}))
        self.assertEqual(r["error"]["code"], "unsupported_version")
        self.assertEqual(r["id"], "x")
        r = json.loads(self._raw({"v": 2, "id": [1], "cmd": "ping", "args": {}}))
        self.assertEqual(r["error"]["code"], "invalid_request")

    def test_v1_reply_is_unchanged(self):
        a = self._raw({"cmd": "ping", "args": {}})
        b = self._raw({"v": 1, "id": "ignored", "cmd": "ping", "args": {}})
        self.assertEqual(a, b)
        self.assertFalse(a.startswith('{"v"'), a)
        self.assertEqual(json.loads(a), {"ok": True, "result": {"version": json.loads(a)["result"]["version"]}})


class TestArgsTopLevelOnly(unittest.TestCase):
    """Request arguments are matched on their outermost keys only. Before,
    a key nested inside another argument's value was found first."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_nested_title_is_not_taken_for_the_argument(self):
        resp = self.c.send("workspace.create", {"meta": {"title": "decoy"}, "title": "real-top"})
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["title"], "real-top")

    def test_nested_only_key_is_ignored(self):
        resp = self.c.send("workspace.create", {"meta": {"title": "decoy-only"}})
        self.assertTrue(resp.get("ok"), resp)
        self.assertNotEqual(resp["result"]["title"], "decoy-only")

    def test_clipboard_paste_index_must_be_top_level(self):
        self.c.send("clipboard.copy", {"text": "first-entry"})
        self.c.send("clipboard.copy", {"text": "latest-entry"})
        resp = self.c.send("clipboard.paste", {"opts": {"index": 0}})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("latest-entry", json.dumps(resp))


class TestLongEscapedValues(unittest.TestCase):
    """lmux_json_esc used 4 KiB slots, so a value whose escaped form was
    longer came back cut short. Control characters escape to six bytes."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_clipboard_entry_of_control_chars_comes_back_whole(self):
        text = "".join(chr(1 + i % 7) for i in range(2000))   # 12 000 bytes escaped
        self.assertTrue(self.c.send("clipboard.copy", {"text": text}).get("ok"))
        entries = self.c.send("clipboard.list", {})["result"]["entries"]
        self.assertIn(text, [e["text"] for e in entries])


class TestCliRefusesForeignSocket(unittest.TestCase):
    """The CLI must not talk to a socket served by another user (e.g. one
    squatted at /tmp/lmux.sock)."""

    def test_socket_served_by_another_uid_is_refused(self):
        if os.getuid() != 0:
            self.skipTest("needs root to run a listener as another uid")
        path = f"/tmp/lmux-foreign-{os.getpid()}.sock"
        Path(path).unlink(missing_ok=True)
        server = subprocess.Popen(
            [sys.executable, "-c",
             "import os,socket,sys\n"
             "s=socket.socket(socket.AF_UNIX);s.bind(sys.argv[1]);os.chmod(sys.argv[1],0o777)\n"
             "os.setgid(65534);os.setuid(65534);s.listen(4)\n"
             "while True:\n"
             "  c,_=s.accept();c.recv(65536)\n"
             "  c.sendall(b'{\"ok\":true,\"result\":{\"pong\":true}}\\n');c.close()\n",
             path])
        try:
            for _ in range(50):
                if Path(path).exists():
                    break
                time.sleep(0.05)
            cli = Path(__file__).resolve().parent.parent / "build" / "lmux"
            r = subprocess.run([str(cli), "--socket", path, "ping"],
                               capture_output=True, text=True, timeout=10)
            self.assertNotEqual(r.returncode, 0, r.stdout)
            self.assertIn("refusing", r.stderr)
            self.assertNotIn("pong", r.stdout)
        finally:
            server.kill()
            server.wait()
            Path(path).unlink(missing_ok=True)

    def test_own_daemon_still_works(self):
        c = _ensure_daemon()
        cli = Path(__file__).resolve().parent.parent / "build" / "lmux"
        r = subprocess.run([str(cli), "--socket", c.socket_path, "ping"],
                           capture_output=True, text=True, timeout=10)
        self.assertEqual(r.returncode, 0, r.stderr)


# ====================================================================
# Clipboard History — clipboard manager
# ====================================================================

class TestClipboardHistory(unittest.TestCase):
    """Clipboard manager that stores and retrieves clipboard history."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_copy_text(self):
        """Copy text to clipboard history."""
        resp = self.c.send("clipboard.copy", {"text": "Hello World"})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("index", resp.get("result", {}))

    def test_paste_recent(self):
        """Paste most recent clipboard entry."""
        self.c.send("clipboard.clear", {})
        self.c.send("clipboard.copy", {"text": "First"})
        self.c.send("clipboard.copy", {"text": "Second"})
        resp = self.c.send("clipboard.paste", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["text"], "Second")

    def test_paste_by_index(self):
        """Paste specific clipboard entry by index."""
        self.c.send("clipboard.clear", {})
        self.c.send("clipboard.copy", {"text": "Alpha"})
        self.c.send("clipboard.copy", {"text": "Beta"})
        resp = self.c.send("clipboard.paste", {"index": 0})
        self.assertTrue(resp.get("ok"), resp)
        self.assertEqual(resp["result"]["text"], "Alpha")

    def test_paste_invalid_index(self):
        """Paste with invalid index fails."""
        resp = self.c.send("clipboard.paste", {"index": 999})
        self.assertFalse(resp.get("ok", True))

    def test_list_history(self):
        """List clipboard history."""
        self.c.send("clipboard.clear", {})
        self.c.send("clipboard.copy", {"text": "Item 1"})
        self.c.send("clipboard.copy", {"text": "Item 2"})
        resp = self.c.send("clipboard.list", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("entries", resp.get("result", {}))
        self.assertGreaterEqual(len(resp["result"]["entries"]), 2)

    def test_clear_history(self):
        """Clear clipboard history."""
        self.c.send("clipboard.copy", {"text": "To be cleared"})
        resp = self.c.send("clipboard.clear", {})
        self.assertTrue(resp.get("ok"), resp)
        # After clear, paste should fail
        resp2 = self.c.send("clipboard.paste", {})
        self.assertFalse(resp2.get("ok", True))

    def test_copy_empty_text(self):
        """Copy empty text fails."""
        resp = self.c.send("clipboard.copy", {"text": ""})
        self.assertFalse(resp.get("ok", True))
        self.assertIn("missing text", resp.get("error", {}).get("message", ""))

    def test_history_limit(self):
        """Clipboard history has a maximum size."""
        # Add many entries
        for i in range(120):
            self.c.send("clipboard.copy", {"text": f"Entry {i}"})
        resp = self.c.send("clipboard.list", {})
        self.assertTrue(resp.get("ok"), resp)
        # Should be capped at 100
        self.assertLessEqual(len(resp["result"]["entries"]), 100)


# ====================================================================
# Workspace Templates — pre-configured workspace layouts
# ====================================================================

class TestWorkspaceTemplates(unittest.TestCase):
    """Pre-configured workspace layouts for quick setup."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_list_templates(self):
        """List available templates."""
        resp = self.c.send("template.list", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("templates", resp.get("result", {}))

    def test_create_from_template(self):
        """Create workspace from a built-in template."""
        resp = self.c.send("template.create", {"template": "development"})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("workspace_id", resp.get("result", {}))

    def test_create_invalid_template(self):
        """Create workspace from non-existent template fails."""
        resp = self.c.send("template.create", {"template": "nonexistent"})
        self.assertFalse(resp.get("ok", True))
        self.assertIn("error", resp)

    def test_save_as_template(self):
        """Save current workspace as a template."""
        ws = self.c.workspace_create("Template Source")
        resp = self.c.send("template.save", {
            "workspace_id": ws["id"],
            "name": "my-custom"
        })
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("name", resp.get("result", {}))

    def test_delete_template(self):
        """Delete a custom template."""
        ws = self.c.workspace_create("For Delete")
        self.c.send("template.save", {"workspace_id": ws["id"], "name": "to-delete"})
        resp = self.c.send("template.delete", {"name": "to-delete"})
        self.assertTrue(resp.get("ok"), resp)

    def test_delete_builtin_template(self):
        """Cannot delete built-in templates."""
        resp = self.c.send("template.delete", {"name": "development"})
        self.assertFalse(resp.get("ok", True))

    def test_delete_missing_name(self):
        """Delete without name fails."""
        resp = self.c.send("template.delete", {})
        self.assertFalse(resp.get("ok", True))


# ====================================================================
# Performance Profiling — built-in profiling tools
# ====================================================================

class TestPerformanceProfiling(unittest.TestCase):
    """Built-in performance profiling tools."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_profile_status(self):
        """Get profiling status."""
        resp = self.c.send("profile.status", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("active", resp.get("result", {}))

    def test_start_stop(self):
        """Start and stop profiling."""
        resp1 = self.c.send("profile.start", {"label": "test-run"})
        self.assertTrue(resp1.get("ok"), resp1)
        resp2 = self.c.send("profile.stop", {})
        self.assertTrue(resp2.get("ok"), resp2)
        self.assertIn("elapsed_ms", resp2.get("result", {}))

    def test_profile_list(self):
        """List profiling results."""
        resp = self.c.send("profile.list", {})
        self.assertTrue(resp.get("ok"), resp)
        self.assertIn("results", resp.get("result", {}))

    def test_start_requires_label(self):
        """Start without label fails."""
        resp = self.c.send("profile.start", {})
        self.assertFalse(resp.get("ok", True))
        self.assertIn("missing label", resp.get("error", {}).get("message", ""))

    def test_stop_without_start(self):
        """Stop without active profiling fails."""
        resp = self.c.send("profile.stop", {})
        self.assertFalse(resp.get("ok", True))


# ====================================================================
# ISS-0026 — companion least-privilege proxy + hook gate
# ====================================================================

class TestCompanionHardening(unittest.TestCase):
    """Source + behavior gates for the companion remote API (ISS-0026)."""

    @classmethod
    def setUpClass(cls):
        cls.repo = Path(__file__).resolve().parent.parent
        cls.src = (cls.repo / "gui" / "companion.py").read_text()
        cls.hooks_src = (cls.repo / "gui" / "agent_hooks.py").read_text()
        sys.path.insert(0, str(cls.repo / "gui"))

    def test_token_never_in_query(self):
        """Token via header/body only — no query-param auth path."""
        self.assertNotIn('params.get("token"', self.src,
                         "query-param token auth must be gone")
        self.assertNotIn("query_token", self.src,
                         "query token plumbing must be gone")
        self.assertIn("X-Companion-Token", self.src)
        self.assertIn("Bearer ", self.src)
        self.assertIn("compare_digest", self.src)

    @unittest.skipUnless(GUI_AVAILABLE, _GUI_SKIP_REASON)
    def test_remote_allowlist(self):
        """Remote role allowlist + denylist with clear 403 denial."""
        from companion import CompanionServer, RemoteCommand
        srv = CompanionServer()
        for cmd in ("pane.focus", "surface.split", "workspace.create",
                    "workspace.close", "workspace.list", "pane.list"):
            ok, _ = srv._check_remote_allowed(cmd)
            self.assertTrue(ok, f"{cmd} should be allowed")
        for cmd in ("hooks.add", "config.set", "agent.spawn",
                    "surface.send_text", "ssh", "pipe-pane",
                    "notification.hooks.add"):
            ok, reason = srv._check_remote_allowed(cmd)
            self.assertFalse(ok, f"{cmd} must be denied")
            self.assertTrue(reason, "denial needs a clear error")
            res = srv._execute_command(RemoteCommand(command=cmd, args={}))
            self.assertFalse(res.get("ok", True))
            self.assertIn("error", res)

    def test_mkstemp_not_mktemp(self):
        """QR temp file must use mkstemp (no mktemp TOCTOU)."""
        self.assertIn("mkstemp", self.src)
        self.assertNotIn("mktemp(",
                         self.src.replace("mkstemp(", ""),
                         "tempfile.mktemp must be gone")

    def test_hook_gate(self):
        """Remote hook registration denied unless locally enabled."""
        from agent_hooks import HookRegistry
        reg = HookRegistry()
        self.assertFalse(reg.register_remote("workspace_created", "/bin/true"))
        reg.allow_remote_registration(True)
        self.assertTrue(reg.register_remote("workspace_created", "/bin/true"))
        self.assertIn("register_remote", self.hooks_src)

    @unittest.skipUnless(GUI_AVAILABLE, _GUI_SKIP_REASON)
    def test_lan_bind_refused_and_qr_json(self):
        """Non-loopback bind refused; QR payload carries no query token."""
        from companion import CompanionServer
        srv = CompanionServer()
        with self.assertRaises(ValueError):
            srv.start(host="0.0.0.0")
        self.assertNotIn("?token=", self.src)


# ====================================================================
# ISS-0015 — auth honesty (GUI lock, not a boundary)
# ====================================================================

class TestAuthHonesty(unittest.TestCase):
    """ISS-0015: no su/PAM fallbacks; docs state the real boundary."""

    @classmethod
    def setUpClass(cls):
        cls.repo = Path(__file__).resolve().parent.parent
        cls.src = (cls.repo / "gui" / "auth.py").read_text()
        cls.sec = (cls.repo / "SECURITY.md").read_text()
        sys.path.insert(0, str(cls.repo / "gui"))

    def test_no_su_fallback(self):
        """The dead su-stdin password-pipe path must be gone."""
        self.assertNotIn('"su"', self.src)
        self.assertNotIn("'su'", self.src)
        self.assertNotIn("subprocess", self.src)

    def test_no_phantom_pam_binary(self):
        """No subprocess invocation of a pam_authenticate binary."""
        self.assertNotIn('["pam_authenticate"', self.src)
        self.assertNotIn("['pam_authenticate'", self.src)

    def test_spwd_path_kept(self):
        """Shadow-database verification (the meaningful case) stays."""
        self.assertIn("spwd.getspnam", self.src)
        self.assertIn("crypt.crypt", self.src)

    def test_honesty_docs(self):
        """Module + SECURITY.md state GUI lock is not the boundary."""
        self.assertIn("not a security boundary", self.src)
        self.assertIn("GUI lock is not a security boundary", self.sec)
        self.assertIn("same-UID", self.sec)

    @unittest.skipUnless(GUI_AVAILABLE, _GUI_SKIP_REASON)
    def test_legit_flow_intact(self):
        """Import + API stable; unknown user cleanly rejected."""
        import auth as auth_mod
        backend = auth_mod.AuthBackend()
        self.assertFalse(backend.authenticate("nonexistent-user-xyz", "x"))
        self.assertFalse(backend.is_authenticated())


# ====================================================================
# ISS-0027 — hardening batch (N7 TOCTOU, N10 shlex, N11 SSE caps)
# ====================================================================

class TestHardeningBatch(unittest.TestCase):
    """Source + behavior gates for ISS-0027 hardening."""

    @classmethod
    def setUpClass(cls):
        cls.repo = Path(__file__).resolve().parent.parent
        sys.path.insert(0, str(cls.repo / "gui"))

    def test_snapshot_no_follow_open(self):
        """snapshot load: O_NOFOLLOW|O_CLOEXEC + fstat + re-validate."""
        src = _core_source()
        self.assertIn("O_NOFOLLOW", src)
        self.assertIn("O_CLOEXEC", src)
        self.assertIn("snapshot_open_nofollow", src)
        self.assertIn("/proc/self/fd/", src)
        self.assertIn("S_ISREG", src)

    @unittest.skipUnless(GUI_AVAILABLE, _GUI_SKIP_REASON)
    def test_resume_shlex_allowlist(self):
        """resume_command: shlex.split + binary allowlist, no .split()."""
        from agent_sessions import parse_resume_command
        mod_src = (self.repo / "gui" / "agent_sessions.py").read_text()
        self.assertIn("shlex.split", mod_src)
        self.assertIn("RESUME_BINARY_ALLOWLIST", mod_src)
        self.assertNotIn("resume_command.split()", mod_src)
        # quoted args survive intact
        self.assertEqual(
            parse_resume_command('claude --resume "my session"'),
            ["claude", "--resume", "my session"])
        # flag-smuggling / unknown binaries refused
        self.assertIsNone(parse_resume_command("my-agent; rm -rf ~"))
        self.assertIsNone(parse_resume_command("/usr/bin/evil --exec id"))
        self.assertIsNone(parse_resume_command("claude \"unterminated"))

    def test_sse_caps(self):
        """SSE: server cap (8 + 503) and client exponential backoff."""
        http_src = (self.repo / "src" / "core" / "http_server.c").read_text()
        self.assertIn("HTTP_MAX_SSE_CLIENTS", http_src)
        self.assertIn("503", http_src)
        self.assertIn("Retry-After", http_src)
        self.assertIn("sse_count", http_src)
        import daemon_client as dc
        self.assertEqual(dc.SSE_BACKOFF_INITIAL, 1.0)
        self.assertEqual(dc.SSE_BACKOFF_MAX, 30.0)
        src = inspect.getsource(dc.DaemonClient.send_events)
        self.assertIn("backoff", src)
        self.assertIn("stop.wait", src)


class TestSessionRestoreConcurrency(unittest.TestCase):
    """Regression tests for issue #9: session.restore frees the whole model
    while client threads may be reading it.

    Each client connection is served on its own thread (client_thread,
    src/core/server.c). Restoring tears down every workspace, so without
    holding the model rw_lock a concurrent reader walks freed memory. Under
    ASan this reproduces immediately; without it, it shows up as an
    intermittent SIGSEGV/double-free that varies run to run.
    """

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_restore_while_other_clients_read(self):
        """Restore repeatedly while other connections list workspaces/panes.

        Before the fix the daemon aborts (ASan: heap-use-after-free in
        dispatch_command reached from client_thread). After the fix every
        restore returns and the daemon is still answering.
        """
        client, daemon, home = _isolated_client()
        try:
            # Seed a snapshot worth restoring.
            for i in range(3):
                client.send("workspace.create", {"title": f"race-{i}"})
            client.send("session.save", {})

            stop = threading.Event()
            errors = []

            def reader():
                sock = client.socket_path
                while not stop.is_set():
                    try:
                        s = socket.socket(socket.AF_UNIX)
                        s.settimeout(2)
                        s.connect(sock)
                        payload = ('{"cmd":"workspace.list","args":{}}\n'
                                   '{"cmd":"pane.list","args":{}}\n')
                        s.sendall(payload.encode())
                        s.recv(65536)
                        s.close()
                    except Exception as e:  # noqa: BLE001 - report, don't mask
                        # A crash shows up here as a connect/send failure. Record
                        # it and stop this reader rather than spinning.
                        errors.append(e)
                        return

            threads = [threading.Thread(target=reader, daemon=True) for _ in range(4)]
            for t in threads:
                t.start()

            # Restore repeatedly. This is the operation that used to crash.
            # Kept small so the test stays fast in CI: against the unfixed
            # additive loader each restore spawns a pty per restored pane, so
            # a large loop would grow without bound. The race is reliably
            # caught by the sanitizer job (issue #14), not by volume here.
            for _ in range(5):
                client.send("session.restore", {})
                client.send("session.save", {})

            stop.set()
            for t in threads:
                t.join(timeout=10)

            self.assertEqual(errors, [], f"reader clients failed: {errors[:3]}")

            # Daemon must still be alive and coherent.
            pong = client.send("ping", {})
            self.assertTrue(pong.get("ok"), pong)
            ws = client.send("workspace.list", {})
            self.assertTrue(ws.get("ok"), ws)
        finally:
            _shutdown_isolated(daemon, home)

    def test_restore_twice_does_not_duplicate(self):
        """Issue #8 regression: restoring twice must not append workspaces."""
        client, daemon, home = _isolated_client()
        try:
            for i in range(3):
                client.send("workspace.create", {"title": f"dup-{i}"})
            client.send("session.save", {})

            first = client.send("session.restore", {}).get("ok")
            self.assertTrue(first)
            n1 = len(client.send("workspace.list", {})["result"]["workspaces"])

            second = client.send("session.restore", {}).get("ok")
            self.assertTrue(second)
            n2 = len(client.send("workspace.list", {})["result"]["workspaces"])

            self.assertEqual(
                n1, n2,
                f"restore duplicated workspaces: {n1} -> {n2} (issue #8)",
            )
        finally:
            _shutdown_isolated(daemon, home)


# ====================================================================

class TestIntegrationSuiteInCI(unittest.TestCase):
    """The 313-test Python suite is the only full gate — it must run in CI.

    ci.yml runs `node scripts/test.mjs --unit` only, so the suite never runs
    on any PR. This pins the fix the same way
    test_ci_builds_the_flatpak_manifest pins the flatpak job.
    """

    def test_ci_runs_the_integration_suite(self):
        """An `integration` job must build core+CLI and run the suite."""
        root = Path(__file__).parent.parent
        ci = (root / ".github" / "workflows" / "ci.yml").read_text()
        self.assertIn(
            "tests/test_integration.py", ci,
            "ci.yml never runs the Python integration suite — the only "
            "full gate runs solely via `make test`, locally")
        self.assertIn(
            "integration:", ci,
            "ci.yml should have a dedicated integration job by name")


# ====================================================================

class TestPackagingEntryPoints(unittest.TestCase):
    """package.json must not advertise commands that don't exist.

    Both `package:appimage` and `package:deb` pointed at non-existent
    `scripts/*.mjs` files, while the real logic lives in `packaging/*.sh`
    (reached through thin `scripts/*.sh` shims). Running them failed with
    "Cannot find module" — silent drift between package.json and the repo.
    """

    def test_script_file_targets_exist(self):
        root = Path(__file__).parent.parent
        pkg = json.loads((root / "package.json").read_text())
        missing = []
        for name, cmd in pkg.get("scripts", {}).items():
            for token in cmd.split():
                if token.startswith(("scripts/", "packaging/")):
                    if not (root / token).exists():
                        missing.append(f"{name} -> {token}")
        self.assertEqual(
            missing, [],
            f"package.json advertises non-existent script targets: {missing}")

    def test_no_stale_github_repo_url(self):
        """The repo lives under Dream-Pixels-Forge, not the old `lmux` org.

        The old org URL sat in the AppImage metainfo (where appstreamcli
        validation aborted `make appimage`) and in seven other tracked files —
        including the `git clone` line in CONTRIBUTING.md and the private
        vulnerability-reporting link in SECURITY.md, both of which are dead.
        Fix the build; this pins it.
        """
        root = Path(__file__).parent.parent
        # Assembled at runtime so this test file does not itself contain the
        # literals -- otherwise `git grep` matches its own source and the test
        # can never pass.
        #
        # Both namespaces: the GitHub org in web URLs and the OCI registry in
        # container-image references. Both should be `Dream-Pixels-Forge`
        # (GHCR lowercases it), never the legacy `lmux` namespace.
        needles = ("github.com/" + "lmux" + "/lmux",
                   "ghcr.io/" + "lmux" + "/lmux")
        found = []
        for needle in needles:
            found.append(subprocess.run(
                ["git", "grep", "-n", needle],
                cwd=root, capture_output=True, text=True).stdout.strip())
        stale = "\n".join(f for f in found if f)
        self.assertEqual(
            stale, "",
            "tracked files still reference the old `lmux` namespace:\n"
            + stale)

    def test_flatpak_metainfo_validates(self):
        """The flatpak manifest ships its own AppStream metainfo — keep it valid.

        Nothing else exercises this file: `flatpak-builder` is not part of the
        test environment, so the component shipped with no <launchable>
        element and `appstreamcli validate` rejected it with
        `E: desktop-app-launchable-missing`. The AppImage copy (inlined in
        packaging/build-appimage.sh) did have one; this copy did not.
        """
        if shutil.which("appstreamcli") is None:
            self.skipTest("appstreamcli unavailable; cannot validate metainfo")
        manifest = (Path(__file__).parent.parent
                    / "packaging" / "io.github.lmux.lmux.yml")
        lines = manifest.read_text().splitlines()
        start = next((i for i, l in enumerate(lines)
                      if "io.github.lmux.lmux.metainfo.xml" in l), None)
        self.assertIsNotNone(start, "manifest should write a metainfo file")
        body = []
        for line in lines[start + 1:]:
            if line.strip() == "EOF":
                break
            body.append(line.strip())
        tmp = tempfile.mkdtemp(prefix="lmux-metainfo-")
        self.addCleanup(shutil.rmtree, tmp, ignore_errors=True)
        # The filename must match the component id, otherwise appstreamcli
        # reports a cid mismatch and skips the checks we care about.
        xml = Path(tmp) / "io.github.lmux.lmux.metainfo.xml"
        xml.write_text("\n".join(body) + "\n")
        res = subprocess.run(
            ["appstreamcli", "validate", "--no-net", str(xml)],
            capture_output=True, text=True, timeout=60)
        errors = [l for l in res.stdout.splitlines() if l.startswith("E:")]
        self.assertEqual(
            errors, [],
            "flatpak AppStream metainfo fails validation:\n"
            + "\n".join(errors))
    def test_flatpak_manifest_compiles_every_core_source(self):
        """The flatpak manifest lists each core .c file by hand. When
        src/core/registry.c was added, the manifest wasn't updated and the
        flatpak CI job failed to link (undefined lmux_registry_all)."""
        root = Path(__file__).parent.parent
        manifest = (root / "packaging" / "io.github.lmux.lmux.yml").read_text()
        missing = []
        for src in sorted((root / "src" / "core").glob("*.c")):
            obj = src.stem + ".o"
            if f"src/core/{src.name}" not in manifest:
                missing.append(f"{src.name} (not compiled)")
            elif not re.search(rf"^\s*- ar rcs .*\b{re.escape(obj)}\b",
                               manifest, re.MULTILINE):
                missing.append(f"{obj} (not archived)")
        self.assertEqual(missing, [],
                         f"flatpak manifest is missing core sources: {missing}")

    def test_make_flatpak_target_references_existing_manifest(self):
        """`make flatpak` must point at a manifest that exists.

        The target runs `flatpak-builder … packaging/io.lmux.lmux.yml`, but the
        real file is `packaging/io.github.lmux.lmux.yml` — so the target has
        never been able to build anything. Same class as the package.json
        entry points above: a documented path that silently rotted because
        nothing exercised it.
        """
        root = Path(__file__).parent.parent
        makefile = (root / "Makefile").read_text()
        # Isolate the flatpak target's recipe lines.
        m = re.search(r"^flatpak:.*?\n((?:\t.*\n|\n)*)", makefile, re.MULTILINE)
        self.assertIsNotNone(m, "Makefile should have a `flatpak` target")
        refs = re.findall(r"packaging/[\w.\-]+\.yml", m.group(0))
        self.assertTrue(refs, "flatpak target should name a manifest file")
        missing = [r for r in refs if not (root / r).exists()]
        self.assertEqual(
            missing, [],
            f"`make flatpak` references nonexistent manifest(s): {missing}")

    def test_flatpak_wrapper_runtime_matches_manifest(self):
        """The wrapper must install the runtime the manifest actually builds.

        PR #32 moved `runtime-version` from 46 to 50 (GNOME 46 went EOL
        2025-04-17), but flatpak-wrapper.sh still pre-installed `//46` — a
        stale duplicate of the manifest's version string. Two pins: any
        hardcoded `//NN` must match the manifest, and the wrapper must derive
        the version from the manifest so the next runtime bump cannot leave
        it behind.
        """
        root = Path(__file__).parent.parent
        manifest = (root / "packaging" / "io.github.lmux.lmux.yml").read_text()
        wrapper = (root / "packaging" / "flatpak-wrapper.sh").read_text()
        mv = re.search(r"^runtime-version:\s*['\"]?(\d+)", manifest, re.MULTILINE)
        self.assertIsNotNone(mv, "manifest should declare runtime-version")
        hardcoded = re.search(r"//(\d+)", wrapper)
        if hardcoded is not None:
            self.assertEqual(
                hardcoded.group(1), mv.group(1),
                "flatpak-wrapper.sh hardcodes a different GNOME runtime than "
                f"the manifest builds against (wrapper: //{hardcoded.group(1)}, "
                f"manifest: {mv.group(1)})")
        self.assertIn(
            "runtime-version", wrapper,
            "flatpak-wrapper.sh must derive the runtime version from the "
            "manifest instead of hardcoding it")

    def test_ci_builds_the_flatpak_manifest(self):
        """CI must actually run flatpak-builder against the manifest.

        All three defects fixed in #31 (dead --build-arg, pip without network,
        wrong wheel tags) survived because nothing ever built this file — the
        metainfo test above says as much. This pins the root-cause fix: a CI
        job that builds it on every PR and push to master.
        """
        root = Path(__file__).parent.parent
        ci = (root / ".github" / "workflows" / "ci.yml").read_text()
        self.assertIn(
            "flatpak-builder", ci,
            "ci.yml never invokes flatpak-builder — the flatpak path is "
            "untested by CI (root cause of #31)")
        self.assertIn(
            "packaging/io.github.lmux.lmux.yml", ci,
            "ci.yml should build the real flatpak manifest by name")

    def test_entry_point_naming_matches_documented_architecture(self):
        """`lmux` is the CLI and `lmux-gui` is the GUI — in every packager.

        README.md, CONTRIBUTING.md, gui/main.py's docstring and the compiled
        binary's own usage text ("Usage: lmux <command> [args...]") all agree
        on that split. The packagers did not: the deb shipped a GUI wrapper as
        `lmux` and hid the real binary behind `lmux-cli`, while the AppImage
        called the CLI `lmux-core`. So a fresh install answered `lmux` with the
        GUI, and the binary was reachable only under a different name than the
        one it prints in its own usage text.
        """
        root = Path(__file__).parent.parent
        blob = "\n".join((root / "packaging" / n).read_text()
                         for n in ("build-deb.sh", "build-appimage.sh"))
        # deb
        self.assertIn('"$BUILD_DIR/usr/bin/lmux"', blob,
                      "deb should ship the CLI as /usr/bin/lmux")
        self.assertIn('"$BUILD_DIR/usr/bin/lmux-gui"', blob,
                      "deb should ship the GUI as /usr/bin/lmux-gui")
        # AppImage
        self.assertIn('"$APPDIR/usr/bin/lmux"', blob,
                      "AppImage should ship the CLI as usr/bin/lmux")
        self.assertIn('"$APPDIR/usr/bin/lmux-gui"', blob,
                      "AppImage should ship the GUI as usr/bin/lmux-gui")
        # The retired install paths must not creep back in. Checked as paths,
        # not bare tokens, so a comment explaining the rename stays allowed.
        for retired in ("usr/bin/lmux-cli", "usr/bin/lmux-core"):
            self.assertNotIn(retired, blob,
                             f"{retired} is a retired install path")



class TestGuiLocaleDirReadOnly(unittest.TestCase):
    """gui/localization.py must survive a read-only install.

    create_default_locales() runs at import time and rewrote its own
    locale files unconditionally. Inside an AppImage the gui tree is
    mounted read-only squashfs, so `open(..., "w")` raised OSError and the
    GUI died before it ever started.
    """

    def test_create_default_locales_tolerates_readonly_locale_dir(self):
        sys.path.insert(0, str(Path(__file__).parent.parent / "gui"))
        import localization  # noqa: E402

        ro_parent = tempfile.mkdtemp(prefix="lmux-ro-locale-")
        self.addCleanup(shutil.rmtree, ro_parent, ignore_errors=True)
        os.chmod(ro_parent, 0o500)
        self.addCleanup(os.chmod, ro_parent, 0o700)

        original = localization.LOCALE_DIR
        localization.LOCALE_DIR = Path(ro_parent) / "locales"
        self.addCleanup(setattr, localization, "LOCALE_DIR", original)

        try:
            localization.create_default_locales()
        except OSError as e:
            self.fail(
                "create_default_locales must tolerate a read-only locale "
                f"dir (AppImage); got {type(e).__name__}: {e}")

    def test_readonly_import_still_provides_translations(self):
        """Shipped locale files must still be usable when we cannot write."""
        sys.path.insert(0, str(Path(__file__).parent.parent / "gui"))
        import localization  # noqa: E402

        loc = localization.get_localization()
        self.assertTrue(loc.get("menu.file"))



# ====================================================================
# Harness defects #37/#38 — teardown must not leak, startup must not kill
# ====================================================================

def _reap_strace_daemon(proc, sock):
    """Kill an strace wrapper AND the daemon running under it (#37).

    `proc` is the strace Popen handle; the real daemon is strace's child,
    so killing strace alone orphans it. After reaping strace, kill any
    process still serving `sock` (matched by its exact argv socket path),
    TERM then KILL, and unlink the socket file.
    """
    try:
        proc.kill()
    except OSError:
        pass
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        try:
            proc.kill()
        except OSError:
            pass
        proc.wait()
    except OSError:
        pass
    try:
        out = subprocess.run(
            ["pgrep", "-f", f"lmux.*--socket {sock}"],
            capture_output=True, text=True, timeout=10,
        )
        pids = [int(p) for p in out.stdout.split() if p.strip().isdigit()]
    except Exception:  # noqa: BLE001 - pgrep missing or no match
        pids = []
    for pid in pids:
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass
    deadline = time.time() + 10
    while time.time() < deadline and pids:
        time.sleep(0.2)
        pids = [p for p in pids if _pid_alive(p)]
    for pid in pids:
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass
    try:
        Path(sock).unlink(missing_ok=True)
    except OSError:
        pass


def _pid_alive(pid):
    """True iff pid exists and is not a zombie."""
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    try:
        with open(f"/proc/{pid}/stat") as f:
            state = f.read().rsplit(")", 1)[-1].split()[0]
        return state != "Z"
    except OSError:
        return False


def _socket_is_live(path):
    """True iff something answers on the AF_UNIX socket at path."""
    s = socket.socket(socket.AF_UNIX)
    try:
        s.settimeout(2)
        s.connect(str(path))
        return True
    except OSError:
        return False
    finally:
        s.close()


def _cleanup_stale_integration_sockets():
    """Unlink only DEAD /tmp/lmux-integration-*.sock files (#38).

    A second runner must never delete a live runner's active socket: probe
    first, unlink only on refusal/timeout.
    """
    for f in Path("/tmp").glob("lmux-integration-*.sock"):
        try:
            if _socket_is_live(f):
                continue
            f.unlink()
        except OSError:
            pass


class TestHarnessSocketCleanup(unittest.TestCase):
    """#38: startup cleanup must not unlink a live runner's socket."""

    def test_startup_cleanup_preserves_a_live_socket(self):
        """T1: a live listener on a matching path survives the cleanup."""
        sock_path = Path(f"/tmp/lmux-integration-harnessprobe-{os.getpid()}.sock")
        sock_path.unlink(missing_ok=True)
        listener = socket.socket(socket.AF_UNIX)
        listener.bind(str(sock_path))
        listener.listen(1)
        try:
            _cleanup_stale_integration_sockets()
            self.assertTrue(sock_path.exists(),
                            "cleanup deleted a LIVE socket — #38 regressed")
            self.assertTrue(_socket_is_live(sock_path),
                            "live socket stopped answering after cleanup")
        finally:
            listener.close()
            sock_path.unlink(missing_ok=True)

    def test_startup_cleanup_removes_a_dead_socket(self):
        """Guard: a stale (no listener) socket file is still reaped."""
        sock_path = Path(f"/tmp/lmux-integration-harnessdead-{os.getpid()}.sock")
        listener = socket.socket(socket.AF_UNIX)
        listener.bind(str(sock_path))
        listener.close()  # bound then closed: file remains, nobody listens
        self.assertTrue(sock_path.exists())
        try:
            _cleanup_stale_integration_sockets()
            self.assertFalse(sock_path.exists(),
                             "dead socket file was not reaped")
        finally:
            sock_path.unlink(missing_ok=True)

    def test_socket_liveness_probe(self):
        """Guard: the probe reports live vs dead correctly."""
        live_path = Path(f"/tmp/lmux-integration-harnesslive-{os.getpid()}.sock")
        dead_path = Path(f"/tmp/lmux-integration-harnessgone-{os.getpid()}.sock")
        live_path.unlink(missing_ok=True)
        dead_path.unlink(missing_ok=True)
        listener = socket.socket(socket.AF_UNIX)
        listener.bind(str(live_path))
        listener.listen(1)
        try:
            self.assertTrue(_socket_is_live(live_path))
            self.assertFalse(_socket_is_live(dead_path))
        finally:
            listener.close()
            live_path.unlink(missing_ok=True)


# ====================================================================
# Log rotation
# ====================================================================

class TestLogRotation(unittest.TestCase):
    """Log rotation: verify rotated files are created and max_files is enforced."""

    def test_log_rotation_creates_rotated_files(self):
        """Configure log_max_size_mb=1, write enough logs to trigger rotation.
        
        Verifies:
        - Rotated files are created (.1, .2, etc.)
        - Old log data is preserved in rotated files
        - Max files limit is enforced (oldest deleted when limit reached)
        """
        # Create an isolated home directory for this test
        home = tempfile.mkdtemp(prefix="lmux-logrot-home-")
        home_path = Path(home)
        try:
            data = home_path / ".local" / "share"
            (data / "lmux").mkdir(parents=True, exist_ok=True)
            config_dir = home_path / ".config"
            config_dir.mkdir(parents=True, exist_ok=True)
            
            # Write config with small log size to trigger rotation quickly
            log_file = str(home_path / "logs" / "lmux.log")
            (home_path / "logs").mkdir(parents=True, exist_ok=True)
            config = {
                "log_level": 0,  # DEBUG - generates more logs
                "log_file": log_file,
                "log_max_size_mb": 1,  # 1 MB - small for testing
                "log_max_files": 3,    # Keep only 3 total files (main + 2 rotated)
                "log_json": False,
            }
            config_path = config_dir / "lmux" / "config.json"
            config_path.parent.mkdir(parents=True, exist_ok=True)
            config_path.write_text(json.dumps(config, indent=2))
            
            # Start daemon with this config
            env = dict(os.environ)
            env["HOME"] = str(home_path)
            env["XDG_DATA_HOME"] = str(data)
            env["XDG_CONFIG_HOME"] = str(config_dir)
            sock = f"/tmp/lmux-logrot-{os.getpid()}.sock"
            Path(sock).unlink(missing_ok=True)
            daemon = LmuxDaemon(sock, env=env)
            client = daemon.start(timeout=60)
            
            try:
                # Generate some initial log entries
                for i in range(5):
                    ws = client.workspace_create(f"ws-{i}")
                    ws_id = ws["id"]
                    client.surface_create(ws_id, f"surf-{i}")
                    client.surface_send_text(f"echo 'test {i}'\n")
                    client.workspace_close(ws_id)
                    time.sleep(0.05)
                
                # Wait for logs to be written
                time.sleep(1)
                
                # Trigger first rotation by padding log file to exceed 1 MB
                log_path = Path(log_file)
                if log_path.exists():
                    current_size = log_path.stat().st_size
                    target_size = 1024 * 1024 + 1000  # 1 MB + 1 KB
                    if current_size < target_size:
                        padding = b"x" * (target_size - current_size)
                        with open(log_path, "ab") as f:
                            f.write(padding)
                
                # Trigger rotation check with a ping
                client.ping()
                time.sleep(0.5)
                
                # Check that rotated log file (.1) was created
                log_dir = home_path / "logs"
                log_files = sorted(log_dir.glob("lmux.log*"))
                
                # Should have main log file + 1 rotated file
                self.assertGreaterEqual(len(log_files), 2,
                    f"Expected at least 2 log files (main + rotated), got {len(log_files)}: {log_files}")
                
                # Verify rotated file exists and has content
                rotated_files = [f for f in log_files if f.name != "lmux.log"]
                self.assertGreaterEqual(len(rotated_files), 1,
                    f"Expected at least 1 rotated log file, got {rotated_files}")
                
                for rot_file in rotated_files:
                    content = rot_file.read_text()
                    self.assertTrue(len(content) > 0,
                        f"Rotated file {rot_file} should not be empty")
                
                # Trigger more rotations to test max_files limit
                # With log_max_files=3, we should have at most 3 files total (main + 2 rotated)
                for rotation in range(4):
                    if log_path.exists():
                        current_size = log_path.stat().st_size
                        target_size = 1024 * 1024 + 1000
                        if current_size < target_size:
                            padding = b"x" * (target_size - current_size)
                            with open(log_path, "ab") as f:
                                f.write(padding)
                    client.ping()
                    time.sleep(0.2)
                
                # Check final file count - should not exceed log_max_files (3)
                log_files = sorted(log_dir.glob("lmux.log*"))
                self.assertLessEqual(len(log_files), 3,
                    f"Expected at most 3 log files (max_files=3), got {len(log_files)}: {log_files}")
                
                # Verify rotated files have correct naming (.1, .2)
                rotated_files = [f for f in log_files if f.name != "lmux.log"]
                rotated_names = sorted([f.name for f in rotated_files])
                # Should have .1 and .2 (2 rotated files for max_files=3)
                self.assertIn("lmux.log.1", rotated_names,
                    f"Expected lmux.log.1 in rotated files: {rotated_names}")
                self.assertIn("lmux.log.2", rotated_names,
                    f"Expected lmux.log.2 in rotated files: {rotated_names}")
                
                # Verify old log data is preserved in rotated files
                for rot_file in rotated_files:
                    content = rot_file.read_text()
                    self.assertTrue(len(content) > 100000,  # Should have ~1MB of padding
                        f"Rotated file {rot_file} should contain preserved data")
                
            finally:
                daemon.stop()
        finally:
            # Clean up
            shutil.rmtree(home, ignore_errors=True)


class TestHarnessPtydTeardown(unittest.TestCase):
    """#37: the ptyd-pattern helper daemon must die with its test."""

    def test_strace_pattern_daemon_is_reaped(self):
        """T2: the traced daemon must not survive as a pid after teardown.

        Mirrors test_restore_forks_no_pty exactly: daemon launched under
        strace, teardown kills strace. Without the fix the traced daemon
        survives as a live process (issue #37: 14 orphans) even though its
        socket file is gone — so assert on the PID via pgrep, not on the
        socket. _reap_strace_daemon must leave no matching pid alive.

        Hardening (ISS-0028): the bind deadline is 60s (tracer overhead on
        loaded CI runners) with one relaunch retry before failing; skipped
        when the strace binary is absent.
        """
        if not shutil.which("strace"):
            self.skipTest("strace unavailable; cannot trace daemon startup")
        sock = f"/tmp/lmux-ptyd-harness-{os.getpid()}.sock"
        Path(sock).unlink(missing_ok=True)
        repo_root = Path(__file__).parent.parent

        def _launch_under_strace():
            return subprocess.Popen(
                ["strace", "-f", "-c", "-e", "trace=clone,clone3,fork,vfork",
                 "-o", "/dev/null",
                 str(repo_root / "build" / "lmux"), "--socket", sock, "daemon"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )

        proc = _launch_under_strace()
        try:
            client = None
            for attempt in (1, 2):
                deadline = time.time() + 60
                while time.time() < deadline and client is None:
                    time.sleep(0.25)
                    # LmuxClient() connects lazily, so constructing it proves
                    # nothing: probe with a real ping until the daemon binds.
                    try:
                        probe = LmuxClient(sock, timeout=5.0)
                        if probe.send("ping", {}).get("ok"):
                            client = probe
                    except Exception:  # noqa: BLE001 - not up yet
                        client = None
                if client is not None:
                    break
                if attempt == 1:
                    print(f"\n[attempt 1/2] daemon under strace did not bind "
                          f"{sock} within 60s; reaping and relaunching once",
                          flush=True)
                    _reap_strace_daemon(proc, sock)
                    proc = _launch_under_strace()
            self.assertIsNotNone(client,
                                 "daemon did not come up after 2 attempts (60s each)")
            self.assertTrue(LmuxClient(sock, timeout=5.0).send("ping", {}).get("ok"))
        finally:
            _reap_strace_daemon(proc, sock)
        time.sleep(1)
        out = subprocess.run(
            ["pgrep", "-f", f"lmux.*--socket {sock}"],
            capture_output=True, text=True, timeout=10,
        )
        survivors = [p for p in out.stdout.split()
                     if p.strip().isdigit() and _pid_alive(int(p))]
        self.assertEqual(survivors, [],
                         f"daemon survived its teardown as pid(s) {survivors} — #37 regressed")


# ====================================================================
# Release version parity — every version site must agree (no daemon).
# ====================================================================
class TestVersionParity(unittest.TestCase):
    """All six version sites must report the same release version.

    package.json is canonical for packaging; the C header, the GUI
    companion/updater, the web /api/ping literal and the flatpak
    metainfo release each duplicated it by hand, and past bumps left
    them disagreeing (1.1.2 vs 1.0.0). Pure file reads — no daemon,
    no Gtk import (companion.py hard-requires Gtk at import).
    """

    def test_all_version_sites_agree(self):
        root = Path(__file__).parent.parent
        sites = {}

        pkg = json.loads((root / "package.json").read_text())
        sites["package.json"] = pkg["version"]

        m = re.search(r'#define\s+LMUX_VERSION\s+"([^"]+)"',
                      (root / "include" / "lmux.h").read_text())
        self.assertIsNotNone(m, "include/lmux.h should define LMUX_VERSION")
        sites["include/lmux.h"] = m.group(1)

        m = re.search(r'^LMUX_VERSION\s*=\s*"([^"]+)"',
                      (root / "gui" / "companion.py").read_text(), re.MULTILINE)
        self.assertIsNotNone(m, "gui/companion.py should set LMUX_VERSION")
        sites["gui/companion.py"] = m.group(1)

        m = re.search(r'^CURRENT_VERSION[^"]*"([^"]+)"',
                      (root / "gui" / "updater.py").read_text(), re.MULTILINE)
        self.assertIsNotNone(m, "gui/updater.py should set CURRENT_VERSION")
        sites["gui/updater.py"] = m.group(1)

        m = re.search(r'"/api/ping".*?"version":\s*"([^"]+)"',
                      (root / "web" / "server.py").read_text(), re.DOTALL)
        self.assertIsNotNone(m, "web/server.py /api/ping should carry a version")
        sites["web/server.py /api/ping"] = m.group(1)

        m = re.search(r'<release\s+version="([^"]+)"',
                      (root / "packaging" / "io.github.lmux.lmux.yml").read_text())
        self.assertIsNotNone(m, "flatpak manifest should declare a release version")
        sites["flatpak metainfo"] = m.group(1)

        distinct = set(sites.values())
        self.assertEqual(
            len(distinct), 1,
            "version sites disagree:\n" + "\n".join(
                f"  {name}: {ver}" for name, ver in sites.items()))


# ====================================================================
# Wait-for barriers (ISS-0036)
# ====================================================================

class TestWaitForBarriers(unittest.TestCase):
    """wait-for [-U] <channel>: blocking synchronization primitive.

    - wait-for <channel>: blocks caller until another client does wait-for -U <channel>
    - wait-for -U <channel>: wake all waiters on channel, increment wake_count
    - Control notifications: %wait-for <channel> <waiters>, %wait-for-wake <channel> <woken>
    """

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_wait_for_nonblocking_check(self):
        """Non-control mode: wait-for returns current state without blocking."""
        resp = self.c.send("wait-for", {"name": "test-channel"})
        self.assertTrue(resp.get("ok"))
        result = resp.get("result", {})
        self.assertEqual(result.get("name"), "test-channel")
        self.assertIn("signaled", result)
        self.assertFalse(result.get("signaled"))
        self.assertIn("wake_count", result)
        self.assertEqual(result.get("wake_count"), 0)

    def test_wait_for_signal_legacy(self):
        """Legacy action=signal sets signaled flag (non-blocking)."""
        resp = self.c.send("wait-for", {"name": "wake-test"})
        self.assertTrue(resp.get("ok"))
        self.assertFalse(resp.get("result", {}).get("signaled"))

        # Signal the channel
        resp = self.c.send("wait-for", {"name": "wake-test", "action": "signal"})
        self.assertTrue(resp.get("ok"))
        self.assertTrue(resp.get("result", {}).get("signaled"))

        # Check state is now signaled
        resp = self.c.send("wait-for", {"name": "wake-test"})
        self.assertTrue(resp.get("ok"))
        self.assertTrue(resp.get("result", {}).get("signaled"))

    def test_wait_for_reset_clears_signal(self):
        """wait-for with action=reset should clear the signal."""
        # Signal first
        self.c.send("wait-for", {"name": "reset-test", "action": "signal"})
        resp = self.c.send("wait-for", {"name": "reset-test"})
        self.assertTrue(resp.get("result", {}).get("signaled"))

        # Reset
        resp = self.c.send("wait-for", {"name": "reset-test", "action": "reset"})
        self.assertTrue(resp.get("ok"))
        self.assertFalse(resp.get("result", {}).get("signaled"))

    def test_wait_for_missing_name_returns_error(self):
        """wait-for without name should return invalid_params error."""
        resp = self.c.send("wait-for", {})
        self.assertFalse(resp.get("ok"))
        self.assertEqual(resp.get("error", {}).get("code"), "invalid_params")

    def test_wait_for_wake_flag_increments_wake_count(self):
        """wait-for with wake=true should increment wake_count and return woken count."""
        # First wake - no waiters
        resp = self.c.send("wait-for", {"name": "wake-count-test", "wake": True})
        self.assertTrue(resp.get("ok"))
        result = resp.get("result", {})
        self.assertEqual(result.get("woken"), 0)
        self.assertEqual(result.get("wake_count"), 1)

        # Second wake
        resp = self.c.send("wait-for", {"name": "wake-count-test", "wake": True})
        self.assertTrue(resp.get("ok"))
        result = resp.get("result", {})
        self.assertEqual(result.get("woken"), 0)
        self.assertEqual(result.get("wake_count"), 2)

    def test_wait_for_wake_flag_returns_wake_count_in_check(self):
        """After wake, non-blocking check should show wake_count."""
        self.c.send("wait-for", {"name": "check-wake-count", "wake": True})
        self.c.send("wait-for", {"name": "check-wake-count", "wake": True})
        resp = self.c.send("wait-for", {"name": "check-wake-count"})
        self.assertTrue(resp.get("ok"))
        self.assertEqual(resp.get("result", {}).get("wake_count"), 2)


# ====================================================================
# Command-error hook (ISS-0036)
# ====================================================================

class TestCommandErrorHook(unittest.TestCase):
    """command-error hook fires when a command dispatch fails.

    - Hook receives: error_code, error_message, failing_command, pane_id
    - Control notification: %command-error <pane-id> <code> <message>
    """

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def test_unknown_command_triggers_error(self):
        """Unknown command should return error response."""
        resp = self.c.send("this.command.does.not.exist")
        self.assertFalse(resp.get("ok"))
        error = resp.get("error", {})
        self.assertIn("code", error)
        self.assertIn("message", error)

    def test_invalid_params_triggers_error(self):
        """Command with invalid params should return error."""
        # wait-for without name
        resp = self.c.send("wait-for", {})
        self.assertFalse(resp.get("ok"))
        error = resp.get("error", {})
        self.assertEqual(error.get("code"), "invalid_params")

    def test_invalid_json_triggers_error(self):
        """Malformed JSON should be handled gracefully."""
        # This is tested at the protocol level in other tests
        pass



# ====================================================================
# Daemon-owned terminals: the GUI attaches to daemon panes (fd passing),
# children get LMUX_* env, CLI targets its own pane, events fan out.
# ====================================================================

_REPO_ROOT = Path(__file__).resolve().parent.parent
_LMUX_BIN = _REPO_ROOT / "build" / "lmux"


def _pane_attach(sock_path, pane_id, ws_id=None):
    """Send pane.attach and return (response, fd-or-None)."""
    args = {"pane_id": str(pane_id)}
    if ws_id is not None:
        args["workspace_id"] = str(ws_id)
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(10)
    s.connect(sock_path)
    try:
        s.sendall((json.dumps({"cmd": "pane.attach", "args": args}) + "\n").encode())
        data, fds, _flags, _addr = socket.recv_fds(s, 65536, 1)
        chunks = [data]
        while True:
            try:
                more = s.recv(65536)
            except socket.timeout:
                break
            if not more:
                break
            chunks.append(more)
    finally:
        s.close()
    resp = json.loads(b"".join(chunks).decode().strip())
    return resp, (fds[0] if fds else None)


def _read_fd_until(fd, needle, timeout=5.0):
    """Read from fd until needle (bytes) appears; return everything read."""
    import select
    buf = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
            if needle in buf:
                return buf
    return buf


def _screen_until(c, args, needle, timeout=5.0):
    text = ""
    deadline = time.time() + timeout
    while time.time() < deadline:
        resp = c.send("read-screen", args)
        text = resp.get("result", {}).get("text", "") if resp.get("ok") else ""
        if needle in text:
            return text
        time.sleep(0.1)
    return text


class _EventTap:
    """Background events subscriber collecting decoded event dicts."""

    def __init__(self, sock_path):
        self.events = []
        self._lock = threading.Lock()
        self._sock = socket.socket(socket.AF_UNIX)
        self._sock.settimeout(0.2)
        self._sock.connect(sock_path)
        self._sock.sendall(b'{"cmd":"events","args":{}}\n')
        self._stop = threading.Event()
        self._ready = threading.Event()
        self._t = threading.Thread(target=self._run, daemon=True)
        self._t.start()
        self._ready.wait(5)

    def _run(self):
        buf = b""
        while not self._stop.is_set():
            try:
                data = self._sock.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                break
            buf += data
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                try:
                    evt = json.loads(line)
                except ValueError:
                    continue
                if evt.get("type") == "ack":
                    self._ready.set()
                with self._lock:
                    self.events.append(evt)

    def wait_for(self, name, pred=lambda d: True, timeout=5.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self._lock:
                for e in self.events:
                    if e.get("name") == name and pred(e.get("data") or {}):
                        return e.get("data") or {}
            time.sleep(0.05)
        return None

    def close(self):
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass


class TestGuiDaemonClientBackToBack(unittest.TestCase):
    """gui/daemon_client.DaemonClient vs the one-request-per-connection server.

    The daemon answers one request per connection and then closes it. The
    client used to keep the socket for the next request, so a quick second
    call could be written into a closed connection and come back as
    "empty response" — which made the GUI fall back to local shells at
    random (flaky tests/test_gui_daemon_terminals.py).
    """

    # Runs on a private daemon: ~250 rapid requests on the shared one used
    # up its 1000 req/60s per-UID budget on fast CI runners, so unrelated
    # tests later in the suite failed with rate_limited.
    @classmethod
    def setUpClass(cls):
        cls.client, cls.daemon, cls.home = _isolated_client()
        sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "gui"))
        from daemon_client import DaemonClient
        cls.dc = DaemonClient(cls.client.socket_path)

    @classmethod
    def tearDownClass(cls):
        _shutdown_isolated(cls.daemon, cls.home)

    def test_back_to_back_requests_all_succeed(self):
        failures = []
        for i in range(200):
            cmd = "surface.list" if i % 2 else "pane.list"
            resp = self.dc.send(cmd, {})
            if not resp.get("ok"):
                failures.append((i, cmd, resp.get("error")))
        self.assertEqual(failures, [])

    def test_large_response_is_read_completely(self):
        ws = self.client.workspace_create(_unique("big-resp"))
        for _ in range(30):
            self.client.assert_ok("surface.create", {"workspace_id": str(ws["id"])})
        for _ in range(20):
            resp = self.dc.send("pane.list", {})
            self.assertTrue(resp.get("ok"), resp.get("error"))


class TestDaemonOwnedTerminals(unittest.TestCase):
    """The daemon is the single owner of pane ptys."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls.sock = _daemon.socket_path

    def _ws(self):
        ws = self.c.workspace_create(_unique("own-ws"))
        return int(ws["id"])

    def _split(self, ws_id, direction="v", **extra):
        # /bin/sh, not $SHELL: an empty test HOME makes zsh run its
        # new-user wizard, which swallows the first keystroke.
        extra.setdefault("command", "/bin/sh")
        args = {"workspace_id": str(ws_id), "direction": direction}
        args.update({k: str(v) for k, v in extra.items()})
        return self.c.assert_ok("surface.split", args)

    def _first_pane(self, ws_id):
        panes = self.c.assert_ok("pane.list", {"workspace_id": str(ws_id)})["panes"]
        return panes[0]

    def test_split_result_reports_surface_and_workspace(self):
        ws = self._ws()
        res = self._split(ws)
        self.assertEqual(int(res["workspace_id"]), ws)
        sid = self._first_pane(ws)["surface_id"]
        self.assertEqual(int(res["surface_id"]), sid)

    def test_surface_create_reports_initial_pane(self):
        ws = self._ws()
        res = self.c.assert_ok("surface.create", {"workspace_id": str(ws)})
        self.assertIn("pane_id", res)
        panes = self.c.assert_ok("pane.list", {"workspace_id": str(ws)})["panes"]
        match = [p for p in panes if p["id"] == int(res["pane_id"])]
        self.assertEqual(len(match), 1)
        self.assertEqual(match[0]["surface_id"], int(res["id"]))

    def test_pane_child_gets_lmux_env(self):
        ws = self._ws()
        out = Path(tempfile.mkdtemp(prefix="lmux-env-")) / "env.txt"
        res = self._split(ws, command=f"env > {out}; sleep 30")
        deadline = time.time() + 5
        while time.time() < deadline and not (out.exists() and out.stat().st_size):
            time.sleep(0.05)
        env = dict(l.split("=", 1) for l in out.read_text().splitlines() if "=" in l)
        self.assertEqual(env.get("LMUX_PANE_ID"), str(res["id"]))
        self.assertEqual(env.get("LMUX_SURFACE_ID"), str(res["surface_id"]))
        self.assertEqual(env.get("LMUX_WORKSPACE_ID"), str(ws))
        self.assertEqual(env.get("LMUX_SOCKET_PATH"), self.sock)

    def test_attach_returns_pty_fd_shared_with_read_screen(self):
        ws = self._ws()
        pid = self._split(ws)["id"]
        resp, fd = _pane_attach(self.sock, pid)
        self.assertTrue(resp.get("ok"), resp)
        self.assertIsNotNone(fd, "pane.attach must pass an fd via SCM_RIGHTS")
        try:
            self.assertTrue(os.isatty(fd))
            os.write(fd, b"echo ATTACH_$((40+2))\n")
            self.assertIn(b"ATTACH_42", _read_fd_until(fd, b"ATTACH_42"))
            # The daemon still sees the output the view received.
            self.assertIn("ATTACH_42",
                          _screen_until(self.c, {"pane_id": str(pid)}, "ATTACH_42"))
        finally:
            os.close(fd)

    def test_send_text_reaches_attached_view(self):
        ws = self._ws()
        pid = self._split(ws)["id"]
        _resp, fd = _pane_attach(self.sock, pid)
        try:
            self.c.assert_ok("surface.send_text",
                             {"pane_id": str(pid), "text": "echo VIEW_$((6*7))\n"})
            self.assertIn(b"VIEW_42", _read_fd_until(fd, b"VIEW_42"))
        finally:
            os.close(fd)

    def test_attach_replays_earlier_output(self):
        ws = self._ws()
        pid = self._split(ws, command="printf 'PRE_%s\\n' ATTACH_MARK; sleep 30")["id"]
        _screen_until(self.c, {"pane_id": str(pid)}, "PRE_ATTACH_MARK")
        _resp, fd = _pane_attach(self.sock, pid)
        try:
            self.assertIn(b"PRE_ATTACH_MARK", _read_fd_until(fd, b"PRE_ATTACH_MARK"))
        finally:
            os.close(fd)

    def test_attach_view_resize_reaches_child(self):
        import fcntl
        import struct
        import termios
        ws = self._ws()
        pid = self._split(ws)["id"]
        _resp, fd = _pane_attach(self.sock, pid)
        try:
            fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 33, 101, 0, 0))
            time.sleep(0.3)
            os.write(fd, b"stty size\n")
            self.assertIn(b"33 101", _read_fd_until(fd, b"33 101"))
        finally:
            os.close(fd)

    # ── stream attach (Phase 5, THREAT-MODEL.md T13/T16) ─────────────

    def _stream(self, pid):
        """pane.attach in stream mode: (reply, socket carrying the view)."""
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(10)
        s.connect(self.sock)
        s.sendall((json.dumps({"cmd": "pane.attach",
                               "args": {"pane_id": str(pid), "mode": "stream"}})
                   + "\n").encode())
        line = b""
        while not line.endswith(b"\n"):
            ch = s.recv(1)
            if not ch:
                break
            line += ch
        return json.loads(line), s

    @staticmethod
    def _keys(s, data):
        import struct
        s.sendall(b"D" + struct.pack(">I", len(data)) + data)

    @staticmethod
    def _until(s, needle, timeout=5.0):
        buf = b""
        s.settimeout(0.2)
        deadline = time.time() + timeout
        while time.time() < deadline and needle not in buf:
            try:
                chunk = s.recv(65536)
            except socket.timeout:
                continue
            if not chunk:
                break
            buf += chunk
        return buf

    def test_stream_attach_carries_output_and_keys_without_an_fd(self):
        ws = self._ws()
        pid = self._split(ws, command="printf 'PRE_%s\\n' STREAM_MARK; exec sh")["id"]
        _screen_until(self.c, {"pane_id": str(pid)}, "PRE_STREAM_MARK")
        resp, s = self._stream(pid)
        try:
            self.assertTrue(resp.get("ok"), resp)
            self.assertEqual(resp["result"]["transport"], "stream")
            self.assertIn(b"PRE_STREAM_MARK", self._until(s, b"PRE_STREAM_MARK"))
            self._keys(s, b"echo STREAM_$((40+2))\n")
            self.assertIn(b"STREAM_42", self._until(s, b"STREAM_42"))
            self.assertIn("STREAM_42",
                          _screen_until(self.c, {"pane_id": str(pid)}, "STREAM_42"))
        finally:
            s.close()

    def test_stream_attach_resize_reaches_child(self):
        import struct
        ws = self._ws()
        pid = self._split(ws)["id"]
        _resp, s = self._stream(pid)
        try:
            s.sendall(b"R" + struct.pack(">HH", 101, 33))
            time.sleep(0.3)
            self._keys(s, b"stty size\n")
            self.assertIn(b"33 101", self._until(s, b"33 101"))
        finally:
            s.close()

    def test_stream_attach_keys_split_across_reads(self):
        """A frame may arrive in pieces (SSH forwards bytes, not frames)."""
        import struct
        ws = self._ws()
        pid = self._split(ws)["id"]
        _resp, s = self._stream(pid)
        try:
            frame = b"D" + struct.pack(">I", 22) + b"echo SPLIT_$((20+22))\n"
            for i in range(len(frame)):
                s.sendall(frame[i:i + 1])
                time.sleep(0.002)
            self.assertIn(b"SPLIT_42", self._until(s, b"SPLIT_42"))
        finally:
            s.close()

    def test_stream_attach_ends_on_a_bad_frame_and_keeps_the_pane(self):
        import struct
        ws = self._ws()
        pid = self._split(ws)["id"]
        for bad in (b"X\0\0\0\0", b"D" + struct.pack(">I", 70000)):
            _resp, s = self._stream(pid)
            try:
                s.sendall(bad)
                s.settimeout(5)
                while s.recv(65536):
                    pass  # the daemon ends the attach: recv returns b""
            finally:
                s.close()
        panes = self.c.assert_ok("pane.list", {"workspace_id": str(ws)})["panes"]
        self.assertTrue(any(p["id"] == pid for p in panes), "the pane outlives its viewer")

    def test_stream_attach_survives_a_dropped_connection(self):
        """T16: the viewer goes away mid-session (network lost); the pane
        and its process carry on, and a new attach sees what happened."""
        ws = self._ws()
        pid = self._split(ws, command="sh -c 'sleep 1; echo AFTER_DROP_$((6*7)); exec sh'")["id"]
        _resp, s = self._stream(pid)
        s.close()  # gone before the pane prints
        time.sleep(1.5)
        _resp, s = self._stream(pid)
        try:
            self.assertIn(b"AFTER_DROP_42", self._until(s, b"AFTER_DROP_42"))
        finally:
            s.close()

    def test_two_views_both_see_output_and_either_can_type(self):
        """Phase 5: the desktop and a remote GUI (or the web client) on one
        pane at once. A second attach used to replace the first."""
        ws = self._ws()
        pid = self._split(ws)["id"]
        _r1, first = self._stream(pid)
        _resp, fd = _pane_attach(self.sock, pid)  # an fd-passing view too
        try:
            self._keys(first, b"echo FROM_FIRST_$((40+2))\n")
            self.assertIn(b"FROM_FIRST_42", self._until(first, b"FROM_FIRST_42"))
            self.assertIn(b"FROM_FIRST_42", _read_fd_until(fd, b"FROM_FIRST_42"))
            os.write(fd, b"echo FROM_FD_$((40+2))\n")
            self.assertIn(b"FROM_FD_42", _read_fd_until(fd, b"FROM_FD_42"))
            self.assertIn(b"FROM_FD_42", self._until(first, b"FROM_FD_42"))
        finally:
            first.close()
            os.close(fd)

    def test_a_view_that_never_reads_does_not_stall_the_others(self):
        """A phone on a bad network: its queue is capped (oldest dropped);
        the desktop's view keeps up."""
        ws = self._ws()
        pid = self._split(ws)["id"]
        _resp, stuck = _pane_attach(self.sock, pid)  # never read
        _r, live = self._stream(pid)
        try:
            # ~3 MB through the pane: far more than the stuck view's queue
            # (1 MiB) and its pty buffer hold.
            self._keys(live, b"head -c 3000000 /dev/zero | tr '\\0' x; echo; echo LIVE_$((40+2))\n")
            self.assertIn(b"LIVE_42", self._until(live, b"LIVE_42", timeout=20))
        finally:
            live.close()
            os.close(stuck)

    def test_a_ninth_view_replaces_the_oldest(self):
        ws = self._ws()
        pid = self._split(ws)["id"]
        views = [self._stream(pid)[1] for _ in range(8)]
        oldest = views[0]
        try:
            _r, ninth = self._stream(pid)
            views.append(ninth)
            oldest.settimeout(5)
            data = b"x"
            while data:
                data = oldest.recv(65536)  # the oldest view ends
            self._keys(ninth, b"echo NINTH_$((40+2))\n")
            self.assertIn(b"NINTH_42", self._until(ninth, b"NINTH_42"))
            self.assertIn(b"NINTH_42", self._until(views[1], b"NINTH_42"),
                          "the other views stay attached")
        finally:
            for v in views:
                v.close()

    def test_attach_unknown_pane_fails_without_fd(self):
        resp, fd = _pane_attach(self.sock, 987654)
        self.assertFalse(resp.get("ok"))
        self.assertIsNone(fd)

    def test_send_text_and_read_screen_honour_pane_id(self):
        ws = self._ws()
        first = self._first_pane(ws)["id"]
        second = self._split(ws)["id"]
        self.c.assert_ok("pane.focus", {"workspace_id": str(ws), "id": str(first)})
        self.c.assert_ok("surface.send_text",
                         {"pane_id": str(second), "text": "echo TARGET_$((1+1))B\n"})
        self.assertIn("TARGET_2B",
                      _screen_until(self.c, {"pane_id": str(second)}, "TARGET_2B"))
        self.assertNotIn("TARGET_2B",
                         _screen_until(self.c, {"pane_id": str(first)}, "TARGET_2B", 0.5))

    def test_events_fan_out_to_every_subscriber(self):
        a, b = _EventTap(self.sock), _EventTap(self.sock)
        try:
            ws = self._ws()
            surf = self.c.assert_ok("surface.create", {"workspace_id": str(ws)})
            sid = int(surf["id"])
            for tap in (a, b):
                d = tap.wait_for("surface.created", lambda d: d.get("id") == sid)
                self.assertIsNotNone(d, "each subscriber must see surface.created")
                self.assertEqual(d.get("workspace_id"), ws)
                self.assertEqual(d.get("pane_id"), int(surf["pane_id"]))
            split = self._split(ws, "h", pane_id=surf["pane_id"])
            for tap in (a, b):
                d = tap.wait_for("pane.created", lambda d: d.get("id") == split["id"])
                self.assertIsNotNone(d, "each subscriber must see pane.created")
                self.assertEqual(d.get("surface_id"), sid)
                self.assertEqual(d.get("workspace_id"), ws)
                self.assertEqual(d.get("target_pane_id"), int(surf["pane_id"]))
                self.assertEqual(d.get("direction"), "h")
        finally:
            a.close()
            b.close()

    def test_pane_close_removes_pane_and_emits_event(self):
        tap = _EventTap(self.sock)
        try:
            ws = self._ws()
            pid = self._split(ws)["id"]
            self.c.assert_ok("pane.close", {"id": str(pid)})
            ids = [p["id"] for p in
                   self.c.assert_ok("pane.list", {"workspace_id": str(ws)})["panes"]]
            self.assertNotIn(pid, ids)
            self.assertIsNotNone(tap.wait_for("pane.closed", lambda d: d.get("id") == pid))
        finally:
            tap.close()

    def _cli(self, *args, env_extra):
        env = dict(os.environ)
        env["LMUX_SOCKET_PATH"] = self.sock
        env.update(env_extra)
        return subprocess.run([str(_LMUX_BIN), *args], env=env, capture_output=True,
                              text=True, timeout=15)

    def test_cli_send_keys_and_read_screen_use_pane_env(self):
        ws = self._ws()
        first = self._first_pane(ws)["id"]
        mine = self._split(ws)["id"]
        self.c.assert_ok("pane.focus", {"workspace_id": str(ws), "id": str(first)})
        # A different workspace has focus, as it would for a background pane.
        self._ws()
        env = {"LMUX_PANE_ID": str(mine), "LMUX_WORKSPACE_ID": str(ws)}
        r = self._cli("send-keys", "echo CLI_$((2+3))_OK", "Enter", env_extra=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        deadline = time.time() + 5
        out = ""
        while time.time() < deadline:
            out = self._cli("read-screen", env_extra=env).stdout
            if "CLI_5_OK" in out:
                break
            time.sleep(0.1)
        self.assertIn("CLI_5_OK", out)

    def test_cli_split_targets_pane_env(self):
        tap = _EventTap(self.sock)
        try:
            ws = self._ws()
            mine = self._first_pane(ws)["id"]
            self._ws()  # move focus elsewhere
            env = {"LMUX_PANE_ID": str(mine), "LMUX_WORKSPACE_ID": str(ws)}
            r = self._cli("surface.split", "v", env_extra=env)
            self.assertEqual(r.returncode, 0, r.stderr)
            d = tap.wait_for("pane.created", lambda d: d.get("target_pane_id") == mine)
            self.assertIsNotNone(d)
            self.assertEqual(d.get("workspace_id"), ws)
            self.assertEqual(d.get("direction"), "v")
        finally:
            tap.close()

    def test_pane_list_reports_split_direction(self):
        ws = self._ws()
        pid = self._split(ws, "v")["id"]
        panes = self.c.assert_ok("pane.list", {"workspace_id": str(ws)})["panes"]
        p = next(p for p in panes if p["id"] == pid)
        self.assertEqual(p.get("split_dir"), "v")



# ====================================================================
# "Auto-save session" decides whether the last session comes back
# ====================================================================

class TestAutoSaveSessionSetting(unittest.TestCase):
    """restore_on_start was derived from auto_save_session but never read, so
    a snapshot on disk was always restored and save-on-quit always ran:
    turning "Auto-save session" off in Settings could not stop an old session
    from coming back."""

    def _titles(self, client):
        return [w["title"] for w in client.assert_ok("workspace.list", {})["workspaces"]]

    def _restart(self, home, daemon):
        daemon.stop()
        return _isolated_client(home=home)

    def test_default_restores_previous_session(self):
        client, daemon, home = _isolated_client()
        try:
            client.assert_ok("workspace.create", {"title": "keep-me"})
            client, daemon, _ = self._restart(home, daemon)
            self.assertIn("keep-me", self._titles(client))
        finally:
            daemon.stop()
            shutil.rmtree(home, ignore_errors=True)

    def test_disabled_in_config_neither_saves_nor_restores(self):
        home = Path(tempfile.mkdtemp(prefix="lmux-iso-home-"))
        (home / ".config" / "lmux").mkdir(parents=True)
        (home / ".config" / "lmux" / "config.json").write_text('{"auto_save_session": false}')
        client, daemon, _ = _isolated_client(home=home)
        try:
            client.assert_ok("workspace.create", {"title": "should-vanish"})
            client, daemon, _ = self._restart(home, daemon)
            self.assertNotIn("should-vanish", self._titles(client))
            self.assertFalse((home / ".local" / "share" / "lmux" / "snapshot.json").exists(),
                             "quit saved a snapshot although auto-save is off")
        finally:
            daemon.stop()
            shutil.rmtree(home, ignore_errors=True)

    def test_turning_it_off_at_runtime_takes_effect(self):
        """The GUI's Settings dialog changes it with config.set."""
        client, daemon, home = _isolated_client()
        try:
            client.assert_ok("workspace.create", {"title": "first"})
            client, daemon, _ = self._restart(home, daemon)
            self.assertIn("first", self._titles(client))
            client.assert_ok("config.set", {"key": "auto_save_session", "value": "false"})
            client.assert_ok("workspace.create", {"title": "second"})
            client, daemon, _ = self._restart(home, daemon)
            titles = self._titles(client)
            self.assertNotIn("first", titles)
            self.assertNotIn("second", titles)
        finally:
            daemon.stop()
            shutil.rmtree(home, ignore_errors=True)


class TestCliListOutput(unittest.TestCase):
    """`lmux workspace.list` printed only the first workspace: the CLI's
    single-object branch matched the first "id" anywhere in the reply (the
    first list element), printed it and returned before the list loop."""

    def test_workspace_list_prints_every_workspace(self):
        client, daemon, home = _isolated_client()
        try:
            titles = ["alpha", "beta", 'gamma "quoted"']
            for t in titles:
                client.assert_ok("workspace.create", {"title": t})
            cli = Path(__file__).parent.parent / "build" / "lmux"
            env = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home / ".config"),
                       XDG_DATA_HOME=str(home / ".local" / "share"))
            out = subprocess.run([str(cli), "--socket", daemon.socket_path, "workspace.list"],
                                 capture_output=True, text=True, timeout=30, env=env).stdout
            for t in titles:
                self.assertIn(t, out, out)
            # A single-object reply still prints its own title.
            out = subprocess.run([str(cli), "--socket", daemon.socket_path,
                                  "workspace.create", "delta"],
                                 capture_output=True, text=True, timeout=30, env=env).stdout
            self.assertRegex(out, r"delta \(id=\d+\)")
        finally:
            daemon.stop()
            shutil.rmtree(home, ignore_errors=True)


# ====================================================================
# Snapshot string decoding: \u escapes and over-long values
# ====================================================================

class TestSnapshotStringDecoding(unittest.TestCase):
    r"""snap_read_string kept only the letter after a backslash, so the
    writer's \u00XX escapes for control characters loaded back as the text
    "u00XX", and an over-long value was cut silently, possibly in the middle
    of a multi-byte character."""

    def _restart(self, home, daemon):
        daemon.stop()
        return _isolated_client(home=home)

    def _titles(self, client):
        return [w["title"] for w in client.assert_ok("workspace.list", {})["workspaces"]]

    def test_control_characters_and_emoji_survive_save_and_restore(self):
        client, daemon, home = _isolated_client()
        title = "bell\x07tab\tend \U0001F600"
        try:
            client.assert_ok("workspace.create", {"title": title})
            client, daemon, _ = self._restart(home, daemon)
            self.assertIn(title, self._titles(client))
        finally:
            daemon.stop()
            shutil.rmtree(home, ignore_errors=True)

    def test_overlong_value_is_cut_at_a_character_boundary(self):
        home = Path(tempfile.mkdtemp(prefix="lmux-iso-home-"))
        snap_dir = home / ".local" / "share" / "lmux"
        snap_dir.mkdir(parents=True)
        long_title = "\u00e9" * 200          # 400 bytes of UTF-8, raw (unescaped)
        snapshot = {"version": 1, "workspaces": [{
            "id": 1, "title": long_title, "cwd": "/tmp", "git_branch": "",
            "surfaces": [{"id": 1, "title": "s", "panes": [
                {"id": 1, "kind": "terminal", "command": "/bin/sh"}]}]}]}
        (snap_dir / "snapshot.json").write_text(json.dumps(snapshot, ensure_ascii=False))
        client, daemon, _ = _isolated_client(home=home)
        try:
            titles = self._titles(client)
            t = next((x for x in titles if x.startswith("\u00e9")), None)
            self.assertIsNotNone(t, titles)
            self.assertLess(len(t.encode()), 400)                 # was truncated
            self.assertEqual(set(t), {"\u00e9"})                    # whole characters only
        finally:
            daemon.stop()
            shutil.rmtree(home, ignore_errors=True)


# ====================================================================
# Agent state: agent.report / agent.states / agent.wait (Phase 2)
# ====================================================================

class TestAgentState(unittest.TestCase):
    """Hooks report an agent's state; every change is an agent.state event."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls.sock = _daemon.socket_path

    def _pane(self, command="/bin/sh"):
        ws = int(self.c.workspace_create(_unique("agent-ws"))["id"])
        res = self.c.assert_ok("surface.split", {"workspace_id": str(ws), "direction": "v",
                                                 "command": command})
        return ws, res["id"]

    def _cli(self, *args, pane=None, stdin=None, timeout=15):
        env = dict(os.environ)
        env["LMUX_SOCKET_PATH"] = self.sock
        env.pop("LMUX_PANE_ID", None)
        if pane is not None:
            env["LMUX_PANE_ID"] = str(pane)
        return subprocess.run([str(_LMUX_BIN), *args], env=env, capture_output=True,
                              text=True, timeout=timeout, input=stdin)

    def _states(self, **args):
        return self.c.assert_ok("agent.states", {k: str(v) for k, v in args.items()})

    def test_report_sets_state_and_emits_event(self):
        tap = _EventTap(self.sock)
        try:
            ws, pane = self._pane()
            res = self.c.assert_ok("agent.report", {"pane_id": str(pane), "state": "working",
                                                    "agent": "claude", "reason": "editing"})
            self.assertEqual(res["state"], "working")
            self.assertEqual(res["prev"], "none")
            self.assertTrue(res["changed"])
            d = tap.wait_for("agent.state", lambda d: d.get("pane_id") == pane)
            self.assertIsNotNone(d)
            self.assertEqual(d["state"], "working")
            self.assertEqual(d["prev"], "none")
            self.assertEqual(d["agent"], "claude")
            self.assertEqual(d["workspace_id"], ws)
        finally:
            tap.close()

    def test_same_state_twice_is_not_a_change(self):
        _, pane = self._pane()
        args = {"pane_id": str(pane), "state": "idle", "agent": "codex"}
        self.assertTrue(self.c.assert_ok("agent.report", args)["changed"])
        self.assertFalse(self.c.assert_ok("agent.report", args)["changed"])

    def test_invalid_state_and_unknown_pane_fail(self):
        _, pane = self._pane()
        bad = self.c.send("agent.report", {"pane_id": str(pane), "state": "sleepy"})
        self.assertFalse(bad["ok"])
        self.assertEqual(bad["error"]["code"], "invalid_params")
        missing = self.c.send("agent.report", {"pane_id": "999999", "state": "idle"})
        self.assertFalse(missing["ok"])

    def test_states_lists_filters_and_counts(self):
        ws, a = self._pane()
        _, b = self._pane()
        self.c.assert_ok("agent.report", {"pane_id": str(a), "state": "blocked",
                                          "agent": "gemini", "reason": "needs approval"})
        self.c.assert_ok("agent.report", {"pane_id": str(b), "state": "working", "agent": "pi"})
        blocked = self._states(state="blocked")
        self.assertIn(a, [x["pane_id"] for x in blocked["agents"]])
        self.assertNotIn(b, [x["pane_id"] for x in blocked["agents"]])
        self.assertGreaterEqual(blocked["counts"]["blocked"], 1)
        self.assertGreaterEqual(blocked["counts"]["working"], 1)
        mine = self._states(workspace_id=ws)["agents"]
        self.assertEqual([x["pane_id"] for x in mine], [a])
        self.assertEqual(mine[0]["reason"], "needs approval")
        self.assertEqual(mine[0]["agent"], "gemini")
        self.assertEqual([x["pane_id"] for x in self._states(pane_id=b)["agents"]], [b])

    def test_cli_report_uses_pane_env_and_hook_stdin(self):
        _, pane = self._pane()
        hook = json.dumps({"session_id": "s-123", "hook_event_name": "Notification",
                           "message": "Claude needs your permission to use Bash"})
        r = self._cli("agent", "report", "blocked", "--agent", "claude", "--from-stdin",
                      pane=pane, stdin=hook)
        self.assertEqual(r.returncode, 0, r.stderr)
        got = self._states(pane_id=pane)["agents"][0]
        self.assertEqual(got["state"], "blocked")
        self.assertEqual(got["session_id"], "s-123")
        self.assertEqual(got["reason"], "Claude needs your permission to use Bash")

    def test_cli_wait_returns_when_state_reached(self):
        _, pane = self._pane()
        self.c.assert_ok("agent.report", {"pane_id": str(pane), "state": "working"})
        env = dict(os.environ, LMUX_SOCKET_PATH=self.sock)
        waiter = subprocess.Popen([str(_LMUX_BIN), "agent", "wait", "blocked", "--pane", str(pane),
                                   "--timeout", "10"], env=env, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True)
        time.sleep(0.3)
        self.assertIsNone(waiter.poll())
        t0 = time.time()
        self.c.assert_ok("agent.report", {"pane_id": str(pane), "state": "blocked"})
        out, err = waiter.communicate(timeout=5)
        self.assertEqual(waiter.returncode, 0, err)
        self.assertLess(time.time() - t0, 1.0)
        self.assertIn(str(pane), out)

    def test_cli_wait_times_out(self):
        _, pane = self._pane()
        t0 = time.time()
        r = self._cli("agent", "wait", "failed", "--pane", str(pane), "--timeout", "0.5")
        self.assertEqual(r.returncode, 124, r.stderr)
        self.assertLess(time.time() - t0, 5)

    def test_fake_agent_working_blocked_idle_then_done(self):
        """The Phase 2 gate: a scripted agent's changes arrive within 1 s each."""
        tap = _EventTap(self.sock)
        script = Path(tempfile.mkdtemp(prefix="lmux-fake-agent-")) / "agent.sh"
        lmux = shlex.quote(str(_LMUX_BIN))
        script.write_text(
            # Each step stamps the time just before it reports, so the test
            # can check the daemon recorded the change within a second.
            "#!/bin/sh\n"
            f"date +%s%N > {shlex.quote(str(script))}.working\n"
            f"{lmux} agent report working --agent fake\n"
            "sleep 0.4\n"
            f"date +%s%N > {shlex.quote(str(script))}.blocked\n"
            f"{lmux} agent report blocked --agent fake --reason 'approve rm?'\n"
            "sleep 0.4\n"
            f"date +%s%N > {shlex.quote(str(script))}.idle\n"
            f"{lmux} agent report idle --agent fake\n"
            "sleep 0.4\n"
            "exit 0\n")
        try:
            _, pane = self._pane(f"/bin/sh {shlex.quote(str(script))}")
            seen = []
            for state in ("working", "blocked", "idle", "done"):
                d = tap.wait_for("agent.state",
                                 lambda d, s=state: d.get("pane_id") == pane and d.get("state") == s,
                                 timeout=10)
                self.assertIsNotNone(d, f"no agent.state {state} event")
                seen.append(state)
                stamp = Path(f"{script}.{state}")
                if state != "done":
                    started_ms = int(stamp.read_text().strip()) / 1e6
                    self.assertGreaterEqual(d["since_ms"], started_ms - 50, state)
                    self.assertLess(d["since_ms"] - started_ms, 1000, state)
            self.assertEqual(seen, ["working", "blocked", "idle", "done"])
        finally:
            tap.close()
            shutil.rmtree(script.parent, ignore_errors=True)

    def test_failing_agent_ends_failed(self):
        tap = _EventTap(self.sock)
        try:
            lmux = shlex.quote(str(_LMUX_BIN))
            _, pane = self._pane(f"/bin/sh -c '{lmux} agent report working; sleep 0.3; exit 3'")
            d = tap.wait_for("agent.state",
                             lambda d: d.get("pane_id") == pane and d.get("state") == "failed",
                             timeout=10)
            self.assertIsNotNone(d)
            self.assertIn("3", d["reason"])
        finally:
            tap.close()


class TestApprovals(unittest.TestCase):
    """Phase 5.3a: while away is on, a Claude Code permission prompt waits for an
    answer from `lmux approvals` (later the phone), bound to the prompt's hash."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls.sock = _daemon.socket_path

    def setUp(self):
        self.c.assert_ok("approval.away", {"on": "off"})

    def tearDown(self):
        self.c.assert_ok("approval.away", {"on": "off"})

    _pane = TestAgentState._pane
    _cli = TestAgentState._cli

    HOOK = json.dumps({"session_id": "s-9", "hook_event_name": "PermissionRequest",
                       "tool_name": "Bash",
                       "tool_input": {"command": "rm -rf build", "description": "clean"}})

    def _hook(self, pane, agent="claude", wait="20"):
        env = dict(os.environ, LMUX_SOCKET_PATH=self.sock, LMUX_PANE_ID=str(pane))
        p = subprocess.Popen([str(_LMUX_BIN), "agent", "report", "blocked", "--agent", agent,
                              "--from-stdin", "--decide", "--wait", wait], env=env,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True)
        p.stdin.write(self.HOOK)
        p.stdin.close()
        return p

    def _pending(self, pane, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            got = [a for a in self.c.assert_ok("approval.list", {})["approvals"]
                   if a["pane_id"] == pane]
            if got:
                return got[0]
            time.sleep(0.05)
        self.fail("no pending approval for pane %s" % pane)

    def _finish(self, p):
        out = p.stdout.read()
        p.wait(timeout=10)
        return p.returncode, out

    def test_away_off_returns_at_once_with_no_decision(self):
        _, pane = self._pane()
        t0 = time.time()
        r = self._cli("agent", "report", "blocked", "--agent", "claude", "--from-stdin",
                      "--decide", pane=pane, stdin=self.HOOK)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, "")
        self.assertLess(time.time() - t0, 3)
        st = self.c.assert_ok("agent.states", {"pane_id": str(pane)})["agents"][0]
        self.assertEqual(st["state"], "blocked")
        self.assertEqual(st["reason"], "Bash")
        self.assertEqual(self.c.assert_ok("approval.list", {})["approvals"], [])

    def test_allow_from_cli_becomes_hook_decision(self):
        tap = _EventTap(self.sock)
        try:
            _, pane = self._pane()
            self.assertEqual(self._cli("away", "on").stdout.strip(), "away: on")
            hook = self._hook(pane)
            a = self._pending(pane)
            self.assertEqual((a["agent"], a["tool"], a["summary"]), ("claude", "Bash", "rm -rf build"))
            self.assertRegex(a["prompt_hash"], r"^[0-9a-f]{16}$")
            self.assertIsNotNone(tap.wait_for("approval.requested", lambda d: d.get("id") == a["id"]))
            time.sleep(0.4)
            self.assertIsNone(hook.poll(), "the hook must wait for an answer")
            r = self._cli("approvals", "allow", str(a["id"]), a["prompt_hash"])
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            rc, out = self._finish(hook)
            self.assertEqual(rc, 0)
            self.assertEqual(json.loads(out), {"hookSpecificOutput": {
                "hookEventName": "PermissionRequest", "decision": {"behavior": "allow"}}})
            self.assertIsNotNone(tap.wait_for("approval.resolved",
                                              lambda d: d.get("id") == a["id"] and d.get("state") == "allow"))
            self.assertEqual(self.c.assert_ok("approval.list", {})["approvals"], [])
        finally:
            tap.close()

    def test_deny_carries_message(self):
        _, pane = self._pane()
        self.c.assert_ok("approval.away", {"on": "on"})
        hook = self._hook(pane)
        a = self._pending(pane)
        self.c.assert_ok("approval.answer", {"id": str(a["id"]), "prompt_hash": a["prompt_hash"],
                                             "answer": "deny", "message": "not \"now\""})
        rc, out = self._finish(hook)
        self.assertEqual(rc, 0)
        dec = json.loads(out)["hookSpecificOutput"]["decision"]
        self.assertEqual(dec, {"behavior": "deny", "message": "not \"now\""})

    def test_stale_hash_and_double_answer_are_refused(self):
        _, pane = self._pane()
        self.c.assert_ok("approval.away", {"on": "on"})
        hook = self._hook(pane)
        a = self._pending(pane)
        args = {"id": str(a["id"]), "prompt_hash": "0" * 16, "answer": "allow"}
        bad = self.c.send("approval.answer", args)
        self.assertFalse(bad["ok"])
        self.assertEqual(bad["error"]["code"], "stale")
        self.assertIsNone(hook.poll())
        bogus = self.c.send("approval.answer", dict(args, answer="maybe"))
        self.assertEqual(bogus["error"]["code"], "invalid_params")
        ok = dict(args, prompt_hash=a["prompt_hash"], answer="deny")
        self.c.assert_ok("approval.answer", ok)
        again = self.c.send("approval.answer", dict(ok, answer="allow"))
        self.assertFalse(again["ok"])
        self.assertIn(again["error"]["code"], ("conflict", "not_found"))
        rc, out = self._finish(hook)
        self.assertEqual(json.loads(out)["hookSpecificOutput"]["decision"]["behavior"], "deny")

    def test_away_off_withdraws_waiting_prompts(self):
        _, pane = self._pane()
        self.c.assert_ok("approval.away", {"on": "on"})
        hook = self._hook(pane)
        a = self._pending(pane)
        res = self.c.assert_ok("approval.away", {"on": "off"})
        self.assertFalse(res["away"])
        self.assertGreaterEqual(res["withdrawn"], 1)
        rc, out = self._finish(hook)
        self.assertEqual((rc, out), (0, ""))
        late = self.c.send("approval.answer", {"id": str(a["id"]), "prompt_hash": a["prompt_hash"],
                                               "answer": "allow"})
        self.assertFalse(late["ok"])

    def test_hook_timeout_cancels_its_prompt(self):
        _, pane = self._pane()
        self.c.assert_ok("approval.away", {"on": "on"})
        hook = self._hook(pane, wait="0.6")
        a = self._pending(pane)
        rc, out = self._finish(hook)
        self.assertEqual((rc, out), (0, ""))
        ids = [x["id"] for x in self.c.assert_ok("approval.list", {})["approvals"]]
        self.assertNotIn(a["id"], ids)

    def test_other_agents_are_not_registered(self):
        _, pane = self._pane()
        self.c.assert_ok("approval.away", {"on": "on"})
        rc, out = self._finish(self._hook(pane, agent="codex"))
        self.assertEqual((rc, out), (0, ""))
        self.assertEqual([x for x in self.c.assert_ok("approval.list", {})["approvals"]
                          if x["pane_id"] == pane], [])

    def test_request_without_pane_fails(self):
        self.c.assert_ok("approval.away", {"on": "on"})
        bad = self.c.send("approval.request", {"agent": "claude", "tool": "Bash"})
        self.assertFalse(bad["ok"])

    def test_pane_cannot_answer_its_own_prompt(self):
        tmp = Path(tempfile.mkdtemp(prefix="lmux-appr-"))
        ticket, out = tmp / "ticket", tmp / "out"
        lmux = shlex.quote(str(_LMUX_BIN))
        script = tmp / "self.sh"
        script.write_text(
            "#!/bin/sh\n"
            f"while [ ! -s {shlex.quote(str(ticket))} ]; do sleep 0.05; done\n"
            f"{lmux} approvals allow $(cat {shlex.quote(str(ticket))}) "
            f"> {shlex.quote(str(out))}.tmp 2>&1\n"
            f"mv {shlex.quote(str(out))}.tmp {shlex.quote(str(out))}\n"
            "sleep 30\n")
        try:
            _, pane = self._pane(f"/bin/sh {shlex.quote(str(script))}")
            self.c.assert_ok("approval.away", {"on": "on"})
            req = self.c.assert_ok("approval.request", {"pane_id": str(pane), "agent": "claude",
                                                        "tool": "Bash", "summary": "x"})
            self.assertTrue(req["pending"])
            ticket.write_text(f"{req['id']} {req['prompt_hash']}\n")
            end = time.time() + 10
            while not out.exists() and time.time() < end:
                time.sleep(0.05)
            self.assertIn("own pane cannot answer", out.read_text())
            got = self.c.assert_ok("approval.get", {"id": str(req["id"])})
            self.assertEqual(got["state"], "pending")
            self.c.assert_ok("approval.cancel", {"id": str(req["id"])})
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


class TestAgentHooksEndToEnd(unittest.TestCase):
    """`lmux agent-hooks install`, then an agent firing those hooks in a pane.

    tests/fake_agent.py stands in for the hook-based agents: it reads the
    hooks the installer wrote and runs them as the real agent does (sh -c,
    JSON on stdin). tests/fake_plugin_agent.mjs loads the OpenCode plugin or
    pi extension the installer wrote and drives it with their events. The
    daemon must see the session's states in order.
    """

    EXPECTED = ["idle", "working", "blocked", "working", "idle", "done"]

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls.sock = _daemon.socket_path

    def _run(self, agent):
        home = Path(tempfile.mkdtemp(prefix=f"lmux-hooks-{agent}-"))
        tap = _EventTap(self.sock)
        try:
            env = dict(os.environ, HOME=str(home))
            env.pop("CODEX_HOME", None)
            env.pop("XDG_CONFIG_HOME", None)
            r = subprocess.run([str(_LMUX_BIN), "agent-hooks", "install", agent, "--yes"],
                               env=env, capture_output=True, text=True, timeout=30)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            ws = int(self.c.workspace_create(_unique(f"hooks-{agent}"))["id"])
            if agent in ("opencode", "pi"):
                plugin = {"opencode": home / ".config/opencode/plugins/lmux-agent-state.js",
                          "pi": home / ".pi/agent/extensions/lmux-agent-state.js"}[agent]
                fake = _REPO_ROOT / "tests" / "fake_plugin_agent.mjs"
                cmd = (f"node {shlex.quote(str(fake))} {agent} "
                       f"{shlex.quote(str(plugin))} --pause 0.25")
            else:
                fake = _REPO_ROOT / "tests" / "fake_agent.py"
                cmd = (f"env HOME={shlex.quote(str(home))} {shlex.quote(sys.executable)} "
                       f"{shlex.quote(str(fake))} {agent} --pause 0.25")
            pane = self.c.assert_ok("surface.split", {"workspace_id": str(ws), "direction": "v",
                                                      "command": cmd})["id"]
            done = tap.wait_for("agent.state",
                                lambda d: d.get("pane_id") == pane and d.get("state") == "done",
                                timeout=20)
            self.assertIsNotNone(done, f"{agent}: never reached done")
            with tap._lock:
                states = [e["data"]["state"] for e in tap.events
                          if e.get("name") == "agent.state" and e["data"].get("pane_id") == pane]
            seq = [s for i, s in enumerate(states) if i == 0 or s != states[i - 1]]
            self.assertEqual(seq, self.EXPECTED, f"{agent}: {states}")
            final = self.c.assert_ok("agent.states", {"pane_id": str(pane)})["agents"][0]
            self.assertEqual(final["agent"], agent)
            if agent != "pi":  # pi's events carry no session id
                self.assertIn(final["session_id"], ("fake-session-1", "ses_fake1"))
        finally:
            tap.close()
            shutil.rmtree(home, ignore_errors=True)

    def test_claude_code(self):
        self._run("claude")

    def test_codex(self):
        self._run("codex")

    def test_gemini(self):
        self._run("gemini")

    @unittest.skipUnless(shutil.which("node"), "node is needed to run the plugin")
    def test_opencode_plugin(self):
        self._run("opencode")

    @unittest.skipUnless(shutil.which("node"), "node is needed to run the extension")
    def test_pi_extension(self):
        self._run("pi")


class TestAgentFallback(unittest.TestCase):
    """Agents without hooks: OSC notifications and inferred state."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()
        cls.sock = _daemon.socket_path

    def _pane(self, command):
        ws = int(self.c.workspace_create(_unique("fallback-ws"))["id"])
        return self.c.assert_ok("surface.split", {"workspace_id": str(ws), "direction": "v",
                                                  "command": command})["id"]

    def _fake_agent(self, name="goose", **opts):
        d = Path(tempfile.mkdtemp(prefix="lmux-tui-agent-"))
        self.addCleanup(shutil.rmtree, d, True)
        script = d / name
        shutil.copy(_REPO_ROOT / "tests" / "fake_tui_agent.py", script)
        extra = " ".join(f"--{k} {v}" for k, v in opts.items())
        return f"{shlex.quote(sys.executable)} {shlex.quote(str(script))} {extra}"

    def _states(self, tap, pane):
        with tap._lock:
            return [e["data"] for e in tap.events
                    if e.get("name") == "agent.state" and e["data"].get("pane_id") == pane]

    def test_osc_notification_becomes_a_pane_notification(self):
        tap = _EventTap(self.sock)
        try:
            pane = self._pane("/bin/sh -c 'printf \"\\033]9;build finished\\007\"; sleep 5'")
            d = tap.wait_for("notification.created",
                             lambda d: d.get("pane_id") == pane, timeout=5)
            self.assertIsNotNone(d, "no notification for OSC 9")
            self.assertEqual(d["text"], "build finished")
            self.assertEqual(d["source"], "osc")
            n = self.c.notification_list()
            self.assertIn("build finished", [x["text"] for x in n])
            # A plain shell is not an agent: no state is inferred.
            time.sleep(0.8)
            self.assertEqual(self._states(tap, pane), [])
        finally:
            tap.close()

    def test_osc_777_notification(self):
        tap = _EventTap(self.sock)
        try:
            pane = self._pane("/bin/sh -c 'printf \"\\033]777;notify;Codex;needs approval\\007\"; sleep 5'")
            d = tap.wait_for("notification.created",
                             lambda d: d.get("pane_id") == pane, timeout=5)
            self.assertIsNotNone(d)
            self.assertEqual(d["text"], "Codex: needs approval")
        finally:
            tap.close()

    def test_hookless_agent_state_is_inferred(self):
        tap = _EventTap(self.sock)
        try:
            pane = self._pane(self._fake_agent())
            blocked = tap.wait_for("agent.state",
                                   lambda d: d.get("pane_id") == pane and d.get("state") == "blocked",
                                   timeout=10)
            self.assertIsNotNone(blocked, f"never blocked: {self._states(tap, pane)}")
            self.assertEqual(blocked["agent"], "goose")
            self.assertEqual(blocked["source"], "heuristic")
            self.assertIn("approve", blocked["reason"])
            # Stays blocked while nobody answers.
            time.sleep(2.5)
            self.assertEqual(self.c.assert_ok("agent.states", {"pane_id": str(pane)})
                             ["agents"][0]["state"], "blocked")
            self.c.assert_ok("surface.send_text", {"pane_id": str(pane), "text": "y\n"})
            done = tap.wait_for("agent.state",
                                lambda d: d.get("pane_id") == pane and d.get("state") == "done",
                                timeout=15)
            self.assertIsNotNone(done, f"never done: {self._states(tap, pane)}")
            states = [d["state"] for d in self._states(tap, pane)]
            seq = [s for i, s in enumerate(states) if i == 0 or s != states[i - 1]]
            if seq and seq[0] == "idle":
                seq = seq[1:]
            self.assertEqual(seq, ["working", "blocked", "working", "idle", "done"], states)
        finally:
            tap.close()

    def test_npm_agent_under_node_is_recognised(self):
        d = Path(tempfile.mkdtemp(prefix="lmux-npm-agent-"))
        self.addCleanup(shutil.rmtree, d, True)
        pkg = d / "node_modules" / "@google" / "gemini-cli" / "dist"
        pkg.mkdir(parents=True)
        (pkg / "index.js").write_text("process.stdout.write('ready> '); setTimeout(() => {}, 4000);\n")
        if not shutil.which("node"):
            self.skipTest("node is not installed")
        tap = _EventTap(self.sock)
        try:
            pane = self._pane(f"node {shlex.quote(str(pkg / 'index.js'))}")
            d = tap.wait_for("agent.state", lambda d: d.get("pane_id") == pane, timeout=5)
            self.assertIsNotNone(d)
            self.assertEqual(d["agent"], "gemini")
        finally:
            tap.close()

    def test_hook_reports_switch_the_fallback_off(self):
        tap = _EventTap(self.sock)
        try:
            pane = self._pane(self._fake_agent(busy=0.5, quiet=4))
            self.c.assert_ok("agent.report", {"pane_id": str(pane), "state": "working",
                                              "agent": "goose", "reason": "from hook"})
            self.assertIsNotNone(tap.wait_for(
                "agent.state", lambda d: d.get("pane_id") == pane and d.get("source") == "hook"))
            n = len(self._states(tap, pane))
            time.sleep(3)  # the fake goes quiet and asks for attention
            later = self._states(tap, pane)[n:]
            self.assertEqual(later, [], "the fallback overrode a hook report")
            got = self.c.assert_ok("agent.states", {"pane_id": str(pane)})["agents"][0]
            self.assertEqual((got["state"], got["source"]), ("working", "hook"))
        finally:
            tap.close()


class TestWorkspaceAgentHeadline(unittest.TestCase):
    """workspace.list's "agent": the pane that most needs the user."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _ws(self):
        ws = int(self.c.workspace_create(_unique("headline-ws"))["id"])
        first = self.c.assert_ok("pane.list", {"workspace_id": str(ws)})["panes"][0]["id"]
        return ws, first

    def _split(self, ws):
        return self.c.assert_ok("surface.split", {"workspace_id": str(ws), "direction": "v",
                                                  "command": "/bin/sh"})["id"]

    def _row(self, ws):
        return next(w for w in self.c.assert_ok("workspace.list")["workspaces"] if w["id"] == ws)

    def _report(self, pane, state, **kw):
        self.c.assert_ok("agent.report", {"pane_id": str(pane), "state": state,
                                          **{k: str(v) for k, v in kw.items()}})

    def test_no_agent_is_null(self):
        ws, _ = self._ws()
        self.assertIsNone(self._row(ws)["agent"])

    def test_blocked_outranks_working_and_counts_add_up(self):
        ws, a = self._ws()
        b = self._split(ws)
        c = self._split(ws)
        self._report(a, "working", agent="codex")
        self._report(b, "blocked", agent="claude", reason="Bash: make deploy")
        self._report(c, "idle", agent="pi")
        head = self._row(ws)["agent"]
        self.assertEqual((head["pane_id"], head["state"], head["agent"]), (b, "blocked", "claude"))
        self.assertEqual(head["reason"], "Bash: make deploy")
        self.assertEqual({k: v for k, v in head["counts"].items() if v},
                         {"working": 1, "blocked": 1, "idle": 1})
        self._report(b, "working")
        self.assertEqual(self._row(ws)["agent"]["state"], "working")

    def test_longest_blocked_wins_a_tie(self):
        ws, a = self._ws()
        b = self._split(ws)
        self._report(a, "blocked", agent="first")
        time.sleep(0.05)
        self._report(b, "blocked", agent="second")
        self.assertEqual(self._row(ws)["agent"]["pane_id"], a)

    def test_opening_the_workspace_keeps_a_blocked_agent(self):
        """Backlog bug: the waiting marker cleared on open while still blocked.
        Opening marks the notifications read (as gui/main.py does); the
        agent headline must still say blocked."""
        ws, pane = self._ws()
        self._report(pane, "blocked", agent="claude", reason="needs permission")
        self.c.assert_ok("notification.create", {"text": "Claude needs your permission",
                                                 "waiting": True, "pane_id": str(pane)})
        self.assertTrue(self._row(ws)["waiting"])
        self.c.assert_ok("notification.mark_read", {"workspace_id": str(ws)})
        row = self._row(ws)
        self.assertFalse(row["waiting"])
        self.assertEqual(row["agent"]["state"], "blocked")
        self._report(pane, "working")
        self.assertEqual(self._row(ws)["agent"]["state"], "working")


def _git(*args, cwd):
    env = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.invalid",
               GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.invalid")
    return subprocess.run(["git", *args], cwd=cwd, env=env, check=True,
                          capture_output=True, text=True).stdout.strip()


def _make_repo(branch="main"):
    d = Path(tempfile.mkdtemp(prefix="lmux-repo-")).resolve()
    _git("init", "-q", "-b", branch, cwd=d)
    (d / "README").write_text("hi\n")
    _git("add", "README", cwd=d)
    _git("commit", "-q", "-m", "init", cwd=d)
    return d


class TestWorkspaceCwdAndBranch(unittest.TestCase):
    """Each workspace reports its own directory and branch (backlog bug)."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def _row(self, ws):
        return next(w for w in self.c.assert_ok("workspace.list")["workspaces"] if w["id"] == ws)

    def _wait_row(self, ws, pred, timeout=5):
        deadline = time.time() + timeout
        row = None
        while time.time() < deadline:
            row = self._row(ws)
            if pred(row):
                return row
            time.sleep(0.2)
        self.fail(f"workspace {ws} never matched: {row}")

    def test_create_with_cwd_starts_panes_there_and_reads_the_branch(self):
        repo = _make_repo("feature-x")
        self.addCleanup(shutil.rmtree, repo, True)
        ws = int(self.c.assert_ok("workspace.create", {"title": _unique("cwd-ws"),
                                                       "cwd": str(repo)})["id"])
        out = repo / "pwd.txt"
        self.c.assert_ok("surface.split", {"workspace_id": str(ws), "direction": "v",
                                           "command": f"pwd > {shlex.quote(str(out))}"})
        deadline = time.time() + 5
        while time.time() < deadline and not out.exists():
            time.sleep(0.1)
        self.assertEqual(out.read_text().strip(), str(repo))
        row = self._wait_row(ws, lambda r: r["git_branch"] == "feature-x")
        self.assertEqual(row["cwd"], str(repo))

    def test_create_with_bad_cwd_is_refused(self):
        for bad in ("relative/dir", "/nonexistent/lmux-xyz"):
            r = self.c.send("workspace.create", {"title": "x", "cwd": bad})
            self.assertFalse(r["ok"], bad)
            self.assertEqual(r["error"]["code"], "invalid_params")

    def test_cwd_follows_the_shell(self):
        repo = _make_repo("trunk")
        self.addCleanup(shutil.rmtree, repo, True)
        sub = repo / "src"
        sub.mkdir()
        ws = int(self.c.workspace_create(_unique("follow-ws"))["id"])
        pane = self.c.assert_ok("pane.list", {"workspace_id": str(ws)})["panes"][0]["id"]
        self.c.assert_ok("surface.send_text", {"pane_id": str(pane),
                                               "text": f"cd {shlex.quote(str(sub))}\n"})
        row = self._wait_row(ws, lambda r: r["cwd"] == str(sub))
        self.assertEqual(row["git_branch"], "trunk")

    def test_branch_of_a_worktree(self):
        repo = _make_repo("main")
        self.addCleanup(shutil.rmtree, repo, True)
        wt = Path(tempfile.mkdtemp(prefix="lmux-wt-")).resolve() / "wt"
        self.addCleanup(shutil.rmtree, wt.parent, True)
        _git("worktree", "add", "-q", "-b", "lmux/fix-1", str(wt), cwd=repo)
        ws = int(self.c.assert_ok("workspace.create", {"title": _unique("wt-ws"),
                                                       "cwd": str(wt)})["id"])
        self._wait_row(ws, lambda r: r["git_branch"] == "lmux/fix-1")

    def test_branch_change_is_an_event(self):
        repo = _make_repo("main")
        self.addCleanup(shutil.rmtree, repo, True)
        tap = _EventTap(_daemon.socket_path)
        try:
            ws = int(self.c.assert_ok("workspace.create", {"title": _unique("ev-ws"),
                                                           "cwd": str(repo)})["id"])
            self._wait_row(ws, lambda r: r["git_branch"] == "main")
            _git("checkout", "-q", "-b", "other", cwd=repo)
            d = tap.wait_for("workspace.updated",
                             lambda d: d.get("id") == ws and d.get("git_branch") == "other")
            self.assertIsNotNone(d)
        finally:
            tap.close()


class TestTasks(unittest.TestCase):
    """task.create / list / get / remove: the daemon side of `lmux task`."""

    @classmethod
    def setUpClass(cls):
        cls.c = _ensure_daemon()

    def setUp(self):
        self.repo = _make_repo("main")
        self.addCleanup(shutil.rmtree, self.repo, True)
        self.wtdir = Path(tempfile.mkdtemp(prefix="lmux-wts-")).resolve()
        self.addCleanup(shutil.rmtree, self.wtdir, True)

    def _worktree(self, name):
        wt = self.wtdir / name
        _git("worktree", "add", "-q", "-b", f"lmux/{name}", str(wt), cwd=self.repo)
        return wt

    def _name(self, base):
        return f"{base}-{int(time.time() * 1000) % 1000000}"

    def test_create_list_get_remove(self):
        name = self._name("fix-login")
        wt = self._worktree(name)
        out = wt / "started-in.txt"
        r = self.c.assert_ok("task.create", {
            "name": name, "repo": str(self.repo), "root": str(wt),
            "branch": f"lmux/{name}", "base": "main", "agent": "claude",
            "title": "Fix the login", "command": f"pwd > {shlex.quote(str(out))}; exec sleep 30"})
        self.assertEqual(r["name"], name)
        self.assertEqual(r["root"], str(wt))
        self.assertEqual(r["checked_out"], f"lmux/{name}")
        self.assertTrue(r["root_exists"])
        deadline = time.time() + 5
        while time.time() < deadline and not out.exists():
            time.sleep(0.1)
        self.assertEqual(out.read_text().strip(), str(wt))
        ws = r["workspace_id"]
        row = next(w for w in self.c.assert_ok("workspace.list")["workspaces"] if w["id"] == ws)
        self.assertEqual(row["title"], "Fix the login")
        self.assertEqual(row["cwd"], str(wt))
        listed = [t["name"] for t in self.c.assert_ok("task.list", {"repo": str(self.repo)})["tasks"]]
        self.assertEqual(listed, [name])
        got = self.c.assert_ok("task.get", {"name": name})
        self.assertEqual((got["agent"], got["base"]), ("claude", "main"))
        gone = self.c.assert_ok("task.remove", {"name": name})
        self.assertTrue(gone["closed"])
        self.assertNotIn(ws, [w["id"] for w in self.c.assert_ok("workspace.list")["workspaces"]])
        self.assertEqual(self.c.send("task.get", {"name": name})["error"]["code"], "not_found")
        self.assertTrue(wt.exists(), "task.remove must not touch the worktree")

    def test_task_cwd_stays_on_the_worktree(self):
        name = self._name("pinned")
        wt = self._worktree(name)
        r = self.c.assert_ok("task.create", {"name": name, "root": str(wt)})
        self.c.assert_ok("surface.send_text", {"pane_id": str(r["pane_id"]), "text": "cd /\n"})
        time.sleep(1.5)
        row = next(w for w in self.c.assert_ok("workspace.list")["workspaces"]
                   if w["id"] == r["workspace_id"])
        self.assertEqual(row["cwd"], str(wt))
        self.c.assert_ok("task.remove", {"name": name})

    def test_remove_keep_workspace(self):
        name = self._name("keep")
        wt = self._worktree(name)
        r = self.c.assert_ok("task.create", {"name": name, "root": str(wt)})
        self.assertFalse(self.c.assert_ok("task.remove", {"name": name,
                                                          "keep_workspace": True})["closed"])
        self.assertIn(r["workspace_id"],
                      [w["id"] for w in self.c.assert_ok("workspace.list")["workspaces"]])

    def test_validation(self):
        wt = self._worktree(self._name("v"))
        cases = [({"name": "Bad Name", "root": str(wt)}, "invalid_params"),
                 ({"name": "-x", "root": str(wt)}, "invalid_params"),
                 ({"name": "ok", "root": "relative"}, "invalid_params"),
                 ({"name": "ok", "root": "/nonexistent/lmux"}, "invalid_params"),
                 ({"name": "ok", "root": str(wt), "repo": "rel"}, "invalid_params")]
        for args, code in cases:
            r = self.c.send("task.create", args)
            self.assertFalse(r["ok"], args)
            self.assertEqual(r["error"]["code"], code, args)
        name = self._name("dup")
        self.c.assert_ok("task.create", {"name": name, "root": str(wt)})
        self.assertEqual(self.c.send("task.create", {"name": name, "root": str(wt)})
                         ["error"]["code"], "exists")
        self.c.assert_ok("task.remove", {"name": name})

    def test_cli_task_commands(self):
        name = self._name("cli")
        wt = self._worktree(name)
        env = dict(os.environ, LMUX_SOCKET_PATH=_daemon.socket_path)
        env.pop("LMUX_PANE_ID", None)
        def cli(*a):
            return subprocess.run([str(_LMUX_BIN), "--json", *a], env=env, capture_output=True,
                                  text=True, timeout=15)
        r = cli("task.create", "--name", name, "--root", str(wt), "--agent", "codex")
        self.assertIn('"ok":true', r.stdout, r.stdout + r.stderr)
        self.assertIn(name, cli("task.list").stdout)
        self.assertIn('"agent":"codex"', cli("task.get", name).stdout)
        r = cli("task.remove", name, "--keep-workspace")
        self.assertIn('"closed":false', r.stdout)

    def test_task_survives_snapshot_restore(self):
        client, daemon, home = _isolated_client()
        try:
            name = self._name("snap")
            wt = self._worktree(name)
            client.assert_ok("task.create", {"name": name, "repo": str(self.repo),
                                             "root": str(wt), "branch": f"lmux/{name}",
                                             "agent": "gemini"})
            saved = client.snapshot_save("task-snap.json")["path"]
            client.snapshot_load(saved)
            t = client.assert_ok("task.get", {"name": name})
            self.assertEqual((t["root"], t["agent"], t["branch"]),
                             (str(wt), "gemini", f"lmux/{name}"))
            row = next(w for w in client.assert_ok("workspace.list")["workspaces"]
                       if w["id"] == t["workspace_id"])
            self.assertEqual(row["cwd"], str(wt))
        finally:
            _shutdown_isolated(daemon, home)


class _TaskCliHarness(unittest.TestCase):
    """A private daemon, a repo and an isolated data/config dir for `lmux task`."""

    def setUp(self):
        self.client, self.daemon, self.home = _isolated_client()
        self.addCleanup(_shutdown_isolated, self.daemon, self.home)
        self.repo = _make_repo("main")
        self.addCleanup(shutil.rmtree, self.repo, True)
        self.data = Path(tempfile.mkdtemp(prefix="lmux-task-data-")).resolve()
        self.addCleanup(shutil.rmtree, self.data, True)

    def task(self, *args, cwd=None, check=True, env_extra=None):
        env = dict(os.environ, LMUX_SOCKET_PATH=self.daemon.socket_path,
                   XDG_DATA_HOME=str(self.data), XDG_CONFIG_HOME=str(self.data / "config"),
                   GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.invalid",
                   GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.invalid",
                   **(env_extra or {}))
        env.pop("LMUX_PANE_ID", None)
        r = subprocess.run([str(_LMUX_BIN), "task", *args], cwd=cwd or self.repo, env=env,
                           capture_output=True, text=True, timeout=60,
                           stdin=subprocess.DEVNULL)
        if check:
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r

    def new(self, name, command="exec sleep 60", **kw):
        args = ["new", "--name", name, "--command", command, "--json"]
        for k, v in kw.items():
            args += [f"--{k}", v]
        return json.loads(self.task(*args).stdout)

    def worktree_list(self):
        out = _git("worktree", "list", "--porcelain", cwd=self.repo)
        return [l[9:] for l in out.splitlines() if l.startswith("worktree ")]


class TestTaskCli(_TaskCliHarness):
    """`lmux task new/list/archive/rm/doctor` against a private daemon."""

    def test_new_creates_branch_worktree_and_workspace(self):
        sub = self.repo / "pkg"
        sub.mkdir()
        t = self.new("first", title="First task")
        root = Path(t["root"])
        self.assertTrue(str(root).startswith(str(self.data / "lmux" / "worktrees")), root)
        self.assertEqual(t["branch"], "lmux/first")
        self.assertEqual(t["base"], "main")
        self.assertEqual(_git("rev-parse", "--abbrev-ref", "HEAD", cwd=root), "lmux/first")
        self.assertEqual(t["repo"], str(self.repo))
        ws = next(w for w in self.client.assert_ok("workspace.list")["workspaces"]
                  if w["id"] == t["workspace_id"])
        self.assertEqual((ws["title"], ws["cwd"]), ("First task", str(root)))
        # From inside the repo's subdirectory, or from inside the worktree:
        # the repository is the same main checkout.
        t2 = json.loads(self.task("new", "--name", "second", "--command", "true", "--json",
                                  cwd=sub).stdout)
        self.assertEqual(t2["repo"], str(self.repo))
        t3 = json.loads(self.task("new", "--name", "third", "--command", "true", "--json",
                                  cwd=root).stdout)
        self.assertEqual(t3["repo"], str(self.repo))

    def test_names_come_from_the_prompt(self):
        r = json.loads(self.task("new", "Fix the LOGIN redirect!", "--command", "true",
                                 "--json").stdout)
        self.assertRegex(r["name"], r"^fix-the-login-redirect-[0-9a-f]{4}$")

    def test_agent_command_gets_the_prompt_and_keeps_a_shell(self):
        bindir = Path(tempfile.mkdtemp(prefix="lmux-fakebin-")).resolve()
        self.addCleanup(shutil.rmtree, bindir, True)
        marker = bindir / "argv.txt"
        fake = bindir / "fakeagent"
        fake.write_text(f"#!/bin/sh\nprintf '%s\\n' \"$@\" > {shlex.quote(str(marker))}\n")
        fake.chmod(0o755)
        r = self.task("new", "--name", "agented", "--agent", str(fake), "--json",
                      "review the auth module")
        t = json.loads(r.stdout)
        deadline = time.time() + 5
        while time.time() < deadline and not marker.exists():
            time.sleep(0.1)
        self.assertEqual(marker.read_text().strip(), "review the auth module")
        time.sleep(0.5)
        panes = self.client.assert_ok("pane.list", {"workspace_id": str(t["workspace_id"])})["panes"]
        self.assertIs(panes[0]["exited"], False, "the pane should keep a shell after the agent")

    def test_refusals_leave_nothing_behind(self):
        self.new("dup")
        r = self.task("new", "--name", "dup", "--command", "true", check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("exists", r.stderr)
        r = self.task("new", "--name", "Bad Name", check=False)
        self.assertNotEqual(r.returncode, 0)
        outside = Path(tempfile.mkdtemp(prefix="lmux-notgit-"))
        self.addCleanup(shutil.rmtree, outside, True)
        r = self.task("new", "--name", "x", cwd=outside, check=False)
        self.assertIn("not inside a git repository", r.stderr)
        self.assertEqual(len(self.worktree_list()), 2)  # main + dup

    def test_archive_keeps_the_branch_and_refuses_changes(self):
        t = self.new("arch")
        root = Path(t["root"])
        (root / "new.txt").write_text("x")
        r = self.task("archive", "arch", check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("uncommitted", r.stderr)
        self.assertTrue(root.exists())
        _git("add", "new.txt", cwd=root)
        _git("commit", "-qm", "work", cwd=root)
        r = self.task("archive", "arch")
        self.assertIn("kept branch lmux/arch", r.stdout)
        self.assertFalse(root.exists())
        self.assertIn("lmux/arch", _git("branch", "--list", "lmux/arch", cwd=self.repo))
        self.assertEqual(self.client.send("task.get", {"name": "arch"})["error"]["code"],
                         "not_found")

    def test_rm_deletes_a_merged_branch_and_keeps_an_unmerged_one(self):
        self.new("merged")
        r = self.task("rm", "merged")
        self.assertIn("deleted branch lmux/merged", r.stdout)
        t = self.new("unmerged")
        _git("commit", "-q", "--allow-empty", "-m", "w", cwd=t["root"])
        r = self.task("rm", "unmerged")
        self.assertIn("kept branch lmux/unmerged", r.stdout)
        self.assertEqual(self.worktree_list(), [str(self.repo)])

    def test_doctor_finds_and_fixes_orphans_and_missing_worktrees(self):
        orphan = self.new("orphan")
        self.client.assert_ok("task.remove", {"name": "orphan"})   # git still has it
        gone = self.new("gone")
        shutil.rmtree(gone["root"])                                # task without worktree
        r = self.task("doctor", "--json", check=False)
        self.assertEqual(r.returncode, 1)
        rep = json.loads(r.stdout)
        self.assertEqual([o["path"] for o in rep["orphaned_worktrees"]], [orphan["root"]])
        self.assertEqual(rep["tasks_missing_worktree"], ["gone"])
        self.task("doctor", "--fix")
        self.assertEqual(self.task("doctor").returncode, 0)
        self.assertEqual(self.worktree_list(), [str(self.repo)])
        self.assertEqual(self.client.assert_ok("task.list")["tasks"], [])

    def test_doctor_keeps_a_changed_orphan_without_force(self):
        o = self.new("changed")
        self.client.assert_ok("task.remove", {"name": "changed"})
        (Path(o["root"]) / "wip.txt").write_text("unsaved")
        r = self.task("doctor", "--fix", check=False)
        self.assertIn("kept", r.stdout)
        self.assertTrue(Path(o["root"], "wip.txt").exists())

    def test_three_parallel_tasks_do_not_collide_and_cleanup_is_complete(self):
        """Phase 3 done gate."""
        script = ("for i in $(seq 15); do echo {n}-$i >> work.txt; git add work.txt; "
                  "git -c user.name=t -c user.email=t@example.invalid commit -qm {n}-$i; "
                  "done; touch .finished; exec sleep 60")
        tasks = [self.new(n, command=script.format(n=n)) for n in ("alpha", "beta", "gamma")]
        deadline = time.time() + 60
        while time.time() < deadline and not all(
                Path(t["root"], ".finished").exists() for t in tasks):
            time.sleep(0.2)
        for t in tasks:
            root, n = Path(t["root"]), t["name"]
            self.assertTrue((root / ".finished").exists(), f"{n} did not finish")
            lines = (root / "work.txt").read_text().split()
            self.assertEqual(lines, [f"{n}-{i}" for i in range(1, 16)], n)
            log = _git("log", "--format=%s", f"main..lmux/{n}", cwd=self.repo).split()
            self.assertEqual(len(log), 15, n)
            self.assertTrue(all(x.startswith(n + "-") for x in log), n)
        self.assertFalse((self.repo / "work.txt").exists())
        self.assertEqual(_git("status", "--porcelain", cwd=self.repo), "")
        self.assertEqual(len(_git("log", "--format=%H", "main", cwd=self.repo).split()), 1)
        listed = json.loads(self.task("list", "--json").stdout)
        self.assertEqual(sorted((r["name"], r["ahead"]) for r in listed),
                         [("alpha", 15), ("beta", 15), ("gamma", 15)])
        for t in tasks:
            (Path(t["root"]) / ".finished").unlink()
            self.task("rm", t["name"], "--force")
        self.assertEqual(self.task("doctor").returncode, 0)
        self.assertEqual(self.worktree_list(), [str(self.repo)])
        wtdir = next((self.data / "lmux" / "worktrees").iterdir())
        self.assertEqual(list(wtdir.iterdir()), [])
        self.assertEqual(self.client.assert_ok("task.list")["tasks"], [])
        self.assertEqual(_git("branch", "--list", "lmux/*", cwd=self.repo), "")


class TestTaskSetupScript(_TaskCliHarness):
    """.lmux/setup.sh runs in a new worktree only once approved (by hash)."""

    SCRIPT = ('#!/bin/sh\nprintf "%s|%s|%s|%s\\n" "$LMUX_TASK_NAME" "$LMUX_TASK_BRANCH" '
              '"$LMUX_REPO" "$PWD" > .setup-ran\n')

    def setUp(self):
        super().setUp()
        self.commit_script(self.SCRIPT)

    def commit_script(self, text):
        d = self.repo / ".lmux"
        d.mkdir(exist_ok=True)
        (d / "setup.sh").write_text(text)
        _git("add", ".lmux/setup.sh", cwd=self.repo)
        _git("commit", "-qm", "setup", cwd=self.repo)

    def ran(self, t):
        return Path(t["root"], ".setup-ran")

    def test_unapproved_script_is_skipped_off_a_terminal(self):
        r = self.task("new", "--name", "s1", "--command", "true", "--json")
        t = json.loads(r.stdout)
        self.assertIn("skipped .lmux/setup.sh: not approved", r.stderr)
        self.assertFalse(self.ran(t).exists())

    def test_trust_setup_runs_it_with_the_task_env_and_pins_it(self):
        r = self.task("new", "--name", "s2", "--command", "true", "--json", "--trust-setup")
        t = json.loads(r.stdout)
        name, branch, repo, pwd = self.ran(t).read_text().strip().split("|")
        self.assertEqual((name, branch, repo, pwd), ("s2", "lmux/s2", str(self.repo), t["root"]))
        # Pinned: the next task runs it without asking.
        t2 = json.loads(self.task("new", "--name", "s3", "--command", "true", "--json").stdout)
        self.assertTrue(self.ran(t2).exists())
        db = json.loads((self.data / "config" / "lmux" / "task_setup_trust.json").read_text())
        self.assertIn(str(self.repo), db)
        self.assertEqual(oct((self.data / "config" / "lmux" / "task_setup_trust.json")
                             .stat().st_mode & 0o777), "0o600")

    def test_a_changed_script_needs_approval_again(self):
        self.task("trust", "--yes")
        t = json.loads(self.task("new", "--name", "s4", "--command", "true", "--json").stdout)
        self.assertTrue(self.ran(t).exists())
        self.commit_script(self.SCRIPT + "echo changed\n")
        r = self.task("new", "--name", "s5", "--command", "true", "--json")
        self.assertIn("not approved", r.stderr)
        self.assertFalse(self.ran(json.loads(r.stdout)).exists())

    def test_no_setup_skips_an_approved_script(self):
        self.task("trust", "--yes")
        t = json.loads(self.task("new", "--name", "s6", "--command", "true", "--json",
                                 "--no-setup").stdout)
        self.assertFalse(self.ran(t).exists())

    def test_a_failing_script_leaves_nothing_behind(self):
        self.commit_script("#!/bin/sh\necho boom >&2\nexit 3\n")
        r = self.task("new", "--name", "s7", "--command", "true", "--trust-setup", check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("failed (exit 3)", r.stderr)
        self.assertEqual(self.worktree_list(), [str(self.repo)])
        self.assertEqual(_git("branch", "--list", "lmux/s7", cwd=self.repo), "")
        self.assertEqual(self.client.assert_ok("task.list")["tasks"], [])

    def test_trust_command_shows_pins_and_revokes(self):
        r = self.task("trust", check=False)
        self.assertEqual(r.returncode, 1)
        self.assertIn("LMUX_TASK_NAME", r.stdout)      # the script is shown
        self.assertIn("--yes", r.stderr)
        self.assertIn("approved", self.task("trust", "--yes").stdout)
        self.assertIn("is approved", self.task("trust").stdout)
        self.assertIn("revoked", self.task("trust", "--revoke").stdout)
        self.assertEqual(self.task("trust", check=False).returncode, 1)
class TestTaskReview(_TaskCliHarness):
    """`lmux task diff/commit/push/pr/open`."""

    def setUp(self):
        super().setUp()
        self.t = self.new("rev")
        self.root = Path(self.t["root"])

    def test_diff_covers_commits_and_uncommitted_work(self):
        (self.root / "a.txt").write_text("committed\n")
        _git("add", "a.txt", cwd=self.root)
        _git("commit", "-qm", "a", cwd=self.root)
        (self.root / "README").write_text("changed\n")
        (self.root / "new.txt").write_text("untracked\n")
        out = self.task("diff", "rev", "--stat").stdout
        self.assertIn("a.txt", out)
        self.assertIn("README", out)
        self.assertIn("untracked (1): new.txt", out)
        # Inside the worktree the name can be left out.
        names = self.task("diff", "--name-only", cwd=self.root).stdout.split()
        self.assertEqual(sorted(n for n in names if n.endswith("txt") or n == "README")[:2],
                         ["README", "a.txt"])

    def test_diff_outside_a_task_needs_a_name(self):
        r = self.task("diff", check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("name the task", r.stderr)

    def test_diff_pane_opens_in_the_task_workspace(self):
        ws = str(self.t["workspace_id"])
        before = len(self.client.assert_ok("pane.list", {"workspace_id": ws})["panes"])
        self.assertIn("opened in pane", self.task("diff", "rev", "--pane").stdout)
        after = len(self.client.assert_ok("pane.list", {"workspace_id": ws})["panes"])
        self.assertEqual(after, before + 1)

    def test_commit_takes_everything_or_only_staged(self):
        r = self.task("commit", "rev", "-m", "nothing", check=False)
        self.assertIn("nothing to commit", r.stderr)
        (self.root / "x.txt").write_text("x")
        (self.root / "y.txt").write_text("y")
        _git("add", "x.txt", cwd=self.root)
        self.task("commit", "rev", "-m", "only x", "--staged")
        self.assertEqual(_git("show", "--name-only", "--format=", "HEAD", cwd=self.root), "x.txt")
        out = self.task("commit", "-m", "the rest", cwd=self.root).stdout
        self.assertIn("committed 1 file(s)", out)
        self.assertEqual(_git("status", "--porcelain", cwd=self.root), "")

    def _remote(self):
        bare = Path(tempfile.mkdtemp(prefix="lmux-remote-")).resolve()
        self.addCleanup(shutil.rmtree, bare, True)
        _git("init", "-q", "--bare", cwd=bare)
        _git("remote", "add", "origin", str(bare), cwd=self.repo)
        return bare

    def test_push(self):
        r = self.task("push", "rev", check=False)
        self.assertIn("no remote named origin", r.stderr)
        bare = self._remote()
        _git("commit", "-q", "--allow-empty", "-m", "w", cwd=self.root)
        self.task("push", "rev")
        self.assertEqual(_git("rev-parse", "lmux/rev", cwd=bare),
                         _git("rev-parse", "HEAD", cwd=self.root))

    def _fake_gh(self):
        bindir = Path(tempfile.mkdtemp(prefix="lmux-gh-")).resolve()
        self.addCleanup(shutil.rmtree, bindir, True)
        log = bindir / "gh-args.json"
        gh = bindir / "gh"
        gh.write_text("#!/usr/bin/env python3\nimport json, os, sys\n"
                      f"json.dump({{'argv': sys.argv[1:], 'cwd': os.getcwd()}}, "
                      f"open({str(log)!r}, 'w'))\nprint('https://example.invalid/pr/1')\n")
        gh.chmod(0o755)
        return {"PATH": f"{bindir}:{os.environ['PATH']}"}, log

    def test_pr_pushes_then_calls_gh(self):
        bare = self._remote()
        _git("commit", "-q", "--allow-empty", "-m", "feature", cwd=self.root)
        env, log = self._fake_gh()
        r = self.task("pr", "rev", "--title", "Add it", "--body", "Why", "--draft", env_extra=env)
        self.assertIn("https://example.invalid/pr/1", r.stdout)
        call = json.loads(log.read_text())
        self.assertEqual(call["argv"], ["pr", "create", "--base", "main", "--head", "lmux/rev",
                                        "--title", "Add it", "--body", "Why", "--draft"])
        self.assertEqual(call["cwd"], str(self.root))
        self.assertEqual(_git("rev-parse", "lmux/rev", cwd=bare),
                         _git("rev-parse", "HEAD", cwd=self.root))
        self.task("pr", "rev", "--no-push", env_extra=env)
        self.assertIn("--fill", json.loads(log.read_text())["argv"])

    def test_pr_refuses_uncommitted_work_and_a_commit_base(self):
        self._remote()
        env, log = self._fake_gh()
        (self.root / "wip.txt").write_text("x")
        r = self.task("pr", "rev", env_extra=env, check=False)
        self.assertIn("uncommitted", r.stderr)
        self.assertFalse(log.exists())
        sha = _git("rev-parse", "HEAD", cwd=self.repo)
        t2 = self.new("frommsha", base=sha)
        r = self.task("pr", t2["name"], env_extra=env, check=False)
        self.assertIn("pass --base", r.stderr)

    def test_open_switches_workspace(self):
        self.client.workspace_create(_unique("elsewhere"))
        self.task("open", "rev")
        cur = self.client.assert_ok("workspace.current")
        self.assertEqual(cur.get("id"), self.t["workspace_id"])


class TestTaskStatus(_TaskCliHarness):
    """Ports per workspace, and `lmux task status` / `list --pr`."""

    def _ws_ports(self, ws):
        return next(w for w in self.client.assert_ok("workspace.list")["workspaces"]
                    if w["id"] == ws)["ports"]

    def test_ports_belong_to_the_workspace_whose_pane_listens(self):
        port = _free_tcp_port()
        # A listener outside lmux must not show up in any workspace.
        outside = socket.socket()
        outside.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        outside.bind(("127.0.0.1", 0))
        outside.listen()
        self.addCleanup(outside.close)
        server = (f"exec {shlex.quote(sys.executable)} -m http.server {port} "
                  "--bind 127.0.0.1")
        t = self.new("web", command=server)
        quiet = self.new("quiet")
        deadline = time.time() + 10
        while time.time() < deadline and self._ws_ports(t["workspace_id"]) != [port]:
            time.sleep(0.3)
        self.assertEqual(self._ws_ports(t["workspace_id"]), [port])
        self.assertEqual(self._ws_ports(quiet["workspace_id"]), [])
        self.assertEqual(self.client.assert_ok("task.get", {"name": "web"})["ports"], [port])
        self.assertIn(f":{port}", self.task("list").stdout)
        self.assertIn(f"ports     {port}", self.task("status", "web").stdout)
        self.assertNotIn(outside.getsockname()[1], self._ws_ports(t["workspace_id"]))
        self.task("rm", "web", "--force")

    def _fake_gh(self, payload):
        bindir = Path(tempfile.mkdtemp(prefix="lmux-gh-")).resolve()
        self.addCleanup(shutil.rmtree, bindir, True)
        gh = bindir / "gh"
        gh.write_text("#!/usr/bin/env python3\nimport json, sys\n"
                      "if sys.argv[1:3] == ['pr', 'view'] and sys.argv[3] == 'lmux/st':\n"
                      f"    print(json.dumps({payload!r}))\n"
                      "else:\n    sys.exit(1)\n")
        gh.chmod(0o755)
        return {"PATH": f"{bindir}:{os.environ['PATH']}"}

    def test_status_and_list_show_the_pr_and_checks(self):
        self.new("st")
        self.new("nopr")
        env = self._fake_gh({
            "number": 42, "state": "OPEN", "url": "https://example.invalid/pr/42",
            "isDraft": True, "reviewDecision": "REVIEW_REQUIRED",
            "statusCheckRollup": [{"conclusion": "SUCCESS"}, {"conclusion": "FAILURE"},
                                  {"state": "PENDING"}, {"conclusion": "SKIPPED"}]})
        out = self.task("status", "st", env_extra=env).stdout
        self.assertIn("#42 open (draft), review review required: https://example.invalid/pr/42", out)
        self.assertIn("2 passed, 1 failed, 1 pending", out)
        rows = {r["name"]: r for r in json.loads(self.task("list", "--pr", "--json",
                                                           env_extra=env).stdout)}
        self.assertEqual(rows["st"]["pr"]["number"], 42)
        self.assertIsNone(rows["nopr"]["pr"])
        listing = self.task("list", "--pr", env_extra=env).stdout
        self.assertIn("PR #42 draft ✗", listing)
        # Without --pr, gh is not called at all.
        self.assertNotIn("PR #", self.task("list", env_extra=env).stdout)

    def test_status_inside_the_worktree_without_a_pr(self):
        t = self.new("plain")
        Path(t["root"], "x").write_text("x")
        env = self._fake_gh({})   # answers only for lmux/st: no PR for this branch
        out = self.task("status", cwd=t["root"], env_extra=env).stdout
        self.assertIn("plain", out)
        self.assertIn("changes   1", out)
        self.assertIn("PR        none", out)

if __name__ == "__main__":
    # Clean up leftover test sockets — only the dead ones (#38): never
    # unlink a socket that still answers, it may belong to a live runner.
    _cleanup_stale_integration_sockets()

    unittest.main(verbosity=2)
