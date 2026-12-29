# Proscenia

A lightweight, clean-interface, no-JIT-contract-first Unity-compatible player runtime supporting both Windows **Mono** and **IL2CPP** builds across macOS, Linux, Android, and iOS (strictly No-JIT on iOS).

> **Disclaimer**: Proscenia is an independent open-source project and is not affiliated with, endorsed by, or sponsored by Unity Technologies or Valve Corporation. All product names, trademarks, and registered trademarks are the property of their respective owners.

## Hard Constraints & JIT Policy

See [AGENTS.md](AGENTS.md) and [CONSTRAINTS.md](CONSTRAINTS.md). In short:

- **Swappable scripting boundary**: Pure C11 ABI (`include/proscenia/script_abi/proscenia_script_host.h`). `proscenia_engine` never includes VM headers or links concrete scripting backends; backends link only `proscenia_script_abi` (plus their own runtime/loader deps).
- **No-JIT-first ABI contract**: `proscenia_script_host_config_t::forbid_jit` defaults to `1`. Backends that cannot run without runtime code generation return `PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN` when `forbid_jit != 0`.
- **Target-default JIT in `proscenia_player`**: On W^X-capable targets (macOS, Linux, Android), `proscenia_player` defaults to enabling JIT via `proscenia::target_allows_jit()` (overridable with `--jit` / `--no-jit`). On iOS, No-JIT is enforced unconditionally.
- **Wine-style traceability**: No Unity proprietary binaries or `UnityCsReference` code; all third-party libraries and licenses are tracked in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **Versioned assets**: Format/version-driven parsers live under `src/assets/` (`UnityVersion`, `SerializedFile` format version, TypeTree metadata).

## Scripting Backends

| Backend (`--backend=...`) | Source | Execution Model | No-JIT (`forbid_jit=1`) | Notes |
| --- | --- | --- | --- | --- |
| `mock` | `src/script_backends/mock/` | Pure C-ABI stub | Yes | Zero-dependency decoupling & ABI contract test backend |
| `leanclr` | `src/script_backends/leanclr/` | ECMA-335 interpreter + optional dynamic `LeanAOT` native module (`--leanclr-aot-lib`) | Yes (interpreter) / optional AOT | Helper script: [tools/proscenia_leanaot_build.sh](tools/proscenia_leanaot_build.sh) |
| `mono` | `src/script_backends/mono/` | `dlopen`-based MonoJIT + `libffi` icall closures | No (returns `JIT_FORBIDDEN`) | Prioritizes open-source `Unity-Technologies/mono` (`libmonobdwgc-2.0`), falls back to upstream `libmonosgen-2.0`; helper: [tools/proscenia_unity_mono_build.sh](tools/proscenia_unity_mono_build.sh) |
| `il2cpp-wire` | `src/script_backends/il2cpp_wire/` | Primary Win64 IL2CPP backend powered by [ProsceniaWIRE](https://github.com/Alphaly2K/ProsceniaWIRE) | Yes (interpreter) | Supports optional AArch64 Dynarec JIT (`wire_dllhost_set_jit_enabled`) |
| `il2cpp` | `src/script_backends/il2cpp/` | Optional native host IL2CPP bridge | Host-dependent | Local dev/testing only |

## Unified Platform Backends

Proscenia prefers portable cross-platform libraries over OS-specific frameworks wherever practical:

- **Desktop**: Unified **SDL3** player (`tools/proscenia_player/`) using `SdlGpuRenderBackend` and `SdlAudioBackend`. Legacy Apple-only AppKit/Metal/AVAudioEngine player paths have been removed.
- **Android**: `EglGlesRenderBackend` and `AAudioBackend` (via `tools/proscenia_tyranor_module`).
- **Headless / tests**: `NullRenderBackend` and `NullAudioBackend`.
- **Media / Text / Compression**: FreeType, `stb_image`/`stb_image_write`, `libwebp`, `libopus`, `stb_vorbis`, LZ4, etc. (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

## Layout

- `include/proscenia/script_abi/` — Pure C11 script host ABI (`proscenia_script_host.h`)
- `include/proscenia/core/` — `Result<T>`, logging, math (`Vec2/3/4`, `Quat`, `Mat4`, TRS), target JIT capability helpers
- `include/proscenia/assets/` — `UnityVersion`, bounds-checked `BinaryReader`, `SerializedFile` header/TypeTree/object reader, `AssetBundle` (`UnityFS`), `PlayerProbe`
- `include/proscenia/engine/` — `ObjectStore`, `SceneWorld`, `IcallRegistry`, `PlayerLoop`, `Runtime`, `UnityObjectBridge`, UI layout/scene utils, FreeType text rasterizer
- `include/proscenia/render/` — `RenderBackend`, `SdlGpuRenderBackend`, `EglGlesRenderBackend`, plus null backend
- `include/proscenia/audio/` — `AudioBackend`, `SdlAudioBackend`, `AAudioBackend`, plus null backend
- `src/script_backends/` — `mock`, `leanclr`, `mono`, `il2cpp_wire`, `il2cpp`, `common`
- `tools/proscenia_player/` — Unified SDL3 desktop player (`proscenia_player`)
- `tools/proscenia_probe/` — CLI tool to inspect a Unity `*_Data` folder, `.assets`, or `.unity3d` bundle
- `tools/proscenia_tyranor_module/` — Android module integration (`EglGlesRenderBackend` + `AAudioBackend`)
- `tools/proscenia_leanaot_build.sh` — Helper for building optional dynamic LeanAOT modules
- `tools/proscenia_unity_mono_build.sh` — Helper for building open-source `Unity-Technologies/mono` (`libmonobdwgc-2.0`)
- `docs/` — Architecture notes, PoC results, compatibility audits, and progress reports:
  - [docs/player_and_paths.md](docs/player_and_paths.md)
  - [docs/script_backend_poc_results.md](docs/script_backend_poc_results.md)
  - [docs/script_backend_poc_checklist.md](docs/script_backend_poc_checklist.md)
  - [docs/progress_report.md](docs/progress_report.md)
- `tests/` — CTest suite (including strict C11 ABI header check, `il2cpp_wire`, `mono_backend`, dynamic LeanAOT, and Steamworks provider tests)

## Build & Test

Default headless build and tests:

```bash
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

Desktop SDL3 player build (when configured with `-B build-mac`):

```bash
cmake --build build-mac
ctest --test-dir build-mac --output-on-failure
```

Android build (when configured with `-B build-android`):

```bash
cmake --build build-android
```

Inspect a Unity game directory or file:

```bash
./build/proscenia_probe <path-to-game-dir-or-file>
```

## License

Copyright (c) 2026 Alphaly

Proscenia is licensed under the **Mozilla Public License 2.0 (MPL-2.0)** — see [LICENSE](LICENSE) for the full text.

Optional external dependencies and candidate libraries retain their own licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
