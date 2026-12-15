# Threat model: remote and mobile access (Phase 5)

Phase 5 lets lmux be used from somewhere other than the machine it runs on:

1. **Remote attach.** Attach the GUI to an `lmuxd` on another machine, lose the
   network, reconnect, and lose no agent.
2. **Web client.** An opt-in browser client, reachable from another device.
3. **Phone approvals.** Approve or deny a blocked agent from a phone.

Until now everything stayed on one machine, behind a Unix socket that only its
owner can open. Each feature here opens a new way in. This document lists what
can go wrong, what stops it, and which choices are the user's. No Phase 5
feature code lands before it is agreed.

## What is being protected

| Asset | Why it matters |
|---|---|
| **The user's shell** | A terminal is code execution as the user. Anyone who can type into a pane, or make lmux type, owns the account. |
| **Agent sessions** | Long-running agent work (minutes to hours) must survive disconnects, and must not be steered by anyone but the user. |
| **Terminal output** | Source code, secrets printed by tools, API keys in env dumps. |
| **The approval decision** | "Allow this command?" is a security decision; approving the wrong prompt is as bad as typing the command. |

## Where things stand today

- **The daemon socket** (`$XDG_RUNTIME_DIR/lmux.sock`, mode 0600) admits a
  connection only when `SO_PEERCRED` says it comes from the daemon's own user
  (`src/core/server.c`, `verify_socket_credentials`). That is the only
  authentication the daemon has, and it is enough because nothing else is
  exposed.
- **The HTTP log server** is off unless asked for, needs a per-start token and
  checks `Host` (Phase 0).
- **The web dashboard** (`lmux web`) is opt-in and loopback by default.
  Reviewing it for this document found that any web page could drive it while it
  ran (DNS rebinding), and so could other local users. **#97 fixes that**
  (findings T1-T3 below) and is a prerequisite for the web client.

## Design in one paragraph

Remote attach adds **no new listener**: the GUI talks to a remote daemon through
an SSH-forwarded Unix socket, so SSH does the authentication and encryption, and
the remote daemon's `SO_PEERCRED` check still sees its own user (sshd connects as
that user). The web client is the existing dashboard server grown a terminal
view, **bound to loopback**; reaching it from another device goes through a
tunnel the user already trusts (SSH, or Tailscale's encrypted network), not
through a port lmux opens to the LAN. Phones get **scoped, revocable device
tokens** that can do one thing: answer the approval prompt of a blocked agent,
bound to that exact prompt.

## Threats

Each threat has an id used in tests and commit messages.

### Web surface (dashboard and web client)

| Id | Threat | Mitigation | Status |
|---|---|---|---|
| **T1** | **DNS rebinding.** A web page the user visits rebinds its name to 127.0.0.1 and talks to the dashboard as same-origin. | `Host` must name this server (loopback, or the `--host` given), else 421. | Fixed in #97 |
| **T2** | **Other local users.** Anyone on the machine can reach a loopback port. | Every `/api/*` needs the token; `/` is a sign-in form; the token is printed to the starting terminal, never served. | Fixed in #97 |
| **T3** | **Cross-port CSRF.** Cookies are not scoped by port, so a page on another localhost port sends ours. | `SameSite=Strict` cookie, plus a browser POST must carry this server's `Origin`. | Fixed in #97 |
| T4 | **Token leakage** through URLs, browser history, proxies or logs. | Tokens never in query strings (rejected); cookie is `HttpOnly`; a new token every start; device tokens stored hashed (see T9). | Done (#97; since 5.2 the page carries no token at all) |
| T5 | **Eavesdropping** on a non-loopback connection (plain HTTP on a LAN or café Wi-Fi). | The server binds loopback only. Remote reach goes through SSH (`ssh -L`) or Tailscale (WireGuard). A non-loopback `--host` is refused unless it is a Tailscale address, or the user passes an explicit `--insecure-listen`. No home-grown TLS. | Done (5.2) |
| T6 | **Hostile terminal output in the browser.** Escape sequences that set the clipboard (OSC 52), open links, or inject markup. | The terminal is rendered by a terminal emulator (xterm.js), never as HTML. OSC 52 clipboard writes are off in the web client (no clipboard addon), and URLs are plain text (no links addon). Strict CSP (`default-src 'self'`), `frame-ancestors 'none'`, no inline script. | Done (5.2) |
| T7 | **Tampered client code.** The web client's JavaScript is the trust anchor for what the user sees and types. | Vendored, pinned xterm.js in the repo (no CDN at runtime); served only by the lmux server; CSP blocks other sources. | Done (5.2) |
| T8 | **Resource exhaustion.** Many connections or a slow reader pile up output. | Bounded per-connection buffers (drop oldest output, never input), connection cap, idle timeout on unauthenticated sockets. | Done (5.1, 5.2) |

### Phones and approvals

| Id | Threat | Mitigation | Status |
|---|---|---|---|
| T9 | **A lost or stolen phone.** | Device tokens are **scoped**: the web server accepts them only under `/phone`, where they can list waiting prompts and answer allow or deny (see T10), never the dashboard, terminals or commands, and never to pair another phone. They expire after 30 days (`lmux devices renew` extends one), are listed and revocable at once (`lmux devices`, `lmux devices revoke ID|all`, or Unpair on the phone), and only their sha256 is stored (`$XDG_STATE_HOME/lmux/devices.json`, mode 0600). Pairing needs someone at the machine: a code from the signed-in dashboard (as a QR code) or `lmux devices pair`, valid for 2 minutes, single use, with failed attempts limited to 10 a minute. The QR code carries the code in the URL fragment, which the browser does not send, and the phone page removes it from the address bar. | Done (5.3b) |
| T10 | **Approval as a backdoor to the shell.** An approval endpoint that sends keystrokes can be abused to type anything. | Approvals send **no keystrokes at all**. The answer reaches the agent only as its permission hook's structured decision (Claude Code's `PermissionRequest` output: `allow`, or `deny` with a message); nothing is ever written to the pane. Prompts are only held for an answer while the user has switched **away** on (`lmux away on`); otherwise the hook returns at once with no decision and the agent shows its own dialog, and turning away off sends every waiting prompt back to that dialog. Only Claude Code is wired up for now; other agents stay desktop-only until their hook formats are verified. A process inside the prompt's own pane cannot answer it (checked by process ancestry; defence in depth, since a process can leave the tree). A device token cannot read terminal output or send keys, and a phone's deny carries a fixed message, so it cannot send the agent any text either. | Done (5.3a, 5.3b) |
| T11 | **Approving the wrong prompt** (TOCTOU). The agent moved on between the phone showing a prompt and the tap. | Each held prompt gets a fresh id and a hash over its id, pane, agent, tool and summary. An answer must carry both; the daemon applies it only while that exact prompt is still waiting, and otherwise answers `stale`, `conflict` or `not_found` so the screen refreshes. A prompt is answered at most once. | Done (5.3a) |
| T12 | **Spoofed prompts.** An agent, or text it prints, fakes a prompt to get a dangerous command approved. | The phone shows the prompt text verbatim, with the agent and workspace, and approvals come only from agents that report through their hook (`agent.report`), not from OSC-inferred state. This is the same trust as the desktop prompt; lmux does not add any. | 5.3 |

### Remote attach

| Id | Threat | Mitigation | Status |
|---|---|---|---|
| T13 | **Someone else attaching to the remote daemon.** | No new listener. The socket is reached with `ssh -L local.sock:remote.sock`; SSH authenticates the user, and the remote daemon still requires its own UID (`SO_PEERCRED` sees sshd running as that user). Host keys use `accept-new`, as the GUI's SSH support already does. | Done (5.1, #100) |
| T14 | **The local forwarded socket.** Another local user connects to the forwarded end. | OpenSSH creates it with `StreamLocalBindMask` 0177 (owner only); lmux puts it in `$XDG_RUNTIME_DIR` (0700) and the client's existing check refuses a socket it does not own. | Done (5.1, #100) |
| T15 | **A compromised or hostile remote daemon** attacking the local machine through the GUI. | The local GUI treats a remote daemon's data as untrusted. Paths it reports are *remote* paths: the diff view and anything else that runs local tools on a daemon-supplied path must ask the remote daemon instead. Terminal output is rendered by VTE as today, but OSC 52 clipboard writes from remote panes are off by default. Notifications show which machine they came from. | Done (5.1, #100) |
| T16 | **Losing work on disconnect** (the acceptance test). | Panes and agents live in the daemon, not the connection; a dropped attach leaves them running. The client reconnects with backoff and resumes from the event stream's `seq`. | Done (5.1, #100) |

`pane.attach` hands over the pane's pty as a file descriptor (`SCM_RIGHTS`), which
cannot cross an SSH forward. Remote attach therefore needs a **byte-stream attach**:
the connection itself carries pane output and keystrokes after the JSON reply,
with resizes as framed control messages. This is the main new daemon code in
5.1; it is reachable only through the existing owner-only socket, and its
buffers are bounded (T8).

## Out of scope

- **A multi-user or shared server.** lmux remains one user's tool. Sharing a
  session with someone else is a different threat model and is not planned.
- **A hosted relay or cloud service.** Nothing leaves the user's machines except
  through tunnels the user sets up.
- **Protecting the user from their own agents.** An agent with the user's
  shell can already do anything the user can; lmux shows and routes its
  prompts, it does not sandbox it.

## Decisions for the user

| # | Question | Recommendation |
|---|---|---|
| D1 | How does the web client reach another device? | **Loopback only, plus the user's own tunnel** (SSH, Tailscale). A LAN listener needs `--insecure-listen` and prints a warning. lmux does not manage TLS certificates. |
| D2 | What can a phone do? | **Approve or deny a blocked agent, nothing else.** A full terminal on the phone can come later as a separate, explicitly enabled scope. |
| D3 | How long does a paired phone stay paired? | **30 days**, renewable, revocable at any time from the CLI and GUI. |
| D4 | How does the GUI reach a remote daemon? | **An SSH-forwarded Unix socket** (`lmux-gtk --remote user@host`), using the user's SSH config and keys. No lmux network port. |

## Order of work

| Step | PR | Contents | Threats |
|---|---|---|---|
| 5.0 | #97 | Dashboard access fix (prerequisite) | T1-T3 |
| 5.1 | remote domain | Byte-stream attach; `lmux-gtk --remote`; reconnect; remote paths stay remote | T8, T13-T16 |
| 5.2 | web client | Terminal view in the dashboard (xterm.js, vendored); loopback bind; CSP | T4-T8 |
| 5.3 | approvals | Device pairing (QR), scoped tokens, approve/deny bound to the prompt | T9-T12 |

Every threat above gets a test named after its id, the way #97's tests are, and
the done gate for Phase 5 is the plan's: attach to a remote box, lose the
network, reconnect, and no agent is lost.
