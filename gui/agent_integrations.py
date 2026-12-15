"""Install, inspect and remove lmux's state hooks in AI coding agents.

Each agent reports its own state to lmux (working, blocked, idle, done,
failed) through `lmux agent report`, run from the agent's hook or plugin
system. This module writes those hooks into each agent's own config:

    Claude Code  ~/.claude/settings.json      "hooks" (JSON, command hooks)
    Codex        ~/.codex/hooks.json          "hooks" (JSON, command hooks)
    Gemini CLI   ~/.gemini/settings.json      "hooks" (JSON, command hooks)
    OpenCode     ~/.config/opencode/plugins/lmux-agent-state.js  (plugin)
    pi           ~/.pi/agent/extensions/lmux-agent-state.js      (extension)

Every change is shown as a diff first, the original file is backed up next
to it, and the write is atomic. `uninstall` removes only lmux's own entries
and leaves everything else in the file as it was; a plugin file is removed
only if it carries lmux's marker line.

The hook commands do nothing outside an lmux pane ($LMUX_PANE_ID unset), and
they always exit 0 with no output, so they can never block or confuse the
agent.

Run as a script: python3 agent_integrations.py {status,diff,install,uninstall}
[AGENT ...] [--yes] [--lmux PATH]. `lmux agent-hooks ...` runs it for you.
"""

from __future__ import annotations

import argparse
import copy
import difflib
import json
import os
import shlex
import shutil
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

# Hook event -> (lmux state, extra report flags). The state machine is in the
# daemon (src/core/agent_state.c); this is only each agent's vocabulary.
CLAUDE_EVENTS = {
    "SessionStart": "idle",
    "UserPromptSubmit": "working",
    "PreToolUse": "working",
    "PermissionRequest": "blocked",
    "PostToolUse": "working",
    "Stop": "idle",
    "StopFailure": "failed",
    "SessionEnd": "done",
}
# Notification is split by matcher: only a permission prompt means blocked.
CLAUDE_NOTIFICATION_MATCHERS = {
    "permission_prompt": "blocked",
    "idle_prompt": "idle",
}

# Codex rejects unknown event names in hooks.json (deny_unknown_fields), so
# list only events it defines.
CODEX_EVENTS = {
    "SessionStart": "idle",
    "UserPromptSubmit": "working",
    "PreToolUse": "working",
    "PermissionRequest": "blocked",
    "PostToolUse": "working",
    "Stop": "idle",
    "Interrupt": "idle",
    "SessionEnd": "done",
}

GEMINI_EVENTS = {
    "SessionStart": "idle",
    "BeforeAgent": "working",
    "BeforeTool": "working",
    "AfterTool": "working",
    "AfterAgent": "idle",
    "SessionEnd": "done",
}
GEMINI_NOTIFICATION_MATCHERS = {
    "ToolPermission": "blocked",
}


def report_command(lmux: str, agent: str, state: str) -> str:
    """The shell command a hook runs. A no-op outside an lmux pane."""
    cmd = f"{shlex.quote(lmux)} agent report {state} --agent {agent} --from-stdin"
    return f'[ -z "$LMUX_PANE_ID" ] || {cmd} >/dev/null 2>&1 || true'


def decide_command(lmux: str, agent: str, state: str) -> str:
    """The PermissionRequest hook: reports like report_command, then, only
    while `lmux away` is on, waits for an answer from `lmux approvals` or the
    phone and prints it as the hook's decision. Its stdout is the decision, so
    it is not discarded; with no answer it prints nothing and the agent shows
    its own dialog."""
    cmd = f"{shlex.quote(lmux)} agent report {state} --agent {agent} --from-stdin --decide"
    return f'[ -z "$LMUX_PANE_ID" ] || {cmd} 2>/dev/null || true'


def is_lmux_command(command: object, agent: str) -> bool:
    """True for a hook command this module wrote for `agent`."""
    return (isinstance(command, str) and " agent report " in command
            and f"--agent {agent} " in command and "LMUX_PANE_ID" in command)


@dataclass
class JsonHooksAgent:
    """An agent whose hooks live in a JSON file:
    {"hooks": {Event: [{"matcher": str?, "hooks": [{"type": "command", ...}]}]}}"""

    key: str                      # agent name passed to `lmux agent report`
    title: str
    path: Callable[[], Path]
    binary: str
    events: dict[str, str]
    notification: dict[str, str] = field(default_factory=dict)
    timeout: int = 5              # in the agent's own unit
    note: str = ""
    # Events whose hook waits for an approval answer, with their timeout.
    decide: dict[str, int] = field(default_factory=dict)

    def handler(self, lmux: str, state: str, event: str = "") -> dict:
        if event in self.decide:
            return {"type": "command", "command": decide_command(lmux, self.key, state),
                    "timeout": self.decide[event]}
        return {"type": "command", "command": report_command(lmux, self.key, state),
                "timeout": self.timeout}

    def wanted(self, lmux: str) -> dict[str, list]:
        """The matcher groups lmux adds, by event."""
        out: dict[str, list] = {}
        for event, state in self.events.items():
            out[event] = [{"hooks": [self.handler(lmux, state, event)]}]
        if self.notification:
            out["Notification"] = [{"matcher": m, "hooks": [self.handler(lmux, s)]}
                                   for m, s in self.notification.items()]
        return out

    def strip(self, doc: dict) -> dict:
        """A copy of `doc` without any lmux hook for this agent."""
        doc = copy.deepcopy(doc)
        hooks = doc.get("hooks")
        if not isinstance(hooks, dict):
            return doc
        for event in list(hooks):
            groups = hooks[event]
            if not isinstance(groups, list):
                continue
            kept_groups = []
            for g in groups:
                if isinstance(g, dict) and isinstance(g.get("hooks"), list):
                    inner = [h for h in g["hooks"]
                             if not (isinstance(h, dict) and is_lmux_command(h.get("command"), self.key))]
                    if not inner and g["hooks"]:
                        continue  # the group held only lmux hooks
                    g = dict(g, hooks=inner)
                kept_groups.append(g)
            if kept_groups:
                hooks[event] = kept_groups
            else:
                del hooks[event]
        if not hooks:
            del doc["hooks"]
        return doc

    def with_hooks(self, doc: dict, lmux: str) -> dict:
        doc = self.strip(doc)
        hooks = doc.setdefault("hooks", {})
        for event, groups in self.wanted(lmux).items():
            hooks.setdefault(event, []).extend(groups)
        return doc

    def plan_install(self, lmux: str) -> "Plan":
        return _json_plan_install(self, lmux)

    def plan_uninstall(self) -> "Plan":
        return _json_plan_uninstall(self)

    def state(self) -> str:
        return _json_state(self)

    def installed_events(self, doc: dict) -> set[str]:
        found = set()
        for event, groups in (doc.get("hooks") or {}).items():
            for g in groups if isinstance(groups, list) else []:
                for h in (g.get("hooks") or []) if isinstance(g, dict) else []:
                    if isinstance(h, dict) and is_lmux_command(h.get("command"), self.key):
                        # A hook from before approvals existed is out of date.
                        if event in self.decide and "--decide" not in h["command"]:
                            continue
                        found.add(event)
        return found


MARKER = "// lmux-managed:"

# OpenCode plugin (Bun runs it; node:child_process works there too). Events
# from OpenCode's schema: session.status {sessionID, status: {type: busy |
# retry | idle}}, session.idle, permission.asked {sessionID, permission,
# patterns}, permission.replied, session.error.
OPENCODE_PLUGIN = """\
// lmux-managed: written by `lmux agent-hooks install opencode`; removed by
// `lmux agent-hooks uninstall opencode`. Reports OpenCode's state to lmux.
import { execFile } from "node:child_process";

const LMUX = __LMUX__;

function report(state, reason, session) {
  const args = ["agent", "report", state, "--agent", "opencode"];
  if (reason) args.push("--reason", String(reason).slice(0, 250));
  if (session) args.push("--session", String(session));
  return new Promise((resolve) => execFile(LMUX, args, { timeout: 5000 }, () => resolve()));
}

export const LmuxAgentState = async () => {
  if (!process.env.LMUX_PANE_ID) return {};
  return {
    event: async ({ event }) => {
      const p = (event && event.properties) || {};
      switch (event && event.type) {
        case "session.status": {
          const t = p.status && p.status.type;
          if (t === "busy") return report("working", "", p.sessionID);
          if (t === "retry") return report("working", p.status.message, p.sessionID);
          if (t === "idle") return report("idle", "", p.sessionID);
          return;
        }
        case "session.idle":
          return report("idle", "", p.sessionID);
        case "permission.asked":
          return report("blocked", [p.permission, ...(p.patterns || [])].filter(Boolean).join(" "),
                        p.sessionID);
        case "permission.replied":
          return report("working", "", p.sessionID);
        case "session.error":
          return report("failed", p.error && (p.error.message || p.error.name), p.sessionID);
      }
    },
  };
};
"""

# pi extension (loaded with jiti; plain JS is accepted). Events from pi's
# extension docs: ui_prompt_* wrap a confirm/select/input waiting on the user,
# agent_settled is the final idle after a run.
PI_EXTENSION = """\
// lmux-managed: written by `lmux agent-hooks install pi`; removed by
// `lmux agent-hooks uninstall pi`. Reports pi's state to lmux.
const LMUX = __LMUX__;

export default function (pi) {
  if (!process.env.LMUX_PANE_ID) return;
  const report = async (state, reason) => {
    const args = ["agent", "report", state, "--agent", "pi"];
    if (reason) args.push("--reason", String(reason).slice(0, 250));
    try {
      await pi.exec(LMUX, args, { timeout: 5000 });
    } catch {
      // lmux being unreachable must never disturb pi.
    }
  };
  pi.on("session_start", () => report("idle"));
  pi.on("agent_start", () => report("working"));
  pi.on("turn_start", () => report("working"));
  pi.on("ui_prompt_start", (e) => report("blocked", (e && (e.title || e.kind)) || "waiting for input"));
  pi.on("ui_prompt_end", () => report("working"));
  pi.on("agent_settled", () => report("idle"));
  pi.on("session_shutdown", () => report("done"));
}
"""


@dataclass
class PluginFileAgent:
    """An agent extended by a code file lmux owns outright."""

    key: str
    title: str
    path: Callable[[], Path]
    binary: str
    template: str
    note: str = ""

    def render(self, lmux: str) -> str:
        return self.template.replace("__LMUX__", json.dumps(lmux))

    def _current(self) -> str:
        p = self.path()
        return p.read_text(encoding="utf-8") if p.exists() else ""

    def _ours(self, text: str) -> bool:
        return text.startswith(MARKER)

    def plan_install(self, lmux: str) -> "Plan":
        old = self._current()
        if old and not self._ours(old):
            raise ConfigError(f"{self.path()} exists and was not written by lmux; "
                              "move it away first")
        return Plan(self, self.path(), old, self.render(lmux))

    def plan_uninstall(self) -> "Plan":
        old = self._current()
        if not old or not self._ours(old):
            return Plan(self, self.path(), old, old)
        return Plan(self, self.path(), old, None)

    def state(self) -> str:
        old = self._current()
        if not old:
            return "not installed"
        return "installed" if self._ours(old) else "not installed (file is not lmux's)"


def _config_home() -> Path:
    return Path(os.environ.get("XDG_CONFIG_HOME") or _home() / ".config")


def _home() -> Path:
    return Path(os.environ.get("HOME") or Path.home())


def _codex_home() -> Path:
    return Path(os.environ.get("CODEX_HOME") or _home() / ".codex")


AGENTS: "dict[str, JsonHooksAgent | PluginFileAgent]" = {
    "claude": JsonHooksAgent(
        key="claude", title="Claude Code", binary="claude",
        path=lambda: _home() / ".claude" / "settings.json",
        events=CLAUDE_EVENTS, notification=CLAUDE_NOTIFICATION_MATCHERS,
        # Waits up to 590 s for an answer while away is on (seconds).
        decide={"PermissionRequest": 600}),
    "codex": JsonHooksAgent(
        key="codex", title="Codex", binary="codex",
        path=lambda: _codex_home() / "hooks.json",
        events=CODEX_EVENTS,
        note="Codex runs new hooks only after you trust them: open Codex and "
             "approve the lmux hooks when it asks (or in /hooks)."),
    "gemini": JsonHooksAgent(
        key="gemini", title="Gemini CLI", binary="gemini",
        path=lambda: _home() / ".gemini" / "settings.json",
        events=GEMINI_EVENTS, notification=GEMINI_NOTIFICATION_MATCHERS,
        timeout=5000),  # Gemini's timeout is in milliseconds
    "opencode": PluginFileAgent(
        key="opencode", title="OpenCode", binary="opencode",
        path=lambda: _config_home() / "opencode" / "plugins" / "lmux-agent-state.js",
        template=OPENCODE_PLUGIN),
    "pi": PluginFileAgent(
        key="pi", title="pi", binary="pi",
        path=lambda: _home() / ".pi" / "agent" / "extensions" / "lmux-agent-state.js",
        template=PI_EXTENSION),
}


class ConfigError(Exception):
    pass


def _load(path: Path) -> tuple[dict, str]:
    """(parsed document, original text). A missing file is an empty one."""
    if not path.exists():
        return {}, ""
    text = path.read_text(encoding="utf-8")
    if not text.strip():
        return {}, text
    try:
        doc = json.loads(text)
    except ValueError as e:
        raise ConfigError(f"{path} is not valid JSON ({e}); fix it by hand first") from e
    if not isinstance(doc, dict):
        raise ConfigError(f"{path} does not hold a JSON object")
    return doc, text


def _dump(doc: dict) -> str:
    return json.dumps(doc, indent=2, ensure_ascii=False) + "\n" if doc else ""


def _diff(path: Path, old: str, new: str) -> str:
    return "".join(difflib.unified_diff(
        old.splitlines(keepends=True), new.splitlines(keepends=True),
        fromfile=f"{path} (current)" if old else "/dev/null",
        tofile=f"{path} (with lmux)" if new else f"{path} (removed)"))


def _backup(path: Path) -> Path | None:
    """Copy `path` to <name>.lmux-backup-<time> next to it, if it exists."""
    if not path.exists():
        return None
    stamp = time.strftime("%Y%m%d-%H%M%S")
    backup = path.with_name(f"{path.name}.lmux-backup-{stamp}")
    n = 1
    while backup.exists():
        backup = path.with_name(f"{path.name}.lmux-backup-{stamp}-{n}")
        n += 1
    shutil.copy2(path, backup)
    return backup


def _write(path: Path, old: str, new: str) -> Path | None:
    """Back up the current file, then replace it atomically. Returns the backup."""
    path.parent.mkdir(parents=True, exist_ok=True)
    mode = path.stat().st_mode & 0o777 if path.exists() else 0o600
    backup = _backup(path)
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=f".{path.name}.")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(new)
        os.chmod(tmp, mode)
        os.replace(tmp, path)
    except BaseException:
        Path(tmp).unlink(missing_ok=True)
        raise
    return backup


@dataclass
class Plan:
    agent: "JsonHooksAgent | PluginFileAgent"
    path: Path
    old: str
    new: str | None          # None: delete the file

    @property
    def changed(self) -> bool:
        return self.old != self.new

    def diff(self) -> str:
        return _diff(self.path, self.old, self.new or "")

    def apply(self) -> Path | None:
        if self.new is None:
            backup = _backup(self.path)
            self.path.unlink()
            return backup
        return _write(self.path, self.old, self.new)


def _json_plan_install(agent: JsonHooksAgent, lmux: str) -> Plan:
    path = agent.path()
    doc, text = _load(path)
    new_doc = agent.with_hooks(doc, lmux)
    # Leave the file byte-for-byte alone when lmux's hooks are already there.
    new = text if new_doc == doc else _dump(new_doc)
    return Plan(agent, path, text, new)


def _json_plan_uninstall(agent: JsonHooksAgent) -> Plan:
    path = agent.path()
    doc, text = _load(path)
    new_doc = agent.strip(doc)
    if new_doc == doc:
        return Plan(agent, path, text, text)
    # An emptied file stays in place as "{}": the agent may expect it.
    return Plan(agent, path, text, _dump(new_doc) or "{}\n")


def _json_state(agent: JsonHooksAgent) -> str:
    doc, _ = _load(agent.path())
    found = agent.installed_events(doc)
    wanted = set(agent.events) | ({"Notification"} if agent.notification else set())
    if found >= wanted:
        return "installed"
    return "partial" if found else "not installed"


def plan_install(agent, lmux: str) -> Plan:
    return agent.plan_install(lmux)


def plan_uninstall(agent) -> Plan:
    return agent.plan_uninstall()


def status(agent) -> dict:
    try:
        state, error = agent.state(), None
    except ConfigError as e:
        state, error = "error", str(e)
    return {"agent": agent.key, "title": agent.title, "config": str(agent.path()),
            "state": state, "agent_on_path": shutil.which(agent.binary) is not None,
            "error": error}


def _select(names: list[str]) -> list[JsonHooksAgent]:
    if not names or names == ["all"]:
        return list(AGENTS.values())
    unknown = [n for n in names if n not in AGENTS]
    if unknown:
        raise SystemExit(f"unknown agent(s): {', '.join(unknown)} "
                         f"(known: {', '.join(AGENTS)})")
    return [AGENTS[n] for n in names]


def _default_lmux() -> str:
    found = shutil.which("lmux")
    return found or "lmux"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="lmux agent-hooks",
                                 description="Install lmux's state hooks into AI coding agents.")
    ap.add_argument("action", choices=["status", "diff", "install", "uninstall"])
    ap.add_argument("agents", nargs="*", help=f"any of: {', '.join(AGENTS)} (default: all)")
    ap.add_argument("--yes", "-y", action="store_true", help="apply without asking")
    ap.add_argument("--lmux", default=None, help="path of the lmux CLI the hooks run")
    ap.add_argument("--json", action="store_true", help="status as JSON")
    args = ap.parse_args(argv)
    agents = _select(args.agents)
    lmux = args.lmux or _default_lmux()

    if args.action == "status":
        rows = [status(a) for a in agents]
        if args.json:
            print(json.dumps(rows, indent=2))
        else:
            for r in rows:
                where = "" if r["agent_on_path"] else "  (agent not on PATH)"
                print(f"{r['title']:<12} {r['state']:<14} {r['config']}{where}")
                if r["error"]:
                    print(f"  {r['error']}")
        return 0

    plans = []
    for a in agents:
        try:
            plans.append(plan_install(a, lmux) if args.action in ("diff", "install")
                         else plan_uninstall(a))
        except ConfigError as e:
            print(f"lmux: {a.title}: {e}", file=sys.stderr)
            return 1
    todo = [p for p in plans if p.changed]
    for p in plans:
        if p.changed:
            sys.stdout.write(p.diff())
        else:
            print(f"{p.agent.title}: nothing to change ({p.path})")
    if args.action == "diff" or not todo:
        return 0
    if not args.yes:
        if not sys.stdin.isatty():
            print("lmux: not applied; rerun with --yes to apply", file=sys.stderr)
            return 1
        reply = input(f"Apply these changes to {len(todo)} file(s)? [y/N] ").strip().lower()
        if reply not in ("y", "yes"):
            print("Nothing changed.")
            return 1
    for p in todo:
        backup = p.apply()
        verb = "removed" if p.new is None else "wrote"
        print(f"{p.agent.title}: {verb} {p.path}" + (f" (backup: {backup})" if backup else ""))
        if args.action == "install" and p.agent.note:
            print(f"  {p.agent.note}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
