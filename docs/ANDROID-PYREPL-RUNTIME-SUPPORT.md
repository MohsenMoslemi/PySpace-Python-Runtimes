# Android PyREPL runtime support

## Purpose

CPython 3.13 includes the pure-Python `_pyrepl` package. On Android, the GNU `readline` and `_curses` extension modules are not provided by the official Android build, so PyREPL uses its Python fallback modules. `_pyrepl._minimal_curses` still needs a loadable ncurses shared library and a terminfo database.

## Runtime payload

Every runtime published by this repository receives these files inside its own CPython prefix:

- `prefix/lib/libncursesw.so.6`
- `prefix/share/terminfo/x/xterm-256color`
- `prefix/share/pyspace/runtime-support.json` (capability/provenance manifest)

The payload is pinned in `native/runtime-support/manifest.json`. The ncurses library is the same Android ARM64 binary already used by the PySpace Zsh 5.9.2-2 runtime. Its ELF metadata has been inspected: AArch64 ELF64 shared object, SONAME `libncursesw.so.6`, only `libc.so` as a direct dependency, and `$ORIGIN` RUNPATH. The Zsh runtime manifest declares its Android package target as API 24+, which is below PySpace's API 30 minimum. The terminfo entry is pinned by SHA-256.

## Build and validation contract

The runtime workflow validates the pinned source payload, copies it into the extracted CPython prefix, and then repacks that augmented prefix while preserving the required `prefix/` archive root. The release validator requires the `_pyrepl` fallback modules, both support files, the in-prefix capability manifest, their exact hashes, and the expected ELF/terminfo headers. The ncurses library remains in the selected CPython prefix and is not duplicated into the version-matched JNI Bridge archive. The workflow additionally checks the ncurses SONAME, direct dependency list, and `$ORIGIN` RUNPATH with the NDK `llvm-readelf`.

PySpace v127 already sets `PYSPACE_NCURSES_LIBRARY`, `TERMINFO`, and `TERMINFO_DIRS`, and its `PythonReplSupportInstaller` checks the selected runtime prefix before extracting its compatibility fallback from the Zsh asset. When the runtime contains the exact pinned files, that installer validates them and skips extraction. This change therefore makes newly published runtime archives self-contained for this PyREPL dependency without changing the app's compatibility behavior for already-installed runtimes.

## Scope

This payload enables the ncurses dependency needed by CPython 3.13 PyREPL's minimal-curses backend. It does not add the `_curses` extension module, GNU `readline`, Tkinter, Tcl/Tk, or a graphical window system. Those require separate Android-compatible builds and integration work.
