#pragma once

#include "../common/wire_dllhost_c_abi.h"
#include "proscenia/script_abi/proscenia_script_host.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace proscenia::il2cpp_wire {

// Win64 Microsoft x64 ABI parameter classification for IL2CPP internal calls.
enum class Win64ParamKind : uint8_t {
    Object,          // Guest Il2CppObject* in GP/stack slot
    Ptr,             // Opaque IntPtr/UIntPtr/raw pointer in GP/stack slot
    ByRef,           // Pointer to caller-owned value/struct in guest memory (copy-in/copy-out)
    ByRefSpan,       // Pointer to Unity ManagedSpanWrapper { void* begin; int32_t length; }
    ByRefBlitArray,  // Pointer to Unity BlittableArrayWrapper { void* data; int32_t size; int32_t flags; }
    Bool,            // 1-byte boolean in GP/stack slot
    I32,             // Signed 8/16/32-bit integer in GP/stack slot
    U32,             // Unsigned 8/16/32-bit integer / char in GP/stack slot
    I64,             // Signed 64-bit integer in GP/stack slot
    U64,             // Unsigned 64-bit integer in GP/stack slot
    F32,             // float in XMM0..3 (low 32 bits) or stack slot
    F64,             // double in XMM0..3 (64 bits) or stack slot
    String,          // Guest Il2CppString* in GP/stack slot -> UTF-8 view
    Vec2,            // 8-byte struct passed by value in GP/stack slot (x in lo32, y in hi32)
    Vec3,            // 12-byte struct passed by hidden pointer in GP/stack slot
    Vec4,            // 16-byte struct passed by hidden pointer in GP/stack slot
    Quat,            // 16-byte struct passed by hidden pointer in GP/stack slot
    StructByVal,     // Other 1/2/4/8-byte POD struct passed by value in GP/stack slot
    StructIndirect,  // Other struct (size != 1,2,4,8) passed by hidden pointer in GP/stack slot
};

enum class Win64RetKind : uint8_t {
    Gp,    // void, bool, int, ptr, object, string -> RAX
    F32,   // float -> XMM0 (low 32 bits)
    F64,   // double -> XMM0 (64 bits)
    Vec2,  // 8-byte struct -> RAX (x in lo32, y in hi32)
    Vec3,  // 12-byte struct -> hidden sret ptr in RCX (slot 0), also returned in RAX
    Vec4,  // 16-byte struct -> hidden sret ptr in RCX (slot 0), also returned in RAX
};

struct Win64ParamPlan {
    Win64ParamKind kind = Win64ParamKind::Object;
    uint16_t byte_size = 0u;
};

inline bool win64_is_register_sized_struct(uint32_t sz) noexcept {
    return sz == 1u || sz == 2u || sz == 4u || sz == 8u;
}

inline bool win64_ret_uses_sret(Win64RetKind rk) noexcept {
    return rk == Win64RetKind::Vec3 || rk == Win64RetKind::Vec4;
}

inline bool win64_param_uses_xmm(Win64ParamKind pk) noexcept {
    return pk == Win64ParamKind::F32 || pk == Win64ParamKind::F64;
}

// Returns the element byte stride (and whether the buffer may be mutated in place by the engine)
// for UnityEngine.Bindings.ManagedSpanWrapper icall parameters.
inline size_t win64_span_elem_size(std::string_view signature, size_t param_idx,
                                   bool* out_in_place = nullptr) noexcept {
    if (out_in_place) *out_in_place = false;
    if (signature.find("FontEngine::TryAddGlyphsToTexture_Internal") != std::string_view::npos) {
        if (param_idx == 0u) return 4u; // uint32_t[] glyphIndexes
        if (param_idx == 9u) {
            if (out_in_place) *out_in_place = true;
            return 48u; // GlyphMarshallingStruct[]
        }
    }
    if (signature.find("ImageConversion::LoadImage") != std::string_view::npos &&
        param_idx == 1u) {
        return 1u; // byte[] image payload span
    }
    if (signature.find("Mesh::SetVertexBufferParamsFromArray") != std::string_view::npos &&
        param_idx == 2u) {
        return 16u; // VertexAttributeDescriptor[]
    }
    if (signature.find("AnimationCurve::SetKeysWithSpan") != std::string_view::npos &&
        param_idx == 1u) {
        return 32u; // Keyframe[]
    }
    return 2u; // Default: UTF-16 char16_t string span
}

// Returns the element byte stride (and whether the buffer may be mutated in place by the engine)
// for UnityEngine.Bindings.BlittableArrayWrapper icall parameters.
inline size_t win64_blit_array_elem_size(std::string_view signature,
                                         bool* out_in_place = nullptr) noexcept {
    if (out_in_place) *out_in_place = false;
    if (signature.find("Screen::get_resolutions") != std::string_view::npos) {
        return 16u; // UnityEngine.Resolution
    }
    if (signature.find("AnimationCurve::GetKeys") != std::string_view::npos) {
        return 32u; // UnityEngine.Keyframe
    }
    if (signature.find("AudioSource::GetOutputDataHelper") != std::string_view::npos ||
        signature.find("AudioSource::GetSpectrumDataHelper") != std::string_view::npos) {
        if (out_in_place) *out_in_place = true;
        return 4u; // float[]
    }
    return 1u; // Default: byte[]
}

template <typename Fn>
inline bool win64_callable_present(const Fn& fn) noexcept {
    if constexpr (std::is_same_v<std::decay_t<Fn>, std::nullptr_t>) {
        return false;
    } else if constexpr (std::is_pointer_v<std::decay_t<Fn>>) {
        return fn != nullptr;
    } else if constexpr (std::is_convertible_v<Fn, bool>) {
        return static_cast<bool>(fn);
    } else {
        return true;
    }
}

// Reads positional Win64 argument slot `slot_idx` (0-based, where slot 0 is RCX/XMM0,
// slots 0..3 are in registers, and slot >= 4 is at [rsp + 0x28 + (slot - 4) * 8]).
template <typename ReadFn>
inline bool win64_read_slot(const wire_dllhost_call_frame_t& frame, size_t slot_idx, bool is_fp,
                            const ReadFn& read_guest, uint64_t& out_bits) {
    if (slot_idx < 4u) {
        if (is_fp) {
            const uint64_t xmms[4] = {frame.xmm0, frame.xmm1, frame.xmm2, frame.xmm3};
            out_bits = xmms[slot_idx];
        } else {
            const uint64_t gps[4] = {frame.rcx, frame.rdx, frame.r8, frame.r9};
            out_bits = gps[slot_idx];
        }
        return true;
    }
    if constexpr (std::is_same_v<std::decay_t<ReadFn>, std::nullptr_t>) {
        out_bits = 0u;
        return false;
    } else {
        if (!win64_callable_present(read_guest) || frame.rsp == 0u) {
            out_bits = 0u;
            return false;
        }
        const uint64_t stack_addr =
            frame.rsp + 0x28ULL + static_cast<uint64_t>(slot_idx - 4u) * 8ULL;
        uint64_t v = 0u;
        if (!read_guest(stack_addr, &v, sizeof(v))) {
            out_bits = 0u;
            return false;
        }
        out_bits = v;
        return true;
    }
}

inline float bits_to_f32(uint64_t bits) noexcept {
    const uint32_t lo = static_cast<uint32_t>(bits & 0xFFFFFFFFu);
    float f = 0.0f;
    std::memcpy(&f, &lo, sizeof(f));
    return f;
}

inline double bits_to_f64(uint64_t bits) noexcept {
    double d = 0.0;
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

inline uint64_t f32_to_bits(float f) noexcept {
    uint32_t u = 0u;
    std::memcpy(&u, &f, sizeof(u));
    return static_cast<uint64_t>(u);
}

inline uint64_t f64_to_bits(double d) noexcept {
    uint64_t u = 0u;
    std::memcpy(&u, &d, sizeof(u));
    return u;
}

inline proscenia_abi_vec2_t bits_to_vec2(uint64_t bits) noexcept {
    const uint32_t lo = static_cast<uint32_t>(bits & 0xFFFFFFFFu);
    const uint32_t hi = static_cast<uint32_t>((bits >> 32u) & 0xFFFFFFFFu);
    proscenia_abi_vec2_t v{};
    std::memcpy(&v.x, &lo, sizeof(v.x));
    std::memcpy(&v.y, &hi, sizeof(v.y));
    return v;
}

inline uint64_t vec2_to_bits(proscenia_abi_vec2_t v) noexcept {
    uint32_t lo = 0u, hi = 0u;
    std::memcpy(&lo, &v.x, sizeof(lo));
    std::memcpy(&hi, &v.y, sizeof(hi));
    return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32u);
}

inline void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

inline std::string utf16_to_utf8(const uint16_t* chars, int32_t len) {
    if (!chars || len <= 0) return {};
    std::string out;
    out.reserve(static_cast<size_t>(len));
    for (int32_t i = 0; i < len; ++i) {
        const uint32_t u = chars[i];
        if (u >= 0xD800u && u <= 0xDBFFu && i + 1 < len) {
            const uint32_t lo = chars[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                const uint32_t cp = 0x10000u + (((u - 0xD800u) << 10u) | (lo - 0xDC00u));
                append_utf8_cp(out, cp);
                ++i;
                continue;
            }
        }
        append_utf8_cp(out, u);
    }
    return out;
}

inline std::u16string utf8_to_utf16(std::string_view utf8) {
    std::u16string out;
    out.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        const uint8_t b0 = static_cast<uint8_t>(utf8[i]);
        uint32_t cp = 0;
        size_t step = 1u;
        if ((b0 & 0x80u) == 0u) {
            cp = b0;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < utf8.size()) {
            cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6u) |
                 static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu);
            step = 2u;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < utf8.size()) {
            cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12u) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu) << 6u) |
                 static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 2u]) & 0x3Fu);
            step = 3u;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < utf8.size()) {
            cp = (static_cast<uint32_t>(b0 & 0x07u) << 18u) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu) << 12u) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 2u]) & 0x3Fu) << 6u) |
                 static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 3u]) & 0x3Fu);
            step = 4u;
        }
        i += step;
        if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            const uint32_t v = cp - 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u | (v >> 10u)));
            out.push_back(static_cast<char16_t>(0xDC00u | (v & 0x3FFu)));
        }
    }
    return out;
}

// Converts a host path inside `guest_root` (the directory containing GameAssembly.dll)
// into a Windows `C:\...` path understood by wire's confined GuestFs.
// Returns empty string if `host_path` is outside `guest_root`.
inline std::string to_wire_guest_windows_path(const std::filesystem::path& guest_root,
                                              const std::filesystem::path& host_path) {
    std::error_code ec;
    const auto canon_root = std::filesystem::weakly_canonical(guest_root, ec);
    if (ec) return {};
    const auto canon_path = std::filesystem::weakly_canonical(host_path, ec);
    if (ec) return {};
    const auto rel = std::filesystem::relative(canon_path, canon_root, ec);
    if (ec) return {};
    const std::string rel_str = rel.generic_string();
    if (rel_str.empty() || rel_str == ".") {
        return "C:\\";
    }
    if (rel_str == ".." || rel_str.rfind("../", 0u) == 0u) {
        return {};
    }
    std::string out = "C:\\";
    out.reserve(3u + rel_str.size());
    for (char c : rel_str) {
        out.push_back(c == '/' ? '\\' : c);
    }
    return out;
}

// Converts a guest Windows `C:/...` or `C:\...` path (or `file:///C:/...` URL) back into a
// host filesystem path rooted at `guest_root`. Returns empty string if input is not a C: path.
inline std::string from_wire_guest_windows_path(const std::filesystem::path& guest_root,
                                                std::string_view guest_path) {
    bool is_file_url = false;
    if (guest_path.rfind("file:///", 0u) == 0u) {
        is_file_url = true;
        guest_path.remove_prefix(8u);
    }
    if (guest_path.size() < 3u) return {};
    const char drv = guest_path[0];
    if ((drv != 'C' && drv != 'c') || guest_path[1] != ':' ||
        (guest_path[2] != '/' && guest_path[2] != '\\')) {
        return {};
    }
    std::string rel(guest_path.substr(3u));
    for (char& c : rel) {
        if (c == '\\') c = '/';
    }
    std::filesystem::path joined = guest_root / std::filesystem::path(rel);
    std::string out = joined.lexically_normal().string();
    if (is_file_url) {
        return std::string("file://") + out;
    }
    return out;
}

// Encodes a return proscenia_value_t into Win64 call frame registers / hidden sret buffer.
template <typename AllocStrFn, typename PtrFn, typename WriteFn>
inline bool win64_encode_return(Win64RetKind ret_kind, uint64_t sret_guest_addr,
                                const proscenia_value_t& r,
                                const AllocStrFn& alloc_guest_il2cpp_string,
                                const PtrFn& host_to_guest_ptr, const WriteFn& write_guest,
                                wire_dllhost_call_frame_t& frame) {
    frame.ret_rax = 0u;
    frame.ret_xmm0 = 0u;
    frame.ret_flags = 0u;

    switch (ret_kind) {
        case Win64RetKind::F32: {
            float fv = 0.0f;
            if (r.kind == PROSCENIA_VAL_F32) fv = r.as.f32;
            else if (r.kind == PROSCENIA_VAL_F64) fv = static_cast<float>(r.as.f64);
            else if (r.kind == PROSCENIA_VAL_I32) fv = static_cast<float>(r.as.i32);
            frame.ret_xmm0 = f32_to_bits(fv);
            frame.ret_flags = WIRE_DLLHOST_RET_FLAG_XMM0;
            return true;
        }
        case Win64RetKind::F64: {
            double dv = 0.0;
            if (r.kind == PROSCENIA_VAL_F64) dv = r.as.f64;
            else if (r.kind == PROSCENIA_VAL_F32) dv = static_cast<double>(r.as.f32);
            frame.ret_xmm0 = f64_to_bits(dv);
            frame.ret_flags = WIRE_DLLHOST_RET_FLAG_XMM0;
            return true;
        }
        case Win64RetKind::Vec2: {
            proscenia_abi_vec2_t v{};
            if (r.kind == PROSCENIA_VAL_VEC2) v = r.as.v2;
            frame.ret_rax = vec2_to_bits(v);
            return true;
        }
        case Win64RetKind::Vec3: {
            proscenia_abi_vec3_t v{};
            if (r.kind == PROSCENIA_VAL_VEC3) v = r.as.v3;
            frame.ret_rax = sret_guest_addr;
            if constexpr (!std::is_same_v<std::decay_t<WriteFn>, std::nullptr_t>) {
                if (sret_guest_addr != 0u && win64_callable_present(write_guest)) {
                    return write_guest(sret_guest_addr, &v, sizeof(v));
                }
            }
            return true;
        }
        case Win64RetKind::Vec4: {
            proscenia_abi_vec4_t v{};
            if (r.kind == PROSCENIA_VAL_VEC4 || r.kind == PROSCENIA_VAL_QUAT) v = r.as.v4;
            frame.ret_rax = sret_guest_addr;
            if constexpr (!std::is_same_v<std::decay_t<WriteFn>, std::nullptr_t>) {
                if (sret_guest_addr != 0u && win64_callable_present(write_guest)) {
                    return write_guest(sret_guest_addr, &v, sizeof(v));
                }
            }
            return true;
        }
        case Win64RetKind::Gp:
        default: {
            switch (r.kind) {
                case PROSCENIA_VAL_VOID: frame.ret_rax = 0u; break;
                case PROSCENIA_VAL_BOOL: frame.ret_rax = r.as.b ? 1u : 0u; break;
                case PROSCENIA_VAL_I32:
                    frame.ret_rax = static_cast<uint64_t>(static_cast<uint32_t>(r.as.i32));
                    break;
                case PROSCENIA_VAL_U32: frame.ret_rax = static_cast<uint64_t>(r.as.u32); break;
                case PROSCENIA_VAL_I64: frame.ret_rax = static_cast<uint64_t>(r.as.i64); break;
                case PROSCENIA_VAL_U64: frame.ret_rax = r.as.u64; break;
                case PROSCENIA_VAL_OBJECT: frame.ret_rax = r.as.obj; break;
                case PROSCENIA_VAL_PTR:
                    if constexpr (!std::is_same_v<std::decay_t<PtrFn>, std::nullptr_t>) {
                        frame.ret_rax =
                            win64_callable_present(host_to_guest_ptr)
                                ? host_to_guest_ptr(r.as.ptr)
                                : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r.as.ptr));
                    } else {
                        frame.ret_rax =
                            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r.as.ptr));
                    }
                    break;
                case PROSCENIA_VAL_UTF8_VIEW:
                    if constexpr (!std::is_same_v<std::decay_t<AllocStrFn>, std::nullptr_t>) {
                        if (r.as.utf8.data && win64_callable_present(alloc_guest_il2cpp_string)) {
                            frame.ret_rax = alloc_guest_il2cpp_string(
                                std::string_view(r.as.utf8.data, r.as.utf8.length));
                        } else {
                            frame.ret_rax = 0u;
                        }
                    } else {
                        frame.ret_rax = 0u;
                    }
                    break;
                default:
                    frame.ret_rax = 0u;
                    break;
            }
            return true;
        }
    }
}

} // namespace proscenia::il2cpp_wire
