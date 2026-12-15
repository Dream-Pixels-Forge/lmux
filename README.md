<p align="center">
  <img src="assets/banner.png" alt="lmux banner" width="100%">
</p>

<h1 align="center">lmux</h1>

<p align="center">
  <strong>A Linux terminal multiplexer for running AI coding agents side by side</strong>
</p>

<p align="center">
  <a href="https://github.com/Dream-Pixels-Forge/lmux/releases/tag/v1.2.0"><img src="https://img.shields.io/badge/release-v1.2.0-blue" alt="Release"></a>
  <a href="https://github.com/Dream-Pixels-Forge/lmux/actions/workflows/ci.yml"><img src="https://github.com/Dream-Pixels-Forge/lmux/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <img src="https://img.shields.io/badge/core-C17-orange" alt="Core">
  <img src="https://img.shields.io/badge/license-MIT-green" alt="License">
</p>

---

## What is lmux?

lmux is a terminal multiplexer for Linux, built for running several CLI
coding agents (Claude Code, Codex, OpenCode, ...) at once. A **C17 daemon**
owns every terminal and keeps it running whether or not a window is open. A
**GTK3/VTE GUI** and the **`lmux` CLI** are both clients of that daemon, over
a Unix socket that speaks JSON.

- **Linux-native.** The daemon and CLI are C17. The GUI is GTK.
- **The daemon owns the terminals.** Close the window and your agents keep
  running; the GUI and `lmux read-screen` see the same output.
- **Scriptable by agents.** Inside a pane, `lmux send-keys`, `lmux
  read-screen` and `lmux surface.split` act on that pane, so an agent can
  open and drive other panes.
- **tmux-compatible.** tmux command names work, and `lmux -C` speaks tmux
  control mode.
- **Hardened socket.** Owner-only access checked with SO_PEERCRED, rate
  limiting, path confinement, fuzzed JSON handling.

lmux is young. Per-agent status (working, blocked, idle) and a worktree per
task are on the roadmap, not in this release.

---

## Architecture

```
┌──────────────────────────────────────────────────────┐
│  lmux (CLI, C)            GUI (Python, GTK3 + VTE)   │
└────────┬───────────────────────────┬─────────────────┘
         │ Unix socket (JSON)        │ + view pty per pane
         ▼                           ▼   (SCM_RIGHTS)
┌──────────────────────────────────────────────────────┐
│  lmux daemon  (liblmux_core.a, C17)                  │
│    ├── model.c   — model + command dispatch          │
│    ├── server.c  — socket server, SO_PEERCRED check  │
│    ├── json.c    — request parsing, reply escaping   │
│    ├── control.c — tmux control mode (-C)            │
│    ├── osc.c     — OSC 9/99/777 + 133 parsing        │
│    └── config.c  — ~/.config/lmux/config.json        │
│  owns every pane's pty                               │
└──────────────────────────────────────────────────────┘
```

### Workspace Model

```
lmuxd
 ├── Workspace 1
 │    ├── Surface 1 (tab)
 │    │    ├── Pane 1  ← terminal
 │    │    └── Pane 2  ← terminal (split)
 │    └── Surface 2
 │         └── Pane 1
 ├── Workspace 2 (SSH)
 │    └── Surface 1
 │         └── Pane 1
 └── ...
```

- **Workspace** — named collection of surfaces
- **Surface** — tab within a workspace, containing one or more panes
- **Pane** — terminal session (local shell or SSH)

---

## Quick Start

### Build from source

```bash
# Install dependencies (Debian/Ubuntu)
sudo apt install build-essential gcc pkg-config \
  libgtk-3-dev libvte-2.91-dev \
  python3 python3-gi python3-gi-cairo \
  gir1.2-vte-2.91 gir1.2-gtk-3.0 gir1.2-glib-2.0 \
  nodejs

# Build everything
node scripts/run.mjs
```

### CLI usage

```bash
# Start the daemon (it runs in the foreground; the GUI starts one for you)
./build/lmux daemon &

# Create a workspace and list them
./build/lmux workspace.create my-project
./build/lmux workspace.list

# Split the focused pane, type into it, read it back
./build/lmux surface.split v
./build/lmux send-keys 'echo hello' Enter
./build/lmux read-screen

# Every command, and help for one
./build/lmux list-commands
./build/lmux surface.split --help
```

### GUI usage

```bash
# The GUI (GTK4, libadwaita, VTE; Rust). It starts the daemon if none runs.
cd gui-rs && cargo run --release -p lmux-gtk

# The previous GTK3 GUI, kept for one release (GTK3 + VTE)
python3 gui/main.py
```

Installed, `lmux-gui` starts the new GUI and `lmux-gui --gtk3` the GTK3 one.

To work with the agents on another machine, run the GUI here against the
daemon there, over SSH (key or agent login; `lmux` installed there):

```bash
lmux-gtk --remote user@host
```

lmux opens no network port for this: SSH carries it. If the connection
drops, the agents keep running on that machine and the window reconnects.

### Web client

```bash
lmux web            # http://127.0.0.1:8080, prints the sign-in token
```

The dashboard has a terminal: pick a pane, open it, type. It listens on
loopback only. From another device, reach it through a tunnel you already
trust: `ssh -L 8080:127.0.0.1:8080 host`, or Tailscale
(`python3 web/server.py --host <your 100.x address>`). Any other address
needs `--insecure-listen` and is plain HTTP. See THREAT-MODEL.md.
The Flatpak ships the new GUI; the .deb and AppImage still ship the GTK3 GUI.

### Install (Debian/Ubuntu)

```bash
# Build + install in one step
make install-deb

# Or build AppImage
./packaging/build-appimage.sh
```

> RPM: build the Flatpak (`make flatpak`) or use the deb / binary — `make rpm` is not available in v1.2.0 (no `packaging/lmux.spec`).

---

## Features

### Core

| Feature | Commands |
|---------|----------|
| **Workspace management** | `workspace.create`, `workspace.list`, `workspace.close`, `workspace.select`, `workspace.rename` |
| **Surface (tabs)** | `surface.create`, `surface.list`, `surface.close`, `surface.focus` |
| **Pane splits** | `surface.split`, `pane.focus`, `pane.close` |
| **Multi-window** | `window.create`, `window.list`, `window.close`, `window.focus`, `window.move_workspace` |

### Agent Features

| Feature | Commands |
|---------|----------|
| **Agent hibernation** | Auto-hibernate after 300s idle; `agent.hibernate`, `agent.resume`, `agent.list` |
| **Agent state** | Hooks report working / blocked / idle / done / failed per pane; `agent.report`, `agent.states`, `lmux agent wait blocked`, `agent.state` events |
| **Agent hooks** | `lmux agent-hooks install` adds state hooks to Claude Code, Codex, Gemini CLI, OpenCode and pi (diff first, backup, `uninstall`) |
| **Tasks** | `lmux task new "…" --agent claude`: a branch, a worktree and a workspace per task, so agents work in parallel without collisions; `task list`, `archive`, `rm`, `doctor` |

### Productivity

| Feature | Commands |
|---------|----------|
| **Tmux compatibility** | `tmux.new-session`, `tmux.split-window`, `tmux.select-pane`, `tmux.send-keys`, etc. |
| **Copy mode (vi)** | `pane.copy_mode.enter/exit`, `h/j/k/l/w/b/0/$/gg/G`, `select_start/end`, `yank`, `paste` |
| **File explorer** | `file_explorer.open/list/navigate/filter/sort/create_dir/delete/rename/search` |
| **Canvas layout** | `canvas.enable/disable/move_pane/resize_pane/set_z/get_layout/set_layout` |
| **Find in terminal** | `search.start`, `search.next`, `search.prev`, `search.cancel`, `search.status` |
| **Clipboard history** | `clipboard.copy`, `clipboard.paste`, `clipboard.list`, `clipboard.clear` |
| **Workspace templates** | `template.list`, `template.create`, `template.save`, `template.delete` |

### Information Panels

| Feature | Commands |
|---------|----------|
| **Feed panel** | `feed.panel.create`, `feed.panel.list`, `feed.panel.close`, `feed.entry.add`, `feed.entry.list` |
| **Performance profiling** | `profile.status`, `profile.start`, `profile.stop`, `profile.list` |

Calendar (.ics) and email (mbox) feeds are an optional extension, not part
of the daemon: see [extensions/feeds](extensions/feeds/README.md).

### Notifications

| Feature | Commands |
|---------|----------|
| **OSC notifications** | Automatic terminal bell detection |
| **Visual rings** | `notification_ring.add`, `notification_ring.clear` |
| **Event hooks** | `notification_hook.add` — trigger commands on events |

---

## Security

lmux applies defense-in-depth hardening:

| Measure | Description |
|---------|-------------|
| **Socket authentication** | `SO_PEERCRED` UID verification — only owner can connect |
| **Socket permissions** | `chmod(0600)` — owner-only access |
| **Rate limiting** | 1000 req/60s per UID, fail-closed on table full |
| **Path traversal prevention** | All file paths validated against `..` sequences |
| **TOCTOU protection** | Bind-first pattern with stale socket detection |
| **Input validation** | JSON structure validated before dispatch |
| **Structured errors** | RFC 7807 format, no stack traces leaked |
| **CWD validation** | Shell injection prevention in workspace refresh |
| **Atomic writes** | Config files use write-to-temp + rename |
| **Structured logging** | JSON logging via `LMUX_LOG_JSON=1` |
| **HTTP log server** | Off by default (`lmux daemon --http-port N`). Loopback only, per-start token from `lmux http.info`, `Host` must be loopback |

See [SECURITY.md](SECURITY.md) for the full security policy.

---

## Configuration

lmux reads configuration from `~/.config/lmux/config.json`:

```json
{
  "font_family": "Fira Code",
  "font_size": 14,
  "theme": "dark",
  "default_shell": "/bin/zsh",
  "auto_save_session": true,
  "groups": {
    "dev": ["workspace-1", "workspace-2"],
    "ops": ["workspace-3"]
  },
  "keybindings": {
    "split-v": "C-b %",
    "split-h": "C-b \""
  }
}
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `font_family` | string | `monospace` | Terminal font |
| `font_size` | int | `12` | Font size |
| `theme` | string | `"dark"` | `"dark"` or `"light"` |
| `default_shell` | string | system `$SHELL` | Shell for new panes |
| `auto_save_session` | bool | `true` | Auto-save/restore sessions |

### Session snapshots

`snapshot.save [path]` and `snapshot.load [path]` persist the workspace
model. With no explicit path both default to `snapshot.json` inside the
data directory:

- `$XDG_DATA_HOME/lmux/snapshot.json` when `XDG_DATA_HOME` is set,
- otherwise `~/.local/share/lmux/snapshot.json` (`/tmp/lmux/snapshot.json`
  as a last resort when `HOME` is unset).

A relative `path` resolves under that data directory; an absolute `path`
is accepted only when it points inside it, otherwise the command fails
with `invalid_params`.

> **Migration note:** older releases defaulted to `~/.lmux_snapshot.json`.
> That file is no longer loaded automatically. To keep it, move it once:
>
> ```sh
> mkdir -p ~/.local/share/lmux
> mv ~/.lmux_snapshot.json ~/.local/share/lmux/snapshot.json
> ```
>
> (Use `$XDG_DATA_HOME/lmux/snapshot.json` as the destination when
> `XDG_DATA_HOME` is set.)

---

## CLI Commands

| Command | Description |
|---------|-------------|
| `version` | Print version |
| `help` / `list-commands` | Show available commands |
| `<command> --help` | Show help for one command |
| `daemon` | Run the daemon (foreground) |
| `workspace.list` | List workspaces |
| `workspace.create <title>` | Create a workspace |
| `workspace.close <id>` | Close a workspace |
| `workspace.select <id>` | Focus a workspace |
| `workspace.rename <id> <title>` | Rename a workspace |
| `surface.create [ws_id] [title]` | Create a surface (tab) |
| `surface.split <h\|v> [s_id] [ws]` | Split; inside a pane, splits that pane |
| `pane.list` | List panes |
| `send-keys <keys...>` | Type into a pane (`Enter`, `Tab`, `C-c` are key names) |
| `read-screen` | Print a pane's recent output |
| `events` | Show model events |
| `notification.list` / `notification.clear` | List or clear notifications |
| `-C` | tmux control mode |

---

## GUI Keyboard Shortcuts

| Shortcut | Action |
|----------|--------|
| `Ctrl+Shift+T` | New surface (tab) |
| `Ctrl+Shift+W` | Close surface |
| `Ctrl+Shift+E` | Split pane vertical |
| `Ctrl+Shift+D` | Split pane horizontal |
| `Ctrl+Shift+X` | Close pane |
| `Ctrl+Shift+N` | New workspace |
| `Ctrl+Shift+Alt+W` | Close workspace |
| `Ctrl+Shift+P` | Command palette |
| `Ctrl+Shift+S` | Toggle sidebar |
| `Ctrl+Shift+B` | Toggle browser panel |
| `Ctrl+Shift+O` | Reopen last session |
| `Ctrl+Shift+Q` | Quit |
| `Ctrl+Shift+Arrow` | Focus prev/next pane |

Plain `Shift+letter` and `Ctrl+letter` always go to the terminal. Custom
bindings live in `~/.config/lmux/shortcuts.json`.

---

## GPU Rendering (Experimental)

lmux has an experimental GTK4 frontend with GPU-accelerated rendering:

```bash
# Auto-detect GPU backend
./scripts/launch-gtk4.sh

# Force specific renderer
GSK_RENDERER=opengl python3 gui/gtk4/main.py
GSK_RENDERER=vulkan python3 gui/gtk4/main.py
```

| Feature | GTK3 | GTK4 |
|---------|------|------|
| Rendering | CPU (Cairo) | GPU (OpenGL/Vulkan) |
| Compositing | Window manager | Built-in |
| Animations | Manual | Automatic (GSK) |

---

## Control Mode (tmux `-C` compatible)

Headless scripts can drive the daemon with a tmux-style control protocol
over the Unix socket. Open a persistent connection whose first request is
`control.attach`; the connection stays open and every command reply is
framed as a `%block`:

```
%begin <epoch> <seq> 0
{"ok":true,"result":{...}}
%end <epoch> <seq> 0          (ok:true)
%error <epoch> <seq> 0       (ok:false, replaces %end)
```

Async notifications stream between blocks (deferred while a block is
open): `%layout-change`, `%session-changed`, `%window-pane-changed`,
`%output`, `%subscription-changed`, `%dropped <n>`.

Subscribe to a filtered notification stream (tmux `refresh-client -B`
form):

```bash
lmux refresh-client -B lo:layout        # layout notifications only
lmux refresh-client -B lo:output        # replace `lo` with an output-only filter
```

Filter `what` values: `layout`, `session`, `pane`, `output` (substring
match). No active subscriptions ⇒ every class is delivered. Backpressure:
per-client 1024-line queue; overflow drops oldest `%output` lines and
reports it as `%dropped <n>`. One-shot JSON clients never see `%` lines.

Tests: `tests/test_control_mode.py`.

---

## Testing

```bash
# Run all tests
make test

# Run C unit tests only
node scripts/test.mjs --unit

# Run integration tests only
python3 tests/test_integration.py -v

# Run unit tests (incl. the OSC and JSON-protocol fuzzers) under ASan/UBSan
node scripts/test.mjs --sanitize --unit

# Run benchmarks
python3 tests/benchmarks.py
```

**What CI runs** (see the badge above for the current status):
- C unit tests, plus the same suite under AddressSanitizer/UBSan
- Fuzzers for the OSC parser and the JSON request parser/dispatcher
- The Python integration suite against a real daemon
- Performance benchmarks (p99 < 50ms)

---

## Comparison with cmux

| Feature | cmux | lmux |
|---------|------|------|
| **Platform** | macOS only | Linux (cross-platform core) |
| **Core** | Swift/Ghostty | C17 static library |
| **Security** | Basic auth | Rate limiting, path traversal, TOCTOU |
| **Clipboard history** | No | Yes |
| **Workspace templates** | No | Yes |
| **Performance profiling** | No | Yes |
| **Tmux compat** | Partial | Full (10 commands) |
| **Tests** | ~100 | ~400 integration + C unit + fuzz |
| **Supply chain** | None | SBOM + signing + Trivy |


### Credits and inspiration

- [cmux](https://github.com/manaflow-ai/cmux): lmux began as a Linux take on
  its agent-first terminal (vertical tabs, notification rings, a socket API).
- [herdr](https://github.com/ogulcancelik/herdr): per-pane agent states
  (working, blocked, idle) and agents that drive the multiplexer over a
  socket, including waiting until another agent is blocked. These are the
  model for lmux's planned agent runtime.
- [tmux](https://github.com/tmux/tmux): command names and the control-mode
  protocol that lmux implements.

---

## Packaging

### Debian/Ubuntu

```bash
make install-deb
# Produces: dist/deb/lmux_<version>_amd64.deb
```

### AppImage

```bash
./packaging/build-appimage.sh
# Produces: build/lmux-<version>-x86_64.AppImage
```

### Static binary

```bash
# Build with musl for fully static binary
node scripts/build-cli.mjs --static
```

See [DEVELOPMENT.md](DEVELOPMENT.md) for build instructions, test commands, and architecture details.

---

## Contributing

1. Fork the repository
2. Create a feature branch (`git checkout -b feat/my-feature`)
3. Commit changes (`git commit -m 'feat: add my feature'`)
4. Push to branch (`git push origin feat/my-feature`)
5. Open a Pull Request

All changes must pass the full test suite (`make test`) before merge.

---

## License

MIT — see [LICENSE](LICENSE)
