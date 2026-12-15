# PySpace Python Runtimes

Official Android ARM64 CPython runtime prefixes and matching PySpace JNI bridges.

This repository is the public distribution registry used by PySpace. Runtime packages are published as GitHub Release assets; the app reads `catalog.json` from the default branch and downloads the exact prefix + Bridge pair for the selected Python version.

## Compatibility contract

- Architecture: `arm64-v8a` / AArch64.
- Minimum Android API: 30 (Android 11).
- Runtime implementation: CPython built for Android, not GNU/Linux/PRoot.
- A Bridge is version-matched to one CPython release and carries an explicit ABI. All versions use the stable JNI class `com.codespace.ide.runtime.PythonRuntimeNative`; the selected Bridge is loaded only in that version’s isolated host process.
- Each CPython version is loaded in the dedicated `:python_runtime` process. Different CPython versions are never loaded side-by-side in one process.
- The Bridge package contains its JNI library, standalone Terminal launcher, and the private shared-library set. Android public system libraries such as `libc.so`, `libm.so`, `libdl.so`, `liblog.so`, and `libz.so` are provided by Android.
- Every published CPython prefix also includes the pinned Android ARM64 `libncursesw.so.6` and `xterm-256color` terminfo entry required by CPython 3.13 PyREPL’s minimal-curses backend. These files are validated before release and live inside the selected runtime prefix.

## Publishing a runtime

Use **Actions → Build and publish Android CPython runtime**, choose an exact CPython tag (for example `3.13.18`) and API level `30`, then run the workflow. It builds CPython from the official `python/cpython` tag, adds the audited Android ncursesw/terminfo runtime support payload, builds the PySpace JNI Bridge against that prefix, validates both archives, publishes a GitHub Release, and updates `catalog.json`.

Do not add an entry to `catalog.json` until the corresponding Release assets exist and have passed validation.

## Release assets

Each Release contains:

- `cpython-X.Y.Z-android-arm64.tar.gz` — official CPython Android prefix archive.
- `pyspace-bridge-X.Y.Z-android-arm64.tar.gz` — matching JNI + CLI Bridge bundle.
- `release-manifest.json` — version, API, ABI, paths, sizes, and SHA-256 values.
- `SHA256SUMS` — checksums for all three assets above except the checksum file itself.

The runtime prefix archive retains CPython's `prefix/` archive root because PySpace's strict tar extractor deliberately accepts only that prefix. The Bridge archive has `lib/`, `bridge-manifest.json`, and `SHA256SUMS` at its root.
