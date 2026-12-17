#!/usr/bin/env python3
"""Validate the immutable artifacts prepared for a PySpace runtime release."""
import hashlib, json, re, struct, sys, tarfile
from pathlib import Path

if len(sys.argv) != 3:
    raise SystemExit("Usage: validate_release.py RELEASE_DIR CPYTHON_SOURCE_DIR")
release = Path(sys.argv[1])
source = Path(sys.argv[2])
source_version_file = source / "Include/patchlevel.h"
assert source_version_file.is_file(), f"CPython source tree is incomplete: {source}"
source_version = re.search(r'^#define PY_VERSION\s+"([^"]+)"', source_version_file.read_text(), re.MULTILINE)
assert source_version and source_version.group(1) == json.loads((release / "release-manifest.json").read_text())["pythonVersion"], "CPython source version does not match release manifest"
manifest = json.loads((release / "release-manifest.json").read_text())
assert manifest["schemaVersion"] == 1
assert manifest["implementation"] == "CPython"
assert manifest["architecture"] == "arm64-v8a"
assert manifest["minimumAndroidApi"] >= 30
assert manifest["runtimeId"] == "android-cpython-" + manifest["pythonVersion"]
assert manifest["loadPolicy"] == "isolated-python-host-process"
assert manifest["jniClass"] == "com.codespace.ide.runtime.PythonRuntimeNative"

for spec_name in ("prefixArchive", "bridgeArchive"):
    spec = manifest[spec_name]
    path = release / spec["file"]
    assert path.is_file(), f"Missing {path.name}"
    assert path.stat().st_size == spec["compressedBytes"], f"Wrong size: {path.name}"
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    assert digest == spec["sha256"], f"SHA-256 mismatch: {path.name}"

version = manifest["pythonVersion"]
major_minor = ".".join(version.split(".")[:2])
support_manifest = json.loads((Path(__file__).resolve().parents[1] / "native/runtime-support/manifest.json").read_text())
with tarfile.open(release / manifest["prefixArchive"]["file"], "r:gz") as archive:
    names = {m.name.removeprefix("./").rstrip("/") for m in archive.getmembers()}
    required = {
        "prefix/include/python" + major_minor + "/Python.h",
        "prefix/lib/libpython" + major_minor + ".so",
        "prefix/lib/python" + major_minor + "/os.py",
        "prefix/lib/python" + major_minor + "/lib-dynload",
        "prefix/lib/python" + major_minor + "/_pyrepl/readline.py",
        "prefix/lib/libncursesw.so.6",
        "prefix/share/terminfo/x/xterm-256color",
        "prefix/share/pyspace/runtime-support.json",
    }
    # _minimal_curses.py is an upstream source capability, not a universal
    # PyREPL requirement: CPython 3.14 removed it while older branches provide it.
    minimal_curses_source = source / "Lib/_pyrepl/_minimal_curses.py"
    if minimal_curses_source.is_file():
        required.add("prefix/lib/python" + major_minor + "/_pyrepl/_minimal_curses.py")
    missing = required - names
    assert not missing, f"CPython prefix missing entries: {sorted(missing)}"
    runtime_support_member = archive.extractfile("prefix/share/pyspace/runtime-support.json")
    assert runtime_support_member is not None, "Runtime support capability manifest missing from prefix"
    assert json.loads(runtime_support_member.read()) == support_manifest, "Runtime support manifest differs from pinned build inputs"
    for component_name in ("ncursesw", "terminfo"):
        component = support_manifest["components"][component_name]
        member_name = "prefix/" + component["file"]
        member = archive.extractfile(member_name)
        assert member is not None, f"Runtime support payload missing: {member_name}"
        payload_bytes = member.read()
        digest = hashlib.sha256(payload_bytes).hexdigest()
        assert digest == component["sha256"], f"Runtime support SHA-256 mismatch: {member_name}"
        if component_name == "ncursesw":
            assert payload_bytes[:4] == b"\x7fELF", "ncursesw payload is not ELF"
            assert payload_bytes[4] == component["elfClass"], "ncursesw ELF class mismatch"
            assert payload_bytes[5] == component["elfData"], "ncursesw ELF endianness mismatch"
            assert struct.unpack_from("<H", payload_bytes, 16)[0] == component["elfType"], "ncursesw ELF type mismatch"
            assert struct.unpack_from("<H", payload_bytes, 18)[0] == component["elfMachine"], "ncursesw is not AArch64"
        else:
            assert payload_bytes[:2].hex() == component["formatMagicLittleEndian"], "xterm-256color terminfo format mismatch"
    payload = sum(m.size for m in archive.getmembers() if m.isfile() and m.name.removeprefix("./").startswith("prefix/"))
    assert payload == manifest["prefixArchive"]["unpackedBytes"], "CPython unpackedBytes mismatch"

with tarfile.open(release / manifest["bridgeArchive"]["file"], "r:gz") as archive:
    names = {m.name.removeprefix("./").rstrip("/") for m in archive.getmembers()}
    for name in ("bridge-manifest.json", "SHA256SUMS", "lib/libpyspace_python.so", "lib/libpyspace_python_cli.so", "lib/libpython" + major_minor + ".so"):
        assert name in names, f"Bridge archive missing {name}"
    internal = json.load(archive.extractfile("./bridge-manifest.json"))
    assert internal["runtimeId"] == manifest["runtimeId"]
    assert internal["pythonVersion"] == version
    assert internal["architecture"] == "aarch64"
    assert internal["androidApiLevel"] == manifest["minimumAndroidApi"]
    assert internal["bridgeAbi"] == manifest["bridgeAbi"]
    assert internal["jniClass"] == manifest["jniClass"]
    internal_sums = {}
    sums_file = archive.extractfile("./SHA256SUMS")
    assert sums_file is not None
    for line in sums_file.read().decode().splitlines():
        match = re.fullmatch(r"([a-f0-9]{64})\s+\*?(.+)", line.strip())
        assert match, f"Malformed Bridge SHA256SUMS line: {line}"
        internal_sums[match.group(2)] = match.group(1)
    for name, expected in internal_sums.items():
        normalized = name.removeprefix("./")
        assert not normalized.startswith("/") and ".." not in normalized.split("/")
        member = archive.extractfile("./" + normalized)
        assert member is not None, f"Bridge checksum entry missing: {normalized}"
        digest = hashlib.sha256(member.read()).hexdigest()
        assert digest == expected, f"Bridge internal SHA-256 mismatch: {normalized}"

sums = {}
for line in (release / "SHA256SUMS").read_text().splitlines():
    match = re.fullmatch(r"([a-f0-9]{64})\s+\*?(.+)", line.strip())
    assert match, f"Malformed SHA256SUMS line: {line}"
    sums[match.group(2)] = match.group(1)
for name in (manifest["prefixArchive"]["file"], manifest["bridgeArchive"]["file"], "release-manifest.json"):
    assert sums.get(name) == hashlib.sha256((release / name).read_bytes()).hexdigest(), f"SHA256SUMS missing or incorrect for {name}"
print(f"Validated CPython {version} Android ARM64 release artifacts")
