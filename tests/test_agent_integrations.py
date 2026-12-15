#!/usr/bin/env python3
"""Unit tests for gui/agent_integrations.py (no daemon, no GTK).

Every test runs against a throwaway $HOME, so the developer's real agent
configs are never read or written.
"""

import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "gui"))
import agent_integrations as ai  # noqa: E402

LMUX = "/opt/lmux/bin/lmux"


class _Home(unittest.TestCase):
    def setUp(self):
        self.home = Path(tempfile.mkdtemp(prefix="lmux-ai-home-"))
        self._old = {k: os.environ.get(k) for k in ("HOME", "CODEX_HOME", "XDG_CONFIG_HOME")}
        os.environ["HOME"] = str(self.home)
        os.environ.pop("CODEX_HOME", None)
        os.environ.pop("XDG_CONFIG_HOME", None)

    def tearDown(self):
        for k, v in self._old.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        import shutil
        shutil.rmtree(self.home, ignore_errors=True)

    def run_main(self, *argv):
        out = io.StringIO()
        with redirect_stdout(out):
            rc = ai.main([*argv, "--lmux", LMUX])
        return rc, out.getvalue()

    def cfg(self, agent):
        return ai.AGENTS[agent].path()

    def write_cfg(self, agent, doc):
        p = self.cfg(agent)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json.dumps(doc, indent=2) + "\n")
        return p


class TestApprovalHook(_Home):
    """Phase 5.3a: Claude Code's PermissionRequest hook can carry a decision."""

    def test_claude_permission_hook_decides_and_keeps_stdout(self):
        rc, out = self.run_main("install", "claude", "--yes")
        self.assertEqual(rc, 0, out)
        doc = json.loads(self.cfg("claude").read_text())
        h = doc["hooks"]["PermissionRequest"][0]["hooks"][0]
        self.assertIn("--decide", h["command"])
        self.assertNotIn(" >/dev/null", h["command"])   # stdout is the decision
        self.assertEqual(h["timeout"], 600)
        other = doc["hooks"]["PreToolUse"][0]["hooks"][0]
        self.assertNotIn("--decide", other["command"])
        self.assertIn(">/dev/null", other["command"])
        self.assertEqual(ai.status(ai.AGENTS["claude"])["state"], "installed")

    def test_other_agents_do_not_decide(self):
        for agent in ("codex", "gemini"):
            rc, out = self.run_main("install", agent, "--yes")
            self.assertEqual(rc, 0, out)
            self.assertNotIn("--decide", self.cfg(agent).read_text())

    def test_hook_from_before_approvals_is_partial_until_reinstalled(self):
        a = ai.AGENTS["claude"]
        old = a.with_hooks({}, LMUX)
        old["hooks"]["PermissionRequest"][0]["hooks"][0]["command"] = \
            ai.report_command(LMUX, "claude", "blocked")
        self.write_cfg("claude", old)
        self.assertEqual(ai.status(a)["state"], "partial")
        rc, _ = self.run_main("install", "claude", "--yes")
        self.assertEqual(rc, 0)
        self.assertEqual(ai.status(a)["state"], "installed")
        hooks = json.loads(self.cfg("claude").read_text())["hooks"]["PermissionRequest"]
        self.assertEqual(len(hooks), 1)   # the old hook was replaced, not kept


class TestInstall(_Home):
    def test_install_into_missing_file_creates_it(self):
        rc, out = self.run_main("install", "claude", "--yes")
        self.assertEqual(rc, 0, out)
        doc = json.loads(self.cfg("claude").read_text())
        self.assertEqual(set(doc["hooks"]),
                         set(ai.CLAUDE_EVENTS) | {"Notification"})
        cmd = doc["hooks"]["PermissionRequest"][0]["hooks"][0]["command"]
        self.assertIn(f"{LMUX} agent report blocked --agent claude --from-stdin", cmd)
        matchers = [g["matcher"] for g in doc["hooks"]["Notification"]]
        self.assertEqual(sorted(matchers), ["idle_prompt", "permission_prompt"])
        self.assertEqual(self.cfg("claude").stat().st_mode & 0o777, 0o600)

    def test_install_keeps_existing_settings_and_hooks(self):
        mine = {"type": "command", "command": "~/bin/my-stop-hook.sh"}
        self.write_cfg("claude", {
            "model": "opus",
            "permissions": {"allow": ["Bash(ls:*)"]},
            "hooks": {"Stop": [{"hooks": [mine]}],
                      "PreToolUse": [{"matcher": "Write", "hooks": [mine]}]},
        })
        rc, _ = self.run_main("install", "claude", "--yes")
        self.assertEqual(rc, 0)
        doc = json.loads(self.cfg("claude").read_text())
        self.assertEqual(doc["model"], "opus")
        self.assertEqual(doc["permissions"], {"allow": ["Bash(ls:*)"]})
        self.assertEqual(doc["hooks"]["Stop"][0], {"hooks": [mine]})
        self.assertEqual(doc["hooks"]["PreToolUse"][0], {"matcher": "Write", "hooks": [mine]})
        self.assertEqual(len(doc["hooks"]["Stop"]), 2)

    def test_install_backs_up_the_original(self):
        p = self.write_cfg("claude", {"model": "opus"})
        original = p.read_text()
        rc, out = self.run_main("install", "claude", "--yes")
        self.assertEqual(rc, 0)
        backups = list(p.parent.glob("settings.json.lmux-backup-*"))
        self.assertEqual(len(backups), 1, out)
        self.assertEqual(backups[0].read_text(), original)
        self.assertIn(str(backups[0]), out)

    def test_install_twice_changes_nothing(self):
        self.run_main("install", "claude", "--yes")
        before = self.cfg("claude").read_text()
        rc, out = self.run_main("install", "claude", "--yes")
        self.assertEqual(rc, 0)
        self.assertIn("nothing to change", out)
        self.assertEqual(self.cfg("claude").read_text(), before)
        self.assertEqual(len(list(self.cfg("claude").parent.glob("*.lmux-backup-*"))), 0)

    def test_reinstall_with_new_lmux_path_replaces_not_duplicates(self):
        self.run_main("install", "claude", "--yes")
        out = io.StringIO()
        with redirect_stdout(out):
            ai.main(["install", "claude", "--yes", "--lmux", "/usr/bin/lmux"])
        doc = json.loads(self.cfg("claude").read_text())
        stop = doc["hooks"]["Stop"]
        self.assertEqual(len(stop), 1)
        self.assertIn("/usr/bin/lmux agent report", stop[0]["hooks"][0]["command"])

    def test_diff_writes_nothing(self):
        rc, out = self.run_main("diff", "claude")
        self.assertEqual(rc, 0)
        self.assertIn("+++", out)
        self.assertIn("agent report working", out)
        self.assertFalse(self.cfg("claude").exists())

    def test_install_without_yes_off_a_tty_does_not_write(self):
        stdin = sys.stdin
        sys.stdin = io.StringIO("")
        try:
            rc, _ = self.run_main("install", "claude")
        finally:
            sys.stdin = stdin
        self.assertEqual(rc, 1)
        self.assertFalse(self.cfg("claude").exists())

    def test_invalid_json_is_refused_and_left_alone(self):
        p = self.cfg("claude")
        p.parent.mkdir(parents=True)
        p.write_text("{ not json")
        rc, _ = self.run_main("install", "claude", "--yes")
        self.assertEqual(rc, 1)
        self.assertEqual(p.read_text(), "{ not json")

    def test_codex_uses_codex_home_and_only_known_events(self):
        codex_home = self.home / "elsewhere"
        os.environ["CODEX_HOME"] = str(codex_home)
        rc, _ = self.run_main("install", "codex", "--yes")
        self.assertEqual(rc, 0)
        doc = json.loads((codex_home / "hooks.json").read_text())
        # Codex's hooks.json rejects unknown event names.
        known = {"PreModelRequest", "PostModelRequest", "PreToolUse", "PermissionRequest",
                 "PostToolUse", "PreCompact", "PostCompact", "SessionStart", "SessionEnd",
                 "UserPromptSubmit", "SubagentStart", "SubagentStop", "Stop", "Interrupt"}
        self.assertLessEqual(set(doc["hooks"]), known)
        self.assertNotIn("Notification", doc["hooks"])

    def test_gemini_timeout_is_milliseconds(self):
        self.run_main("install", "gemini", "--yes")
        doc = json.loads(self.cfg("gemini").read_text())
        h = doc["hooks"]["AfterAgent"][0]["hooks"][0]
        self.assertEqual(h["timeout"], 5000)
        self.assertEqual(doc["hooks"]["Notification"][0]["matcher"], "ToolPermission")

    def test_unknown_agent_is_an_error(self):
        with self.assertRaises(SystemExit):
            ai.main(["install", "nope", "--yes"])


class TestUninstall(_Home):
    def test_uninstall_restores_the_users_content(self):
        mine = {"type": "command", "command": "~/bin/my-stop-hook.sh"}
        original = {"model": "opus", "hooks": {"Stop": [{"hooks": [mine]}]}}
        self.write_cfg("claude", original)
        self.run_main("install", "claude", "--yes")
        rc, _ = self.run_main("uninstall", "claude", "--yes")
        self.assertEqual(rc, 0)
        self.assertEqual(json.loads(self.cfg("claude").read_text()), original)

    def test_uninstall_of_lmux_only_file_leaves_empty_object(self):
        self.run_main("install", "gemini", "--yes")
        self.run_main("uninstall", "gemini", "--yes")
        self.assertEqual(json.loads(self.cfg("gemini").read_text()), {})

    def test_uninstall_keeps_other_hooks_in_a_shared_group(self):
        lmux_hook = ai.AGENTS["claude"].handler(LMUX, "idle")
        mine = {"type": "command", "command": "notify-send done"}
        self.write_cfg("claude", {"hooks": {"Stop": [{"hooks": [mine, lmux_hook]}]}})
        self.run_main("uninstall", "claude", "--yes")
        doc = json.loads(self.cfg("claude").read_text())
        self.assertEqual(doc, {"hooks": {"Stop": [{"hooks": [mine]}]}})

    def test_uninstall_leaves_other_agents_hooks(self):
        # A hook another lmux agent adapter wrote is not this agent's to remove.
        other = ai.AGENTS["codex"].handler(LMUX, "idle")
        self.write_cfg("claude", {"hooks": {"Stop": [{"hooks": [other]}]}})
        rc, out = self.run_main("uninstall", "claude", "--yes")
        self.assertEqual(rc, 0)
        self.assertIn("nothing to change", out)

    def test_uninstall_when_not_installed_is_a_no_op(self):
        rc, out = self.run_main("uninstall", "--yes")
        self.assertEqual(rc, 0)
        self.assertEqual(out.count("nothing to change"), len(ai.AGENTS))
        for a in ai.AGENTS:
            self.assertFalse(self.cfg(a).exists())


class TestPluginFiles(_Home):
    def test_install_writes_plugin_with_marker_and_lmux_path(self):
        rc, out = self.run_main("install", "opencode", "pi", "--yes")
        self.assertEqual(rc, 0, out)
        oc = self.home / ".config/opencode/plugins/lmux-agent-state.js"
        pi = self.home / ".pi/agent/extensions/lmux-agent-state.js"
        for p in (oc, pi):
            text = p.read_text()
            self.assertTrue(text.startswith(ai.MARKER), p)
            self.assertIn(f'const LMUX = "{LMUX}";', text)
            self.assertNotIn("__LMUX__", text)
        self.assertIn("permission.asked", oc.read_text())
        self.assertIn('pi.on("ui_prompt_start"', pi.read_text())

    def test_opencode_follows_xdg_config_home(self):
        os.environ["XDG_CONFIG_HOME"] = str(self.home / "xdg")
        self.run_main("install", "opencode", "--yes")
        self.assertTrue((self.home / "xdg/opencode/plugins/lmux-agent-state.js").exists())

    def test_lmux_path_is_a_safe_js_string(self):
        text = ai.AGENTS["pi"].render('/opt/a"b\\c/lmux')
        self.assertIn('const LMUX = "/opt/a\\"b\\\\c/lmux";', text)

    def test_install_twice_changes_nothing(self):
        self.run_main("install", "pi", "--yes")
        rc, out = self.run_main("install", "pi", "--yes")
        self.assertEqual(rc, 0)
        self.assertIn("nothing to change", out)

    def test_a_foreign_file_is_never_overwritten(self):
        p = ai.AGENTS["pi"].path()
        p.parent.mkdir(parents=True)
        p.write_text("export default function (pi) {}\n")
        rc, _ = self.run_main("install", "pi", "--yes")
        self.assertEqual(rc, 1)
        self.assertEqual(p.read_text(), "export default function (pi) {}\n")
        rc, out = self.run_main("uninstall", "pi", "--yes")
        self.assertEqual(rc, 0)
        self.assertTrue(p.exists())
        self.assertIn("not lmux's", ai.status(ai.AGENTS["pi"])["state"])

    def test_uninstall_removes_the_file_and_keeps_a_backup(self):
        self.run_main("install", "opencode", "--yes")
        p = ai.AGENTS["opencode"].path()
        written = p.read_text()
        rc, out = self.run_main("uninstall", "opencode", "--yes")
        self.assertEqual(rc, 0, out)
        self.assertFalse(p.exists())
        backups = list(p.parent.glob("lmux-agent-state.js.lmux-backup-*"))
        self.assertEqual([b.read_text() for b in backups], [written])
        self.assertIn("removed", out)


class TestStatus(_Home):
    def test_status_reports_each_state(self):
        self.run_main("install", "claude", "--yes")
        doc = json.loads(self.cfg("claude").read_text())
        del doc["hooks"]["Stop"]
        self.cfg("claude").write_text(json.dumps(doc))
        p = self.cfg("gemini")
        p.parent.mkdir(parents=True)
        p.write_text("[")
        rows = {r["agent"]: r for r in (ai.status(a) for a in ai.AGENTS.values())}
        self.assertEqual(rows["claude"]["state"], "partial")
        self.assertEqual(rows["codex"]["state"], "not installed")
        self.assertEqual(rows["gemini"]["state"], "error")
        self.run_main("install", "codex", "--yes")
        self.assertEqual(ai.status(ai.AGENTS["codex"])["state"], "installed")


class TestHookCommand(unittest.TestCase):
    def test_outside_lmux_it_is_a_silent_no_op(self):
        cmd = ai.report_command("/nonexistent/lmux", "claude", "working")
        env = {k: v for k, v in os.environ.items() if k != "LMUX_PANE_ID"}
        r = subprocess.run(["sh", "-c", cmd], input="{}", capture_output=True, text=True, env=env)
        self.assertEqual((r.returncode, r.stdout, r.stderr), (0, "", ""))

    def test_a_failing_lmux_never_fails_the_hook(self):
        cmd = ai.report_command("/nonexistent/lmux", "claude", "working")
        env = dict(os.environ, LMUX_PANE_ID="1")
        r = subprocess.run(["sh", "-c", cmd], input="{}", capture_output=True, text=True, env=env)
        self.assertEqual((r.returncode, r.stdout, r.stderr), (0, "", ""))

    def test_paths_with_spaces_are_quoted(self):
        cmd = ai.report_command("/opt/my apps/lmux", "claude", "idle")
        self.assertIn("'/opt/my apps/lmux' agent report idle", cmd)
        self.assertTrue(ai.is_lmux_command(cmd, "claude"))
        self.assertFalse(ai.is_lmux_command(cmd, "codex"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
