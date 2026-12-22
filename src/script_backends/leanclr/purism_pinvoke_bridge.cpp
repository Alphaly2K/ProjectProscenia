#include "purism_pinvoke_bridge.h"

#ifndef PSM_COMPAT_VERSION
#define PSM_COMPAT_VERSION 0x05010000L
#endif
#include "PurismCore.h"
#include "public/leanclr.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace {

template <csmVersion (*Fn)(void)>
void inv_void_to_u32(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject*,
                     LeanclrStackObject* ret, LeanclrException**) {
    if (ret) {
        const uint32_t v = Fn();
        leanclr_set_return_value(ret, &v, sizeof(v));
    }
}

template <csmMocVersion (*Fn)(const void*, unsigned int)>
void inv_ptr_u32_to_u32(LeanclrMethodPointer, const LeanclrMethodInfo*,
                        const LeanclrStackObject* args, LeanclrStackObject* ret,
                        LeanclrException**) {
    const void* p = nullptr;
    uint32_t n = 0;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &p, sizeof(p));
        leanclr_get_argument(args, &off, &n, sizeof(n));
    }
    if (ret) {
        const uint32_t v = Fn(p, n);
        leanclr_set_return_value(ret, &v, sizeof(v));
    }
}

void inv_has_moc_consistency(LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject* args, LeanclrStackObject* ret,
                             LeanclrException**) {
    void* p = nullptr;
    uint32_t n = 0;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &p, sizeof(p));
        leanclr_get_argument(args, &off, &n, sizeof(n));
    }
    if (ret) {
        const int32_t v = csmHasMocConsistency(p, n);
        leanclr_set_return_value(ret, &v, sizeof(v));
    }
}

void inv_get_log_fn(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject*,
                    LeanclrStackObject* ret, LeanclrException**) {
    if (ret) {
        void* fn = reinterpret_cast<void*>(csmGetLogFunction());
        leanclr_set_return_value(ret, &fn, sizeof(fn));
    }
}

void inv_set_log_fn(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject* args,
                    LeanclrStackObject*, LeanclrException**) {
    void* fn = nullptr;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &fn, sizeof(fn));
    }
    csmSetLogFunction(reinterpret_cast<csmLogFunction>(fn));
}

void inv_revive_moc(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject* args,
                    LeanclrStackObject* ret, LeanclrException**) {
    void* addr = nullptr;
    uint32_t sz = 0;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &addr, sizeof(addr));
        leanclr_get_argument(args, &off, &sz, sizeof(sz));
    }
    if (ret) {
        void* moc = csmReviveMocInPlace(addr, sz);
        leanclr_set_return_value(ret, &moc, sizeof(moc));
    }
}

void inv_sizeof_model(LeanclrMethodPointer, const LeanclrMethodInfo*,
                      const LeanclrStackObject* args, LeanclrStackObject* ret,
                      LeanclrException**) {
    const void* moc = nullptr;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &moc, sizeof(moc));
    }
    if (ret) {
        const uint32_t sz = csmGetSizeofModel(static_cast<const csmMoc*>(moc));
        leanclr_set_return_value(ret, &sz, sizeof(sz));
    }
}

void inv_init_model(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject* args,
                    LeanclrStackObject* ret, LeanclrException**) {
    const void* moc = nullptr;
    void* addr = nullptr;
    uint32_t sz = 0;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &moc, sizeof(moc));
        leanclr_get_argument(args, &off, &addr, sizeof(addr));
        leanclr_get_argument(args, &off, &sz, sizeof(sz));
    }
    if (ret) {
        void* model = csmInitializeModelInPlace(static_cast<const csmMoc*>(moc), addr, sz);
        leanclr_set_return_value(ret, &model, sizeof(model));
    }
}

template <void (*Fn)(csmModel*)>
void inv_model_void(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject* args,
                    LeanclrStackObject*, LeanclrException**) {
    void* model = nullptr;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &model, sizeof(model));
    }
    Fn(static_cast<csmModel*>(model));
}

void inv_read_canvas_info(LeanclrMethodPointer, const LeanclrMethodInfo*,
                          const LeanclrStackObject* args, LeanclrStackObject*,
                          LeanclrException**) {
    const void* model = nullptr;
    void* size_in_pixels = nullptr;
    void* origin_in_pixels = nullptr;
    void* pixels_per_unit = nullptr;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &model, sizeof(model));
        leanclr_get_argument(args, &off, &size_in_pixels, sizeof(size_in_pixels));
        leanclr_get_argument(args, &off, &origin_in_pixels, sizeof(origin_in_pixels));
        leanclr_get_argument(args, &off, &pixels_per_unit, sizeof(pixels_per_unit));
    }
    csmReadCanvasInfo(static_cast<const csmModel*>(model),
                      static_cast<csmVector2*>(size_in_pixels),
                      static_cast<csmVector2*>(origin_in_pixels),
                      static_cast<float*>(pixels_per_unit));
}

template <int (*Fn)(const csmModel*)>
void inv_cmodel_to_i32(LeanclrMethodPointer, const LeanclrMethodInfo*,
                       const LeanclrStackObject* args, LeanclrStackObject* ret,
                       LeanclrException**) {
    const void* model = nullptr;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &model, sizeof(model));
    }
    if (ret) {
        const int32_t v = Fn(static_cast<const csmModel*>(model));
        leanclr_set_return_value(ret, &v, sizeof(v));
    }
}

template <typename RetPtr, RetPtr (*Fn)(const csmModel*)>
void inv_cmodel_to_ptr(LeanclrMethodPointer, const LeanclrMethodInfo*,
                       const LeanclrStackObject* args, LeanclrStackObject* ret,
                       LeanclrException**) {
    const void* model = nullptr;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &model, sizeof(model));
    }
    if (ret) {
        void* p = const_cast<void*>(static_cast<const void*>(Fn(static_cast<const csmModel*>(model))));
        leanclr_set_return_value(ret, &p, sizeof(p));
    }
}

template <typename RetPtr, RetPtr (*Fn)(csmModel*)>
void inv_model_to_ptr(LeanclrMethodPointer, const LeanclrMethodInfo*,
                      const LeanclrStackObject* args, LeanclrStackObject* ret,
                      LeanclrException**) {
    void* model = nullptr;
    if (args) {
        size_t off = 0;
        leanclr_get_argument(args, &off, &model, sizeof(model));
    }
    if (ret) {
        void* p = static_cast<void*>(Fn(static_cast<csmModel*>(model)));
        leanclr_set_return_value(ret, &p, sizeof(p));
    }
}

struct PInvokeEntry {
    const char* name;
    LeanclrMethodInvoker invoker;
};

void register_entry(const char* sym, LeanclrMethodInvoker invoker) {
    // Live2D.Cubism.dll declares P/Invokes on Live2D.Cubism.Core.Unmanaged.CubismCoreDll
    // with managed names stripped of the "csm" prefix (e.g. GetVersion -> EntryPoint csmGetVersion).
    // LeanCLR matches P/Invoke invokers by managed method full name.
    const std::string sig = std::string("Live2D.Cubism.Core.Unmanaged.CubismCoreDll::") + sym;
    leanclr_register_pinvoke_func(sig.c_str(), nullptr, invoker);
}

} // namespace

extern "C" void proscenia_leanclr_register_purism_pinvokes(void) {
    const PInvokeEntry kEntries[] = {
        {"GetVersion", inv_void_to_u32<csmGetVersion>},
        {"GetLatestMocVersion", inv_void_to_u32<csmGetLatestMocVersion>},
        {"GetMocVersion", inv_ptr_u32_to_u32<csmGetMocVersion>},
        {"HasMocConsistency", inv_has_moc_consistency},
        {"GetLogFunction", inv_get_log_fn},
        {"SetLogFunction", inv_set_log_fn},
        {"ReviveMocInPlace", inv_revive_moc},
        {"GetSizeofModel", inv_sizeof_model},
        {"InitializeModelInPlace", inv_init_model},
        {"UpdateModel", inv_model_void<csmUpdateModel>},
        {"ReadCanvasInfo", inv_read_canvas_info},

        {"GetParameterCount", inv_cmodel_to_i32<csmGetParameterCount>},
        {"GetParameterIds", inv_cmodel_to_ptr<const char**, csmGetParameterIds>},
        {"GetParameterMinimumValues",
         inv_cmodel_to_ptr<const float*, csmGetParameterMinimumValues>},
        {"GetParameterTypes",
         inv_cmodel_to_ptr<const csmParameterType*, csmGetParameterTypes>},
        {"GetParameterMaximumValues",
         inv_cmodel_to_ptr<const float*, csmGetParameterMaximumValues>},
        {"GetParameterDefaultValues",
         inv_cmodel_to_ptr<const float*, csmGetParameterDefaultValues>},
        {"GetParameterValues", inv_model_to_ptr<float*, csmGetParameterValues>},
        {"GetParameterKeyCounts", inv_cmodel_to_ptr<const int*, csmGetParameterKeyCounts>},
        {"GetParameterKeyValues", inv_cmodel_to_ptr<const float**, csmGetParameterKeyValues>},

        {"GetPartCount", inv_cmodel_to_i32<csmGetPartCount>},
        {"GetPartIds", inv_cmodel_to_ptr<const char**, csmGetPartIds>},
        {"GetPartOpacities", inv_model_to_ptr<float*, csmGetPartOpacities>},
        {"GetPartParentPartIndices",
         inv_cmodel_to_ptr<const int*, csmGetPartParentPartIndices>},

        {"GetDrawableCount", inv_cmodel_to_i32<csmGetDrawableCount>},
        {"GetDrawableIds", inv_cmodel_to_ptr<const char**, csmGetDrawableIds>},
        {"GetDrawableConstantFlags",
         inv_cmodel_to_ptr<const csmFlags*, csmGetDrawableConstantFlags>},
        {"GetDrawableDynamicFlags",
         inv_cmodel_to_ptr<const csmFlags*, csmGetDrawableDynamicFlags>},
        {"GetDrawableTextureIndices",
         inv_cmodel_to_ptr<const int*, csmGetDrawableTextureIndices>},
        {"GetDrawableDrawOrders", inv_cmodel_to_ptr<const int*, csmGetDrawableDrawOrders>},
        {"GetDrawableRenderOrders",
         inv_cmodel_to_ptr<const int*, csmGetDrawableRenderOrders>},
        {"GetDrawableOpacities", inv_cmodel_to_ptr<const float*, csmGetDrawableOpacities>},
        {"GetDrawableMaskCounts", inv_cmodel_to_ptr<const int*, csmGetDrawableMaskCounts>},
        {"GetDrawableMasks", inv_cmodel_to_ptr<const int**, csmGetDrawableMasks>},
        {"GetDrawableVertexCounts", inv_cmodel_to_ptr<const int*, csmGetDrawableVertexCounts>},
        {"GetDrawableVertexPositions",
         inv_cmodel_to_ptr<const csmVector2**, csmGetDrawableVertexPositions>},
        {"GetDrawableVertexUvs",
         inv_cmodel_to_ptr<const csmVector2**, csmGetDrawableVertexUvs>},
        {"GetDrawableIndexCounts", inv_cmodel_to_ptr<const int*, csmGetDrawableIndexCounts>},
        {"GetDrawableIndices",
         inv_cmodel_to_ptr<const unsigned short**, csmGetDrawableIndices>},
        {"ResetDrawableDynamicFlags", inv_model_void<csmResetDrawableDynamicFlags>},
        {"GetDrawableMultiplyColors",
         inv_cmodel_to_ptr<const csmVector4*, csmGetDrawableMultiplyColors>},
        {"GetDrawableScreenColors",
         inv_cmodel_to_ptr<const csmVector4*, csmGetDrawableScreenColors>},
        {"GetDrawableParentPartIndices",
         inv_cmodel_to_ptr<const int*, csmGetDrawableParentPartIndices>},
    };
    for (const auto& entry : kEntries) {
        register_entry(entry.name, entry.invoker);
    }
}
