<p align="center">
  <img src="assets/banner.png" alt="lmux banner" width="100%">
</p>

<h1 align="center">lmux</h1>

<p align="center">
  <strong>Terminal multiplexer for AI coding agents — Linux-native, enterprise-grade</strong>
</p>

<p align="center">
  <a href="https://github.com/Dream-Pixels-Forge/lmux/releases/tag/v1.2.0"><img src="https://img.shields.io/badge/release-v1.2.0-blue" alt="Release"></a>
  <a href="https://github.com/Dream-Pixels-Forge/lmux/actions/workflows/ci.yml"><img src="https://github.com/Dream-Pixels-Forge/lmux/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <img src="https://img.shields.io/badge/core-C17-orange" alt="Core">
  <img src="https://img.shields.io/badge/license-MIT-green" alt="License">
</p>

---

## What is lmux?

lmux is a modern terminal multiplexer designed for running multiple AI coding agents in parallel. It combines a **C17 core daemon** with a **GTK3/VTE GUI**, communicating over Unix domain sockets with a JSON wire protocol.

**Key advantages:**
- **Linux-native** — cross-platform C core (cmux is macOS-only)
- **Enterprise security** — path traversal prevention, rate limiting, TOCTOU protection
- **Agent-optimized** — hibernation, teams, cloud VMs, clipboard history
- **Tmux-compatible** — familiar commands work out of the box
- **Embeddable** — `liblmux_core.a` static library

---

## Architecture

```
┌──────────────────────────────────────────────────────┐
│  lmux (CLI)              lmux-gui (Python GTK3/VTE)  │
│  C binary                 GUI frontend               │
└────────┬───────────────────────────┬─────────────────┘
         │ Unix domain socket (JSON) │
         ▼                           ▼
┌──────────────────────────────────────────────────────┐
│  lmuxd — Core Daemon                                 │
│  liblmux_core.a (C17 static library)                 │
│    ├── model.c   — workspace/surface/pane lifecycle  │
│    ├── server.c  — UDS JSON server + auth            │
│    ├── config.c  — configuration loader              │
│    └── osc.c     — OSC notification parser           │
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
# Start daemon
./build/lmux daemon --detach

# Create a workspace
./build/lmux workspace create --name "my-project"

# List workspaces
./build/lmux workspace list

# Show all commands
./build/lmux help
```

### GUI usage

```bash
# Requires GTK3 + VTE
python3 gui/main.py
```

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
| **Agent teams** | `team.create`, `team.add`, `team.remove`, `team.list`, `team.dispatch`, `team.delete` |
| **Cloud VMs** | `cloud_vm.list`, `cloud_vm.create`, `cloud_vm.destroy`, `cloud_vm.ssh` |
| **iOS companion** | `ios.register`, `ios.status`, `ios.notify`, `ios.unregister` |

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
| **Feed panel** | `feed.create`, `feed.list`, `feed.close`, `feed.entry_add/list` |
| **Calendar** | `calendar.import`, `calendar.today`, `calendar.upcoming` |
| **Email** | `email.import`, `email.list`, `email.search` |
| **Weather** | `weather.get`, `weather.set_location`, `weather.refresh` |
| **Performance profiling** | `profile.status`, `profile.start`, `profile.stop`, `profile.list` |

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
| `help` | Show available commands |
| `daemon` | Run in daemon mode |
| `daemon --detach` | Run daemon in background |
| `workspace list` | List all workspaces |
| `workspace create [--name <name>]` | Create workspace |
| `workspace close <id>` | Close workspace |
| `workspace select <id>` | Switch to workspace |
| `workspace rename <id> <name>` | Rename workspace |
| `surface create <workspace_id>` | Create surface (tab) |
| `surface split <ws_id> <surf_id> [h\|v]` | Split pane |
| `pane.create` | Create pane |
| `notification list` | List notifications |
| `notification clear` | Clear all |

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
| **Agent teams** | No | Yes (create/add/dispatch/delete) |
| **Cloud VMs** | No | Yes (list/create/destroy/ssh) |
| **Clipboard history** | No | Yes |
| **Workspace templates** | No | Yes |
| **Performance profiling** | No | Yes |
| **Tmux compat** | Partial | Full (10 commands) |
| **Tests** | ~100 | ~400 integration + C unit + fuzz |
| **Supply chain** | None | SBOM + signing + Trivy |

See [dev-notes/COMPARISON.md](dev-notes/COMPARISON.md) for detailed analysis.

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
