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

retry() {
    local max="$1"; shift
    for attempt in $(seq 1 "$max"); do
        if "$@"; then return 0; fi
        echo "[Unity-Mono] attempt $attempt/$max failed; retrying..." >&2
        sleep $((attempt * 2))
    done
    return 1
}

if [[ ! -d "$MONO_SRC/.git" ]]; then
    echo "[Unity-Mono] Cloning Unity-Technologies/mono ($BRANCH) into $MONO_SRC ..."
    retry 5 git clone --depth 1 --branch "$BRANCH" --single-branch \
        https://github.com/Unity-Technologies/mono.git "$MONO_SRC"
fi

# Fetch only the minimal submodules required for the C runtime (--disable-mcs-build):
# external/bdwgc (+ libatomic_ops) and sparse external/corefx src/Native/.
if [[ ! -f "$MONO_SRC/external/bdwgc/configure.ac" ]]; then
    retry 5 git -C "$MONO_SRC" submodule update --init --depth 1 external/bdwgc
fi
if [[ ! -d "$MONO_SRC/external/bdwgc/libatomic_ops/src" ]]; then
    retry 5 git -C "$MONO_SRC/external/bdwgc" submodule update --init --depth 1 libatomic_ops
fi
if [[ ! -f "$MONO_SRC/external/corefx/README.md" ]]; then
    COREFX_SHA="$(git -C "$MONO_SRC" ls-tree HEAD external/corefx | awk '{print $3}')"
    COREFX_DIR="$MONO_SRC/external/corefx"
    rm -rf "$COREFX_DIR" && mkdir -p "$COREFX_DIR"
    git -C "$COREFX_DIR" init -q
    git -C "$COREFX_DIR" remote add origin https://github.com/mono/corefx.git
    git -C "$COREFX_DIR" config core.sparseCheckout true
    printf '%s\n' '/README.md' 'src/Native/' > "$COREFX_DIR/.git/info/sparse-checkout"
    retry 5 git -C "$COREFX_DIR" fetch --depth 1 --filter=blob:none origin "$COREFX_SHA"
    git -C "$COREFX_DIR" checkout --detach FETCH_HEAD
fi

# Avoid pulling unrelated multi-GB submodules (llvm-project, roslyn-binaries, etc.)
if [[ -f "$MONO_SRC/scripts/update_submodules.sh" ]]; then
    cat > "$MONO_SRC/scripts/update_submodules.sh" <<'EOF'
#!/bin/sh
echo "Skipping full submodule fetch (minimal runtime submodules already present)"
EOF
    chmod +x "$MONO_SRC/scripts/update_submodules.sh"
fi

mkdir -p "$OUT_DIR"
BUILD_DIR="$MONO_SRC/build-$TARGET"
mkdir -p "$BUILD_DIR"

COMMON_FLAGS=(
    --disable-mcs-build
    --with-glib=embedded
    --with-mcs-docs=no
    --with-sgen=no
    --enable-boehm
    --with-gc=boehm
    --enable-no-threads-discovery=yes
    --enable-ignore-dynamic-loading=yes
    --enable-dont-register-main-static-data=yes
    --enable-thread-local-alloc=no
    --enable-unity-define=yes
    --disable-parallel-mark
    --disable-btls
    --enable-minimal=com,shared_perfcounters,profiler,debug,logging
    --without-sigaltstack
    --disable-nls
    --prefix="$OUT_DIR"
)

EXTRA_CFLAGS=""
case "$TARGET" in
    macos-arm64)
        export PATH="/opt/homebrew/opt/libtool/libexec/gnubin:/opt/homebrew/bin:$PATH"
        SDK="$(xcrun --show-sdk-path)"
        export CC="$(xcrun -f clang) -arch arm64"
        export CXX="$(xcrun -f clang++) -arch arm64"
        # Modern AppleClang / macOS SDK compatibility flags (no upstream source edits)
        EXTRA_CFLAGS="-Os -D__OBJC2__=1 -DMONO_DLL_EXPORT -Wno-incompatible-function-pointer-types -Wno-int-conversion -Wno-implicit-function-declaration -Wno-incompatible-pointer-types -mmacosx-version-min=11.0 -isysroot $SDK"
        export CFLAGS="$EXTRA_CFLAGS"
        export CXXFLAGS="$EXTRA_CFLAGS"
        export CPPFLAGS="-D__OBJC2__=1 -DMONO_DLL_EXPORT -mmacosx-version-min=11.0 -isysroot $SDK"
        export LDFLAGS="-arch arm64 -mmacosx-version-min=11.0 -isysroot $SDK"
        if [[ ! -f "$MONO_SRC/configure" ]]; then
            (cd "$MONO_SRC" && NOCONFIGURE=1 ./autogen.sh)
        fi
        if [[ ! -f "$MONO_SRC/external/bdwgc/configure" ]]; then
            (cd "$MONO_SRC/external/bdwgc" && autoreconf -fi)
        fi
        (cd "$BUILD_DIR" && "$MONO_SRC/configure" --host=aarch64-apple-darwin \
            --with-libgdiplus=libgdiplus.dylib "${COMMON_FLAGS[@]}")
        # icall.c requires gnu23 so stdbool.h does not expand `bool` inside token-pasted ICALL_SIG macros
        make -C "$BUILD_DIR/mono/metadata" -j"$JOBS" \
            libmonoruntime_la-icall.lo \
            CFLAGS="$EXTRA_CFLAGS -std=gnu23"
        # Build runtime subdirs explicitly (mono/unit-tests still references libmonoruntimesgen.la under --with-sgen=no)
        for d in culture eglib arch utils cil zlib metadata mini native; do
            make -C "$BUILD_DIR/mono/$d" -j"$JOBS"
        done
        make -C "$BUILD_DIR/support" -j"$JOBS"
        ;;
    linux-x64)
        (cd "$BUILD_DIR" && "$MONO_SRC/autogen.sh" --host=x86_64-linux-gnu "${COMMON_FLAGS[@]}")
        make -C "$BUILD_DIR" -j"$JOBS"
        ;;
    linux-arm64)
        (cd "$BUILD_DIR" && "$MONO_SRC/autogen.sh" --host=aarch64-linux-gnu "${COMMON_FLAGS[@]}")
        make -C "$BUILD_DIR" -j"$JOBS"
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
        make -C "$BUILD_DIR" -j"$JOBS"
        ;;
    *)
        echo "error: unsupported target '$TARGET'" >&2
        exit 2
        ;;
esac

for d in mono/mini mono/native support; do
    make -C "$BUILD_DIR/$d" install
done

# Mirror Unity's build.pl naming convention (libmonoboehm-2.0 -> libmonobdwgc-2.0)
for ext in dylib so; do
    if [[ -f "$OUT_DIR/lib/libmonoboehm-2.0.$ext" && ! -e "$OUT_DIR/lib/libmonobdwgc-2.0.$ext" ]]; then
        ln -sf "libmonoboehm-2.0.$ext" "$OUT_DIR/lib/libmonobdwgc-2.0.$ext"
    fi
done

echo "[Unity-Mono] Installed runtime into $OUT_DIR/lib"
echo "Run Proscenia with: --backend=mono --mono-lib=$OUT_DIR/lib/libmonobdwgc-2.0.{dylib,so}"
