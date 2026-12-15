# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Security
- The web dashboard (`lmux web`, `web/server.py`) could be driven by any
  web page you visited while it ran, and by any other user on the machine.
  It answered every Host name, so a page could rebind its own name to
  127.0.0.1 (DNS rebinding), load the dashboard, read the command token
  out of it, and run commands in your terminals. Its read API needed no
  token at all. Now: requests must name this server in Host (loopback, or
  the `--host` given); `/api/*` needs the token (header, or the cookie set
  by signing in with it); the page is only served after signing in, and
  the token is printed where the server started instead of being served;
  a browser POST must come from this origin.
- `lmux web` looked for `web/server.py` in the current directory first, so
  running it inside a cloned repository ran that repository's script. It
  now only uses the dashboard next to its own binary or in
  /usr/share/lmux.
- The HTTP log server is now opt-in and authenticated. It used to start
  with every daemon on 127.0.0.1:8080 with no access control, so any local
  user could read the daemon's logs, a web page could read them through
  DNS rebinding, and it took the port most dev servers use. Start it with
  `lmux daemon --http-port N` (or `LMUX_HTTP_PORT=N`). Each request needs
  the per-start token from `lmux http.info`, as `Authorization: Bearer` or
  `?token=`, and a loopback `Host` header. `lmux logs --follow` gets the
  port and token over the Unix socket and says how to enable the server
  when it is off.
- Command replies now JSON-escape every user-supplied string. 112 values were
  inserted raw: titles, names, paths, hosts, hook commands, config values and
  error-message fragments. One `"` in any of them made the reply invalid
  JSON, or let it carry extra fields.
- Replies grow to fit instead of being written with `written += snprintf(...)`.
  An over-long value used to push `written` past the buffer, so the next
  `result_cap - written` wrapped around and the following write overflowed
  the heap. Fifteen list commands had the same pattern in fixed stack
  buffers.
- `events`: `after_seq` was copied into the reply as a bare value, so a
  non-numeric one could add fields that the server then read back; it now
  accepts digits only. The server parses the stream filters with the JSON
  helpers instead of `strstr`.
- Fixed a stack buffer overflow in the daemon's JSON string parser: a
  `\uXXXX` escape landing at the end of a field's buffer wrote past it, so a
  single request could crash `lmuxd` (and every terminal it owns). A string
  ending in a lone backslash also read past the end of the request.
- Event-stream payloads (`notification.created`, `workspace.created`,
  `surface.renamed`, `agent.*`, `browser.*`, buffer/hook events, ...) now
  JSON-escape user text; a quote in a title or notification could break or
  forge events for every subscriber. Same for `pane.list` `formatted`.
- Request fields are only matched as real JSON keys, never as text inside a
  value, and `cmd`/`args` only at the top level of the request.
- Socket auth compares the peer to the daemon's own UID instead of
  `stat()`ing the socket path; concurrent connections are capped (256).

### Fixed
- `lmux web` passed only `--port` to the dashboard server, so `--host`
  (a Tailscale address, to reach it from a phone) and `--insecure-listen`
  were ignored. Every option is passed through now.
- Flatpak: the sandbox had no access to the home folder, so shells and
  agents in lmux could not see the user's projects, and `lmux agent-hooks`
  could not reach the agents' configs. The Flatpak now has
  `--filesystem=home`.
- `lmux web --port N` ignored N and always used 8080.
- A workspace created with a directory could lose it to the daemon's own
  directory, and every pane opened after that started there. The cwd
  tracker read a new pane's directory between fork and exec, before the
  child had moved to the workspace's directory. It now skips a process
  that has not exec'd yet.
- `workspace.refresh` set every listening port on the machine as the
  workspace's ports. Ports are now found per workspace.
- Every workspace showed the same directory and branch (the GUI's or the
  daemon's). A workspace now reports where its focused pane actually is
  and the branch checked out there (worktrees included), updated within a
  second, with a `workspace.updated` event.
- The sidebar's waiting marker cleared as soon as you opened the workspace,
  while its agent was still blocked. The marker now follows the agent's
  state: it stays until the agent moves on.
- OSC 9/99/777 notifications printed by an agent were dropped since the
  daemon took over the ptys: nothing turned them into notifications. The
  daemon now raises them, pinned to the pane, with `"source":"osc"`.
- OSC 777 and OSC 99 notifications decoded to empty text: the parser lost
  the separator between metadata and body. OSC 777 now gives "title: body"
  and only for `notify`. OSC 9 progress sequences (`9;4;...`) are no longer
  read as notifications, and OSC 777's `notify` no longer counts as
  "waiting".
- OSC 133 `D;<code>`, the form most shells send, now records the exit code
  (only `D<code>` worked).
- Request arguments are matched on their outermost keys only. A key nested
  inside another argument's value (`{"meta":{"title":"x"},"title":"y"}`)
  used to be found first, so it could replace the real argument.
  `clipboard.paste` read `index` with a raw text search; it now reads the
  `index` argument.
- Long values are no longer cut short in replies and events. Escaped
  strings went through sixteen 4 KiB per-thread slots, so a value whose
  escaped form passed 4 KiB was truncated (a 2 KiB clipboard entry of
  control characters is 12 KiB escaped). The slots now grow to fit and are
  freed when their thread exits.
- The CLI refuses a daemon socket served by another user. Without
  `XDG_RUNTIME_DIR` its default is `/tmp/lmux.sock`, which another local
  user could create first and then read our `send-keys` payloads. It checks
  the server's SO_PEERCRED uid after connecting.
- In the daemon, `pane-died` / `pane-exited` hooks now fire and pane exit
  codes are kept. The daemon's SIGCHLD handler reaped every child with
  `waitpid(-1)`, so the per-pane check found nothing to read. The handler now
  only wakes the main loop. Each tick checks panes first and then reaps only
  children no pane owns (pipe-pane, notifications, resumed agents), so nothing
  is left as a zombie.
- Snapshot loading decodes `\uXXXX` escapes. Titles with control characters
  used to come back as the literal text `u0007`. An over-long value is
  truncated at a whole UTF-8 character and logged, instead of being cut
  silently.
- Turning **Auto-save session** off now works. The daemon always restored
  the last snapshot at startup (the setting's `restore_on_start` was set but
  never read) and always saved one on quit, so an old session kept coming
  back. The setting now controls both, takes effect immediately when changed
  from Settings (`config.set`), and the shutdown path no longer saves a second
  copy to a recomputed path that ignored a custom `auto_save_path`.
- `lmux workspace.list` printed only the first workspace: the CLI's
  single-object output matched the first `"id"` anywhere in the reply, so a
  list's first element was printed alone. Titles with quotes now also print
  unescaped.
- The sidebar no longer shows two file browsers. The built-in "Files"
  extension tab duplicated the File Explorer panel, and listed the GUI
  process's working directory rather than the workspace's. Removing it also
  narrows the sidebar from 364px to 316px (window minimum width 447 → 397px).
- Replies that escaped two values with `JESC()` (`template.create`,
  `cloud.vms.create`, `team.add`, `file_explorer.open_file`/`create_dir`) printed
  one of the values twice, because both calls shared a single buffer.
  `template.create` reported the workspace title as the template name.
- `workspace.env` listing cut keys using the raw string's length applied to
  the escaped string, which gave wrong keys and could split an escape.
- `naming.suggest` could cache a list truncated mid-element and later replay
  it as invalid JSON.
- `lmux_app_free` now frees windows, SSH sessions and feed panels/entries
  that are still open at shutdown.
- Emoji and other non-BMP characters (`\ud83d\ude00` pairs) decode
  correctly instead of becoming U+FFFD.
- `buffer-*`, `hook-fired`, `window.created`, `ssh.session_created`,
  `feed.panel_created` and `weather.refreshed` events carried
  `"data":{{...}}`, which is not valid JSON.
- HTTP log server: an early read failure could release an SSE slot it never
  took (uninitialized flag); writes now retry short writes; the heartbeat
  timer is per connection instead of shared across threads.
- `#{...}` format expansion no longer truncates long URLs to 255 bytes and no
  longer has a shared static fallback buffer.
- Build is warning-free under `-Wall -Wextra -Wpedantic`.

### Added
- Phone approvals (Phase 5.3b). "Pair a phone" on the web dashboard shows
  a QR code (single use, 2 minutes); the phone then gets a page listing the
  prompts waiting while `lmux away` is on, each with Allow and Deny, and
  nothing else: its device token cannot open the dashboard, terminals or
  commands. Tokens last 30 days and are stored hashed. `lmux devices`
  lists paired phones; `lmux devices revoke ID|all`, `renew ID` and
  `pair` (a code to type in) manage them.
- Approvals while you are away (Phase 5.3a). `lmux away on` makes Claude
  Code's permission prompts wait for an answer instead of the desktop
  dialog; `lmux approvals` lists them and `lmux approvals allow|deny <id>
  <hash>` answers one (the phone page in 5.3b uses the same commands). The
  answer goes back as the hook's decision, never as keystrokes, and only
  to the exact prompt you saw. `lmux away off` sends any waiting prompt
  back to the desktop. Re-run `lmux agent-hooks install claude` to get the
  new PermissionRequest hook; `agent-hooks status` shows older installs as
  partial.
- The web client has a terminal: pick a pane, open it, type (vendored
  xterm.js 5.5, no CDN). It is one more view of the pane, next to the
  desktop's. The page is served with a strict Content-Security-Policy (no
  inline script; the dashboard's script moved to `web/app.js`), cannot be
  framed, and carries no token (the sign-in cookie authenticates). The
  server listens on loopback, a Tailscale address, or anything else only
  with `--insecure-listen`; idle connections close after 30 s.
- A pane can be viewed by several clients at once (up to 8): the desktop
  GUI, `lmux-gtk --remote` from another machine, the web client. Output
  goes to all of them and keys come from any; the size a view changed to
  last applies. A new attach used to replace the previous view, so
  opening a pane remotely cut it off on the desktop. A view that stops
  reading no longer holds up the others.
- `lmux-gtk --remote [user@]host`: the GUI here, the daemon on another
  machine, over an SSH tunnel to its Unix socket (no lmux network port;
  SSH authenticates). The daemon is started there if needed. Losing the
  connection loses no agent: the window restarts the tunnel and
  reattaches. Task diffs and change counts are not shown for a remote
  workspace yet (they would run local git on the remote machine's paths).
- `pane.attach` mode `stream`: the pane's terminal over the connection
  itself, for clients that cannot receive an fd (a forwarded socket).
- The new GUI, in Rust (`gui-rs/`, gtk4-rs + libadwaita + vte4), first
  slice: `lmux-gtk` lists workspaces with their agent state and renders the
  selected workspace's pane, attached to the daemon's terminal, updating
  from the event stream. `lmux-client` is the daemon protocol as a Rust
  library. CI builds, lints and tests it. The GTK3 GUI is unchanged.
- `lmux-gtk` shows each workspace's tabs and splits, one terminal per
  pane, and follows changes made elsewhere (CLI, agents). Ctrl+Shift+E/D
  split, X closes a pane, T/W open and close tabs, N adds a workspace and
  the arrows move focus, also while a terminal has the keyboard (the GTK3
  GUI's palette key lost to VTE). Task workspaces get a badge.
- `lmux-gtk`: Ctrl+Shift+U goes to the next agent waiting on you (blocked
  or failed, longest waiting first), across workspaces and tabs; a header
  button shows how many there are. Ctrl+Shift+Z zooms the focused pane.
  Ctrl+K (or Ctrl+Shift+P) opens a command palette with fuzzy ranking over
  every action and workspace. After a split made elsewhere, the focused
  terminal keeps the keyboard (the first keys typed used to be lost).
- `lmux-gtk`: Ctrl+Shift+G shows what a task changed against its base
  branch (uncommitted and untracked files included): changed files with
  their line counts, and each file's diff in colour. Other workspaces show
  their uncommitted changes. Task cards in the sidebar show +/- totals.
- The Flatpak ships the new GUI: `lmux-gui` starts `lmux-gtk`, and
  `lmux-gui --gtk3` the GTK3 GUI for one more release. Crates are vendored
  for the offline build (`packaging/cargo-sources.json`, generated from
  `gui-rs/Cargo.lock` by `scripts/flatpak-cargo-sources.py`). The .deb
  and AppImage keep the GTK3 GUI for now.
- `lmux-gtk` palette: Enter runs what the typed text ranks first, even
  when it comes right after the typing. The list used to update 150 ms
  after the last key, so a quick Enter ran the first row of the old list
  (usually "New workspace").
- `lmux-gtk` starts the daemon when none is running (`LMUX_NO_AUTOSTART=1`
  turns that off), like the GTK3 GUI. Startup with 10 panes: about 170 ms
  measured under Xvfb, held under 300 ms by a test.
- `lmux-gtk`: settings (Ctrl+, or the gear): theme, terminal font,
  scrollback, session saving and the shell for new panes. They are the
  daemon's config.json, changed through `config.set`; a value the daemon
  refuses is reported and not applied. The font is applied at start.
- `lmux-gtk` palette: the search box keeps the keyboard. Before, the
  dialog could move focus to the first row, so Enter ran that row whatever
  was typed. Closing any dialog gives the keyboard back to the terminal.
- `lmux task status [NAME]`: branch, ahead/behind, changes, agent state,
  listening ports, and the branch's PR with its review and checks (via
  `gh`). `task list` shows ports, and `task list --pr` the PRs.
- Each workspace reports the TCP ports its own processes listen on
  (`ports` in `workspace.list` and on tasks), e.g. a dev server started in
  one of its panes.
- Reviewing a task: `lmux task diff` (changes since its base, uncommitted
  included; `--stat`, `--pane`), `task commit -m`, `task push`, `task pr`
  (push, then `gh pr create`; refuses uncommitted work) and `task open`.
  Inside a task's worktree the task name can be left out.
- Per-repository task setup: `.lmux/setup.sh` runs in each new task's
  worktree (install dependencies, copy `.env` from the main checkout, ...)
  once you approve its exact content. lmux shows it, pins its SHA-256, and
  asks again when it changes. `lmux task trust` reviews and approves it;
  `--no-setup` skips it; a failing script leaves no task behind.
- `lmux task`: run several agents on one repository without collisions.
  `lmux task new "fix the login redirect" --agent claude` creates branch
  `lmux/<name>` and a worktree outside the repository
  (`$XDG_DATA_HOME/lmux/worktrees`), and opens a workspace there running
  the agent with that prompt. `task list` shows each task's branch,
  changes, ahead/behind and agent state; `task archive` drops the worktree
  and keeps the branch; `task rm` drops both (an unmerged branch only with
  `--force`); `task doctor --fix` cleans up orphaned worktrees.
- Tasks, the daemon side of `lmux task`: `task.create` registers a git
  worktree as a task, with a workspace rooted there whose first pane runs
  the given command (the agent). `task.list`, `task.get` and `task.remove`.
  Tasks are saved in the session snapshot and come back with their panes
  in the worktree.
- `workspace.create --cwd DIR`: its panes start in DIR. Panes now start in
  their workspace's directory.

- Agent state per pane: starting, working, blocked, idle, done, failed.
  `lmux agent report <state> [--agent NAME] [--reason TEXT] [--session ID]
  [--from-stdin]` sets it from an agent's hooks (the pane defaults to
  `$LMUX_PANE_ID`), and each change emits an `agent.state` event carrying
  the previous state. The pane's exit marks a reporting agent done or
  failed. `agent.states` lists agents with counts per state, and
  `lmux agent wait <state> [--pane N] [--timeout S]` returns as soon as an
  agent reaches it (exit 124 on timeout).
- `lmux agent <sub>` now works as well as `lmux agent.<sub>`.
- The sidebar shows each workspace's agent state: a red dot and the reason
  while an agent is blocked, a cross when it failed, then working, idle
  and done markers. `workspace.list` gains an `agent` headline (the pane
  that most needs you, with counts per state).
- Agents without hooks get a state too. When a known agent is a pane's
  foreground process, lmux infers working (output), blocked (it printed a
  notification and nobody has typed yet), idle (quiet) and done (it left the
  foreground). These carry `"source":"heuristic"` in `agent.state` and
  `agent.states`; a hook report on the pane turns the guessing off.
- `lmux agent-hooks status|diff|install|uninstall [claude|codex|gemini]`
  installs lmux's state hooks into Claude Code (`~/.claude/settings.json`),
  Codex (`~/.codex/hooks.json`) and Gemini CLI (`~/.gemini/settings.json`).
  It prints a diff, asks before writing (or `--yes`), backs up the file,
  keeps everything else in it, and `uninstall` removes only lmux's entries.
  The hooks do nothing outside an lmux pane. Codex asks you to trust new
  hooks before it runs them.
- `lmux agent-hooks install opencode pi` writes a plugin for OpenCode
  (`~/.config/opencode/plugins/lmux-agent-state.js`) and an extension for pi
  (`~/.pi/agent/extensions/lmux-agent-state.js`) that report the same states
  from their event APIs. An existing file that lmux did not write is never
  overwritten or removed.
- `src/core/json.c` / `include/lmux_json.h`: the shared JSON field helpers
  used by the dispatcher, server and config loader.
- `tests/test_json_fuzz.c`: regressions plus fuzzing of the JSON layer and
  dispatcher, asserting every response and event stays valid JSON.

### Removed

- `gui/hooks_setup.py`: it wrote `lmux agent.spawn` commands into lmux's
  own hook table instead of the agents' configs, so no agent ever ran them.
  `lmux agent-hooks` replaces it.
- Commands that reported success without doing anything. They now fail with
  error code `removed` (one release), then become unknown commands:
  - `weather.*` returned temperatures made up from a hash of the place name.
  - `cloud.vms.*` kept "VMs" in an in-memory list and called them running.
  - `team.*`: `team.dispatch` answered "dispatched" and sent nothing.
  - `companion.*` (the daemon's phone-companion commands) answered "sent"
    without contacting a device. The GUI pairing module `gui/companion.py`
    is unchanged.
  - `auth`, `auth.login`, `auth.logout`: a stub. The daemon's access control
    is the socket's SO_PEERCRED check.
- `calendar.*` and `email.*` moved out of the daemon into the optional
  [lmux-feeds](extensions/feeds/README.md) extension. The daemon answers them
  with `removed` and a pointer to the extension.

### Added
- Protocol v2, opt-in per request: send `"v":2` and an optional `"id"`, and
  the reply starts with the same `"v"` and `"id"`, so clients can match
  replies to requests. Requests without `"v"` get v1 replies, unchanged.
- `hello` handshake: the protocol versions the daemon speaks (1, 2), the
  one picked for the client's `versions`, the daemon version and its
  capabilities.
- `feed.entry.list` now returns the panel's `entries` (seq, event_type,
  source, text, timestamp) as well as `count`.
- `extensions/feeds/lmux_feeds.py`: calendar and email import and queries,
  against daemon feed panels. `calendar upcoming --days` now filters by date;
  the daemon version ignored it.

## [1.2.0] - 2026-10-13

### Changed

- Session snapshot default moved to the data directory
  (`$XDG_DATA_HOME/lmux/snapshot.json`, else
  `~/.local/share/lmux/snapshot.json`); `snapshot.save`/`snapshot.load`
  confine paths to that directory. The legacy default
  `~/.lmux_snapshot.json` is no longer loaded — move it once to the new
  location (see "Session snapshots" in the README).

### Fixed

- Harness PTY descriptor reap on teardown (#40).
- Shutdown race, SIGTERM handling, `/api/logs` limit + tail parameters
  (#43).
- SSH host keys accept-new policy, `sshpass -e` password handling (#45).

### Security

- SSE streaming with log rotation, fail-closed updater, snapshot
  directory confinement (#42).
- Web gates: XSS escaping, path-traversal confinement, token
  authentication; dropped wildcard CORS (#44).
- Updater trust chain, `log_file` confinement, extension type-on-first-use
  verification, `shell=False` subprocess hardening (#46).
- Companion least-privilege allowlist, auth honesty, TOCTOU/shlex/SSE
  hardening, test hardening (#47).

### CI

- Integration test suite runs on every PR (#41).

### Known limitations

- Auto-update stays inactive until the release-signing key ships.
- Daemon HTTP is fixed at `:8080` (the dashboard accepts `--port`).
- RPM packaging is unsupported.
- Headless installs still pull GUI dependencies.

## [0.1.0] - 2026-06-20

### Added

- Workspace management with create, list, and close operations
- Surface (tab) management within workspaces with create, list, and close operations
- Pane (terminal) management with create, list, close, and vertical/horizontal splitting
- SSH workspace support for remote terminal sessions
- Client-server architecture over Unix domain sockets with a single daemon process
- JSON wire protocol with newline-delimited messages for commands and events
- Static library core (`liblmux_core`) embeddable in other tools
- CLI binary (`lmux`) with 40+ commands covering workspaces, surfaces, panes, and daemon control
- Daemon mode with background (`--detach`) and foreground operation
- GTK3/VTE graphical frontend (`lmux-gui`) with workspace sidebar and tiled pane manager
- GUI keyboard shortcuts for surface and pane management
- OSC terminal notification parser and notification list/clear commands
- Event streaming over the JSON protocol for real-time state updates
- Snapshot save and restore for session persistence
- Configuration system reading from `~/.config/lmux/config.json`
- Configurable font family, font size, color theme, and default shell
- Agent management paths for Claude Code, OpenCode, Codex CLI, Aider, and Goose
- Workspace groups for organizing related workspaces
- Customizable keybindings for split operations
- Debian/Ubuntu package build script
- AppImage package build script
- C17 unit tests for model, config, and OSC modules
- Node.js build scripts for core library, CLI binary, watch mode, and test runner

[unreleased]: https://github.com/Dream-Pixels-Forge/lmux/compare/v1.2.0...HEAD
[1.2.0]: https://github.com/Dream-Pixels-Forge/lmux/releases/tag/v1.2.0
[0.1.0]: https://github.com/Dream-Pixels-Forge/lmux/releases/tag/v0.1.0
