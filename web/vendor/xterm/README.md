# Vendored xterm.js

The web client's terminal (web/app.js). Served by web/server.py from this
directory only; nothing is loaded from a CDN at runtime (THREAT-MODEL.md T7).

| File | From | npm tarball sha256 |
|---|---|---|
| `xterm.js`, `xterm.css` | `@xterm/xterm@5.5.0` (`lib/`, `css/`) | `bd954fa721872170188cc5d7e83e88db3c83c9a18a4e8d24c2783d26491f59d2` |
| `addon-fit.js` | `@xterm/addon-fit@0.10.0` (`lib/`) | `917ac44972453d5eed52edc1e50260c76398ce48cf2290c2e60671102bba0b33` |

`LICENSE` is xterm.js's (MIT; the addon is from the same repository and
license). No other addons: in particular no clipboard addon (OSC 52 from a
pane cannot write the browser's clipboard) and no web-links addon (T6).

To update: `npm pack @xterm/xterm@<v> @xterm/addon-fit@<v>`, check the
tarballs' sha256, copy the same files, and update this table.
