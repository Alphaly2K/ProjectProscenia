#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Registers a minimal, zero-dependency C++20 GDI+ flat-API shim for System.Drawing.Bitmap
// resizing and PNG encoding on platforms without libgdiplus (macOS/iOS/Android/Linux).
void proscenia_leanclr_register_gdiplus_shim(void);

#ifdef __cplusplus
}
#endif
