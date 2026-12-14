#!/usr/bin/env python3
"""Validate the immutable artifacts prepared for a PySpace runtime release."""
import hashlib, json, re, sys, tarfile
from pathlib import Path

release = Path(sys.argv[1] if len(sys.argv) > 1 else "release")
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
with tarfile.open(release / manifest["prefixArchive"]["file"], "r:gz") as archive:
    names = {m.name.removeprefix("./").rstrip("/") for m in archive.getmembers()}
    required = {
        "prefix/include/python" + major_minor + "/Python.h",
        "prefix/lib/libpython" + major_minor + ".so",
        "prefix/lib/python" + major_minor + "/os.py",
        "prefix/lib/python" + major_minor + "/lib-dynload",
    }
    missing = required - names
    assert not missing, f"CPython prefix missing entries: {sorted(missing)}"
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
