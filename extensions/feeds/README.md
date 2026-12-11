# lmux-feeds (optional)

Calendar and email feeds for lmux. This used to be the daemon's
`calendar.*` and `email.*` commands. It moved out of the core because it has
nothing to do with running terminals or agents. The daemon now answers those
commands with error code `removed`.

`lmux-feeds` reads a local `.ics` or mbox file and stores one line per event
or message in a daemon feed panel ("Calendar" or "Email"). Queries read the
panel back. It uses only the Python standard library and talks to the daemon
over its socket, like the `lmux` CLI.

It is not installed by the .deb, AppImage or Flatpak packages. To use it from
a checkout:

```sh
ln -s "$PWD/extensions/feeds/lmux_feeds.py" ~/.local/bin/lmux-feeds
```

## Commands

| Old daemon command | Now |
|---|---|
| `calendar.import {path}` | `lmux-feeds calendar import FILE.ics` |
| `calendar.today` | `lmux-feeds calendar today` |
| `calendar.upcoming {days}` | `lmux-feeds calendar upcoming --days N` |
| `email.import {path}` | `lmux-feeds email import FILE.mbox` |
| `email.list` | `lmux-feeds email list` |
| `email.search {query}` | `lmux-feeds email search QUERY` |

Add `--json` for machine-readable output and `--socket PATH` to choose a
daemon.

## What changed compared with the daemon version

- `calendar upcoming --days N` now filters by date. The daemon version ignored
  `days` and returned every event.
- Dates are local time. UTC (`...Z`) times are converted; all-day events
  (`VALUE=DATE`) and folded lines are handled.
- Email headers are MIME-decoded, and search ignores case.
- Importing twice reuses the existing panel instead of creating a new one
  each time.
- It refuses a socket owned by another user.
