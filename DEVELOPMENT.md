# Development Guide

## Prerequisites

- **C17** compiler (GCC or Clang)
- **Node.js** 18+ (build scripts)
- **Python 3** with PyGObject + VTE (GTK3 GUI)
- **Rust** (stable) with GTK 4.14+, libadwaita 1.5+ and VTE for GTK4 dev
  packages (the new GUI in `gui-rs/`; on Debian/Ubuntu:
  `libgtk-4-dev libadwaita-1-dev libvte-2.91-gtk4-dev`)
- **meson** / ninja (optional native build)
- **fakeroot** + **dpkg-deb** (for Debian packaging)

## Build

```bash
# Build everything
node scripts/run.mjs

# Build core library only
node scripts/build-core.mjs

# Build CLI binary only
node scripts/build-cli.mjs

# Debug build
node scripts/build-core.mjs --debug
node scripts/build-cli.mjs --debug

# Watch mode (auto-rebuild on source changes)
node scripts/dev.mjs

# Clean build artifacts
node scripts/clean.mjs

# The Rust GUI (gui-rs/): run it against a daemon
cd gui-rs && cargo run -p lmux-gtk -- [--socket PATH]
```

## Test

```bash
# Run all tests
make test

# Run C unit tests only
node scripts/test.mjs --unit

# Run integration tests only
python3 tests/test_integration.py -v

# Run fuzz tests
./tests/fuzz_json

# Run benchmarks
python3 tests/benchmarks.py

# Build with sanitizers (ASan/UBSan)
node scripts/build-core.mjs --sanitize
node scripts/test.mjs --sanitize --unit

# The Rust GUI: format, lints, tests (the client's tests start build/lmux)
cd gui-rs && cargo fmt --all --check && cargo clippy --all-targets -- -D warnings && cargo test
```

## Directory Structure

```
lmux/
├── src/
│   ├── core/              # C17 core library
│   │   ├── model.c        # Workspace/surface/pane model + all commands
│   │   ├── server.c       # UDS JSON server + auth + rate limiting
│   │   ├── config.c       # Configuration loader
│   │   └── osc.c          # OSC notification parser
│   ├── cli/
│   │   └── main.c         # CLI entry point + daemon mode
│   └── browser.c          # Browser integration (WebKit2GTK stub)
├── include/
│   ├── lmux.h             # Public API
│   └── lmux_browser.h     # Browser API
├── gui/                   # Python GTK3/VTE GUI
│   ├── main.py            # GTK window entry
│   ├── daemon_client.py   # UDS socket client
│   ├── terminal.py        # VTE terminal widget
│   ├── panes.py           # Tiled pane manager
│   ├── sidebar.py         # Workspace sidebar
│   └── ...                # Feature modules
├── tests/
│   ├── test_integration.py  # 217 integration tests
│   ├── test_model.c         # C unit tests
│   ├── test_browser.c       # Browser unit tests
│   ├── test_config.c        # Config unit tests
│   └── lmux.py              # Python test client
├── scripts/               # Build scripts (Node.js ESM)
├── packaging/             # Debian/AppImage packaging
└── .github/workflows/     # CI/CD
    ├── ci.yml             # Build + test + lint + package
    ├── nightly.yml        # Nightly build + release
    ├── release.yml        # Tag-triggered release
    ├── sbom.yml           # SBOM generation
    ├── sign.yml           # Container signing
    └── trivy.yml          # Dependency scanning
```

## Architecture

- **C core** (`src/core/`) — static library `liblmux_core.a` with all workspace/surface/pane logic
- **CLI** (`src/cli/`) — thin CLI wrapper that links against the core library
- **Server** (`server.c`) — Unix domain socket server, one-shot per connection, JSON wire protocol
- **Model** (`model.c`) — all command dispatch, ~7800 lines, handles 80+ commands
- **GUI** (`gui/`) — Python GTK3/VTE frontend, connects to daemon via socket

## Wire Protocol

Commands are newline-delimited JSON:
```json
{"cmd":"workspace.create","args":{"name":"my-project"}}\n
```

Responses:
```json
{"ok":true,"result":{"id":1,"title":"my-project"}}\n
```

Errors (RFC 7807):
```json
{"ok":false,"error":{"code":"not_found","message":"workspace not found"}}\n
```

## CI/CD

All workflows run on push to `main` and on PRs:
- **ci.yml** — build, unit tests, sanitizers, cppcheck, Debian packaging
- **nightly.yml** — nightly build + release
- **release.yml** — triggered by `v*` tags
- **sbom.yml** — SBOM generation on release
- **trivy.yml** — dependency vulnerability scanning

## Packaging

### Debian/Ubuntu
```bash
make install-deb
# Or: bash packaging/build-deb.sh
# Produces: dist/deb/lmux_<version>_amd64.deb
```

### AppImage
```bash
./packaging/build-appimage.sh
# Produces: build/lmux-<version>-x86_64.AppImage
```

## Working on the code

Notes for contributors, kept from the maintainers' handoff.

- Build with `node scripts/build-core.mjs && node scripts/build-cli.mjs` (or
  `make build`). Rebuild the CLI whenever you rebuild the core: it links the
  static library, so a stale `liblmux_core.a` gives confusing results.
- Fast checks: `node scripts/test.mjs --unit`, then `--sanitize --unit`.
  Full gate: `python3 tests/test_integration.py` (about 70 s).
- Run test suites one at a time, and never start a second integration
  runner while one is live: they share socket paths.
- GUI tests need a display: `xvfb-run -a python3 tests/test_gui_startup.py`.
  Without GTK bindings they skip, which looks like a pass.
- **Command replies:** build them with `RESULT_SETF(...)` /
  `RESULT_APPENDF(...)` and wrap every user string in `lmux_json_esc()`
  (`JESC()`). `test_json_fuzz` fails a new handler that forgets either.
- **Child processes:** don't install a SIGCHLD reaper and don't
  `waitpid(-1)`. The daemon's tick owns reaping (`reap_stray_children`);
  code that forks and waits for its own child does so under the model lock.
- Local cppcheck over `model.c` takes many minutes; CI's `lint` job runs it.
- The Flatpak manifest pins Python wheel tags to the GNOME SDK's Python. A
  preflight assertion in the manifest fails loudly when the SDK changes;
  re-probe the tags when it does.
- The Flatpak builds `lmux-gtk` offline from `packaging/cargo-sources.json`,
  one entry per crate in `gui-rs/Cargo.lock`. After changing Rust
  dependencies, run `python3 scripts/flatpak-cargo-sources.py`; CI's `lint`
  job fails while the two disagree.
- `LMUX_GTK_TIMING=1 lmux-gtk` prints the startup time (to the first frame
  showing the first workspace's terminals). `tests/test_gui_rs.py` holds a
  release build with 10 panes under 300 ms (`LMUX_GTK_STARTUP_BUDGET_MS`).
- Reproduce a failure before fixing it, and when a check fails but the diff
  can't explain it, check the check (a concurrent test runner caused one
  past "regression").
