#!/usr/bin/env python3
"""Verify the pinned Android-native support payload copied into each CPython prefix."""
import hashlib
import json
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SUPPORT = ROOT / "native/runtime-support"
manifest = json.loads((SUPPORT / "manifest.json").read_text())
assert manifest["schemaVersion"] == 1
assert manifest["target"] == "Android ARM64"
assert manifest["minimumAndroidApi"] <= 30

ncurses = manifest["components"]["ncursesw"]
lib_path = SUPPORT / ncurses["file"]
lib_data = lib_path.read_bytes()
assert hashlib.sha256(lib_data).hexdigest() == ncurses["sha256"]
assert lib_data[:4] == b"\x7fELF", "ncurses payload is not ELF"
assert lib_data[4] == ncurses["elfClass"], "ncurses ELF class mismatch"
assert lib_data[5] == ncurses["elfData"], "ncurses ELF endianness mismatch"
assert struct.unpack_from("<H", lib_data, 16)[0] == ncurses["elfType"], "ncurses ELF type mismatch"
assert struct.unpack_from("<H", lib_data, 18)[0] == ncurses["elfMachine"], "ncurses ELF machine mismatch"
assert ncurses["elfMachine"] == 183, "ncurses must be AArch64"
assert ncurses["soname"] == "libncursesw.so.6"
assert ncurses["needed"] == ["libc.so"], "unexpected private dependency in ncurses"
assert ncurses["runpath"] == "$ORIGIN"

terminfo = manifest["components"]["terminfo"]
terminfo_path = SUPPORT / terminfo["file"]
terminfo_data = terminfo_path.read_bytes()
assert hashlib.sha256(terminfo_data).hexdigest() == terminfo["sha256"]
assert len(terminfo_data) >= 100
assert terminfo_data[:2].hex() == terminfo["formatMagicLittleEndian"]

workflow = (ROOT / ".github/workflows/build-runtime.yml").read_text()
assert "scripts/test_runtime_support.py" in workflow
assert '"$PYTHON_PREFIX/lib/libncursesw.so.6"' in workflow
assert '"$PYTHON_PREFIX/share/terminfo/x/xterm-256color"' in workflow
assert '"$PYTHON_PREFIX/share/pyspace/runtime-support.json"' in workflow
assert "gzip -n > \"release/cpython-${PYTHON_VERSION}-android-arm64.tar.gz\"" in workflow

print("ANDROID_RUNTIME_SUPPORT_PAYLOAD_VALIDATED")
