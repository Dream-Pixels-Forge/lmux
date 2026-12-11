"""A stand-in for Claude Code, Codex or Gemini CLI that runs their hooks.

It reads the hooks lmux installed into the agent's config under $HOME and
fires a scripted session through them the way the real agent does: each
command hook runs through `sh -c` with the event's JSON payload on stdin.

    python3 fake_agent.py claude|codex|gemini [--pause SECONDS] [--exit N]

The session: start, prompt, a tool, a permission prompt, the tool after
approval, end of turn, end of session. Between steps it pauses so a test
can watch each state change arrive.
"""

import json
import os
import subprocess
import sys
import time
from pathlib import Path

SESSION = "fake-session-1"

# (event, matcher value or None, payload extras) per agent, in order.
SCRIPTS = {
    "claude": [
        ("SessionStart", None, {"source": "startup"}),
        ("UserPromptSubmit", None, {"prompt": "fix the bug"}),
        ("PreToolUse", "Bash", {"tool_name": "Bash"}),
        ("PermissionRequest", "Bash", {"tool_name": "Bash"}),
        ("Notification", "permission_prompt",
         {"message": "Claude needs your permission to use Bash",
          "notification_type": "permission_prompt"}),
        ("PostToolUse", "Bash", {"tool_name": "Bash"}),
        ("Stop", None, {"stop_hook_active": False}),
        ("SessionEnd", None, {"reason": "exit"}),
    ],
    "codex": [
        ("SessionStart", None, {"source": "startup"}),
        ("UserPromptSubmit", None, {"prompt": "fix the bug"}),
        ("PreToolUse", "shell", {"tool_name": "shell"}),
        ("PermissionRequest", "shell", {"tool_name": "shell"}),
        ("PostToolUse", "shell", {"tool_name": "shell"}),
        ("Stop", None, {}),
        ("SessionEnd", None, {}),
    ],
    "gemini": [
        ("SessionStart", None, {"source": "startup"}),
        ("BeforeAgent", None, {"prompt": "fix the bug"}),
        ("BeforeTool", "run_shell_command", {"tool_name": "run_shell_command"}),
        ("Notification", "ToolPermission",
         {"notification_type": "ToolPermission", "message": "Allow run_shell_command?"}),
        ("AfterTool", "run_shell_command", {"tool_name": "run_shell_command"}),
        ("AfterAgent", None, {}),
        ("SessionEnd", None, {}),
    ],
}

CONFIG = {
    "claude": ".claude/settings.json",
    "codex": ".codex/hooks.json",
    "gemini": ".gemini/settings.json",
}


def matches(matcher, value):
    if not matcher or matcher == "*":
        return True
    return value is not None and value in matcher.split("|")


def fire(hooks, event, value, payload):
    for group in hooks.get(event, []):
        if not matches(group.get("matcher"), value):
            continue
        for h in group.get("hooks", []):
            if h.get("type") == "command":
                r = subprocess.run(["sh", "-c", h["command"]], input=json.dumps(payload),
                                   capture_output=True, text=True, timeout=10)
                # Real agents treat stdout as data and exit 2 as "block".
                assert r.returncode == 0, (event, r.returncode, r.stderr)
                assert r.stdout == "", (event, r.stdout)


def main():
    agent = sys.argv[1]
    pause = float(sys.argv[sys.argv.index("--pause") + 1]) if "--pause" in sys.argv else 0.3
    code = int(sys.argv[sys.argv.index("--exit") + 1]) if "--exit" in sys.argv else 0
    cfg = json.loads((Path(os.environ["HOME"]) / CONFIG[agent]).read_text())
    hooks = cfg.get("hooks", {})
    for event, value, extra in SCRIPTS[agent]:
        payload = {"session_id": SESSION, "cwd": os.getcwd(), "hook_event_name": event, **extra}
        fire(hooks, event, value, payload)
        time.sleep(pause)
    sys.exit(code)


if __name__ == "__main__":
    main()
