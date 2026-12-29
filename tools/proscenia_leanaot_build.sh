#!/usr/bin/env bash
set -euo pipefail

# Build an optional dynamic LeanAOT module (`proscenia_leanaot.{dylib,so}`)
# for W^X / dynamic-loading platforms (macOS, Linux, Android).
# Never required on iOS or when running with `--no-jit` / `forbid_jit=1`.

MANAGED_DIR=""
BCL_DIR=""
LEANCLR_DIR=""
OUT_PATH=""
ASSEMBLIES=()

usage() {
    cat <<'EOF'
Usage: proscenia_leanaot_build.sh --managed-dir DIR --leanclr-dir DIR [options]

Options:
  --managed-dir DIR    Game Managed/ directory containing game .dll assemblies
  --bcl-dir DIR        Optional Mono BCL directory to add to search paths
  --leanclr-dir DIR    Path to LeanCLR source root containing src/leanaot and src/runtime
  --out PATH           Output shared module path (default: <managed-dir>/proscenia_leanaot.{dylib,so})
  --assembly NAME      Assembly short name or full .dll path (repeatable)
  -h, --help           Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --managed-dir) MANAGED_DIR="$2"; shift 2 ;;
        --bcl-dir) BCL_DIR="$2"; shift 2 ;;
        --leanclr-dir) LEANCLR_DIR="$2"; shift 2 ;;
        --out) OUT_PATH="$2"; shift 2 ;;
        --assembly) ASSEMBLIES+=("$2"); shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "error: unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "$MANAGED_DIR" || -z "$LEANCLR_DIR" ]]; then
    echo "error: --managed-dir and --leanclr-dir are required" >&2
    usage >&2
    exit 2
fi

UNAME_S="$(uname -s)"
if [[ -z "$OUT_PATH" ]]; then
    if [[ "$UNAME_S" == "Darwin" ]]; then
        OUT_PATH="${MANAGED_DIR}/proscenia_leanaot.dylib"
    else
        OUT_PATH="${MANAGED_DIR}/proscenia_leanaot.so"
    fi
fi

if ! command -v dotnet >/dev/null 2>&1; then
    cat >&2 <<'EOF'
error: 'dotnet' SDK is required to run LeanAOT (src/leanaot/LeanAOT/LeanAOT.csproj).
Install .NET 8+ SDK (e.g. `brew install --cask dotnet-sdk` on macOS) and re-run this script.
EOF
    exit 1
fi

CXX_BIN="${CXX:-clang++}"
if ! command -v "$CXX_BIN" >/dev/null 2>&1; then
    CXX_BIN="c++"
fi
if ! command -v "$CXX_BIN" >/dev/null 2>&1; then
    echo "error: no C++ compiler (clang++/c++) found" >&2
    exit 1
fi

LEANAOT_CSPROJ="${LEANCLR_DIR}/src/leanaot/LeanAOT/LeanAOT.csproj"
if [[ ! -f "$LEANAOT_CSPROJ" ]]; then
    echo "error: LeanAOT project not found: $LEANAOT_CSPROJ" >&2
    exit 1
fi

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/proscenia_leanaot.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT
GEN_DIR="${WORK_DIR}/gen"
mkdir -p "$GEN_DIR"

AOT_ARGS=(
    --convert-to-cpp
    --directory "$MANAGED_DIR"
    -d "$MANAGED_DIR"
    --generatedcppdir "$GEN_DIR"
)
if [[ -n "$BCL_DIR" ]]; then
    AOT_ARGS+=(-d "$BCL_DIR")
fi
for asm in "${ASSEMBLIES[@]+"${ASSEMBLIES[@]}"}"; do
    AOT_ARGS+=(--assembly "$asm")
done

echo "[LeanAOT] Generating C++ into $GEN_DIR ..."
dotnet run --project "$LEANAOT_CSPROJ" -c Release -- "${AOT_ARGS[@]}"

cat > "${GEN_DIR}/proscenia_leanaot_entry.cpp" <<'EOF'
#include "metadata/rt_metadata.h"
extern leanclr::metadata::RtAotModulesData g_aot_modules_data;
extern "C" const leanclr::metadata::RtAotModulesData* proscenia_leanaot_get_modules_data(void) {
    return &g_aot_modules_data;
}
EOF

CPP_FILES=()
while IFS= read -r -d '' f; do
    CPP_FILES+=("$f")
done < <(find "$GEN_DIR" -name '*.cpp' -print0)

if [[ ${#CPP_FILES[@]} -eq 0 ]]; then
    echo "error: LeanAOT produced no .cpp files in $GEN_DIR" >&2
    exit 1
fi

LINK_FLAGS=(-shared -fPIC)
if [[ "$UNAME_S" == "Darwin" ]]; then
    LINK_FLAGS+=(-undefined dynamic_lookup)
else
    LINK_FLAGS+=(-Wl,--allow-shlib-undefined)
fi

echo "[LeanAOT] Compiling ${#CPP_FILES[@]} C++ files -> $OUT_PATH ..."
"$CXX_BIN" -O2 -std=c++17 -DLEANCLR_STATIC \
    -I"${LEANCLR_DIR}/src/runtime" \
    -I"${GEN_DIR}" \
    "${LINK_FLAGS[@]}" \
    "${CPP_FILES[@]}" \
    -o "$OUT_PATH"

echo "[LeanAOT] Built $OUT_PATH"
