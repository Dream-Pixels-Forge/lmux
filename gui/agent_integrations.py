"""Install, inspect and remove lmux's state hooks in AI coding agents.

Each agent reports its own state to lmux (working, blocked, idle, done,
failed) through `lmux agent report`, run from the agent's hook or plugin
system. This module writes those hooks into each agent's own config:

    Claude Code  ~/.claude/settings.json      "hooks" (JSON, command hooks)
    Codex        ~/.codex/hooks.json          "hooks" (JSON, command hooks)
    Gemini CLI   ~/.gemini/settings.json      "hooks" (JSON, command hooks)

Every change is shown as a diff first, the original file is backed up next
to it, and the write is atomic. `uninstall` removes only lmux's own entries
and leaves everything else in the file as it was.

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

    def handler(self, lmux: str, state: str) -> dict:
        return {"type": "command", "command": report_command(lmux, self.key, state),
                "timeout": self.timeout}

    def wanted(self, lmux: str) -> dict[str, list]:
        """The matcher groups lmux adds, by event."""
        out: dict[str, list] = {}
        for event, state in self.events.items():
            out[event] = [{"hooks": [self.handler(lmux, state)]}]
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

    def installed_events(self, doc: dict) -> set[str]:
        found = set()
        for event, groups in (doc.get("hooks") or {}).items():
            for g in groups if isinstance(groups, list) else []:
                for h in (g.get("hooks") or []) if isinstance(g, dict) else []:
                    if isinstance(h, dict) and is_lmux_command(h.get("command"), self.key):
                        found.add(event)
        return found


def _home() -> Path:
    return Path(os.environ.get("HOME") or Path.home())


def _codex_home() -> Path:
    return Path(os.environ.get("CODEX_HOME") or _home() / ".codex")


AGENTS: dict[str, JsonHooksAgent] = {
    "claude": JsonHooksAgent(
        key="claude", title="Claude Code", binary="claude",
        path=lambda: _home() / ".claude" / "settings.json",
        events=CLAUDE_EVENTS, notification=CLAUDE_NOTIFICATION_MATCHERS),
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
        fromfile=f"{path} (current)", tofile=f"{path} (with lmux)" if new else f"{path} (removed)"))


def _write(path: Path, old: str, new: str) -> Path | None:
    """Back up the current file, then replace it atomically. Returns the backup."""
    path.parent.mkdir(parents=True, exist_ok=True)
    backup = None
    mode = 0o600
    if path.exists():
        mode = path.stat().st_mode & 0o777
        stamp = time.strftime("%Y%m%d-%H%M%S")
        backup = path.with_name(f"{path.name}.lmux-backup-{stamp}")
        n = 1
        while backup.exists():
            backup = path.with_name(f"{path.name}.lmux-backup-{stamp}-{n}")
            n += 1
        shutil.copy2(path, backup)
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
    agent: JsonHooksAgent
    path: Path
    old: str
    new: str

    @property
    def changed(self) -> bool:
        return self.old != self.new

    def diff(self) -> str:
        return _diff(self.path, self.old, self.new)


def plan_install(agent: JsonHooksAgent, lmux: str) -> Plan:
    path = agent.path()
    doc, text = _load(path)
    new_doc = agent.with_hooks(doc, lmux)
    # Leave the file byte-for-byte alone when lmux's hooks are already there.
    new = text if new_doc == doc else _dump(new_doc)
    return Plan(agent, path, text, new)


def plan_uninstall(agent: JsonHooksAgent) -> Plan:
    path = agent.path()
    doc, text = _load(path)
    new_doc = agent.strip(doc)
    if new_doc == doc:
        return Plan(agent, path, text, text)
    # An emptied file stays in place as "{}": the agent may expect it.
    return Plan(agent, path, text, _dump(new_doc) or "{}\n")


def status(agent: JsonHooksAgent) -> dict:
    path = agent.path()
    try:
        doc, _ = _load(path)
        found = agent.installed_events(doc)
        error = None
    except ConfigError as e:
        found, error = set(), str(e)
    wanted = set(agent.events) | ({"Notification"} if agent.notification else set())
    if error:
        state = "error"
    elif found >= wanted:
        state = "installed"
    elif found:
        state = "partial"
    else:
        state = "not installed"
    return {"agent": agent.key, "title": agent.title, "config": str(path),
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
        backup = _write(p.path, p.old, p.new)
        print(f"{p.agent.title}: wrote {p.path}" + (f" (backup: {backup})" if backup else ""))
        if args.action == "install" and p.agent.note:
            print(f"  {p.agent.note}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
