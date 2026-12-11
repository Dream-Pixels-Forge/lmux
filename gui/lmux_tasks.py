"""`lmux task`: run several agents on one repository without collisions.

Each task gets its own branch and git worktree, and a workspace in lmux
whose first pane runs the agent in that worktree:

    lmux task new "fix the login redirect" --agent claude     # in a repo
    lmux task list
    lmux task archive fix-the-login-redirect-3f2a   # drop the worktree, keep the branch
    lmux task rm fix-the-login-redirect-3f2a        # drop worktree and branch
    lmux task doctor [--fix]                        # find orphaned worktrees
    lmux task trust                                 # approve .lmux/setup.sh
    lmux task diff [NAME] [--stat|--pane]           # changes since the task's base
    lmux task commit [NAME] -m "message"            # commit everything in the worktree
    lmux task push [NAME]                           # push the task's branch
    lmux task pr [NAME] [--title T] [--draft]       # open a pull request (gh)
    lmux task open NAME                             # switch to the task's workspace
    lmux task status [NAME]                         # branch, changes, ports, PR and checks

Inside a task's worktree (or its panes) NAME can be left out.

A repository can ship .lmux/setup.sh to prepare each new worktree (install
dependencies, copy .env from the main checkout, ...). It is code from the
repository, so it runs only after you approve that exact content: lmux pins
its SHA-256 per repository and asks again whenever it changes.

Worktrees live under $XDG_DATA_HOME/lmux/worktrees/<repo>-<hash>/<task>, so
they never clutter the repository or its parent directory. Git runs here,
as the user; the daemon only keeps the registry (task.* commands).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import secrets
import shlex
import shutil
import socket
import subprocess
import sys
from pathlib import Path

BRANCH_PREFIX = "lmux/"
SETUP_SCRIPT = Path(".lmux") / "setup.sh"

# How each agent is started with a first prompt. The pane keeps a shell
# after the agent exits, so its output stays readable.
AGENT_COMMANDS = {
    "claude": ["claude"],
    "codex": ["codex"],
    "gemini": ["gemini", "-i"],
    "opencode": ["opencode", "--prompt"],
    "pi": ["pi"],
}


class TaskError(Exception):
    pass


# ── daemon ──────────────────────────────────────────────────────────

def socket_path() -> str:
    if os.environ.get("LMUX_SOCKET_PATH"):
        return os.environ["LMUX_SOCKET_PATH"]
    run = os.environ.get("XDG_RUNTIME_DIR") or "/tmp"
    return f"{run}/lmux.sock"


def daemon(cmd: str, **args) -> dict:
    """One request; returns its result or raises TaskError."""
    try:
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(30)
        s.connect(socket_path())
    except OSError as e:
        raise TaskError(f"cannot reach the lmux daemon at {socket_path()} ({e}); "
                        "start it with `lmux daemon`") from e
    with s:
        payload = {k: v for k, v in args.items() if v is not None}
        s.sendall((json.dumps({"cmd": cmd, "args": payload}) + "\n").encode())
        buf = b""
        while True:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
    try:
        resp = json.loads(buf.decode() or "{}")
    except ValueError as e:
        raise TaskError(f"bad reply from the daemon to {cmd}") from e
    if not resp.get("ok"):
        err = resp.get("error") or {}
        msg = err.get("message", err) if isinstance(err, dict) else err
        raise TaskError(f"{cmd}: {msg}")
    return resp.get("result") or {}


# ── git ─────────────────────────────────────────────────────────────

def git(*args: str, cwd: Path | str, check: bool = True) -> str:
    r = subprocess.run(["git", *args], cwd=str(cwd), capture_output=True, text=True)
    if check and r.returncode != 0:
        raise TaskError(f"git {' '.join(args)}: {r.stderr.strip() or r.stdout.strip()}")
    return r.stdout.strip()


def main_repo(path: str) -> Path:
    """The main checkout of the repository containing `path` (also when
    `path` is inside one of its worktrees)."""
    try:
        common = git("rev-parse", "--path-format=absolute", "--git-common-dir", cwd=path)
    except (TaskError, FileNotFoundError, NotADirectoryError) as e:
        raise TaskError(f"{path} is not inside a git repository") from e
    common_p = Path(common)
    if common_p.name == ".git":
        return common_p.parent.resolve()
    # A bare repository, or a separate git dir: fall back to the toplevel.
    return Path(git("rev-parse", "--show-toplevel", cwd=path)).resolve()


def data_home() -> Path:
    return Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local" / "share")


def worktrees_dir(repo: Path) -> Path:
    digest = hashlib.sha256(str(repo).encode()).hexdigest()[:8]
    return data_home() / "lmux" / "worktrees" / f"{repo.name}-{digest}"


def slugify(text: str, limit: int = 40) -> str:
    words = re.findall(r"[a-z0-9]+", text.lower())
    slug = ""
    for w in words:
        nxt = f"{slug}-{w}" if slug else w
        if len(nxt) > limit:
            break
        slug = nxt
    return slug or "task"


def branch_exists(repo: Path, branch: str) -> bool:
    r = subprocess.run(["git", "show-ref", "--verify", "--quiet", f"refs/heads/{branch}"],
                       cwd=str(repo))
    return r.returncode == 0


def dirty_files(root: Path) -> list[str]:
    if not root.exists():
        return []
    out = git("status", "--porcelain", cwd=root, check=False)
    return [line for line in out.splitlines() if line.strip()]


def ahead_behind(root: Path, base: str) -> tuple[int, int] | None:
    if not base or not root.exists():
        return None
    out = git("rev-list", "--left-right", "--count", f"{base}...HEAD", cwd=root, check=False)
    try:
        behind, ahead = (int(x) for x in out.split())
        return ahead, behind
    except ValueError:
        return None


def lmux_worktrees(repo: Path) -> dict[Path, str]:
    """Worktrees of `repo` that live in lmux's directory: path -> branch."""
    out = git("worktree", "list", "--porcelain", cwd=repo, check=False)
    mine = worktrees_dir(repo).resolve()
    found: dict[Path, str] = {}
    path = None
    for line in out.splitlines() + [""]:
        if line.startswith("worktree "):
            path = Path(line[9:]).resolve()
            found_branch = ""
        elif line.startswith("branch ") and path is not None:
            found_branch = line[7:].removeprefix("refs/heads/")
        elif not line and path is not None:
            if mine in path.parents:
                found[path] = found_branch
            path = None
    return found


# ── setup script trust ──────────────────────────────────────────────

def trust_db_path() -> Path:
    base = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config")
    return base / "lmux" / "task_setup_trust.json"


def load_trust() -> dict:
    try:
        data = json.loads(trust_db_path().read_text())
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def save_trust(db: dict) -> None:
    p = trust_db_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.with_name(p.name + ".tmp")
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        json.dump(db, f, indent=2, sort_keys=True)
    os.replace(tmp, p)


def script_digest(script: Path) -> str:
    return hashlib.sha256(script.read_bytes()).hexdigest()


def is_trusted(repo: Path, script: Path) -> bool:
    entry = load_trust().get(str(repo))
    return bool(entry) and entry.get("sha256") == script_digest(script)


def pin_trust(repo: Path, script: Path) -> None:
    db = load_trust()
    db[str(repo)] = {"sha256": script_digest(script), "script": str(SETUP_SCRIPT)}
    save_trust(db)


def revoke_trust(repo: Path) -> bool:
    db = load_trust()
    if str(repo) not in db:
        return False
    del db[str(repo)]
    save_trust(db)
    return True


def show_script(script: Path, out=sys.stderr) -> None:
    text = script.read_text(errors="replace")
    print(f"--- {script} (sha256 {script_digest(script)[:16]}…) ---", file=out)
    print(text.rstrip("\n"), file=out)
    print("--- end ---", file=out)


def ask_setup(repo: Path, script: Path) -> str:
    """Interactive approval: 'once', 'always' or 'no'."""
    changed = str(repo) in load_trust()
    why = "changed since you approved it" if changed else "has not been approved"
    print(f"{SETUP_SCRIPT} in {repo} {why}. It will run in the new worktree:", file=sys.stderr)
    show_script(script)
    reply = input("Run it? [o]nce / [a]lways for this content / [N]o: ").strip().lower()
    return {"o": "once", "once": "once", "a": "always", "always": "always"}.get(reply, "no")


def run_setup(a, repo: Path, root: Path, name: str, branch: str) -> bool:
    """Run the worktree's .lmux/setup.sh if approved. False if it failed."""
    script = root / SETUP_SCRIPT
    if a.no_setup or not script.is_file():
        return True
    if a.trust_setup:
        pin_trust(repo, script)
    elif not is_trusted(repo, script):
        if not sys.stdin.isatty():
            print(f"lmux task: skipped {SETUP_SCRIPT}: not approved (review it with "
                  "`lmux task trust`, or pass --trust-setup)", file=sys.stderr)
            return True
        choice = ask_setup(repo, script)
        if choice == "no":
            print(f"skipped {SETUP_SCRIPT}", file=sys.stderr)
            return True
        if choice == "always":
            pin_trust(repo, script)
    env = dict(os.environ, LMUX_TASK_NAME=name, LMUX_TASK_ROOT=str(root),
               LMUX_TASK_BRANCH=branch, LMUX_REPO=str(repo))
    argv = [str(script)] if os.access(script, os.X_OK) else ["sh", str(script)]
    print(f"running {SETUP_SCRIPT} …", file=sys.stderr)
    r = subprocess.run(argv, cwd=str(root), env=env, stdin=subprocess.DEVNULL,
                       stdout=sys.stderr)
    if r.returncode != 0:
        print(f"lmux task: {SETUP_SCRIPT} failed (exit {r.returncode})", file=sys.stderr)
        return False
    return True


# ── commands ────────────────────────────────────────────────────────

def agent_command(agent: str | None, prompt: str, override: str | None) -> str | None:
    if override:
        return override
    if not agent:
        return None
    base = AGENT_COMMANDS.get(agent, [agent])
    argv = base + ([prompt] if prompt else [])
    if not prompt and base[-1].startswith("-"):
        argv = base[:-1]  # a prompt flag without a prompt
    shell = os.environ.get("SHELL") or "/bin/sh"
    # Keep a shell in the pane once the agent exits.
    return f"{shlex.join(argv)}; exec {shlex.quote(shell)}"


def cmd_new(a) -> int:
    repo = main_repo(a.repo)
    prompt = " ".join(a.prompt).strip()
    existing = {t["name"] for t in daemon("task.list").get("tasks", [])}
    if a.name:
        name = a.name
    else:
        name = ""
        for _ in range(20):
            cand = f"{slugify(a.title or prompt)}-{secrets.token_hex(2)}"
            if cand not in existing and not branch_exists(repo, BRANCH_PREFIX + cand):
                name = cand
                break
        if not name:
            raise TaskError("could not pick a free task name; pass --name")
    if not re.fullmatch(r"[a-z0-9][a-z0-9._-]{0,62}", name):
        raise TaskError("--name must be 1-63 of a-z 0-9 . _ - and start with a letter or digit")
    if name in existing:
        raise TaskError(f"a task named {name} exists")
    branch = a.branch or BRANCH_PREFIX + name
    if branch_exists(repo, branch):
        raise TaskError(f"branch {branch} exists; pass --branch or --name")
    base = a.base or git("rev-parse", "--abbrev-ref", "HEAD", cwd=repo)
    if base == "HEAD":  # detached
        base = git("rev-parse", "HEAD", cwd=repo)
    root = worktrees_dir(repo) / name
    if root.exists():
        raise TaskError(f"{root} exists; run `lmux task doctor`")
    root.parent.mkdir(parents=True, exist_ok=True)
    git("worktree", "add", "-q", "-b", branch, str(root), base, cwd=repo)
    if not run_setup(a, repo, root, name, branch):
        git("worktree", "remove", "--force", str(root), cwd=repo, check=False)
        git("branch", "-D", branch, cwd=repo, check=False)
        raise TaskError("task not created (pass --no-setup to skip the setup script)")
    try:
        t = daemon("task.create", name=name, repo=str(repo), root=str(root), branch=branch,
                   base=base, agent=a.agent, title=a.title or (prompt[:60] if prompt else name),
                   command=agent_command(a.agent, prompt, a.command))
    except TaskError:
        # Leave nothing behind when the daemon refuses.
        git("worktree", "remove", "--force", str(root), cwd=repo, check=False)
        git("branch", "-D", branch, cwd=repo, check=False)
        raise
    if a.json:
        print(json.dumps(t, indent=2))
    else:
        print(f"task {name}: branch {branch} from {base}")
        print(f"  worktree  {root}")
        print(f"  workspace {t.get('workspace_id')}" + (f", running {a.agent}" if a.agent else ""))
    return 0


def _task(name: str | None) -> dict:
    """The named task, or the one whose worktree contains the current
    directory (so `lmux task diff` works inside a task's panes)."""
    if name:
        return daemon("task.get", name=name)
    here = Path.cwd().resolve()
    for t in daemon("task.list").get("tasks", []):
        root = Path(t["root"]).resolve()
        if here == root or root in here.parents:
            return t
    raise TaskError("not inside a task's worktree; name the task")


def merge_base(root: Path, base: str) -> str:
    if not base:
        raise TaskError("the task has no recorded base")
    return git("merge-base", base, "HEAD", cwd=root)


def untracked(root: Path) -> list[str]:
    out = git("ls-files", "--others", "--exclude-standard", cwd=root, check=False)
    return [l for l in out.splitlines() if l]


def cmd_diff(a) -> int:
    t = _task(a.name)
    root = Path(t["root"])
    mb = merge_base(root, t["base"])
    if a.pane:
        shell = os.environ.get("SHELL") or "/bin/sh"
        view = (f"git -c color.ui=always diff --stat {mb} && "
                f"git -c color.ui=always diff {mb} | less -R; exec {shlex.quote(shell)}")
        r = daemon("surface.split", workspace_id=str(t["workspace_id"]), direction="h",
                   command=view)
        print(f"diff of {t['name']} opened in pane {r.get('id')}")
        return 0
    args = ["diff"]
    if a.stat:
        args.append("--stat")
    elif a.name_only:
        args.append("--name-only")
    args.append(mb)
    # Let git page and colour as it would in the user's own terminal.
    rc = subprocess.run(["git", *args], cwd=str(root)).returncode
    new = untracked(root)
    if new:
        print(f"untracked ({len(new)}): " + " ".join(new[:20]) + (" …" if len(new) > 20 else ""))
    return rc


def cmd_commit(a) -> int:
    t = _task(a.name)
    root = Path(t["root"])
    if not a.staged:
        git("add", "--all", cwd=root)
    staged = git("diff", "--cached", "--name-only", cwd=root)
    if not staged:
        raise TaskError("nothing to commit")
    git("commit", "-q", "-m", a.message, cwd=root)
    head = git("log", "-1", "--format=%h %s", cwd=root)
    print(f"{t['name']}: committed {len(staged.splitlines())} file(s): {head}")
    return 0


def _push(t: dict, remote: str) -> None:
    root = Path(t["root"])
    if remote not in git("remote", cwd=root).split():
        raise TaskError(f"no remote named {remote}; add one or pass --remote")
    git("push", "-q", "-u", remote, t["branch"], cwd=root)


def cmd_push(a) -> int:
    t = _task(a.name)
    _push(t, a.remote)
    print(f"{t['name']}: pushed {t['branch']} to {a.remote}")
    return 0


def cmd_pr(a) -> int:
    t = _task(a.name)
    root = Path(t["root"])
    gh = shutil.which("gh")
    if not gh:
        raise TaskError("the GitHub CLI (gh) is not installed")
    base = a.base or t["base"]
    if not base or re.fullmatch(r"[0-9a-f]{7,40}", base):
        raise TaskError("the task started from a commit, not a branch; pass --base BRANCH")
    if dirty_files(root) and not a.allow_dirty:
        raise TaskError("the worktree has uncommitted changes; `lmux task commit` them first "
                        "(or pass --allow-dirty)")
    if not a.no_push:
        _push(t, a.remote)
    argv = [gh, "pr", "create", "--base", base, "--head", t["branch"]]
    if a.title:
        argv += ["--title", a.title, "--body", a.body or ""]
    else:
        argv.append("--fill")
    if a.draft:
        argv.append("--draft")
    r = subprocess.run(argv, cwd=str(root))
    return r.returncode


def cmd_open(a) -> int:
    t = _task(a.name)
    daemon("workspace.select", id=str(t["workspace_id"]))
    print(f"switched to {t['name']} (workspace {t['workspace_id']})")
    return 0


def pr_status(t: dict) -> dict | None:
    """The task branch's pull request via gh, or None (no gh, no PR, offline)."""
    gh = shutil.which("gh")
    root = Path(t["root"])
    if not gh or not root.exists() or not t.get("branch"):
        return None
    r = subprocess.run([gh, "pr", "view", t["branch"], "--json",
                        "number,state,url,isDraft,reviewDecision,statusCheckRollup"],
                       cwd=str(root), capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        return None
    try:
        pr = json.loads(r.stdout)
    except ValueError:
        return None
    checks = {"passed": 0, "failed": 0, "pending": 0}
    for c in pr.get("statusCheckRollup") or []:
        result = (c.get("conclusion") or c.get("state") or "").upper()
        if result in ("SUCCESS", "NEUTRAL", "SKIPPED"):
            checks["passed"] += 1
        elif result in ("FAILURE", "ERROR", "CANCELLED", "TIMED_OUT", "ACTION_REQUIRED"):
            checks["failed"] += 1
        else:
            checks["pending"] += 1
    return {"number": pr.get("number"), "state": pr.get("state"), "url": pr.get("url"),
            "draft": bool(pr.get("isDraft")), "review": pr.get("reviewDecision") or "",
            "checks": checks}


def pr_label(pr: dict | None) -> str:
    if not pr:
        return ""
    c = pr["checks"]
    checks = (" ✗" if c["failed"] else " …" if c["pending"] else " ✓" if c["passed"] else "")
    kind = "draft" if pr["draft"] and pr["state"] == "OPEN" else pr["state"].lower()
    return f" PR #{pr['number']} {kind}{checks}"


def task_row(t: dict, with_pr: bool) -> dict:
    root = Path(t["root"])
    ab = ahead_behind(root, t.get("base", ""))
    return {**t, "dirty": len(dirty_files(root)),
            "ahead": ab[0] if ab else None, "behind": ab[1] if ab else None,
            "pr": pr_status(t) if with_pr else None}


def cmd_status(a) -> int:
    r = task_row(_task(a.name), with_pr=True)
    if a.json:
        print(json.dumps(r, indent=2))
        return 0
    ab = "" if r["ahead"] is None else f", {r['ahead']} ahead / {r['behind']} behind {r['base']}"
    print(f"{r['name']}  ({r['title']})")
    print(f"  branch    {r['checked_out'] or r['branch']}{ab}")
    print(f"  worktree  {r['root']}" + ("" if r["root_exists"] else "  (missing)"))
    print(f"  changes   {r['dirty'] or 'none'}")
    print(f"  agent     {r.get('agent') or '-'}: {r.get('agent_state') or 'none'}"
          + (f" ({r['agent_reason']})" if r.get("agent_reason") else ""))
    ports = ", ".join(str(p) for p in r.get("ports") or []) or "none"
    print(f"  ports     {ports}")
    pr = r["pr"]
    if pr:
        c = pr["checks"]
        review = f", review {pr['review'].lower().replace('_', ' ')}" if pr["review"] else ""
        print(f"  PR        #{pr['number']} {pr['state'].lower()}{' (draft)' if pr['draft'] else ''}"
              f"{review}: {pr['url']}")
        print(f"  checks    {c['passed']} passed, {c['failed']} failed, {c['pending']} pending")
    else:
        print("  PR        none" + ("" if shutil.which("gh") else " (gh not installed)"))
    return 0


def cmd_list(a) -> int:
    repo = str(main_repo(a.repo)) if a.repo else None
    tasks = daemon("task.list", repo=repo).get("tasks", [])
    rows = [task_row(t, with_pr=a.pr) for t in tasks]
    if a.json:
        print(json.dumps(rows, indent=2))
        return 0
    if not rows:
        print("no tasks")
        return 0
    for r in rows:
        ab = "" if r["ahead"] is None else f" +{r['ahead']}/-{r['behind']}"
        dirty = f" {r['dirty']} changed" if r["dirty"] else ""
        missing = "" if r["root_exists"] else " (worktree missing)"
        state = r.get("agent_state") or "-"
        ports = (" :" + ",".join(str(p) for p in r["ports"])) if r.get("ports") else ""
        print(f"{r['name']:<36} {state:<8} {r['checked_out'] or r['branch']}{ab}{dirty}"
              f"{ports}{pr_label(r['pr'])}{missing}")
    return 0


def _drop(a, delete_branch: bool) -> int:
    t = _task(a.name)
    repo, root, branch = Path(t["repo"] or t["root"]), Path(t["root"]), t["branch"]
    if root.exists():
        changed = dirty_files(root)
        if changed and not a.force:
            raise TaskError(f"{root} has {len(changed)} uncommitted change(s); commit them or "
                            "pass --force to discard")
    # Close the workspace first: its agent must not keep writing into a
    # worktree being removed. A failed removal leaves an orphan for doctor.
    daemon("task.remove", name=a.name)
    if root.exists():
        git("worktree", "remove", *(["--force"] if a.force else []), str(root),
            cwd=repo, check=True)
    note = ""
    if delete_branch and branch and branch_exists(repo, branch):
        r = subprocess.run(["git", "branch", "-D" if a.force else "-d", branch],
                           cwd=str(repo), capture_output=True, text=True)
        if r.returncode != 0:
            note = (f"; kept branch {branch}: it is not merged into its upstream or HEAD "
                    "(rerun with --force to delete it)")
        else:
            note = f"; deleted branch {branch}"
    elif branch:
        note = f"; kept branch {branch}"
    print(f"removed task {a.name}{note}")
    return 0


def cmd_archive(a) -> int:
    return _drop(a, delete_branch=False)


def cmd_rm(a) -> int:
    return _drop(a, delete_branch=True)


def doctor_report(repo: Path) -> dict:
    tasks = daemon("task.list").get("tasks", [])
    roots = {Path(t["root"]).resolve() for t in tasks}
    mine = lmux_worktrees(repo)
    orphans = [{"path": str(p), "branch": b, "dirty": len(dirty_files(p))}
               for p, b in sorted(mine.items()) if p not in roots]
    missing = [t["name"] for t in tasks
               if not t["root_exists"] and Path(t["repo"] or "/") == repo]
    # Directories under lmux's worktree dir that git no longer knows.
    strays = []
    base = worktrees_dir(repo)
    if base.exists():
        for d in sorted(base.iterdir()):
            if d.is_dir() and d.resolve() not in mine:
                strays.append(str(d))
    prunable = git("worktree", "prune", "--dry-run", "-v", cwd=repo, check=False)
    return {"repo": str(repo), "orphaned_worktrees": orphans, "tasks_missing_worktree": missing,
            "stray_directories": strays, "prunable": [l for l in prunable.splitlines() if l]}


def cmd_doctor(a) -> int:
    repo = main_repo(a.repo)
    rep = doctor_report(repo)
    problems = (rep["orphaned_worktrees"] or rep["tasks_missing_worktree"]
                or rep["stray_directories"] or rep["prunable"])
    if a.fix:
        git("worktree", "prune", cwd=repo, check=False)
        for o in rep["orphaned_worktrees"]:
            if o["dirty"] and not a.force:
                print(f"kept {o['path']}: {o['dirty']} uncommitted change(s) (--force to drop)")
                continue
            git("worktree", "remove", "--force", o["path"], cwd=repo, check=False)
            print(f"removed orphaned worktree {o['path']} (branch {o['branch']} kept)")
        for name in rep["tasks_missing_worktree"]:
            daemon("task.remove", name=name)
            print(f"forgot task {name}: its worktree is gone")
        for d in rep["stray_directories"]:
            p = Path(d)
            if not any(p.iterdir()) or a.force:
                shutil.rmtree(p, ignore_errors=True)
                print(f"removed stray directory {d}")
            else:
                print(f"kept {d}: not a worktree git knows, and not empty (--force to delete)")
        rep = doctor_report(repo)
        problems = (rep["orphaned_worktrees"] or rep["tasks_missing_worktree"]
                    or rep["stray_directories"] or rep["prunable"])
    if a.json:
        print(json.dumps(rep, indent=2))
    elif not problems:
        print(f"{repo}: no orphaned worktrees")
    else:
        for o in rep["orphaned_worktrees"]:
            print(f"orphaned worktree {o['path']} (branch {o['branch']}, {o['dirty']} changed)")
        for n in rep["tasks_missing_worktree"]:
            print(f"task {n}: worktree missing")
        for d in rep["stray_directories"]:
            print(f"stray directory {d}")
        for p in rep["prunable"]:
            print(f"prunable: {p}")
        if not a.fix:
            print("run `lmux task doctor --fix` to clean up")
    return 1 if problems else 0


def cmd_trust(a) -> int:
    repo = main_repo(a.repo)
    script = repo / SETUP_SCRIPT
    if a.revoke:
        print("revoked" if revoke_trust(repo) else "nothing was approved", "for", repo)
        return 0
    if not script.is_file():
        print(f"{repo} has no {SETUP_SCRIPT}")
        return 0
    if is_trusted(repo, script):
        print(f"{SETUP_SCRIPT} in {repo} is approved (this exact content)")
        return 0
    show_script(script, out=sys.stdout)
    if a.yes:
        ok = True
    elif sys.stdin.isatty():
        ok = input("Approve this content for new tasks? [y/N] ").strip().lower() in ("y", "yes")
    else:
        print("not approved: rerun with --yes to approve this content", file=sys.stderr)
        return 1
    if ok:
        pin_trust(repo, script)
        print("approved; it will run for new tasks until it changes")
        return 0
    print("not approved")
    return 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="lmux task", description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="action", required=True)

    p = sub.add_parser("new", help="branch + worktree + workspace (+ agent)")
    p.add_argument("prompt", nargs="*", help="first prompt for the agent")
    p.add_argument("--repo", default=".", help="repository (default: current directory)")
    p.add_argument("--agent", help=f"agent to start: {', '.join(AGENT_COMMANDS)} or any command name")
    p.add_argument("--name", help="task name (default: from the prompt)")
    p.add_argument("--title", help="workspace title")
    p.add_argument("--base", help="branch or commit to start from (default: current HEAD)")
    p.add_argument("--branch", help=f"branch to create (default: {BRANCH_PREFIX}<name>)")
    p.add_argument("--command", help="command for the first pane instead of the agent")
    p.add_argument("--no-setup", action="store_true", help=f"do not run {SETUP_SCRIPT}")
    p.add_argument("--trust-setup", action="store_true",
                   help=f"approve {SETUP_SCRIPT} as it is now, and run it")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_new)

    p = sub.add_parser("list", aliases=["ls"], help="tasks with branch, changes and agent state")
    p.add_argument("--repo", help="only this repository's tasks")
    p.add_argument("--pr", action="store_true", help="also look up each branch's PR with gh")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_list)

    p = sub.add_parser("status", help="one task: branch, changes, agent, ports, PR and checks")
    p.add_argument("name", nargs="?")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_status)

    for name, func, text in (("archive", cmd_archive, "remove the worktree, keep the branch"),
                             ("rm", cmd_rm, "remove the worktree and the branch")):
        p = sub.add_parser(name, help=text)
        p.add_argument("name")
        p.add_argument("--force", action="store_true",
                       help="discard uncommitted changes (rm: and delete an unmerged branch)")
        p.set_defaults(func=func)

    p = sub.add_parser("trust", help=f"review and approve the repository's {SETUP_SCRIPT}")
    p.add_argument("--repo", default=".")
    p.add_argument("--yes", action="store_true", help="approve without asking")
    p.add_argument("--revoke", action="store_true", help="forget the approval")
    p.set_defaults(func=cmd_trust)

    p = sub.add_parser("diff", help="changes since the task's base, uncommitted included")
    p.add_argument("name", nargs="?")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--stat", action="store_true")
    g.add_argument("--name-only", action="store_true")
    g.add_argument("--pane", action="store_true", help="open it in a pane of the task's workspace")
    p.set_defaults(func=cmd_diff)

    p = sub.add_parser("commit", help="commit the worktree's changes (all of them by default)")
    p.add_argument("name", nargs="?")
    p.add_argument("-m", "--message", required=True)
    p.add_argument("--staged", action="store_true", help="commit only what is staged")
    p.set_defaults(func=cmd_commit)

    p = sub.add_parser("push", help="push the task's branch")
    p.add_argument("name", nargs="?")
    p.add_argument("--remote", default="origin")
    p.set_defaults(func=cmd_push)

    p = sub.add_parser("pr", help="push and open a pull request with gh")
    p.add_argument("name", nargs="?")
    p.add_argument("--title")
    p.add_argument("--body")
    p.add_argument("--base", help="target branch (default: the task's base)")
    p.add_argument("--draft", action="store_true")
    p.add_argument("--remote", default="origin")
    p.add_argument("--no-push", action="store_true")
    p.add_argument("--allow-dirty", action="store_true")
    p.set_defaults(func=cmd_pr)

    p = sub.add_parser("open", help="switch to the task's workspace")
    p.add_argument("name")
    p.set_defaults(func=cmd_open)

    p = sub.add_parser("doctor", help="find orphaned worktrees and stale tasks")
    p.add_argument("--repo", default=".")
    p.add_argument("--fix", action="store_true", help="clean up what is safe to remove")
    p.add_argument("--force", action="store_true", help="with --fix: also drop changed worktrees")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_doctor)

    argv = list(sys.argv[1:] if argv is None else argv)
    if "--lmux" in argv:  # added by the `lmux` launcher, after the subcommand
        i = argv.index("--lmux")
        del argv[i:i + 2]
    a = ap.parse_args(argv)
    try:
        return a.func(a)
    except TaskError as e:
        print(f"lmux task: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
