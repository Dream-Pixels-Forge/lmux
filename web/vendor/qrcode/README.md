# Vendored qrcode-generator

Draws the pairing QR code on the desktop dashboard ("Pair a phone",
Phase 5.3b). Served by web/server.py from this directory only; nothing is
loaded from a CDN at runtime (THREAT-MODEL.md T7). web/app.js only calls
`qrcode(...)`, `addData`, `make`, `getModuleCount` and `isDark`, and draws
the modules on a canvas itself; the library's HTML helpers are not used.

| File | From | npm tarball sha256 |
|---|---|---|
| `qrcode.js` | `qrcode-generator@1.4.4` (`qrcode.js`, unmodified) | `ab6ed47d378877441deae95972e07b2716c26545a735a23aa6b9d442b33026ed` |

License: MIT, Copyright (c) 2009 Kazuhiko Arase (header of `qrcode.js`).
"QR Code" is a registered trademark of DENSO WAVE INCORPORATED.

To update: `npm pack qrcode-generator@<v>`, check the tarball's sha256,
copy `qrcode.js`, and update this table.
