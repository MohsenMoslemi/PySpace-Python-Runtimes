#!/usr/bin/env bash
# Build a version-matched PySpace JNI bridge and CLI for Android ARM64.
# Inputs: PYTHON_PREFIX, PYTHON_VERSION, ANDROID_API_LEVEL, ANDROID_NDK_HOME, OUTPUT_DIR.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PYTHON_VERSION="${PYTHON_VERSION:?Set PYTHON_VERSION (for example 3.13.18)}"
[[ "$PYTHON_VERSION" =~ ^3\.[0-9]+\.[0-9]+([a-z0-9.]*)?$ ]] || { echo "Invalid CPython version: $PYTHON_VERSION" >&2; exit 2; }
PYTHON_MAJOR_MINOR="$(printf '%s' "$PYTHON_VERSION" | awk -F. '{print $1 "." $2}')"
ANDROID_API_LEVEL="${ANDROID_API_LEVEL:-30}"
(( ANDROID_API_LEVEL >= 30 )) || { echo "ANDROID_API_LEVEL must be >= 30" >&2; exit 2; }
PYTHON_PREFIX="$(realpath "${PYTHON_PREFIX:?Set PYTHON_PREFIX}")"
ANDROID_NDK_HOME="$(realpath "${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME}")"
OUTPUT_DIR="${OUTPUT_DIR:?Set OUTPUT_DIR}"
HOST_TAG="${ANDROID_NDK_HOST_TAG:-linux-x86_64}"
TOOLCHAIN="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/$HOST_TAG/bin"
CLANG="$TOOLCHAIN/clang"
READELF="$TOOLCHAIN/llvm-readelf"
NM="$TOOLCHAIN/llvm-nm"
TARGET="aarch64-linux-android${ANDROID_API_LEVEL}"
INCLUDE_DIR="$PYTHON_PREFIX/include/python$PYTHON_MAJOR_MINOR"
LIB_DIR="$PYTHON_PREFIX/lib"
PYTHON_LIB="$LIB_DIR/libpython$PYTHON_MAJOR_MINOR.so"
BRIDGE_SOURCE="$ROOT/native/python_runtime_bridge.c"
CLI_SOURCE="$ROOT/native/python_runtime_cli.c"
PATCHELF="$(command -v patchelf || true)"
for required in "$CLANG" "$READELF" "$NM" "$PATCHELF" "$INCLUDE_DIR/Python.h" "$INCLUDE_DIR/patchlevel.h" "$PYTHON_LIB" "$BRIDGE_SOURCE" "$CLI_SOURCE" "$ROOT/native/input_broker.c" "$ROOT/native/input_broker.h" "$ROOT/native/pyspace_execution_cancel.h"; do
  [[ -n "$required" && -f "$required" ]] || { echo "Missing required build input: $required" >&2; exit 3; }
done
grep -Fq "#define PY_VERSION              \"$PYTHON_VERSION\"" "$INCLUDE_DIR/patchlevel.h" || {
  echo "CPython headers do not match requested version $PYTHON_VERSION" >&2; grep '#define PY_VERSION' "$INCLUDE_DIR/patchlevel.h" >&2 || true; exit 4;
}
for required in libcrypto_python.so libssl_python.so libsqlite3_python.so; do
  [[ -f "$LIB_DIR/$required" ]] || { echo "Missing CPython support library: $required" >&2; exit 4; }
done
mkdir -p "$OUTPUT_DIR/lib"
OUTPUT_DIR="$(realpath "$OUTPUT_DIR")"
"$CLANG" --target="$TARGET" -O2 -fPIC -shared -I"$INCLUDE_DIR" -L"$LIB_DIR" \
  -Wl,-soname,libpyspace_python.so -Wl,-rpath,'$ORIGIN' -Wl,-rpath-link,"$LIB_DIR" \
  -Wl,--no-undefined -Wl,--build-id=sha1 -Wl,-z,max-page-size=16384 \
  -o "$OUTPUT_DIR/lib/libpyspace_python.so" "$BRIDGE_SOURCE" "$ROOT/native/input_broker.c" \
  -lpython"$PYTHON_MAJOR_MINOR" -llog
"$CLANG" --target="$TARGET" -O2 -fPIE -pie -I"$INCLUDE_DIR" -L"$LIB_DIR" \
  -Wl,-rpath,'$ORIGIN' -Wl,-rpath-link,"$LIB_DIR" -Wl,--no-undefined \
  -Wl,--build-id=sha1 -Wl,-z,max-page-size=16384 \
  -o "$OUTPUT_DIR/lib/libpyspace_python_cli.so" "$CLI_SOURCE" \
  -lpython"$PYTHON_MAJOR_MINOR" -llog -ldl -lm
chmod 755 "$OUTPUT_DIR/lib/libpyspace_python_cli.so"
# The CPython build prefix may also contain host-side shared libraries (for
# example libcrypto.so from the build/host environment). Never copy those into
# the Android bundle. Inspect each candidate before copying it; only AArch64
# ELF shared libraries are eligible. Required Android support libraries are
# checked again below, so skipping a host library cannot silently produce an
# incomplete runtime.
while IFS= read -r -d '' candidate; do
  if [[ "$(basename "$candidate")" == "libncursesw.so.6" ]]; then
    echo "Keeping libncursesw.so.6 in the selected CPython prefix (not duplicating it in the Bridge bundle)."
    continue
  fi
  if ! "$READELF" -h "$candidate" >/dev/null 2>&1; then
    echo "Invalid shared-library candidate (not ELF): $candidate" >&2
    exit 5
  fi
  if "$READELF" -h "$candidate" | grep -q 'Machine:.*AArch64'; then
    cp -L -f "$candidate" "$OUTPUT_DIR/lib/"
  else
    echo "Skipping non-Android-ARM64 shared library: $candidate"
  fi
done < <(find "$LIB_DIR" -maxdepth 1 \( -type f -o -type l \) -name '*.so*' -print0)

# Ensure all mandatory CPython and PySpace libraries made it into the bundle
# and are actually Android ARM64 ELF files.
for required in "libpython${PYTHON_MAJOR_MINOR}.so" libcrypto_python.so libssl_python.so libsqlite3_python.so; do
  required_path="$OUTPUT_DIR/lib/$required"
  [[ -f "$required_path" ]] || { echo "Required Android ARM64 library was not bundled: $required" >&2; exit 5; }
  "$READELF" -h "$required_path" | grep -q 'Machine:.*AArch64' || {
    echo "Required library is not Android ARM64: $required_path" >&2
    exit 5
  }
done
# Every bundled ELF resolves private dependencies beside itself. Android public
# system libraries (libc/libm/libdl/liblog/libz) remain provided by Android.
for f in "$OUTPUT_DIR"/lib/*.so*; do
  [[ -f "$f" ]] || continue
  "$PATCHELF" --set-rpath '$ORIGIN' "$f"
done
for f in "$OUTPUT_DIR"/lib/*.so*; do
  [[ -f "$f" ]] || continue
  "$READELF" -h "$f" | grep -q 'Machine:.*AArch64' || { echo "Non-AArch64 ELF: $f" >&2; exit 5; }
  DYNAMIC="$("$READELF" -d "$f")"
  if grep -Eq '/usr/local/lib|/data/data/com[.]termux' <<<"$DYNAMIC"; then echo "Host path leaked into $f" >&2; exit 5; fi
  grep -Fq 'Library runpath: [$ORIGIN]' <<<"$DYNAMIC" || { echo "Missing ORIGIN RUNPATH: $f" >&2; exit 5; }
done
SYMBOLS="$("$NM" -D --defined-only "$OUTPUT_DIR/lib/libpyspace_python.so")"
for symbol in nativeBridgeAbi nativeInitialize nativeProbeExpression nativeExecuteSource nativeReleaseNotebookSession nativeCreateVirtualEnv nativePrepareExecution nativeCancelExecution nativeIsCancellationRequested; do
  grep -q "Java_com_codespace_ide_runtime_PythonRuntimeNative_${symbol}$" <<<"$SYMBOLS" || { echo "Missing JNI export: $symbol" >&2; exit 6; }
done
cat > "$OUTPUT_DIR/bridge-manifest.json" <<JSON
{
  "schemaVersion": 1,
  "runtimeId": "android-cpython-${PYTHON_VERSION}",
  "pythonVersion": "${PYTHON_VERSION}",
  "architecture": "aarch64",
  "androidApiLevel": ${ANDROID_API_LEVEL},
  "bridgeAbi": 4,
  "jniClass": "com.codespace.ide.runtime.PythonRuntimeNative",
  "bridgeLibrary": "lib/libpyspace_python.so",
  "terminalLauncher": "lib/libpyspace_python_cli.so",
  "pythonLibrary": "lib/libpython${PYTHON_MAJOR_MINOR}.so",
  "loadPolicy": "isolated-python-host-process"
}
JSON
(
  cd "$OUTPUT_DIR"
  find lib -maxdepth 1 -type f -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS
  sha256sum bridge-manifest.json >> SHA256SUMS
)
echo "Built Android ARM64 Bridge for CPython $PYTHON_VERSION at $OUTPUT_DIR"
