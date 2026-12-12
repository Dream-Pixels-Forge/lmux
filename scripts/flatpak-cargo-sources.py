#!/usr/bin/env python3
"""Generate packaging/cargo-sources.json from gui-rs/Cargo.lock.

The Flatpak build sandbox has no network, so cargo cannot fetch crates.
flatpak-builder downloads sources before the build instead: this lists every
crate in Cargo.lock as an archive source (checked by the lockfile's sha256)
unpacked into cargo/vendor, plus the cargo config that points crates.io at
that directory. It writes the same layout as flatpak-builder-tools'
flatpak-cargo-generator, for the one case lmux has (crates.io only), with
no dependencies beyond Python.

    python3 scripts/flatpak-cargo-sources.py           # rewrite the file
    python3 scripts/flatpak-cargo-sources.py --check   # fail if out of date (CI)
"""

import json
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LOCK = ROOT / "gui-rs" / "Cargo.lock"
OUT = ROOT / "packaging" / "cargo-sources.json"
CRATES_IO = "registry+https://github.com/rust-lang/crates.io-index"

CONFIG = """[source.vendored-sources]
directory = "cargo/vendor"

[source.crates-io]
replace-with = "vendored-sources"
"""


def sources() -> list[dict]:
    lock = tomllib.loads(LOCK.read_text())
    out = []
    for pkg in sorted(lock["package"], key=lambda p: (p["name"], p["version"])):
        src = pkg.get("source")
        if src is None:
            continue  # a workspace member: built from the tree
        if src != CRATES_IO:
            sys.exit(f"{pkg['name']} {pkg['version']}: only crates.io sources are supported ({src})")
        name, version, sha = pkg["name"], pkg["version"], pkg["checksum"]
        dest = f"cargo/vendor/{name}-{version}"
        out.append({
            "type": "archive",
            "archive-type": "tar-gzip",
            "url": f"https://static.crates.io/crates/{name}/{name}-{version}.crate",
            "sha256": sha,
            "dest": dest,
        })
        # cargo checks vendored crates against this; "files": {} skips the
        # per-file hashes, the archive's sha256 above already covers them.
        out.append({
            "type": "inline",
            "contents": json.dumps({"package": sha, "files": {}}),
            "dest": dest,
            "dest-filename": ".cargo-checksum.json",
        })
    out.append({"type": "inline", "contents": CONFIG, "dest": "cargo",
                "dest-filename": "config.toml"})
    return out


def main() -> int:
    text = json.dumps(sources(), indent=2) + "\n"
    if "--check" in sys.argv[1:]:
        if not OUT.exists() or OUT.read_text() != text:
            print(f"{OUT.relative_to(ROOT)} is out of date with gui-rs/Cargo.lock; run\n"
                  f"  python3 scripts/flatpak-cargo-sources.py", file=sys.stderr)
            return 1
        print(f"{OUT.relative_to(ROOT)} is up to date")
        return 0
    OUT.write_text(text)
    print(f"wrote {OUT.relative_to(ROOT)} ({(len(sources()) - 1) // 2} crates)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
