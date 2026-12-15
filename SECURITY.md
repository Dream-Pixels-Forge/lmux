# Security Policy

## Supported Versions

| Version | Supported          |
| ------- | ------------------ |
| 1.2.x   | :white_check_mark: |
| 1.0–1.1 | :x: (superseded — upgrade to 1.2.x) |
| 0.1.x   | :white_check_mark: |
| < 0.1   | :x:                |

Only the latest release receives security updates. Users on older versions
should upgrade.

## Threat model

Local use: the daemon's socket admits only its own user (`SO_PEERCRED`).
Remote and mobile access (Phase 5): see [THREAT-MODEL.md](THREAT-MODEL.md).

## Reporting a Vulnerability

If you discover a security vulnerability in lmux, please report it
responsibly. **Do not open a public GitHub issue.**

**Option 1 — Email**

Send a description to **security@lmux.dev** (or the maintainer's direct
email listed in `package.json`).

**Option 2 — GitHub Security Advisory**

Use [GitHub's private vulnerability reporting](https://github.com/Dream-Pixels-Forge/lmux/security/advisories/new)
to create an advisory directly.

Include:

- Steps to reproduce
- Affected version
- Potential impact
- Any suggested fix (if applicable)

## Response Timeline

| Action               | Target              |
| --------------------- | ------------------- |
| Acknowledgement       | Within **48 hours** |
| Critical fix          | Within **7 days**   |
| Non-critical fix      | Within **30 days**  |

We will coordinate disclosure with the reporter before any public
announcement.

## Security Measures

lmux applies the following hardening practices:

- **Socket ownership verification** — Clients refuse a daemon socket run
  by another user, so a socket squatted at the default path (for example
  `/tmp/lmux.sock` when `XDG_RUNTIME_DIR` is unset) cannot impersonate
  the daemon. The CLI checks the server's SO_PEERCRED uid after
  connecting (`src/cli/main.c`); the GUI checks the socket's owner
  (`gui/daemon_client.py`).

- **GUI lock is not a security boundary (ISS-0015)** — The GUI login
  dialog (`gui/auth.py`) is a screen-lock nicety against casual
  shoulder-surfing clicks. The daemon's trust boundary is the Unix
  domain socket with SO_PEERCRED UID checks: **the daemon trusts any
  same-UID socket peer**, and a local same-UID process can always
  talk to the socket directly. No GUI password prompt can stop it,
  so it does not try — `AuthBackend` verifies via the shadow
  database only, with no `su`/PAM fallbacks.
- **Rate limiting** — 1000 requests per 60 seconds per UID. When the
  rate limit table is full, new UIDs are denied (fail-closed).
  (`src/core/server.c`)
- **Path traversal prevention** — All file paths from client commands
  are validated against `..` sequences and absolute path escapes.
  Affected: snapshot save/load, file explorer create/delete/rename,
  SSH session save/restore, config load. (`src/core/model.c`)
- **JSON input validation** — All JSON received over the socket is
  validated for structural integrity before parsing. (`src/core/config.c`)
- **Structured error responses** — RFC 7807 format errors with no
  stack traces or internal paths leaked to clients.
- **CWD validation** — Shell injection prevention in workspace refresh
  validates current working directory exists and is accessible.
  (`src/core/model.c`)
- **ASan / USan in CI** — Every pull request and nightly build compiles
  and runs the test suite with AddressSanitizer and UndefinedBehaviorSanitizer
  enabled. (`.github/workflows/ci.yml`)
- **No hardcoded secrets** — Credentials and tokens are never stored in
  source. Auth fields are reserved for future use only.
- **Atomic config writes** — Config files are written to a temporary file
  then renamed, preventing corruption on crash. (`src/core/config.c`)
- **Update trust (fail-closed)** — The auto-updater (`gui/updater.py`)
  refuses network payloads unless they verify against a trusted Ed25519
  key, and extraction uses `filter="data"` on top of member validation:
  - No trusted key on disk → the update is **refused**, even when the
    feed-supplied SHA-256 matches (SHA-256 alone is self-attestation:
    the feed provides both payload and hash). The SHA-256 comparison
    survives only as a compat path when a key context exists.
  - The default feed URL is pinned at build time (`_DEFAULT_FEED`);
    a `~/.lmux/update_feed_url` override is honoured for development
    but logs a loud `SECURITY` warning on every use.
  - `install.sh` inside an update archive never auto-runs; execution
    requires explicit `allow_exec=True`.
  - **Key deployment (packagers):** generate an Ed25519 keypair at
    build time (`python3 -c "from nacl.signing import SigningKey; ..."`),
    keep the signing key offline, and ship the 32-byte public half as
    `gui/updates/update.pub` (preferred, takes precedence) or
    `/usr/share/lmux/update.pub` (`/app/share/lmux/update.pub` for
    Flatpak). Raw 32 bytes or 64 hex chars are accepted. Operators
    without a packaged key may install `~/.lmux/update.pub` manually.
    Until a key exists, the updater checks feeds but refuses to
    install — the offline/no-update path is unaffected.
- **Extension trust (TOFU + allowlist)** — Sidebar extensions
  (`gui/extensions.py`) are arbitrary Python in the GUI process, so the
  extension directory is trusted-only: bundled extensions load
  directly; any other directory is scanned only when listed in the
  `extensions.allowlist` config key (secure default: skipped with a
  stderr note); each allowlisted extension needs trust-on-first-use
  approval ("Enable X?" once/always/never) with its SHA-256 pinned in
  `~/.config/lmux/extension_trust.json`. A hash mismatch re-prompts
  and refuses when no prompt is wired (fail closed). Per-extension
  exception isolation in event fan-out is preserved. No sandbox: treat
  an approved extension as fully privileged.
- **Flatpak sandbox** — lmux is a terminal, so its Flatpak grants
  `--filesystem=home`: the shells and agents you run in it work on your
  files with your permissions, as in any terminal. Do not treat the
  sandbox as a boundary around what you run in lmux.
- **Task setup scripts (approve by content)** — A repository's
  `.lmux/setup.sh` runs in each new task worktree (`lmux task new`) only
  after the user approves that exact content: its SHA-256 is pinned per
  repository in `~/.config/lmux/task_setup_trust.json` (mode 0600), and
  any change asks again. The script is shown in full before approval.
  Off a terminal an unapproved script is skipped with a note (fail
  closed); `--trust-setup` and `lmux task trust --yes` are the explicit
  non-interactive approvals. It runs as the user with no sandbox.
- **HTTP log server (opt-in, token, loopback Host)** — The log server
  (`/api/logs`, `/api/logs/stream`) is off unless the daemon is started
  with `--http-port N` or `LMUX_HTTP_PORT=N`. It binds 127.0.0.1 only.
  Every request needs a random 256-bit token that changes on each start
  and is handed out only over the owner-only Unix socket (`lmux
  http.info`), so other local users who can reach 127.0.0.1 cannot read
  the logs. Requests whose `Host` header is not `127.0.0.1`, `localhost`
  or `[::1]` get 403, which blocks DNS-rebinding attacks from web pages.
  (`src/core/http_server.c`)

## Scope

This policy covers the `lmux` C core (`src/core/`), CLI (`src/cli/`),
Python GUI (`gui/`), and build/packaging scripts. Third-party dependencies
(such as VTE or GTK) are out of scope; report issues in those projects
directly.

## Disclosure Policy

We follow [coordinated disclosure](https://en.wikipedia.org/wiki/Coordinated_vulnerability_disclosure).
Researchers who report in good faith will not be pursued legally.
