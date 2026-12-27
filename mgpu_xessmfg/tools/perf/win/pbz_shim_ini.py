#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Edit MGPU_* keys inside a shim ini (PBZ: mgpu_shim.ini next to PBZ.exe).

Steam-launched games inherit the Steam client environment, so env vars set by
a launcher bat never reach the game process.  The shim/producer therefore reads
the same MGPU_* keys from mgpu_shim.ini in the exe directory when the process
env is empty (see include/mgpu/shim/shim_ini_win.h).  This tool merges keys
into that ini while keeping comments and ordering intact.

Usage:
    python pbz_shim_ini.py set <ini> KEY=VAL [KEY=VAL ...] [--backup FILE]
    python pbz_shim_ini.py del <ini> KEY [KEY ...] [--backup FILE]
    python pbz_shim_ini.py show <ini> [KEY ...]

Keys match case-insensitively and must start with MGPU_.  An existing active
line is rewritten in place (all occurrences); a missing key is appended.
Line endings are preserved per line (new lines use the dominant style).
Bytes are round-tripped through latin-1 so non-ASCII comments are untouched.
"""
import os
import shutil
import sys


def load_lines(path):
    with open(path, "rb") as f:
        data = f.read()
    return data.decode("latin-1").splitlines(True)


def save_lines(path, lines, backup=None):
    if backup:
        try:
            if os.path.abspath(backup) != os.path.abspath(path):
                d = os.path.dirname(backup)
                if d:
                    os.makedirs(d, exist_ok=True)
                shutil.copyfile(path, backup)
        except OSError as e:
            sys.stderr.write("warn: backup failed: %s\n" % e)
    with open(path, "wb") as f:
        f.write("".join(lines).encode("latin-1"))


def active_key(line):
    """Return (key_upper, eq_index) for an active KEY=VAL line, else None."""
    s = line.rstrip("\r\n")
    i = 0
    while i < len(s) and s[i] in " \t":
        i += 1
    if i >= len(s) or s[i] in ";#[":
        return None
    eq = s.find("=")
    if eq < 0:
        return None
    key = s[:eq].strip()
    if not key:
        return None
    return key.upper(), eq


def dominant_eol(lines):
    crlf = sum(1 for ln in lines if ln.endswith("\r\n"))
    lf = sum(1 for ln in lines if ln.endswith("\n") and not ln.endswith("\r\n"))
    return "\r\n" if crlf > lf else "\n"


def cmd_set(ini, assigns, backup):
    lines = load_lines(ini)
    eol = dominant_eol(lines)
    for key, val in assigns:
        ku = key.upper()
        rest = val.encode("latin-1", "replace").decode("latin-1")
        newline = ku + "=" + rest
        hits = 0
        for idx, ln in enumerate(lines):
            ak = active_key(ln)
            if ak is not None and ak[0] == ku:
                ending = ln[len(ln.rstrip("\r\n")):]
                lines[idx] = newline + ending
                hits += 1
        if hits == 0:
            if lines and not lines[-1].endswith("\n"):
                lines[-1] = lines[-1] + eol
            lines.append(newline + eol)
            print("[ini] set %s=%s (appended)" % (ku, rest))
        else:
            print("[ini] set %s=%s (%d line%s replaced)" % (
                ku, rest, hits, "" if hits == 1 else "s"))
    save_lines(ini, lines, backup)
    return 0


def cmd_del(ini, keys, backup):
    lines = load_lines(ini)
    wanted = set(k.upper() for k in keys)
    kept = []
    removed = 0
    for ln in lines:
        ak = active_key(ln)
        if ak is not None and ak[0] in wanted:
            removed += 1
            print("[ini] del %s" % ak[0])
            continue
        kept.append(ln)
    if removed == 0:
        print("[ini] del: no matching keys (%s)" % ",".join(sorted(wanted)))
    save_lines(ini, kept, backup)
    return 0


def cmd_show(ini, keys):
    lines = load_lines(ini)
    wanted = set(k.upper() for k in keys) if keys else None
    for ln in lines:
        ak = active_key(ln)
        if ak is None:
            continue
        if wanted is not None and ak[0] not in wanted:
            continue
        print("%s=%s" % (ak[0], ln.split("=", 1)[1].strip()))
    return 0


def main(argv):
    if len(argv) < 3 or argv[1] not in ("set", "del", "show"):
        sys.stderr.write(__doc__)
        return 2
    cmd = argv[1]
    ini = argv[2]
    rest = argv[3:]
    backup = None
    items = []
    i = 0
    while i < len(rest):
        if rest[i] == "--backup" and i + 1 < len(rest):
            backup = rest[i + 1]
            i += 2
            continue
        items.append(rest[i])
        i += 1
    if not os.path.isfile(ini):
        sys.stderr.write("error: ini not found: %s\n" % ini)
        return 1
    if cmd == "show":
        return cmd_show(ini, items)
    if not items:
        sys.stderr.write("error: no keys given\n")
        return 2
    if cmd == "set":
        assigns = []
        for it in items:
            if "=" not in it:
                sys.stderr.write("error: expected KEY=VAL, got %r\n" % it)
                return 2
            k, v = it.split("=", 1)
            k = k.strip()
            if not k.upper().startswith("MGPU_"):
                sys.stderr.write("error: key must start with MGPU_: %r\n" % k)
                return 2
            assigns.append((k, v))
        return cmd_set(ini, assigns, backup)
    for it in items:
        if not it.upper().startswith("MGPU_"):
            sys.stderr.write("error: key must start with MGPU_: %r\n" % it)
            return 2
    return cmd_del(ini, items, backup)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
