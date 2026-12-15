#!/usr/bin/env python3
"""Paired phones for lmux's approval page (Phase 5.3b, THREAT-MODEL T9/T10).

A phone is paired by redeeming a pairing code that someone at the machine
created (`lmux devices pair`, or "Pair a phone" on the desktop dashboard).
A code is single use and valid for 2 minutes. Redeeming it gives the phone
a device token, valid for 30 days, that the web server accepts only on the
phone page (/phone): it can list the prompts waiting while you are away and
answer them, nothing else (D2). It cannot read terminals or send keys.

Only sha256 hashes of codes and tokens are stored, in
$XDG_STATE_HOME/lmux/devices.json (mode 0600). The web server re-reads the
file on each request, so `lmux devices revoke` takes effect at once.

    lmux devices                 list paired phones
    lmux devices pair            print a pairing code (2 minutes, single use)
    lmux devices revoke ID|all   unpair
    lmux devices renew ID        another 30 days from now
"""
import fcntl
import hashlib
import json
import os
import secrets
import sys
import time
from contextlib import contextmanager
from pathlib import Path

PAIR_TTL = 120                 # seconds a pairing code is valid
DEVICE_TTL = 30 * 24 * 3600    # seconds a device token is valid (D3)
MAX_DEVICES = 16
MAX_PENDING = 8
NAME_MAX = 40


def state_path() -> Path:
    base = os.environ.get("XDG_STATE_HOME") or str(Path.home() / ".local" / "state")
    return Path(base) / "lmux" / "devices.json"


def _hash(secret: str) -> str:
    return hashlib.sha256(secret.encode()).hexdigest()


def _clean_name(name: object) -> str:
    s = "".join(ch for ch in str(name or "") if ch.isprintable()).strip()
    return s[:NAME_MAX] or "phone"


def _empty() -> dict:
    return {"version": 1, "devices": [], "pending": []}


@contextmanager
def _locked(path: Path | None = None):
    """The store, read under an exclusive lock and written back on exit."""
    path = path or state_path()
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    lock = os.open(str(path) + ".lock", os.O_RDWR | os.O_CREAT, 0o600)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
        doc = _read(path)
        before = json.dumps(doc, sort_keys=True)
        yield doc
        if json.dumps(doc, sort_keys=True) != before:
            _write(path, doc)
    finally:
        os.close(lock)


def _read(path: Path) -> dict:
    try:
        with open(path) as f:
            doc = json.load(f)
    except FileNotFoundError:
        return _empty()
    except (OSError, ValueError):
        return _empty()   # unreadable: no device is trusted
    if not isinstance(doc, dict):
        return _empty()
    doc.setdefault("devices", [])
    doc.setdefault("pending", [])
    return doc


def _write(path: Path, doc: dict) -> None:
    tmp = path.with_suffix(".tmp")
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
    os.replace(tmp, path)


def _prune(doc: dict, now: float) -> None:
    doc["pending"] = [p for p in doc["pending"] if p.get("expires", 0) > now]
    doc["devices"] = [d for d in doc["devices"] if d.get("expires", 0) > now]


def new_pairing_code(path: Path | None = None, now: float | None = None) -> dict:
    """A fresh single-use code: {"code", "expires"}. Only its hash is kept."""
    now = time.time() if now is None else now
    code = secrets.token_urlsafe(16)
    with _locked(path) as doc:
        _prune(doc, now)
        doc["pending"] = doc["pending"][-(MAX_PENDING - 1):]
        doc["pending"].append({"code_sha256": _hash(code), "expires": now + PAIR_TTL})
    return {"code": code, "expires": now + PAIR_TTL}


def redeem(code: str, name: str, path: Path | None = None,
           now: float | None = None) -> dict | None:
    """Trade a valid pairing code for a device: {"id", "token", "expires"},
    or None. The code is spent either way it matched."""
    now = time.time() if now is None else now
    if not isinstance(code, str) or not code or len(code) > 128:
        return None
    h = _hash(code.strip())
    with _locked(path) as doc:
        _prune(doc, now)
        match = [p for p in doc["pending"] if secrets.compare_digest(p["code_sha256"], h)]
        if not match:
            return None
        doc["pending"] = [p for p in doc["pending"] if p not in match]
        if len(doc["devices"]) >= MAX_DEVICES:
            doc["devices"].sort(key=lambda d: d.get("last_used") or d.get("created", 0))
            doc["devices"] = doc["devices"][-(MAX_DEVICES - 1):]
        token = secrets.token_urlsafe(32)
        dev = {"id": secrets.token_hex(4), "name": _clean_name(name),
               "token_sha256": _hash(token), "created": now,
               "expires": now + DEVICE_TTL, "last_used": None}
        doc["devices"].append(dev)
    return {"id": dev["id"], "token": token, "expires": dev["expires"], "name": dev["name"]}


def check(token: str, path: Path | None = None, now: float | None = None,
          touch: bool = True) -> dict | None:
    """The device a token belongs to (without its hash), or None."""
    now = time.time() if now is None else now
    if not isinstance(token, str) or not token or len(token) > 128:
        return None
    h = _hash(token)
    path = path or state_path()
    if not touch:
        doc = _read(path)
        _prune(doc, now)
        for d in doc["devices"]:
            if secrets.compare_digest(d.get("token_sha256", ""), h):
                return {k: v for k, v in d.items() if k != "token_sha256"}
        return None
    with _locked(path) as doc:
        _prune(doc, now)
        for d in doc["devices"]:
            if secrets.compare_digest(d.get("token_sha256", ""), h):
                # Record use at most once a minute (not on every poll).
                if not d.get("last_used") or now - d["last_used"] > 60:
                    d["last_used"] = now
                return {k: v for k, v in d.items() if k != "token_sha256"}
    return None


def list_devices(path: Path | None = None, now: float | None = None) -> list[dict]:
    now = time.time() if now is None else now
    with _locked(path) as doc:
        _prune(doc, now)
        return [{k: v for k, v in d.items() if k != "token_sha256"} for d in doc["devices"]]


def revoke(dev_id: str, path: Path | None = None) -> int:
    with _locked(path) as doc:
        before = len(doc["devices"])
        if dev_id == "all":
            doc["devices"] = []
            doc["pending"] = []
        else:
            doc["devices"] = [d for d in doc["devices"] if d.get("id") != dev_id]
        return before - len(doc["devices"])


def renew(dev_id: str, path: Path | None = None, now: float | None = None) -> bool:
    now = time.time() if now is None else now
    with _locked(path) as doc:
        _prune(doc, now)
        for d in doc["devices"]:
            if d.get("id") == dev_id:
                d["expires"] = now + DEVICE_TTL
                return True
    return False


# ── CLI (lmux devices) ──────────────────────────────────────

def _when(ts) -> str:
    return time.strftime("%Y-%m-%d %H:%M", time.localtime(ts)) if ts else "never"


def main(argv: list[str]) -> int:
    if "--lmux" in argv:   # added by the lmux CLI's helper launcher
        i = argv.index("--lmux")
        argv = argv[:i] + argv[i + 2:]
    args = [a for a in argv if a != "--json"]
    as_json = len(args) != len(argv)
    cmd = args[0] if args else "list"
    if cmd in ("list", "ls"):
        devs = list_devices()
        if as_json:
            print(json.dumps({"devices": devs}))
        elif not devs:
            print("No paired phones. Pair one with: lmux devices pair")
        else:
            print(f"{'ID':<10}{'NAME':<22}{'LAST USED':<18}EXPIRES")
            for d in devs:
                print(f"{d['id']:<10}{d['name'][:21]:<22}{_when(d.get('last_used')):<18}"
                      f"{_when(d['expires'])}")
        return 0
    if cmd == "pair":
        p = new_pairing_code()
        if as_json:
            print(json.dumps(p))
        else:
            print("Pairing code (single use, valid for 2 minutes):")
            print(f"  {p['code']}")
            print("On the phone, open the lmux web page at /phone/pair and enter it,")
            print("or use \"Pair a phone\" on the desktop dashboard to scan a QR code.")
        return 0
    if cmd == "revoke" and len(args) == 2:
        n = revoke(args[1])
        print(f"revoked {n} device{'s' if n != 1 else ''}")
        return 0 if n or args[1] == "all" else 1
    if cmd == "renew" and len(args) == 2:
        if renew(args[1]):
            print(f"{args[1]}: valid for 30 more days")
            return 0
        print(f"lmux devices: no device {args[1]}", file=sys.stderr)
        return 1
    print("usage: lmux devices [list | pair | revoke ID|all | renew ID] [--json]",
          file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
