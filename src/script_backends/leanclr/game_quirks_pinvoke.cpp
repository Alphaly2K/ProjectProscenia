#include "game_quirks_pinvoke.hpp"

#if defined(LEANCLR_STATIC)
#include "public/leanclr.h"
#include "public/leanclr.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

proscenia_image_decode_fn g_quirk_image_decoder = nullptr;
proscenia_opus_decoder_ops_t g_quirk_opus_ops{};

void quirk_noop_void(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject*,
                     LeanclrStackObject*, LeanclrException**) {}

// Aokana's bundled aokanaproc.dll re-exports WebP and Opus helpers alongside InitAspect.
void quirk_webp_decode(LeanclrMethodPointer, const LeanclrMethodInfo*,
                       const LeanclrStackObject* args, LeanclrStackObject* ret,
                       LeanclrException**) {
    int32_t result = 0;
    if (g_quirk_image_decoder && args) {
        size_t off = 0;
        void* raw_ptr = nullptr;
        int32_t raw_len = 0;
        void* out_ptr = nullptr;
        int32_t out_len = 0;
        int32_t stride = 0;
        leanclr_get_argument(args, &off, &raw_ptr, sizeof(raw_ptr));
        leanclr_get_argument(args, &off, &raw_len, sizeof(raw_len));
        leanclr_get_argument(args, &off, &out_ptr, sizeof(out_ptr));
        leanclr_get_argument(args, &off, &out_len, sizeof(out_len));
        leanclr_get_argument(args, &off, &stride, sizeof(stride));
        int32_t w = 0, h = 0;
        if (raw_ptr && raw_len > 0 &&
            g_quirk_image_decoder(static_cast<const uint8_t*>(raw_ptr),
                                  static_cast<size_t>(raw_len), static_cast<uint8_t*>(out_ptr),
                                  out_len, stride, &w, &h)) {
            result = ((w & 0xFFFF) << 16) | (h & 0xFFFF);
        }
    }
    if (ret) leanclr_set_return_value(ret, &result, sizeof(result));
}

void quirk_opdec_load(LeanclrMethodPointer, const LeanclrMethodInfo*,
                      const LeanclrStackObject* args, LeanclrStackObject* ret,
                      LeanclrException**) {
    void* handle = nullptr;
    if (g_quirk_opus_ops.load && args) {
        size_t off = 0;
        void* data = nullptr;
        int32_t len = 0;
        leanclr_get_argument(args, &off, &data, sizeof(data));
        leanclr_get_argument(args, &off, &len, sizeof(len));
        if (data && len > 0) {
            handle = g_quirk_opus_ops.load(static_cast<const uint8_t*>(data), len);
        }
    }
    if (ret) leanclr_set_return_value(ret, &handle, sizeof(handle));
}

void quirk_opdec_info(LeanclrMethodPointer, const LeanclrMethodInfo*,
                      const LeanclrStackObject* args, LeanclrStackObject* ret,
                      LeanclrException**) {
    int32_t ok = 0;
    if (g_quirk_opus_ops.info && args) {
        size_t off = 0;
        void* handle = nullptr;
        int32_t* out_samples = nullptr;
        int32_t* out_freq = nullptr;
        int32_t* out_ch = nullptr;
        leanclr_get_argument(args, &off, &handle, sizeof(handle));
        leanclr_get_argument(args, &off, &out_samples, sizeof(out_samples));
        leanclr_get_argument(args, &off, &out_freq, sizeof(out_freq));
        leanclr_get_argument(args, &off, &out_ch, sizeof(out_ch));
        if (handle) {
            ok = g_quirk_opus_ops.info(handle, out_samples, out_freq, out_ch);
        }
    }
    if (ret) leanclr_set_return_value(ret, &ok, sizeof(ok));
}

void quirk_opdec_read(LeanclrMethodPointer, const LeanclrMethodInfo*,
                      const LeanclrStackObject* args, LeanclrStackObject* ret,
                      LeanclrException**) {
    int32_t read_frames = 0;
    if (g_quirk_opus_ops.read && args) {
        size_t off = 0;
        void* handle = nullptr;
        void* pcm_ptr = nullptr;
        int32_t max_samples = 0;
        leanclr_get_argument(args, &off, &handle, sizeof(handle));
        leanclr_get_argument(args, &off, &pcm_ptr, sizeof(pcm_ptr));
        leanclr_get_argument(args, &off, &max_samples, sizeof(max_samples));
        if (handle && pcm_ptr && max_samples > 0) {
            read_frames =
                g_quirk_opus_ops.read(handle, static_cast<float*>(pcm_ptr), max_samples);
        }
    }
    if (ret) leanclr_set_return_value(ret, &read_frames, sizeof(read_frames));
}

void quirk_opdec_seek(LeanclrMethodPointer, const LeanclrMethodInfo*,
                      const LeanclrStackObject* args, LeanclrStackObject* ret,
                      LeanclrException**) {
    int32_t ok = 0;
    if (g_quirk_opus_ops.seek && args) {
        size_t off = 0;
        void* handle = nullptr;
        int32_t pos = 0;
        leanclr_get_argument(args, &off, &handle, sizeof(handle));
        leanclr_get_argument(args, &off, &pos, sizeof(pos));
        if (handle) {
            ok = g_quirk_opus_ops.seek(handle, pos);
        }
    }
    if (ret) leanclr_set_return_value(ret, &ok, sizeof(ok));
}

void quirk_opdec_free(LeanclrMethodPointer, const LeanclrMethodInfo*,
                      const LeanclrStackObject* args, LeanclrStackObject*, LeanclrException**) {
    if (g_quirk_opus_ops.free_handle && args) {
        size_t off = 0;
        void* handle = nullptr;
        leanclr_get_argument(args, &off, &handle, sizeof(handle));
        if (handle) {
            g_quirk_opus_ops.free_handle(handle);
        }
    }
}

} // namespace

extern "C" void proscenia_leanclr_set_game_quirks_media(
    proscenia_image_decode_fn image_decoder, const proscenia_opus_decoder_ops_t* ops) {
    g_quirk_image_decoder = image_decoder;
    if (ops) {
        g_quirk_opus_ops = *ops;
    } else {
        std::memset(&g_quirk_opus_ops, 0, sizeof(g_quirk_opus_ops));
    }
}

extern "C" void proscenia_leanclr_register_game_quirks(proscenia_image_decode_fn image_decoder,
                                                       const proscenia_opus_decoder_ops_t* ops) {
    proscenia_leanclr_set_game_quirks_media(image_decoder, ops);

    // Aokana-specific window aspect & helper DLL aliases.
    leanclr_register_pinvoke_func("PlatformApi::InitAspect(System.IntPtr)", nullptr,
                                  quirk_noop_void);
    leanclr_register_pinvoke_func("PlatformApi::InitAspect", nullptr, quirk_noop_void);
    leanclr_register_pinvoke_func("PlatformApi::MovePointerPos", nullptr, quirk_noop_void);
    leanclr_register_pinvoke_func("aokanaproc::InitAspect", nullptr, quirk_noop_void);
    leanclr_register_pinvoke_func("aokanaproc::decodewebp", nullptr, quirk_webp_decode);
    leanclr_register_pinvoke_func("aokanaproc.dll::decodewebp", nullptr, quirk_webp_decode);
    leanclr_register_pinvoke_func("aokanaproc::opdec_load", nullptr, quirk_opdec_load);
    leanclr_register_pinvoke_func("aokanaproc.dll::opdec_load", nullptr, quirk_opdec_load);
    leanclr_register_pinvoke_func("aokanaproc::opdec_info", nullptr, quirk_opdec_info);
    leanclr_register_pinvoke_func("aokanaproc.dll::opdec_info", nullptr, quirk_opdec_info);
    leanclr_register_pinvoke_func("aokanaproc::opdec_read", nullptr, quirk_opdec_read);
    leanclr_register_pinvoke_func("aokanaproc.dll::opdec_read", nullptr, quirk_opdec_read);
    leanclr_register_pinvoke_func("aokanaproc::opdec_seek", nullptr, quirk_opdec_seek);
    leanclr_register_pinvoke_func("aokanaproc.dll::opdec_seek", nullptr, quirk_opdec_seek);
    leanclr_register_pinvoke_func("aokanaproc::opdec_free", nullptr, quirk_opdec_free);
    leanclr_register_pinvoke_func("aokanaproc.dll::opdec_free", nullptr, quirk_opdec_free);
}

#else

extern "C" void proscenia_leanclr_set_game_quirks_media(proscenia_image_decode_fn,
                                                       const proscenia_opus_decoder_ops_t*) {}
extern "C" void proscenia_leanclr_register_game_quirks(proscenia_image_decode_fn,
                                                       const proscenia_opus_decoder_ops_t*) {}

#endif
