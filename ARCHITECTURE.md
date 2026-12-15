# lmux Architecture

This describes the code as it is. Plans live in the roadmap, not here.

## Overview

lmux is a Linux terminal multiplexer for running several CLI coding agents
side by side. It started as a Linux take on [cmux](https://github.com/manaflow-ai/cmux)
(macOS). It has three parts:

- **`lmux daemon`** (C17, `liblmux_core.a` + `src/cli/main.c`): owns every
  workspace, surface and pane, and every pane's pty. It keeps running when no
  window is open.
- **`lmux` CLI** (C, the same binary): sends one JSON request per connection
  to the daemon's Unix socket. Agents running inside panes use it too.
- **GUI** (Python, GTK3 + VTE, `gui/`): a client that renders the daemon's
  panes. It starts the daemon if none is running, and falls back to local
  shells if it cannot. An experimental GTK4 port lives in `gui/gtk4/`.

```
  lmux CLI / scripts / agents        GUI (GTK3 + VTE)       tmux -C clients
            │                          │   ▲ view pty (SCM_RIGHTS)    │
            └────────── Unix socket, newline-delimited JSON ──────────┘
                                       │
  ┌────────────────────────────────────▼───────────────────────────────┐
  │ lmux daemon                                                        │
  │  server.c     socket server, SO_PEERCRED same-UID check, rate limit│
  │  dispatch.c   request parsing, command table (bsearch), epilogue   │
  │  cmd_*.c      command handlers: workspace, pane, hooks, app        │
  │  model.c      app lifecycle, workspaces, surfaces, windows         │
  │  pane.c       pty spawn/teardown, scrollback, view relay, reaping  │
  │  hooks.c buffer.c notify.c events.c log.c                          │
  │  snapshot.c util.c extras.c   split out of model.c                 │
  │  model_internal.h  types and prototypes shared by the files above  │
  │  registry.c   summaries and help text for list-commands / --help   │
  │  json.c       request field extraction, reply escaping             │
  │  control.c    tmux control-mode (-C) framing and notifications     │
  │  format.c     tmux-style #{...} format expander                    │
  │  osc.c        OSC 9/99/777 notifications, OSC 133 command marks    │
  │  config.c     ~/.config/lmux/config.json                           │
  │  http_server.c optional loopback log server (/api/logs)            │
  │                                                                    │
  │  panes ── real pty ── shell / agent process                        │
  └────────────────────────────────────────────────────────────────────┘
```

## Model

```
daemon
 └── Workspace         named group of tabs; cwd, git branch, ports, env
      └── Surface      a tab
           └── Pane    a terminal (shell, agent, or ssh), split tree
```

Panes record `split_from` / `split_dir`, so a client can rebuild the split
tree. A pane starts in its workspace's directory. A workspace's `cwd` and
`git_branch` follow its focused pane (read from `/proc/<pid>/cwd` and the
repository's `HEAD` once a second, without forking; `workspace.updated` on
change), except for a task, which stays on its worktree. Every 3 s the tick
also finds the TCP ports each workspace's processes listen on (sessions of
its panes' shells matched against LISTEN sockets in `/proc/net/tcp{,6}`),
reported as `ports` in `workspace.list` and on tasks.

**Tasks** (`src/core/task.c`) are workspaces bound to a git worktree and
branch: `task.create` registers a worktree as a task, `task.list` /
`task.get` report it with its live branch and agent state, and
`task.remove` forgets it and closes its workspace. The name is the task's
identity (workspace ids change on restore), and the task is saved with its
workspace in the snapshot. The daemon never runs git for a task: creating
and removing worktrees is the CLI's job, because a checkout can take
seconds and dispatch holds the model lock.

`lmux task` (`gui/lmux_tasks.py`, launched by the CLI like `agent-hooks`)
does that job. `task new [PROMPT] --agent A` picks a name from the prompt,
creates branch `lmux/<name>` from the current HEAD and a worktree under
`$XDG_DATA_HOME/lmux/worktrees/<repo>-<hash>/<name>`, then registers it
with `task.create`, whose pane runs the agent with the prompt and keeps a
shell afterwards. `task list` adds uncommitted changes and ahead/behind
counts. `task archive` removes the worktree and keeps the branch; `task
rm` also deletes the branch if it is merged (or with `--force`). Both
close the workspace first and refuse uncommitted changes. `task doctor
[--fix]` finds worktrees git still has but no task owns, tasks whose
worktree is gone, and stray directories.

Reviewing a task: `task diff` shows its changes against the merge base
with its base branch, uncommitted work included (`--pane` opens that in a
pane of the task's workspace); `task commit -m` commits everything in the
worktree; `task push` and `task pr` push the branch and open a pull
request with `gh pr create --base <base> --head <branch>`. `task status`
and `task list --pr` add the PR's state, review and checks from `gh pr
view`; that is network, so it stays in the CLI and never in the daemon. Inside a task's
worktree the name can be omitted.

A repository's `.lmux/setup.sh` (from the new worktree) runs there before
the agent starts, with `LMUX_TASK_NAME`, `LMUX_TASK_ROOT`,
`LMUX_TASK_BRANCH` and `LMUX_REPO` set, but only once its exact content is
approved (SHA-256 pinned per repository; see SECURITY.md). A failing
script rolls the new task back.

Windows, session groups, paste buffers, hooks, feed panels and
notifications hang off the same `lmux_app` state. One `pthread_rwlock_t`
guards the model; read-only commands take the read lock.

## Commands and the wire protocol

```json
{"cmd": "workspace.create", "args": {"title": "api"}}
{"ok": true, "result": {"id": 2, "title": "api"}}
{"ok": false, "error": {"code": "not_found", "message": "workspace not found"}}
```

- One request per connection, terminated by a newline.
- Protocol v2 is opt-in per request: add `"v":2` and an optional `"id"`
  (a string or an integer), and the reply starts with the same `"v"` and
  `"id"`: `{"v":2,"id":"r7","ok":true,"result":{...}}`. Requests without
  `"v"` get v1 replies, unchanged. `hello` (`{"cmd":"hello","args":
  {"versions":[1,2]}}`) reports the versions the daemon speaks, the one
  picked for the client, the daemon version and its capabilities.
- Dispatch looks the command up in `cmd_table` (`src/core/dispatch.c`), a
  sorted array with one row per name, aliases included. Each handler is a
  `cmd_<name>(lmux_cmd_ctx *)` function in one of the `cmd_*.c` files.
- `lmux list-commands` (and `lmux <command> --help`) take their summaries and
  help text from `src/core/registry.c`. A unit test checks that every command
  listed there has a handler.
- tmux names (`split-window`, `send-keys`, `capture-pane`, ...) are aliases of
  the same commands; `lmux tmux <cmd>` translates tmux argument syntax.
- `lmux -C` speaks tmux control mode (`%begin`/`%end`, `%output`,
  notifications), so tmux-aware tools can drive lmux.
- `events` streams model changes (`workspace.created`, `pane.created`,
  `pane.exited`, `notification.created`, ...) from a replay ring; pass
  `after_seq` to resume.

Inside a pane, `LMUX_SOCKET_PATH`, `LMUX_WORKSPACE_ID`, `LMUX_SURFACE_ID`
and `LMUX_PANE_ID` are set, so `lmux send-keys`, `lmux read-screen` and
`lmux surface.split` act on the calling pane by default.

## Terminal Ownership (daemon-owned panes)

The daemon is the single owner of every terminal. The GUI never spawns a
shell while the daemon is reachable; it renders the daemon's panes.

- **Creation.** GUI tabs and splits go through `surface.create` /
  `surface.split` (with `pane_id`) and are keyed by the ids the daemon
  returns. `pane.list` reports `split_from` / `split_dir`, so a GUI that
  attaches to an existing workspace rebuilds the same split tree.
- **Attach (fd passing).** `pane.attach {pane_id}` replies with JSON and
  passes a pty master over the Unix socket as `SCM_RIGHTS` ancillary data.
  The GUI wraps it with `Vte.Pty.new_foreign_sync`. The fd is not the pane's
  real pty: the daemon opens a second, raw-mode *view* pty per attach and
  relays it. Output read from the real pty goes to the scrollback (what
  `read-screen` renders), the OSC 133 parser and the view; bytes typed in
  the view are written to the real pty; a window size VTE sets on the view
  is applied to the real pty. Keeping the daemon the only reader of the
  real pty is what lets `read-screen` and the GUI see the same stream (two
  readers of one pty master would each get part of the output). On attach
  the scrollback tail is replayed into the view. The relay never blocks the
  daemon: output the view has not accepted is queued (bounded at 1 MiB) and
  the real pty is not read while that queue is non-empty (backpressure).
  The daemon loop waits in `poll()` on all pty and view fds
  (`lmux_app_wait`), so relayed keystrokes are not delayed by a fixed tick.
  Streaming output over the JSON socket was the alternative; fd passing
  keeps VTE on a real tty (native resize, no base64 framing).
- **Environment.** Pane children get `LMUX_SOCKET_PATH`, `LMUX_WORKSPACE_ID`,
  `LMUX_SURFACE_ID` and `LMUX_PANE_ID` (and `TERM=xterm-256color` when the
  daemon has none). Inside a pane, `lmux read-screen`, `lmux send-keys`,
  `surface.send_text` and `surface.split` default to `$LMUX_PANE_ID`.
- **Events.** `surface.created`, `surface.closed`, `pane.created` (with
  `target_pane_id`, `direction`), `pane.closed` and `pane.exited` are
  streamed to every `events` subscriber; each subscriber reads the replay
  ring through its own cursor (`after_seq` to resume), so the GUI and a CLI
  `lmux events` both see everything. The GUI applies them idempotently, so
  `lmux surface.split v` from a shell splits the visible window. A shell
  exit closes its pane unless `remain-on-exit` is set.
- **Offline fallback.** With no daemon (and autostart disabled or failed)
  the GUI falls back to local VTE shells with local ids.

## Agents and notifications

- `agent.spawn` starts an agent command in a new pane and tracks it;
  `agent.hibernate` / `agent.resume` stop and restart it.
- Agents signal through OSC 9/99/777 escape sequences or `lmux
  notification.create`. The daemon reads OSC notifications from each pane's
  output and raises them as notifications pinned to that pane
  (`notification.created` with `"source":"osc"`). The GUI sidebar marks a
  workspace as unread or waiting from those notifications.
- **Agent state.** Each pane carries an agent state: starting, working,
  blocked, idle, done or failed (`src/core/agent_state.c`). An agent's hooks
  run `lmux agent report <state>` inside the pane, which targets
  `$LMUX_PANE_ID`; `--from-stdin` takes the reason and session id from the
  hook's JSON payload. Every change is pushed as an `agent.state` event with
  the previous state. When the pane's process exits, a reporting agent
  becomes done (exit 0) or failed. `agent.states` lists agents with counts
  per state, and `lmux agent wait <state>` blocks until one gets there.
- **Hook installer.** `lmux agent-hooks install [AGENT...]` runs
  `gui/agent_integrations.py`, which writes those hooks into each agent's own
  config: `~/.claude/settings.json`, `~/.codex/hooks.json` (`$CODEX_HOME`)
  and `~/.gemini/settings.json`; for OpenCode and pi it writes a plugin file
  (`~/.config/opencode/plugins/lmux-agent-state.js`,
  `~/.pi/agent/extensions/lmux-agent-state.js`) that reports the same
  states from their event APIs. It shows a diff, backs the file up next to
  itself, writes atomically, and `uninstall` removes only lmux's entries
  (a plugin file only when it carries lmux's marker line).
  The hook command is a no-op outside an lmux pane and always exits 0 with
  no output. Codex runs new hooks only once the user trusts them in Codex.
- **Fallback without hooks.** When a known agent (claude, codex, gemini,
  opencode, pi, aider, goose, ... or an npm-installed one under node/bun) is
  a pane's foreground process and no hook has reported, the daemon infers
  its state: output that is not just the echo of typing means working, an
  OSC notification means blocked until the user types, two quiet seconds
  mean idle, and leaving the foreground means done. These states carry
  `"source":"heuristic"`; the first hook report on a pane switches the
  fallback off for it. The pty reader only records times (it can run under
  the read lock); `pane_agent_tick()` acts on them under the write lock.
- **Sidebar.** `workspace.list` gives each workspace an `agent` headline:
  the agent pane that most needs the user (blocked, then failed, working,
  idle, done; the longest-waiting wins a tie), with counts per state. The
  sidebar (`gui/agent_markers.py`) shows a blocked or failed agent over
  everything else and keeps it until the agent moves on, so opening the
  workspace (which marks its notifications read) no longer hides it.
  Unread notifications come next, then the calmer states. It refreshes on
  every `agent.state` event.

## Security boundary

The trust boundary is the Unix socket: mode 0600 and an SO_PEERCRED check
that the peer has the daemon's UID. The GUI's lock screen (`gui/auth.py`)
is a convenience, not a boundary. See [SECURITY.md](SECURITY.md).

## GUI

`gui/main.py` builds the window: a workspace sidebar (`sidebar.py`), tabs and
splits (`panes.py`, `tiling.py` with 7 layouts), VTE terminals attached to
daemon panes (`terminal.py`), a command palette, a WebKit browser pane,
notification rings and settings. `daemon_client.py` is the socket client and
starts the daemon when none answers. Sidebar extensions (`extensions.py`)
are Python modules; only bundled ones load without approval.

**The new GUI (Phase 4) is Rust** on gtk4-rs, libadwaita and vte4, in
`gui-rs/`, and will replace the GTK3 one (kept behind a flag until it does):

- `gui-rs/client` (`lmux-client`): the daemon protocol, no GTK. Typed
  replies (`Workspace`, `Pane`, `Task`, `AgentStates`), the event stream,
  and `pane.attach`, whose pty arrives as `SCM_RIGHTS`. It refuses a socket
  that is not ours, like the CLI.
- `gui-rs/app` (`lmux-gtk`): a libadwaita window. The sidebar lists
  workspaces with their agent state (`markers.rs`, the same rules as
  `gui/agent_markers.py`), tasks with a badge. The content shows the
  selected workspace (`view.rs`): its tabs in an `adw::TabView`, each tab's
  panes in `gtk::Paned`s rebuilt from the daemon's `split_from` /
  `split_dir` (`layout.rs`), one VTE per pane attached with `pane.attach`.
  Terminals are cached by pane id and moved, not re-attached; a tab is
  rebuilt only when its split tree changes, and focus is put back after.
  The event stream drives refreshes; when the daemon is down it shows that
  and reconnects. Keys match the GTK3 GUI (Ctrl+Shift+E/D split, X close,
  T/W tabs, N workspace, arrows move focus) and work while a terminal has
  the keyboard. Ctrl+Shift+U walks the agents waiting on the user, longest
  waiting first (`attention.rs`, from `agent.states`), switching workspace
  and tab as needed; the header counts them. Ctrl+Shift+Z zooms the
  focused pane. Ctrl+K or Ctrl+Shift+P opens the command palette
  (`palette.rs`): every action and "Go to" each workspace, ranked by
  `fuzzy.rs` (prefix, word starts, runs of letters). Ctrl+Shift+G shows
  what the workspace changed (`diffview.rs`): a task against the merge
  base of its base branch, working tree and untracked files included, as
  `lmux task diff` does; any other workspace against HEAD in its cwd. Task
  cards show the same +/- totals. Git runs in `diff.rs`, off the main
  thread, through `flatpak-spawn --host` inside a Flatpak. Settings
  (Ctrl+,, `settings.rs`) edit the daemon's config.json through
  `config.set`, which validates and saves; the window applies font,
  scrollback and theme once the daemon has accepted them. With no daemon
  on its socket it starts `lmux daemon` in its own session
  (`autostart.rs`), as the GTK3 GUI does. `lmux-gui` (packaging/) starts
  it, or the GTK3 GUI with `--gtk3`. `tests/test_gui_rs.py` drives it
  under Xvfb.
- Remote (`lmux-gtk --remote [user@]host`, `app/src/remote.rs`): no lmux
  network port. An SSH tunnel forwards a local socket
  (`$XDG_RUNTIME_DIR/lmux-remote-<host>.sock`, owner only) to the remote
  daemon's, which still admits only its own user; a probe over SSH starts
  that daemon if needed. An fd cannot cross the tunnel, so panes attach
  as a stream (`pane.attach` mode `stream`): the daemon relays the view pty
  over the connection (`src/core/server.c`), and the client puts a local
  pty in front of it (`client/src/stream.rs`) so VTE sees a pty as usual.
  When the tunnel drops the agents keep running; the window restarts the
  tunnel and reattaches. A pane takes several views at once (up to 8:
  the desktop, a remote GUI, the web client): its output goes to all of
  them, keys come from any, and the size a view changed to last applies.
  The daemon stops reading a pane only when every view is behind; a slow
  view's own queue is capped and drops its oldest output. Paths a remote daemon reports are its machine's:
  the diff view and task totals do not run local git on them. Threat
  model: THREAT-MODEL.md.

The web client (`web/server.py`, `lmux web`) is a small HTTP server on
loopback (or a Tailscale address; anything else needs `--insecure-listen`).
Every request must name it in `Host`; everything but the sign-in form needs
the token, as a header or the cookie signing in sets; a browser POST must
carry its `Origin`; every response has a strict CSP (scripts only from
itself: `app.js` and the vendored xterm.js). A pane in the browser is one
more view of it: `GET /api/term/stream` attaches in stream mode and relays
the output as server-sent events; keys and sizes come back as POSTs. See
THREAT-MODEL.md.

Optional add-ons that are not part of the daemon live in `extensions/`
(for example `extensions/feeds`, calendar and email feeds).

## Source layout

```
include/            lmux.h (C API), lmux_json.h
src/core/           daemon library (files listed in the diagram above)
src/cli/main.c      CLI and `lmux daemon` entry point
src/browser.c       daemon-side browser command stub (rendering is in the GUI)
gui/                Python GTK3 GUI (gui/gtk4/: experimental GTK4 port)
gui-rs/             the new GUI in Rust: client/ (daemon protocol), app/ (GTK4)
extensions/         optional add-ons, not installed by default
web/                web client (`lmux web`): server.py, app.js, vendored xterm.js
tests/              C unit tests (test_*.c), Python integration suite
                    (test_integration.py), headless GUI tests
scripts/            build / test / package scripts (Node)
packaging/          .deb, AppImage and Flatpak recipes
```

## Building and testing

```bash
node scripts/build-core.mjs && node scripts/build-cli.mjs   # or: make build
node scripts/test.mjs --unit          # C unit tests (add --sanitize for ASan/UBSan)
python3 tests/test_integration.py     # integration suite against a real daemon
```

CI (`.github/workflows/ci.yml`) runs the build, the unit tests, the
integration suite, the headless GUI tests, a sanitizer build and cppcheck on
every pull request. Run integration suites one at a time: they share
socket paths.

## Related projects

lmux owes ideas to [cmux](https://github.com/manaflow-ai/cmux), where it
started; [herdr](https://github.com/ogulcancelik/herdr), whose per-pane agent
states and agents-drive-the-multiplexer socket API inspire lmux's planned
agent runtime; and [tmux](https://github.com/tmux/tmux), whose control mode
lmux implements.
