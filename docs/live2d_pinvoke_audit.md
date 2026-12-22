# Live2D Cubism Core P/Invoke Audit

Audited read-only via `proscenia_probe .../Live2D.Cubism.dll --clr` on the Unity `6000.3.11f1` test game.
Only **43** native imports exist under module `Live2DCubismCore` — no other game-specific native P/Invokes were found in `Live2D.Cubism.dll`.

This surface matches **Purism Core** (MIT, Sakura Motion Project) and avoids redistributing closed-source Live2D Cubism Core binaries.

- **Verified on macOS ARM64 (2026-12-21)**: `SakuraMotion/PurismCore` commit `1069334965522df5d0b791e97f01e26b19c45456` built with `-DPURISM_CORE_ABI=v5 -DBUILD_SHARED_LIBS=OFF` produced `libPurismCore-v5.a` with zero warnings and **43 / 43** audited symbols defined (`missing=0`). Note: the default `v6` ABI omits `csmGetDrawableRenderOrders` in favor of `csmGetRenderOrders`; `v5` provides exact parity with `Live2D.Cubism.dll`.

## Imported Symbols (43)

- Version / Logging:
  `csmGetVersion`, `csmGetLatestMocVersion`, `csmGetMocVersion`, `csmSetLogFunction`, `csmGetLogFunction`
- Model Lifecycle:
  `csmGetSizeofModel`, `csmReviveMocInPlace`, `csmInitializeModelInPlace`, `csmHasMocConsistency`, `csmUpdateModel`, `csmReadCanvasInfo`
- Parameters:
  `csmGetParameterCount`, `csmGetParameterIds`, `csmGetParameterMinimumValues`, `csmGetParameterTypes`, `csmGetParameterMaximumValues`, `csmGetParameterDefaultValues`, `csmGetParameterValues`, `csmGetParameterKeyCounts`, `csmGetParameterKeyValues`
- Parts:
  `csmGetPartCount`, `csmGetPartIds`, `csmGetPartOpacities`, `csmGetPartParentPartIndices`
- Drawables:
  `csmGetDrawableCount`, `csmGetDrawableIds`, `csmGetDrawableConstantFlags`, `csmGetDrawableDynamicFlags`, `csmGetDrawableTextureIndices`, `csmGetDrawableDrawOrders`, `csmGetDrawableRenderOrders`, `csmGetDrawableOpacities`, `csmGetDrawableMaskCounts`, `csmGetDrawableMasks`, `csmGetDrawableVertexCounts`, `csmGetDrawableVertexPositions`, `csmGetDrawableVertexUvs`, `csmGetDrawableIndexCounts`, `csmGetDrawableIndices`, `csmResetDrawableDynamicFlags`, `csmGetDrawableMultiplyColors`, `csmGetDrawableScreenColors`, `csmGetDrawableParentPartIndices`
