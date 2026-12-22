# Shader Pipeline Verification Results (DXBC → RDEF Synth → HLSLcc → Metal MSL)

Date: 2026-12-21
Host: macOS ARM64, AppleClang `21.0.0`, Apple Silicon Metal runtime
Optional translator: `Unity-Technologies/HLSLcc` commit `3ea1fcd6bd0ac445bc078de0bf32f0950188577b` (MIT + BSD-3-Clause `bstring`)

## Key Finding

Unity standalone Windows builds (`6000.3.11f1`) strip the `RDEF` chunk from most D3D11 `DXBC` shader containers (`3,308 / 3,341` blobs had `rdef=0`). Unmodified `HLSLcc` dereferences a null `ConstantBuffer*` pointer in `toMetalDeclaration.cpp` when `RDEF` is missing.

`proscenia::synthesize_dxbc_rdef()` reconstructs a valid minimal `RDEF` chunk directly from `SHDR`/`SHEX` declaration opcodes (`DCL_CONSTANT_BUFFER`, `DCL_RESOURCE`, `DCL_SAMPLER`, `DCL_RESOURCE_RAW`, `DCL_RESOURCE_STRUCTURED`) with zero dependency on `HLSLcc`, prefixing synthesized sampler names with `"sampler"` to match `HLSLcc`'s Metal emitter rule.

## Verified Compilation Results

| Asset File | Shaders | DXBC Blobs | `RDEF` Synthesized | `HLSLcc` OK | Metal MSL Compile OK |
| --- | ---: | ---: | ---: | ---: | ---: |
| `resources.assets` | 20 | 218 | 186 | **218 / 218** | **218 / 218 (100.0%)** |
| `globalgamemanagers.assets` | 39 | 3,123 (`--skip 2103`) | 3,122 | **3,122 / 3,122** | **3,118 / 3,122 (99.87%)** |
| **Combined** | **59** | **3,341** | **3,308** | **3,340 / 3,340** | **3,336 / 3,341 (99.85%)** |

## Remaining Known Upstream `HLSLcc` Edge Cases (5 / 3,341)

- `globalgamemanagers.assets` `#2103` (`PS sm5.0`, 1012 bytes): crashes inside unmodified `HLSLcc` during translation.
- 4 `PS` shaders using buffer texel fetch (`RESOURCE_DIMENSION_BUFFER`): unmodified `HLSLcc`'s `toMetalInstruction.cpp:660` emits `tex0.read(` and returns early without closing the statement or reporting failure.
