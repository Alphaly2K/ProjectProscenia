#!/usr/bin/env bash
set -euo pipefail

# Helper script to configure and build the open-source Unity-Technologies/mono fork
# (`libmonobdwgc-2.0.{dylib,so}`) for Proscenia's optional `--backend=mono` backend.
#
# Never touches proprietary Unity binaries; builds purely from the public GitHub fork.

MONO_SRC=""
BRANCH="unity-2022.3-mbe"
TARGET="macos-arm64"
OUT_DIR=""
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

usage() {
    cat <<'EOF'
Usage: proscenia_unity_mono_build.sh --src DIR --out DIR [options]

Options:
  --src DIR       Path to Unity-Technologies/mono checkout (cloned if missing)
  --branch NAME   Git branch/tag (default: unity-2022.3-mbe)
  --target NAME   Target: macos-arm64 | linux-x64 | linux-arm64 | android-arm64
  --out DIR       Output directory receiving libmonobdwgc-2.0.{dylib,so}
  --jobs N        Parallel make jobs (default: host CPU count)
  -h, --help      Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --src) MONO_SRC="$2"; shift 2 ;;
        --branch) BRANCH="$2"; shift 2 ;;
        --target) TARGET="$2"; shift 2 ;;
        --out) OUT_DIR="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "error: unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "$MONO_SRC" || -z "$OUT_DIR" ]]; then
    echo "error: --src and --out are required" >&2
    usage >&2
    exit 2
fi

if [[ ! -d "$MONO_SRC/.git" ]]; then
    echo "[Unity-Mono] Cloning Unity-Technologies/mono ($BRANCH) into $MONO_SRC ..."
    git clone --depth 1 --branch "$BRANCH" --recurse-submodules \
        https://github.com/Unity-Technologies/mono.git "$MONO_SRC"
fi

mkdir -p "$OUT_DIR"
BUILD_DIR="$MONO_SRC/build-$TARGET"
mkdir -p "$BUILD_DIR"

COMMON_FLAGS=(
    --disable-mcs-build
    --disable-boehm=no
    --with-gc=boehm
    --enable-minimal=profiler,debug,logging
    --without-sigaltstack
    --prefix="$OUT_DIR"
)

case "$TARGET" in
    macos-arm64)
        (cd "$BUILD_DIR" && "$MONO_SRC/autogen.sh" --host=aarch64-apple-darwin "${COMMON_FLAGS[@]}")
        ;;
    linux-x64)
        (cd "$BUILD_DIR" && "$MONO_SRC/autogen.sh" --host=x86_64-linux-gnu "${COMMON_FLAGS[@]}")
        ;;
    linux-arm64)
        (cd "$BUILD_DIR" && "$MONO_SRC/autogen.sh" --host=aarch64-linux-gnu "${COMMON_FLAGS[@]}")
        ;;
    android-arm64)
        NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
        if [[ -z "$NDK" ]]; then
            echo "error: ANDROID_NDK_HOME must be set for android-arm64" >&2
            exit 1
        fi
        TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/$(uname -s | tr '[:upper:]' '[:lower:]')-x86_64/bin"
        export CC="$TOOLCHAIN/aarch64-linux-android26-clang"
        export CXX="$TOOLCHAIN/aarch64-linux-android26-clang++"
        export AR="$TOOLCHAIN/llvm-ar"
        export RANLIB="$TOOLCHAIN/llvm-ranlib"
        export STRIP="$TOOLCHAIN/llvm-strip"
        (cd "$BUILD_DIR" && "$MONO_SRC/autogen.sh" --host=aarch64-linux-android \
            "${COMMON_FLAGS[@]}" --with-cross-offsets=yes)
        ;;
    *)
        echo "error: unsupported target '$TARGET'" >&2
        exit 2
        ;;
esac

make -C "$BUILD_DIR" -j"$JOBS"
make -C "$BUILD_DIR" install

echo "[Unity-Mono] Installed runtime into $OUT_DIR/lib"
echo "Run Proscenia with: --backend=mono --mono-lib=$OUT_DIR/lib/libmonobdwgc-2.0.{dylib,so}"
