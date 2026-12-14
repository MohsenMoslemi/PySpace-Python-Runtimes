#!/usr/bin/env python3
"""Add or replace one fully published runtime in catalog.json."""
import json, os, re, sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
manifest_path = Path(sys.argv[1]) if len(sys.argv) > 1 else root / "release-manifest.json"
manifest = json.loads(manifest_path.read_text())
repo = os.environ.get("GITHUB_REPOSITORY", "MohsenMoslemi/PySpace-Python-Runtimes")
version = manifest["pythonVersion"]
if not re.fullmatch(r"\d+\.\d+\.\d+", version):
    raise SystemExit("Invalid Python version in release manifest")
tag = f"python-{version}"
base = f"https://github.com/{repo}/releases/download/{tag}"
entry = {
    "id": manifest["runtimeId"],
    "version": version,
    "implementation": manifest["implementation"],
    "architecture": manifest["architecture"],
    "minimumAndroidApi": manifest["minimumAndroidApi"],
    "bridgeAbi": manifest["bridgeAbi"],
    "releaseTag": tag,
    "manifestUrl": f"{base}/release-manifest.json",
    "prefixArchive": {
        "file": manifest["prefixArchive"]["file"],
        "url": f"{base}/{manifest['prefixArchive']['file']}",
        "sha256": manifest["prefixArchive"]["sha256"],
        "compressedBytes": manifest["prefixArchive"]["compressedBytes"],
        "unpackedBytes": manifest["prefixArchive"]["unpackedBytes"],
    },
    "bridgeArchive": {
        "file": manifest["bridgeArchive"]["file"],
        "url": f"{base}/{manifest['bridgeArchive']['file']}",
        "sha256": manifest["bridgeArchive"]["sha256"],
        "compressedBytes": manifest["bridgeArchive"]["compressedBytes"],
    },
}
catalog_path = root / "catalog.json"
catalog = json.loads(catalog_path.read_text())
if catalog.get("schemaVersion") != 1:
    raise SystemExit("Unsupported catalog schema")
runtimes = [x for x in catalog.get("runtimes", []) if x.get("id") != entry["id"]]
runtimes.append(entry)
def version_key(item):
    return tuple(int(part) for part in item["version"].split("."))
runtimes.sort(key=version_key, reverse=True)
catalog["runtimes"] = runtimes
catalog_path.write_text(json.dumps(catalog, indent=2) + "\n")
print(f"Updated catalog with {entry['id']}")
