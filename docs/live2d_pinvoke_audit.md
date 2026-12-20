# Live2D Cubism Core P/Invoke Audit

Audited read-only via `unitas_probe .../Live2D.Cubism.dll --clr` on the Unity `6000.3.11f1` test game.
Only **43** native imports exist under module `Live2DCubismCore` — no other game-specific native P/Invokes were found in `Live2D.Cubism.dll`.

This surface matches **Purism Core** (MIT, Sakura Motion Project) and avoids redistributing closed-source Live2D Cubism Core binaries.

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
