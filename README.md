# Proscenia

A lightweight, no-JIT-first, clean-interface Unity-compatible player runtime under active initial construction.

> **Disclaimer**: Proscenia is an independent open-source project and is not affiliated with, endorsed by, or sponsored by Unity Technologies or Valve Corporation. All product names, trademarks, and registered trademarks are the property of their respective owners.

> Initial target: **Windows 64-bit Unity Mono builds** (`*_Data/` + `Managed/*.dll`), running across macOS (headless dev/test), iOS (Metal, no JIT), and Android.

## Hard Constraints

See [AGENTS.md](AGENTS.md) and [CONSTRAINTS.md](CONSTRAINTS.md). In short:

- **Swappable scripting boundary**: Pure C11 ABI (`include/proscenia/script_abi/proscenia_script_host.h`). Engine core never includes or links concrete CLR/VM implementations.
- **No-JIT first**: Default execution assumes runtime code generation is forbidden (`forbid_jit = 1`).
- **Wine-style traceability**: No Unity proprietary binaries or `UnityCsReference` code; all third-party licenses tracked in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **Versioned assets**: Format/version-driven parsers under `src/assets/`.

## Layout

- `include/proscenia/script_abi/` — Pure C11 script host ABI (`proscenia_script_host.h`)
- `include/proscenia/core/` — `Result<T>`, logging, math (`Vec2/3/4`, `Quat`, `Mat4`, TRS)
- `include/proscenia/assets/` — `UnityVersion`, bounds-checked `BinaryReader`, `SerializedFile` header/TypeTree/object reader, `AssetBundle` (`UnityFS`) probe, `PlayerProbe` (Win64 Mono vs IL2CPP vs unsupported)
- `include/proscenia/engine/` — `ObjectStore` (fake-null & deferred destroy), `SceneWorld` (`GameObject`/`Transform`/`Component`), `IcallRegistry`, `PlayerLoop`, `Runtime`
- `include/proscenia/render/`, `include/proscenia/audio/` — Abstract backends + null implementations
- `src/script_backends/mock/` — Pure C-ABI mock backend proving full decoupling
- `tools/proscenia_probe/` — CLI tool to inspect a Unity `*_Data` folder, `.assets`, or `.unity3d` bundle
- `tools/proscenia_player/` — Unified SDL3 player executable (`proscenia_player`)
- `docs/player_and_paths.md` — Unified SDL3 player CLI, Unity `Application` storage paths, and offscreen `Camera.Render()` notes
- `docs/script_backend_poc_checklist.md` — LeanCLR vs Mono PoC evaluation matrix
- `tests/` — Zero-dependency CTest suite (including strict C11 ABI header compilation test)

## Build & Test

```bash
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

Inspect a Unity game directory or file:

```bash
./build/proscenia_probe <path-to-game-dir-or-file>
```

## License

Copyright (c) 2026 Alphaly

Proscenia is licensed under the **Mozilla Public License 2.0 (MPL-2.0)** — see [LICENSE](LICENSE) for the full text.

Optional external dependencies and candidate libraries retain their own licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
