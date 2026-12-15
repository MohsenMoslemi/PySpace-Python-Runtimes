# Release format (schema 1)

A runtime release is one atomic compatibility unit: a CPython prefix archive plus its matching PySpace Bridge archive. The app must not install or activate only one half.

`release-manifest.json` records:

- `runtimeId`, `pythonVersion`, `architecture`, `minimumAndroidApi`, `bridgeAbi`;
- `prefixArchive.file`, `sha256`, `compressedBytes`, `unpackedBytes`, and `archivePrefix`;
- `bridgeArchive.file`, `sha256`, `manifest`, `jniLibrary`, `terminalLauncher`, and `pythonLibrary`.

`catalog.json` is the lightweight index fetched by PySpace. It contains only published releases and direct HTTPS URLs to the release manifest and both archives. All URLs must point to assets from this repository's GitHub Releases.

The installer verifies the catalog entry against the release manifest, checks archive hashes before extraction, validates the internal Bridge manifest and all Bridge SHA256 entries, extracts into staging directories, then activates the runtime and Bridge together. Failed installs must leave the previous version untouched. The CPython prefix archive also carries the pinned Android ARM64 `libncursesw.so.6` and compiled `xterm-256color` terminfo entry; release validation checks their hashes and ELF/terminfo headers before publication.
