#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge_internal.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/shader_probe.hpp"
#include "proscenia/core/log.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>

namespace proscenia {

using namespace bridge_detail;

NativeAssetObject* UnityObjectBridge::attach_native(proscenia_script_host_t* host,
                                                    proscenia_vm_object_t vm_obj, int32_t class_id,
                                                    std::string name) {
    auto nat = std::make_unique<NativeAssetObject>();
    nat->instance_id = next_instance_id_++;
    nat->class_id = class_id;
    nat->name_utf8 = std::move(name);
    nat->name_utf16 = utf8_to_utf16_basic(nat->name_utf8);
    if (host && host->vtable && host->vtable->set_field_ptr && vm_obj != PROSCENIA_VM_HANDLE_NULL) {
        (void)host->vtable->set_field_ptr(host, vm_obj, "m_CachedPtr", nat.get());
    }
    if (host && host->vtable && host->vtable->retain_handle && vm_obj != PROSCENIA_VM_HANDLE_NULL) {
        (void)host->vtable->retain_handle(host, vm_obj, 0, &nat->gc_handle);
    }
    NativeAssetObject* raw_ptr = nat.get();
    by_ptr_.emplace(raw_ptr, raw_ptr);
    objects_.push_back(std::move(nat));
    return raw_ptr;
}

proscenia_vm_assembly_t UnityObjectBridge::resolve_assembly(proscenia_script_host_t* host,
                                                         const std::string& name) {
    if (!host || !host->vtable || !host->vtable->load_assembly_bytes || name.empty()) {
        return PROSCENIA_VM_HANDLE_NULL;
    }
    if (auto it = assemblies_.find(name); it != assemblies_.end()) {
        return it->second;
    }
    proscenia_vm_assembly_t asm_h = PROSCENIA_VM_HANDLE_NULL;
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    if (host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &asm_h, &err) !=
        PROSCENIA_SCRIPT_OK) {
        asm_h = PROSCENIA_VM_HANDLE_NULL;
    }
    assemblies_.emplace(name, asm_h);
    return asm_h;
}

proscenia_vm_class_t UnityObjectBridge::resolve_class(proscenia_script_host_t* host,
                                                   const std::string& asm_name,
                                                   const std::string& ns,
                                                   const std::string& cls_name) {
    if (!host || !host->vtable || !host->vtable->find_class || cls_name.empty()) {
        return PROSCENIA_VM_HANDLE_NULL;
    }
    const std::string key = asm_name + "::" + ns + "." + cls_name;
    if (auto it = classes_.find(key); it != classes_.end()) {
        return it->second;
    }
    const auto asm_h = resolve_assembly(host, asm_name);
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (asm_h != PROSCENIA_VM_HANDLE_NULL) {
        if (host->vtable->find_class(host, asm_h, ns.c_str(), cls_name.c_str(), &cls) !=
            PROSCENIA_SCRIPT_OK) {
            cls = PROSCENIA_VM_HANDLE_NULL;
        }
    }
    classes_.emplace(key, cls);
    return cls;
}

static bool read_scalar_raw(BinaryReader& r, proscenia_field_kind_t kind, uint32_t scalar_size,
                     uint64_t& out_raw, bool align_after) {
    out_raw = 0;
    const uint32_t sz = (scalar_size == 1 || scalar_size == 2 || scalar_size == 4 ||
                         scalar_size == 8)
                            ? scalar_size
                            : 4u;
    if (kind == PROSCENIA_FIELD_BOOL || sz == 1u) {
        auto b = r.read_u8();
        if (!b) return false;
        out_raw = (kind == PROSCENIA_FIELD_BOOL) ? (b.value() ? 1u : 0u) : b.value();
    } else if (sz == 2u) {
        auto bytes = r.read_bytes(2u);
        if (!bytes) return false;
        const auto s = bytes.value();
        out_raw = (r.byte_order() == ByteOrder::Little)
                      ? static_cast<uint16_t>(s[0] | (s[1] << 8u))
                      : static_cast<uint16_t>((s[0] << 8u) | s[1]);
    } else if (sz == 4u) {
        auto v = r.read_u32();
        if (!v) return false;
        out_raw = v.value();
    } else {
        auto v = r.read_u64();
        if (!v) return false;
        out_raw = v.value();
    }
    if (align_after && sz < 4u) {
        if (!r.align(4u)) return false;
    }
    return true;
}

static bool read_pptr_raw(BinaryReader& r, PPtr& out_pptr) {
    auto fid = r.read_i32();
    auto pid = r.read_i64();
    if (!fid || !pid) return false;
    out_pptr.file_id = fid.value();
    out_pptr.path_id = pid.value();
    return true;
}

void UnityObjectBridge::deserialize_managed_fields(
    proscenia_script_host_t* host, proscenia_vm_object_t target_obj, const ResolvedAssetRef& ref,
    size_t custom_data_offset, const std::string& type_label, proscenia_error_buf_t* out_err,
    NativeAssetObject* owner_nat,
    std::unordered_map<std::string, NativeAssetObject*>* clone_cache) {
    if (!host || !host->vtable || !host->vtable->get_object_class ||
        !host->vtable->get_serializable_fields || !host->vtable->set_field_data ||
        !host->vtable->set_field_list_or_array || !ref.file ||
        custom_data_offset >= ref.payload.size()) {
        return;
    }
    bool track_ui = owner_nat && (type_label == "UnityEngine.UI.Image" ||
                                  type_label == "UnityEngine.UI.RawImage");
    if (track_ui) {
        owner_nat->ui_has_graphic = true;
        owner_nat->ui_is_raw_image = (type_label == "UnityEngine.UI.RawImage");
    }
    proscenia_vm_class_t root_cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, target_obj, &root_cls) != PROSCENIA_SCRIPT_OK ||
        root_cls == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    bool track_scaler = owner_nat && (type_label == "UnityEngine.UI.CanvasScaler");
    if (owner_nat && !track_scaler && host->vtable->find_method) {
        proscenia_vm_method_t m_sm = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_rr = PROSCENIA_VM_HANDLE_NULL;
        if ((host->vtable->find_method(host, root_cls, "get_uiScaleMode", 0u, &m_sm) ==
                 PROSCENIA_SCRIPT_OK &&
             m_sm != PROSCENIA_VM_HANDLE_NULL) ||
            (host->vtable->find_method(host, root_cls, "get_referenceResolution", 0u, &m_rr) ==
                 PROSCENIA_SCRIPT_OK &&
             m_rr != PROSCENIA_VM_HANDLE_NULL)) {
            track_scaler = true;
        }
    }
    const bool track_fitter = owner_nat && (type_label == "UnityEngine.UI.ContentSizeFitter");
    const bool track_layout_elem = owner_nat && (type_label == "UnityEngine.UI.LayoutElement");
    bool track_mask = owner_nat && (type_label == "UnityEngine.UI.Mask");
    bool track_rect_mask_2d = owner_nat && (type_label == "UnityEngine.UI.RectMask2D");
    if (owner_nat && host->vtable->find_method && (!track_mask || !track_rect_mask_2d)) {
        proscenia_vm_method_t pm1 = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t pm2 = PROSCENIA_VM_HANDLE_NULL;
        if (!track_mask &&
            host->vtable->find_method(host, root_cls, "get_showMaskGraphic", 0u, &pm1) ==
                PROSCENIA_SCRIPT_OK &&
            pm1 != PROSCENIA_VM_HANDLE_NULL) {
            track_mask = true;
        }
        if (!track_rect_mask_2d &&
            host->vtable->find_method(host, root_cls, "get_padding", 0u, &pm1) ==
                PROSCENIA_SCRIPT_OK &&
            pm1 != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->find_method(host, root_cls, "get_softness", 0u, &pm2) ==
                PROSCENIA_SCRIPT_OK &&
            pm2 != PROSCENIA_VM_HANDLE_NULL) {
            track_rect_mask_2d = true;
        }
    }
    const bool track_scroll_rect = owner_nat && (type_label == "UnityEngine.UI.ScrollRect");
    if (track_scroll_rect) {
        owner_nat->is_scroll_rect = true;
    }
    const bool track_shadow = owner_nat && (type_label == "UnityEngine.UI.Shadow" ||
                                            type_label == "UnityEngine.UI.Outline");
    if (track_shadow) {
        owner_nat->ui_has_shadow = true;
        owner_nat->ui_is_outline = (type_label == "UnityEngine.UI.Outline");
    }
    const bool track_timeline_asset =
        owner_nat && (type_label == "UnityEngine.Timeline.TimelineAsset");
    const bool track_anim_playable_asset =
        owner_nat && (type_label == "UnityEngine.Timeline.AnimationPlayableAsset");
    const bool track_control_playable_asset =
        owner_nat && (type_label == "UnityEngine.Timeline.ControlPlayableAsset");
    const bool track_audio_playable_asset =
        owner_nat && (type_label == "UnityEngine.Timeline.AudioPlayableAsset");
    TimelineTrackKind tl_track_kind = TimelineTrackKind::Other;
    if (owner_nat) {
        if (type_label == "UnityEngine.Timeline.AnimationTrack") {
            tl_track_kind = TimelineTrackKind::Animation;
        } else if (type_label == "UnityEngine.Timeline.ActivationTrack") {
            tl_track_kind = TimelineTrackKind::Activation;
        } else if (type_label == "UnityEngine.Timeline.GroupTrack") {
            tl_track_kind = TimelineTrackKind::Group;
        } else if (type_label == "UnityEngine.Timeline.ControlTrack") {
            tl_track_kind = TimelineTrackKind::Control;
        } else if (type_label == "UnityEngine.Timeline.AudioTrack") {
            tl_track_kind = TimelineTrackKind::Audio;
        }
    }
    if (!property_name_lookup_attempted_) {
        property_name_lookup_attempted_ = true;
        cls_property_name_ =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "PropertyName");
        if (cls_property_name_ == PROSCENIA_VM_HANDLE_NULL) {
            cls_property_name_ = resolve_class(host, "UnityEngine", "UnityEngine", "PropertyName");
        }
    }
    NativeTimelineAsset* tl_asset_out = nullptr;
    if (track_timeline_asset) {
        tl_asset_out = &timeline_assets_[owner_nat];
        *tl_asset_out = NativeTimelineAsset{};
    }
    NativeTimelineTrack* tl_track_out = nullptr;
    if (tl_track_kind != TimelineTrackKind::Other) {
        tl_track_out = &timeline_tracks_[owner_nat];
        *tl_track_out = NativeTimelineTrack{};
        tl_track_out->kind = tl_track_kind;
    }
    NativeAnimPlayableAsset* tl_apa_out = nullptr;
    if (track_anim_playable_asset) {
        tl_apa_out = &anim_playable_assets_[owner_nat];
        *tl_apa_out = NativeAnimPlayableAsset{};
    }
    NativeControlPlayableAsset* tl_cpa_out = nullptr;
    if (track_control_playable_asset) {
        tl_cpa_out = &control_playable_assets_[owner_nat];
        *tl_cpa_out = NativeControlPlayableAsset{};
    }
    NativeAudioPlayableAsset* tl_audio_pa_out = nullptr;
    if (track_audio_playable_asset) {
        tl_audio_pa_out = &audio_playable_assets_[owner_nat];
        *tl_audio_pa_out = NativeAudioPlayableAsset{};
    }
    NativeTimelineClip* active_tl_clip = nullptr;
    if (track_layout_elem) {
        owner_nat->layout_elem.has_element = true;
    }
    if (track_mask) {
        owner_nat->ui_has_mask = true;
    }
    if (track_rect_mask_2d) {
        owner_nat->ui_has_rect_mask_2d = true;
    }
    const bool track_layout =
        owner_nat && (type_label == "UnityEngine.UI.HorizontalLayoutGroup" ||
                      type_label == "UnityEngine.UI.VerticalLayoutGroup" ||
                      type_label == "UnityEngine.UI.GridLayoutGroup");
    if (track_layout) {
        if (type_label == "UnityEngine.UI.HorizontalLayoutGroup") {
            owner_nat->layout_group.kind = LayoutGroupKind::Horizontal;
        } else if (type_label == "UnityEngine.UI.VerticalLayoutGroup") {
            owner_nat->layout_group.kind = LayoutGroupKind::Vertical;
        } else {
            owner_nat->layout_group.kind = LayoutGroupKind::Grid;
        }
    }
    bool track_text = false;
    if (owner_nat && host->vtable->find_method) {
        proscenia_vm_method_t probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (type_label == "UnityEngine.UI.Button" ||
            (host->vtable->find_method(host, root_cls, "get_onClick", 0u, &probe_m) ==
                 PROSCENIA_SCRIPT_OK &&
             probe_m != PROSCENIA_VM_HANDLE_NULL)) {
            owner_nat->is_button = true;
        }
        probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (type_label == "UnityEngine.UI.Toggle" ||
            (host->vtable->find_method(host, root_cls, "get_isOn", 0u, &probe_m) ==
                 PROSCENIA_SCRIPT_OK &&
             probe_m != PROSCENIA_VM_HANDLE_NULL)) {
            owner_nat->is_toggle = true;
        }
        probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (type_label == "TMPro.TMP_Dropdown" || type_label == "UnityEngine.UI.Dropdown") {
            owner_nat->is_dropdown = true;
        } else {
            proscenia_vm_method_t m_sh = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_hi = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_op = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "Show", 0u, &m_sh) ==
                    PROSCENIA_SCRIPT_OK &&
                m_sh != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->find_method(host, root_cls, "Hide", 0u, &m_hi) ==
                    PROSCENIA_SCRIPT_OK &&
                m_hi != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->find_method(host, root_cls, "get_options", 0u, &m_op) ==
                    PROSCENIA_SCRIPT_OK &&
                m_op != PROSCENIA_VM_HANDLE_NULL) {
                owner_nat->is_dropdown = true;
            }
        }
        probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (type_label == "UnityEngine.UI.Slider") {
            owner_nat->is_slider = true;
        } else {
            proscenia_vm_method_t m_sn = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "set_normalizedValue", 1u, &m_sn) ==
                    PROSCENIA_SCRIPT_OK &&
                m_sn != PROSCENIA_VM_HANDLE_NULL) {
                owner_nat->is_slider = true;
            }
        }
        if (!owner_nat->is_scroll_rect) {
            proscenia_vm_method_t m_os = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "OnScroll", 1u, &m_os) ==
                    PROSCENIA_SCRIPT_OK &&
                m_os != PROSCENIA_VM_HANDLE_NULL) {
                owner_nat->is_scroll_rect = true;
            }
        }
        if (!owner_nat->is_button && !owner_nat->is_toggle && !owner_nat->is_dropdown &&
            !owner_nat->is_slider) {
            uint8_t pmask = 0u;
            proscenia_vm_method_t m_probe = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "OnPointerEnter", 1u, &m_probe) ==
                    PROSCENIA_SCRIPT_OK &&
                m_probe != PROSCENIA_VM_HANDLE_NULL) {
                pmask |= 0x01u;
            }
            m_probe = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "OnPointerDown", 1u, &m_probe) ==
                    PROSCENIA_SCRIPT_OK &&
                m_probe != PROSCENIA_VM_HANDLE_NULL) {
                pmask |= 0x02u;
            }
            m_probe = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "OnPointerUp", 1u, &m_probe) ==
                    PROSCENIA_SCRIPT_OK &&
                m_probe != PROSCENIA_VM_HANDLE_NULL) {
                pmask |= 0x04u;
            }
            m_probe = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "OnPointerClick", 1u, &m_probe) ==
                    PROSCENIA_SCRIPT_OK &&
                m_probe != PROSCENIA_VM_HANDLE_NULL) {
                pmask |= 0x08u;
            }
            m_probe = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "OnPointerExit", 1u, &m_probe) ==
                    PROSCENIA_SCRIPT_OK &&
                m_probe != PROSCENIA_VM_HANDLE_NULL) {
                pmask |= 0x10u;
            }
            owner_nat->pointer_handler_mask = pmask;
            if (pmask != 0u) {
                owner_nat->is_pointer_handler = true;
            }
        }
        probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, root_cls, "get_text", 0u, &probe_m) ==
                PROSCENIA_SCRIPT_OK &&
            probe_m != PROSCENIA_VM_HANDLE_NULL) {
            track_text = true;
        }
        // Detect subclasses of UnityEngine.UI.RawImage, Image, or MaskableGraphic/Graphic
        // (e.g. custom polygon/shape UI graphics) via public UGUI property getters so their
        // raycastTarget, sprite/texture, and rendering are handled uniformly.
        if (!track_ui && !track_text) {
            auto has_m = [&](const char* name, uint32_t argc) {
                proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
                return host->vtable->find_method(host, root_cls, name, argc, &m) ==
                           PROSCENIA_SCRIPT_OK &&
                       m != PROSCENIA_VM_HANDLE_NULL;
            };
            if (has_m("get_uvRect", 0u) && has_m("set_texture", 1u)) {
                track_ui = true;
                owner_nat->ui_has_graphic = true;
                owner_nat->ui_is_raw_image = true;
            } else if (has_m("get_sprite", 0u) && has_m("get_type", 0u)) {
                track_ui = true;
                owner_nat->ui_has_graphic = true;
                owner_nat->ui_is_raw_image = false;
            } else if (has_m("get_raycastTarget", 0u) && has_m("get_canvasRenderer", 0u) &&
                       has_m("get_mainTexture", 0u) && !has_m("get_textComponent", 0u) &&
                       type_label.find("ShadowRenderer") == std::string::npos &&
                       type_label.find("TMP_SubMeshUI") == std::string::npos) {
                track_ui = true;
                owner_nat->ui_has_graphic = true;
                owner_nat->ui_is_raw_image = false;
            }
        }
        // Detect custom UnityEngine.UI.ILayoutElement implementations / LayoutElement subclasses
        // (distinct from built-in Image/RawImage/Text/LayoutGroup/LayoutElement/ContentSizeFitter)
        // so the renderer trusts managed ContentSizeFitter's computed RectTransform size.
        if (!track_ui && !track_layout && !track_layout_elem && !track_fitter && !track_text) {
            auto has_m0 = [&](const char* name) {
                proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
                return host->vtable->find_method(host, root_cls, name, 0u, &m) ==
                           PROSCENIA_SCRIPT_OK &&
                       m != PROSCENIA_VM_HANDLE_NULL;
            };
            const bool has_pref_h =
                has_m0("get_preferredHeight") ||
                has_m0("UnityEngine.UI.ILayoutElement.get_preferredHeight");
            const bool has_pref_w =
                has_m0("get_preferredWidth") ||
                has_m0("UnityEngine.UI.ILayoutElement.get_preferredWidth");
            const bool has_prio =
                has_m0("get_layoutPriority") ||
                has_m0("UnityEngine.UI.ILayoutElement.get_layoutPriority");
            if (has_pref_h && has_pref_w && has_prio) {
                owner_nat->is_custom_layout_element = true;
            }
        }
    }

    const bool be = ref.file->file.header.big_endian;
    BinaryReader r(ref.payload.subspan(custom_data_offset),
                   be ? ByteOrder::Big : ByteOrder::Little);
    const size_t total_bytes = r.remaining();
    size_t fields_set = 0;
    std::string stop_reason;

    auto resolve_pptr_nat = [&](const PPtr& pp) -> NativeAssetObject* {
        if (pp.path_id == 0) return nullptr;
        auto target_ref = assets_->resolve_pptr(*ref.file, pp);
        if (!target_ref) return nullptr;
        auto mat = materialize_object(host, target_ref.value(), out_err, 1, clone_cache);
        return (mat && mat.value()) ? mat.value() : nullptr;
    };

    auto invoke_ctor_if_present = [&](proscenia_vm_class_t cls, proscenia_vm_object_t obj) {
        if (!host->vtable->find_method || !host->vtable->invoke_method) return;
        proscenia_vm_method_t ctor = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, ".ctor", 0u, &ctor) == PROSCENIA_SCRIPT_OK &&
            ctor != PROSCENIA_VM_HANDLE_NULL) {
            char cbuf[256] = {};
            proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
            (void)host->vtable->invoke_method(host, ctor, obj, 0u, nullptr, nullptr, &cerr);
        }
    };

    struct PendingRefPatch {
        proscenia_vm_object_t target = PROSCENIA_VM_HANDLE_NULL;
        uint32_t field_id = 0;
        int64_t rid = -1;
    };
    struct PendingListRefPatch {
        proscenia_vm_object_t target = PROSCENIA_VM_HANDLE_NULL;
        uint32_t field_id = 0;
        proscenia_field_kind_t container_kind = PROSCENIA_FIELD_LIST;
        proscenia_vm_class_t elem_class = PROSCENIA_VM_HANDLE_NULL;
        std::vector<int64_t> rids;
    };
    bool saw_serialize_reference = false;
    std::vector<PendingRefPatch> pending_ref_patches;
    std::vector<PendingListRefPatch> pending_list_ref_patches;
    std::vector<proscenia_vm_gc_handle_t> temp_gc_handles;
    struct AfterDeserializeTarget {
        proscenia_vm_method_t method = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
    };
    std::vector<AfterDeserializeTarget> after_deserialize_targets;
    auto maybe_record_after_deserialize = [&](proscenia_vm_class_t c, proscenia_vm_object_t o) {
        if (!c || !o || !host->vtable->find_method || !host->vtable->invoke_method ||
            !host->vtable->retain_handle || !host->vtable->resolve_handle) {
            return;
        }
        proscenia_vm_method_t m_oad = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, c, "OnAfterDeserialize", 0u, &m_oad) ==
                PROSCENIA_SCRIPT_OK &&
            m_oad != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->retain_handle(host, o, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                after_deserialize_targets.push_back({m_oad, gh});
            }
        }
    };
    auto pin_temp_obj = [&](proscenia_vm_object_t o) {
        if (o != PROSCENIA_VM_HANDLE_NULL && host->vtable->retain_handle) {
            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->retain_handle(host, o, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                temp_gc_handles.push_back(gh);
            }
        }
    };
    struct ScopedGcPin {
        proscenia_script_host_t* host = nullptr;
        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
        ScopedGcPin(proscenia_script_host_t* h, proscenia_vm_object_t o) : host(h) {
            if (host && host->vtable && host->vtable->retain_handle &&
                o != PROSCENIA_VM_HANDLE_NULL) {
                if (host->vtable->retain_handle(host, o, 0, &gh) != PROSCENIA_SCRIPT_OK) {
                    gh = PROSCENIA_VM_HANDLE_NULL;
                }
            }
        }
        ~ScopedGcPin() {
            if (host && host->vtable && host->vtable->release_handle &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, gh);
            }
        }
    };
    struct ScopedGcPinList {
        proscenia_script_host_t* host = nullptr;
        std::vector<proscenia_vm_gc_handle_t> handles;
        explicit ScopedGcPinList(proscenia_script_host_t* h) : host(h) {}
        void pin(proscenia_vm_object_t o) {
            if (host && host->vtable && host->vtable->retain_handle &&
                o != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->retain_handle(host, o, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                    gh != PROSCENIA_VM_HANDLE_NULL) {
                    handles.push_back(gh);
                }
            }
        }
        ~ScopedGcPinList() {
            if (host && host->vtable && host->vtable->release_handle) {
                for (auto gh : handles) {
                    host->vtable->release_handle(host, gh);
                }
            }
        }
    };
    auto release_temp_handles = [&]() {
        if (host->vtable->release_handle) {
            for (auto gh : temp_gc_handles) {
                host->vtable->release_handle(host, gh);
            }
        }
        temp_gc_handles.clear();
    };

    std::function<bool(proscenia_vm_class_t, proscenia_vm_object_t, int)> read_object_fields;
    read_object_fields = [&](proscenia_vm_class_t cls, proscenia_vm_object_t obj, int depth) -> bool {
        if (depth > 16) {
            stop_reason = "depth_limit";
            return false;
        }
        size_t need = 0;
        if (host->vtable->get_serializable_fields(host, cls, nullptr, 0, &need) !=
            PROSCENIA_SCRIPT_OK) {
            stop_reason = "enum_fields_failed";
            return false;
        }
        std::vector<proscenia_field_desc_t> fields(need);
        if (need > 0 && host->vtable->get_serializable_fields(host, cls, fields.data(), need,
                                                              &need) != PROSCENIA_SCRIPT_OK) {
            stop_reason = "enum_fields_failed";
            return false;
        }

        // Unity Color32 has explicit overlapping layout (rgba, r, g, b, a) serialized as 4 packed
        // bytes without per-channel 4-byte alignment.
        if (fields.size() == 4u && fields[0].kind == PROSCENIA_FIELD_U8 &&
            fields[1].kind == PROSCENIA_FIELD_U8 && fields[2].kind == PROSCENIA_FIELD_U8 &&
            fields[3].kind == PROSCENIA_FIELD_U8 && fields[0].name && fields[1].name &&
            fields[2].name && fields[3].name && std::strcmp(fields[0].name, "r") == 0 &&
            std::strcmp(fields[1].name, "g") == 0 && std::strcmp(fields[2].name, "b") == 0 &&
            std::strcmp(fields[3].name, "a") == 0) {
            for (int ci = 0; ci < 4; ++ci) {
                auto cb = r.read_u8();
                if (!cb) {
                    stop_reason = "eof_color32";
                    return false;
                }
                const uint64_t raw_c = cb.value();
                if (host->vtable->set_field_data(host, obj, fields[static_cast<size_t>(ci)].field_id,
                                                 PROSCENIA_FIELD_U8, &raw_c, 1u) == PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            }
            return true;
        }
        // Unity ExposedReference<T> serializes as (PropertyName exposedName, PPtr defaultValue),
        // where PropertyName is a UTF-8 aligned string on disk. Backends that omit PropertyName
        // from get_serializable_fields report only `defaultValue`; detect ExposedReference<T>
        // (via its 1-arg Resolve method or ControlPlayableAsset.sourceGameObject) and consume the
        // leading PropertyName string before reading defaultValue so stream alignment stays exact.
        if (depth >= 1 && fields.size() == 1u &&
            fields[0].kind == PROSCENIA_FIELD_UNITY_OBJECT && fields[0].name &&
            std::strcmp(fields[0].name, "defaultValue") == 0) {
            bool is_exposed_ref = (tl_cpa_out != nullptr && depth == 1);
            if (!is_exposed_ref && host->vtable->find_method) {
                proscenia_vm_method_t m_res = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->find_method(host, cls, "Resolve", 1u, &m_res) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_res != PROSCENIA_VM_HANDLE_NULL) {
                    is_exposed_ref = true;
                }
            }
            if (is_exposed_ref) {
                auto pn_str = r.read_aligned_string();
                if (!pn_str) {
                    stop_reason = "eof_exposed_ref_name";
                    return false;
                }
                const int32_t pn_id =
                    pn_str.value().empty() ? 0 : static_cast<int32_t>(unity_crc32(pn_str.value()));
                if (tl_cpa_out && depth == 1) {
                    tl_cpa_out->source_go_exposed_id = pn_id;
                }
                ++fields_set;
            }
        }
        for (const auto& f : fields) {
            if (f.kind == PROSCENIA_FIELD_UNSUPPORTED) {
                stop_reason = std::string("unsupported_field:") + (f.name ? f.name : "?");
                return false;
            }
            if (f.is_serialize_reference != 0u) {
                saw_serialize_reference = true;
                if (f.kind == PROSCENIA_FIELD_ARRAY || f.kind == PROSCENIA_FIELD_LIST) {
                    auto cnt_r = r.read_u32();
                    if (!cnt_r || cnt_r.value() > 100000u) {
                        stop_reason = std::string("bad_serref_count:") + (f.name ? f.name : "?");
                        return false;
                    }
                    std::vector<int64_t> rids;
                    rids.reserve(cnt_r.value());
                    for (uint32_t i = 0; i < cnt_r.value(); ++i) {
                        auto rid_r = r.read_i64();
                        if (!rid_r) {
                            stop_reason = std::string("eof_serref_rid:") + (f.name ? f.name : "?");
                            return false;
                        }
                        rids.push_back(rid_r.value());
                    }
                    pending_list_ref_patches.push_back(
                        {obj, f.field_id, f.kind, f.value_class, std::move(rids)});
                } else {
                    auto rid_r = r.read_i64();
                    if (!rid_r) {
                        stop_reason = std::string("eof_serref_rid:") + (f.name ? f.name : "?");
                        return false;
                    }
                    pending_ref_patches.push_back({obj, f.field_id, rid_r.value()});
                }
                continue;
            }
            if (f.kind == PROSCENIA_FIELD_STRING) {
                auto s_r = r.read_aligned_string();
                if (!s_r) {
                    stop_reason = std::string("eof_string:") + (f.name ? f.name : "?");
                    return false;
                }
                if (track_text && depth == 0 && f.name &&
                    (std::strcmp(f.name, "m_Text") == 0 || std::strcmp(f.name, "m_text") == 0)) {
                    owner_nat->ui_has_text = true;
                    owner_nat->ui_text = s_r.value();
                    if (std::strcmp(f.name, "m_text") == 0) {
                        owner_nat->ui_is_tmp = true;
                    }
                }
                proscenia_utf8_view_t uv{s_r.value().data(), s_r.value().size()};
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &uv, sizeof(uv)) ==
                    PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == PROSCENIA_FIELD_UNITY_OBJECT) {
                PPtr pp{};
                if (!read_pptr_raw(r, pp)) {
                    stop_reason = std::string("eof_pptr:") + (f.name ? f.name : "?");
                    return false;
                }
                NativeAssetObject* ptr_nat = resolve_pptr_nat(pp);
                if (tl_apa_out && depth == 0 && f.name && std::strcmp(f.name, "m_Clip") == 0) {
                    tl_apa_out->clip = ptr_nat;
                }
                if (tl_audio_pa_out && depth == 0 && f.name && std::strcmp(f.name, "m_Clip") == 0) {
                    tl_audio_pa_out->clip = ptr_nat;
                }
                if (tl_cpa_out && f.name) {
                    if (depth == 1 && std::strcmp(f.name, "defaultValue") == 0) {
                        tl_cpa_out->source_go_default = ptr_nat;
                    } else if (depth == 0 && std::strcmp(f.name, "prefabGameObject") == 0) {
                        tl_cpa_out->prefab_go = ptr_nat;
                    }
                }
                if (tl_track_out && depth == 0 && f.name &&
                    std::strcmp(f.name, "m_InfiniteClip") == 0) {
                    tl_track_out->infinite_clip = ptr_nat;
                }
                if (active_tl_clip && depth == 1 && f.name && std::strcmp(f.name, "m_Asset") == 0) {
                    active_tl_clip->asset = ptr_nat;
                }
                if (track_ui && depth == 0 && f.name) {
                    if (std::strcmp(f.name, "m_Sprite") == 0) owner_nat->ui_sprite = ptr_nat;
                    else if (std::strcmp(f.name, "m_Texture") == 0) owner_nat->ui_texture = ptr_nat;
                }
                if (track_text && f.name && ptr_nat &&
                    ((depth == 0 && std::strcmp(f.name, "m_fontAsset") == 0) ||
                     (depth == 1 && std::strcmp(f.name, "m_Font") == 0))) {
                    owner_nat->ui_font_asset = ptr_nat;
                    owner_nat->ui_font_name = ptr_nat->name_utf8;
                }
                if (track_scroll_rect && depth == 0 && f.name && ptr_nat &&
                    std::strcmp(f.name, "m_Viewport") == 0) {
                    // Unity ScrollRect drives its Viewport RectTransform at runtime and commonly
                    // serializes it with zeroed anchors (0,0)-(0,0) and zero sizeDelta.
                    NativeAssetObject* vp_tr =
                        (ptr_nat->class_id == 224) ? ptr_nat : ptr_nat->transform;
                    if (vp_tr && std::fabs(vp_tr->anchor_max.x - vp_tr->anchor_min.x) < 1e-4f &&
                        std::fabs(vp_tr->anchor_max.y - vp_tr->anchor_min.y) < 1e-4f &&
                        std::fabs(vp_tr->size_delta.x) < 1e-4f &&
                        std::fabs(vp_tr->size_delta.y) < 1e-4f) {
                        vp_tr->anchor_min = Vec2{0.0f, 0.0f};
                        vp_tr->anchor_max = Vec2{1.0f, 1.0f};
                    }
                }
                proscenia_vm_object_t ptr_obj = PROSCENIA_VM_HANDLE_NULL;
                if (ptr_nat && ptr_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                    host->vtable->resolve_handle) {
                    (void)host->vtable->resolve_handle(host, ptr_nat->gc_handle, &ptr_obj);
                }
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &ptr_obj,
                                                 sizeof(ptr_obj)) == PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE ||
                       f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                proscenia_vm_object_t nested = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->create_object(host, f.value_class, &nested, out_err) !=
                        PROSCENIA_SCRIPT_OK ||
                    nested == PROSCENIA_VM_HANDLE_NULL) {
                    stop_reason = std::string("alloc_nested:") + (f.name ? f.name : "?");
                    return false;
                }
                ScopedGcPin nested_pin(host, nested);
                if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                    invoke_ctor_if_present(f.value_class, nested);
                }
                // Unity RectOffset serializes as 4 int32s (left, right, top, bottom) even though
                // its managed fields are non-serialized (m_Ptr / m_SourceStyle) so sub_need == 0.
                // Check getters (set_* may be stripped under IL2CPP) and populate via setters when
                // available or directly into the native RectOffsetData* stored in m_Ptr.
                bool handled_rect_offset = false;
                if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS && host->vtable->find_method) {
                    size_t sub_need = 0;
                    if (host->vtable->get_serializable_fields(host, f.value_class, nullptr, 0,
                                                              &sub_need) == PROSCENIA_SCRIPT_OK &&
                        sub_need == 0u) {
                        const char* getters[4]{"get_left", "get_right", "get_top", "get_bottom"};
                        const char* setters[4]{"set_left", "set_right", "set_top", "set_bottom"};
                        proscenia_vm_method_t gm[4]{};
                        proscenia_vm_method_t sm[4]{};
                        bool is_rect_offset = true;
                        for (int si = 0; si < 4; ++si) {
                            if (host->vtable->find_method(host, f.value_class, getters[si], 0u,
                                                          &gm[si]) != PROSCENIA_SCRIPT_OK ||
                                gm[si] == PROSCENIA_VM_HANDLE_NULL) {
                                is_rect_offset = false;
                                break;
                            }
                        }
                        if (is_rect_offset) {
                            auto l = r.read_i32();
                            auto ri = r.read_i32();
                            auto t = r.read_i32();
                            auto b = r.read_i32();
                            if (!l || !ri || !t || !b) {
                                stop_reason =
                                    std::string("eof_rect_offset:") + (f.name ? f.name : "?");
                                return false;
                            }
                            const int32_t vals_i[4]{l.value(), ri.value(), t.value(), b.value()};
                            bool has_all_setters = (host->vtable->invoke_method != nullptr);
                            for (int si = 0; si < 4 && has_all_setters; ++si) {
                                if (host->vtable->find_method(host, f.value_class, setters[si], 1u,
                                                              &sm[si]) != PROSCENIA_SCRIPT_OK ||
                                    sm[si] == PROSCENIA_VM_HANDLE_NULL) {
                                    has_all_setters = false;
                                }
                            }
                            if (has_all_setters) {
                                for (int si = 0; si < 4; ++si) {
                                    proscenia_value_t av{};
                                    av.kind = PROSCENIA_VAL_I32;
                                    av.as.i32 = vals_i[si];
                                    char ebuf[128] = {};
                                    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                                    (void)host->vtable->invoke_method(host, sm[si], nested, 1u, &av,
                                                                      nullptr, &eb);
                                }
                            } else if (host->vtable->get_field_ptr) {
                                void* ro_ptr = nullptr;
                                (void)host->vtable->get_field_ptr(host, nested, "m_Ptr", &ro_ptr);
                                if (!ro_ptr && host->vtable->set_field_ptr) {
                                    auto* fresh = new RectOffsetData{};
                                    (void)host->vtable->set_field_ptr(host, nested, "m_Ptr", fresh);
                                    ro_ptr = fresh;
                                }
                                if (ro_ptr) {
                                    auto* ro = static_cast<RectOffsetData*>(ro_ptr);
                                    ro->left = vals_i[0];
                                    ro->right = vals_i[1];
                                    ro->top = vals_i[2];
                                    ro->bottom = vals_i[3];
                                }
                            }
                            if (track_layout && depth == 0 && f.name &&
                                std::strcmp(f.name, "m_Padding") == 0) {
                                owner_nat->layout_group.padding_left =
                                    static_cast<float>(vals_i[0]);
                                owner_nat->layout_group.padding_right =
                                    static_cast<float>(vals_i[1]);
                                owner_nat->layout_group.padding_top =
                                    static_cast<float>(vals_i[2]);
                                owner_nat->layout_group.padding_bottom =
                                    static_cast<float>(vals_i[3]);
                            }
                            handled_rect_offset = true;
                        }
                    }
                }
                if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS &&
                    cls_animation_curve_ != PROSCENIA_VM_HANDLE_NULL &&
                    f.value_class == cls_animation_curve_) {
                    NativeAnimCurve parsed{};
                    if (!read_animation_curve_binary(r, parsed, stop_reason)) {
                        return false;
                    }
                    if (!populate_managed_anim_curve(host, nested, std::move(parsed))) {
                        stop_reason = std::string("set_anim_curve:") + (f.name ? f.name : "?");
                        return false;
                    }
                    handled_rect_offset = true;
                } else if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS &&
                           cls_gradient_ != PROSCENIA_VM_HANDLE_NULL &&
                           f.value_class == cls_gradient_) {
                    NativeGradient parsed{};
                    if (!read_gradient_binary(r, ref.file->file.unity_version, parsed,
                                              stop_reason)) {
                        return false;
                    }
                    if (!populate_managed_gradient(host, nested, parsed)) {
                        stop_reason = std::string("set_gradient:") + (f.name ? f.name : "?");
                        return false;
                    }
                    handled_rect_offset = true;
                } else if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE &&
                           cls_property_name_ != PROSCENIA_VM_HANDLE_NULL &&
                           f.value_class == cls_property_name_) {
                    // Unity PropertyName is serialized as an aligned UTF-8 string even though its
                    // managed struct holds a single internal int32 id (not [SerializeField]).
                    auto pn_str = r.read_aligned_string();
                    if (!pn_str) {
                        stop_reason = std::string("eof_property_name:") + (f.name ? f.name : "?");
                        return false;
                    }
                    const int32_t pn_id =
                        pn_str.value().empty() ? 0 : static_cast<int32_t>(unity_crc32(pn_str.value()));
                    if (tl_cpa_out && depth == 1 && f.name &&
                        std::strcmp(f.name, "exposedName") == 0) {
                        tl_cpa_out->source_go_exposed_id = pn_id;
                    }
                    if (host->vtable->box_value_bytes) {
                        proscenia_vm_object_t boxed = PROSCENIA_VM_HANDLE_NULL;
                        if (host->vtable->box_value_bytes(host, f.value_class, &pn_id,
                                                          sizeof(pn_id), &boxed) ==
                                PROSCENIA_SCRIPT_OK &&
                            boxed != PROSCENIA_VM_HANDLE_NULL) {
                            nested = boxed;
                            pin_temp_obj(nested);
                        }
                    } else if (host->vtable->get_serializable_fields &&
                               host->vtable->set_field_data) {
                        size_t sub_need = 0;
                        if (host->vtable->get_serializable_fields(host, f.value_class, nullptr, 0,
                                                                  &sub_need) ==
                                PROSCENIA_SCRIPT_OK &&
                            sub_need == 1u) {
                            proscenia_field_desc_t sf{};
                            if (host->vtable->get_serializable_fields(host, f.value_class, &sf, 1u,
                                                                      &sub_need) ==
                                    PROSCENIA_SCRIPT_OK &&
                                sf.name && std::strcmp(sf.name, "id") == 0) {
                                (void)host->vtable->set_field_data(
                                    host, nested, sf.field_id, PROSCENIA_FIELD_I32, &pn_id,
                                    sizeof(pn_id));
                            }
                        }
                    }
                    handled_rect_offset = true;
                }
                const size_t before_pos = r.position();
                if (!handled_rect_offset && !read_object_fields(f.value_class, nested, depth + 1)) {
                    return false;
                }
                if (!handled_rect_offset && f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                    maybe_record_after_deserialize(f.value_class, nested);
                }
                const size_t consumed = r.position() - before_pos;
                if (depth == 0 && f.name && consumed == 16u &&
                    (track_ui || track_text || track_shadow)) {
                    const size_t abs_off = custom_data_offset + before_pos;
                    if (abs_off + 16u <= ref.payload.size()) {
                        BinaryReader cr(ref.payload.subspan(abs_off, 16u),
                                        be ? ByteOrder::Big : ByteOrder::Little);
                        auto c0 = cr.read_f32();
                        auto c1 = cr.read_f32();
                        auto c2 = cr.read_f32();
                        auto c3 = cr.read_f32();
                        if (c0 && c1 && c2 && c3) {
                            if (std::strcmp(f.name, "m_Color") == 0) {
                                if (track_ui) {
                                    owner_nat->ui_color = Color{c0.value(), c1.value(), c2.value(),
                                                                c3.value()};
                                }
                                if (track_text) {
                                    owner_nat->ui_text_color = Color{c0.value(), c1.value(),
                                                                     c2.value(), c3.value()};
                                }
                            } else if (std::strcmp(f.name, "m_fontColor") == 0 && track_text) {
                                owner_nat->ui_is_tmp = true;
                                owner_nat->ui_text_color = Color{c0.value(), c1.value(), c2.value(),
                                                                 c3.value()};
                            } else if (std::strcmp(f.name, "m_UVRect") == 0 && track_ui) {
                                owner_nat->ui_uv_rect = Rect{c0.value(), c1.value(), c2.value(),
                                                             c3.value()};
                            } else if (std::strcmp(f.name, "m_EffectColor") == 0 && track_shadow) {
                                owner_nat->ui_effect_color =
                                    Color{c0.value(), c1.value(), c2.value(), c3.value()};
                            }
                        }
                    }
                } else if (depth == 0 && f.name && consumed == 12u &&
                           ((tl_track_out && tl_track_out->kind == TimelineTrackKind::Animation) ||
                            tl_apa_out != nullptr)) {
                    const size_t abs_off = custom_data_offset + before_pos;
                    if (abs_off + 12u <= ref.payload.size()) {
                        BinaryReader vr(ref.payload.subspan(abs_off, 12u),
                                        be ? ByteOrder::Big : ByteOrder::Little);
                        auto v0 = vr.read_f32();
                        auto v1 = vr.read_f32();
                        auto v2 = vr.read_f32();
                        if (v0 && v1 && v2 && std::isfinite(v0.value()) &&
                            std::isfinite(v1.value()) && std::isfinite(v2.value())) {
                            const Vec3 v{v0.value(), v1.value(), v2.value()};
                            if (tl_track_out) {
                                if (std::strcmp(f.name, "m_InfiniteClipOffsetPosition") == 0) {
                                    tl_track_out->infinite_clip_offset_pos = v;
                                } else if (std::strcmp(f.name, "m_InfiniteClipOffsetEulerAngles") ==
                                           0) {
                                    tl_track_out->infinite_clip_offset_euler = v;
                                } else if (std::strcmp(f.name, "m_Position") == 0) {
                                    tl_track_out->track_offset_pos = v;
                                } else if (std::strcmp(f.name, "m_EulerAngles") == 0) {
                                    tl_track_out->track_offset_euler = v;
                                }
                            }
                            if (tl_apa_out) {
                                if (std::strcmp(f.name, "m_Position") == 0) {
                                    tl_apa_out->offset_pos = v;
                                } else if (std::strcmp(f.name, "m_EulerAngles") == 0) {
                                    tl_apa_out->offset_euler = v;
                                }
                            }
                        }
                    }
                } else if (depth == 0 && f.name && consumed == 8u &&
                           ((track_layout &&
                             owner_nat->layout_group.kind == LayoutGroupKind::Grid) ||
                            track_scaler || track_shadow)) {
                    const size_t abs_off = custom_data_offset + before_pos;
                    if (abs_off + 8u <= ref.payload.size()) {
                        BinaryReader vr(ref.payload.subspan(abs_off, 8u),
                                        be ? ByteOrder::Big : ByteOrder::Little);
                        auto v0 = vr.read_f32();
                        auto v1 = vr.read_f32();
                        if (v0 && v1) {
                            if (track_layout && std::strcmp(f.name, "m_CellSize") == 0) {
                                owner_nat->layout_group.cell_size = Vec2{v0.value(), v1.value()};
                            } else if (track_layout && std::strcmp(f.name, "m_Spacing") == 0) {
                                owner_nat->layout_group.grid_spacing = Vec2{v0.value(), v1.value()};
                            } else if (track_scaler &&
                                       std::strcmp(f.name, "m_ReferenceResolution") == 0 &&
                                       v0.value() > 1.0f && v1.value() > 1.0f) {
                                owner_nat->canvas_ref_resolution = Vec2{v0.value(), v1.value()};
                            } else if (track_shadow &&
                                       std::strcmp(f.name, "m_EffectDistance") == 0) {
                                owner_nat->ui_effect_distance = Vec2{v0.value(), v1.value()};
                            }
                        }
                    }
                }
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &nested,
                                                 sizeof(nested)) == PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == PROSCENIA_FIELD_ARRAY || f.kind == PROSCENIA_FIELD_LIST) {
                if (f.elem_kind == PROSCENIA_FIELD_UNSUPPORTED) {
                    stop_reason = std::string("unsupported_elem:") + (f.name ? f.name : "?");
                    return false;
                }
                auto cnt_r = r.read_u32();
                const size_t max_count =
                    (f.elem_kind == PROSCENIA_FIELD_U8 || f.elem_kind == PROSCENIA_FIELD_I8)
                        ? std::min<size_t>(r.remaining(), 64u * 1024u * 1024u)
                        : std::min<size_t>(r.remaining(), 1000000u);
                if (!cnt_r || static_cast<size_t>(cnt_r.value()) > max_count) {
                    stop_reason = std::string("bad_count:") + (f.name ? f.name : "?");
                    return false;
                }
                const uint32_t count = cnt_r.value();
                std::vector<std::string> str_keep;
                std::vector<proscenia_value_t> vals(count);
                ScopedGcPinList elem_pins(host);
                if (f.elem_kind == PROSCENIA_FIELD_STRING) {
                    str_keep.reserve(count);
                } else if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE ||
                           f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                    elem_pins.handles.reserve(count);
                }
                for (uint32_t i = 0; i < count; ++i) {
                    if (f.elem_kind == PROSCENIA_FIELD_STRING) {
                        auto s_r = r.read_aligned_string();
                        if (!s_r) {
                            stop_reason = std::string("eof_arr_str:") + (f.name ? f.name : "?");
                            return false;
                        }
                        str_keep.push_back(std::move(s_r.value()));
                        vals[i].kind = PROSCENIA_VAL_UTF8_VIEW;
                        vals[i].as.utf8 = {str_keep.back().data(), str_keep.back().size()};
                    } else if (f.elem_kind == PROSCENIA_FIELD_UNITY_OBJECT) {
                        PPtr pp{};
                        if (!read_pptr_raw(r, pp)) {
                            stop_reason = std::string("eof_arr_pptr:") + (f.name ? f.name : "?");
                            return false;
                        }
                        NativeAssetObject* elem_nat = resolve_pptr_nat(pp);
                        if (tl_asset_out && depth == 0 && f.name &&
                            std::strcmp(f.name, "m_Tracks") == 0 && elem_nat) {
                            tl_asset_out->tracks.push_back(elem_nat);
                        }
                        if (tl_track_out && depth == 0 && f.name &&
                            std::strcmp(f.name, "m_Children") == 0 && elem_nat) {
                            tl_track_out->children.push_back(elem_nat);
                        }
                        proscenia_vm_object_t elem_obj = PROSCENIA_VM_HANDLE_NULL;
                        if (elem_nat && elem_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                            host->vtable->resolve_handle) {
                            (void)host->vtable->resolve_handle(host, elem_nat->gc_handle,
                                                               &elem_obj);
                        }
                        vals[i].kind = PROSCENIA_VAL_OBJECT;
                        vals[i].as.obj = elem_obj;
                    } else if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE ||
                               f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                        proscenia_vm_object_t elem_obj = PROSCENIA_VM_HANDLE_NULL;
                        if (host->vtable->create_object(host, f.value_class, &elem_obj, out_err) !=
                                PROSCENIA_SCRIPT_OK ||
                            elem_obj == PROSCENIA_VM_HANDLE_NULL) {
                            stop_reason = std::string("alloc_arr_elem:") + (f.name ? f.name : "?");
                            return false;
                        }
                        elem_pins.pin(elem_obj);
                        if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                            invoke_ctor_if_present(f.value_class, elem_obj);
                        }
                        if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS &&
                            cls_animation_curve_ != PROSCENIA_VM_HANDLE_NULL &&
                            f.value_class == cls_animation_curve_) {
                            NativeAnimCurve parsed{};
                            if (!read_animation_curve_binary(r, parsed, stop_reason)) {
                                return false;
                            }
                            if (!populate_managed_anim_curve(host, elem_obj, std::move(parsed))) {
                                stop_reason =
                                    std::string("set_arr_anim_curve:") + (f.name ? f.name : "?");
                                return false;
                            }
                        } else if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS &&
                                   cls_gradient_ != PROSCENIA_VM_HANDLE_NULL &&
                                   f.value_class == cls_gradient_) {
                            NativeGradient parsed{};
                            if (!read_gradient_binary(r, ref.file->file.unity_version, parsed,
                                                      stop_reason)) {
                                return false;
                            }
                            if (!populate_managed_gradient(host, elem_obj, parsed)) {
                                stop_reason =
                                    std::string("set_arr_gradient:") + (f.name ? f.name : "?");
                                return false;
                            }
                        } else if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE &&
                                   cls_property_name_ != PROSCENIA_VM_HANDLE_NULL &&
                                   f.value_class == cls_property_name_) {
                            auto pn_str = r.read_aligned_string();
                            if (!pn_str) {
                                stop_reason =
                                    std::string("eof_arr_property_name:") + (f.name ? f.name : "?");
                                return false;
                            }
                            const int32_t pn_id =
                                pn_str.value().empty()
                                    ? 0
                                    : static_cast<int32_t>(unity_crc32(pn_str.value()));
                            if (host->vtable->box_value_bytes) {
                                proscenia_vm_object_t boxed = PROSCENIA_VM_HANDLE_NULL;
                                if (host->vtable->box_value_bytes(host, f.value_class, &pn_id,
                                                                  sizeof(pn_id), &boxed) ==
                                        PROSCENIA_SCRIPT_OK &&
                                    boxed != PROSCENIA_VM_HANDLE_NULL) {
                                    elem_obj = boxed;
                                    elem_pins.pin(elem_obj);
                                }
                            }
                        } else {
                            const bool capture_clip =
                                (tl_track_out != nullptr && depth == 0 && f.name &&
                                 std::strcmp(f.name, "m_Clips") == 0);
                            if (capture_clip) {
                                tl_track_out->clips.emplace_back();
                                active_tl_clip = &tl_track_out->clips.back();
                            }
                            const bool elem_ok =
                                read_object_fields(f.value_class, elem_obj, depth + 1);
                            if (capture_clip) {
                                active_tl_clip = nullptr;
                            }
                            if (!elem_ok) {
                                return false;
                            }
                            if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                                maybe_record_after_deserialize(f.value_class, elem_obj);
                            }
                        }
                        vals[i].kind = PROSCENIA_VAL_OBJECT;
                        vals[i].as.obj = elem_obj;
                    } else {
                        uint64_t raw = 0;
                        if (!read_scalar_raw(r, f.elem_kind, f.scalar_size, raw, false)) {
                            stop_reason = std::string("eof_arr_scalar:") + (f.name ? f.name : "?");
                            return false;
                        }
                        vals[i].kind = PROSCENIA_VAL_U64;
                        vals[i].as.u64 = raw;
                    }
                }
                if (!r.align(4u)) {
                    stop_reason = std::string("align_arr:") + (f.name ? f.name : "?");
                    return false;
                }
                if (host->vtable->set_field_list_or_array(host, obj, f.field_id, f.kind,
                                                          f.value_class, f.elem_kind, vals.data(),
                                                          vals.size()) == PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            } else {
                uint64_t raw = 0;
                if (!read_scalar_raw(r, f.kind, f.scalar_size, raw, true)) {
                    stop_reason = std::string("eof_scalar:") + (f.name ? f.name : "?");
                    return false;
                }
                const size_t sz = (f.scalar_size == 1 || f.scalar_size == 2 || f.scalar_size == 4 ||
                                   f.scalar_size == 8)
                                      ? f.scalar_size
                                      : 4u;
                if (owner_nat && f.name) {
                    auto read_f32 = [&]() -> float {
                        const uint32_t bits = static_cast<uint32_t>(raw);
                        float fv = 0.0f;
                        std::memcpy(&fv, &bits, sizeof(fv));
                        return fv;
                    };
                    auto read_f64 = [&]() -> double {
                        double dv = 0.0;
                        std::memcpy(&dv, &raw, sizeof(dv));
                        return dv;
                    };
                    if (tl_asset_out && depth == 0) {
                        if (std::strcmp(f.name, "m_FixedDuration") == 0) {
                            const double fd = read_f64();
                            if (std::isfinite(fd)) tl_asset_out->fixed_duration = fd;
                        } else if (std::strcmp(f.name, "m_DurationMode") == 0) {
                            tl_asset_out->duration_mode = static_cast<int32_t>(raw);
                        }
                    }
                    if (tl_apa_out && depth == 0 && std::strcmp(f.name, "m_Loop") == 0) {
                        tl_apa_out->loop_mode = static_cast<int32_t>(raw);
                    }
                    if (tl_audio_pa_out) {
                        if (depth == 0 && std::strcmp(f.name, "m_Loop") == 0) {
                            tl_audio_pa_out->loop = (raw != 0);
                        } else if (depth == 1 && std::strcmp(f.name, "volume") == 0) {
                            const float v = read_f32();
                            if (std::isfinite(v)) tl_audio_pa_out->volume = std::clamp(v, 0.0f, 1.0f);
                        }
                    }
                    if (tl_cpa_out && depth == 0) {
                        if (std::strcmp(f.name, "updateParticle") == 0) {
                            tl_cpa_out->update_particle = (raw != 0);
                        } else if (std::strcmp(f.name, "updateDirector") == 0) {
                            tl_cpa_out->update_director = (raw != 0);
                        } else if (std::strcmp(f.name, "updateITimeControl") == 0) {
                            tl_cpa_out->update_itime_control = (raw != 0);
                        } else if (std::strcmp(f.name, "searchHierarchy") == 0) {
                            tl_cpa_out->search_hierarchy = (raw != 0);
                        } else if (std::strcmp(f.name, "active") == 0) {
                            tl_cpa_out->active = (raw != 0);
                        } else if (std::strcmp(f.name, "postPlayback") == 0) {
                            tl_cpa_out->post_playback = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "directorOnClipEnd") == 0) {
                            tl_cpa_out->director_on_clip_end = static_cast<int32_t>(raw);
                        }
                    }
                    if (tl_track_out && depth == 0) {
                        if (std::strcmp(f.name, "m_Muted") == 0) {
                            tl_track_out->muted = (raw != 0);
                        } else if (std::strcmp(f.name, "m_InfiniteClipTimeOffset") == 0) {
                            const double off = read_f64();
                            if (std::isfinite(off)) tl_track_out->infinite_clip_time_offset = off;
                        } else if (std::strcmp(f.name, "m_InfiniteClipPreExtrapolation") == 0) {
                            tl_track_out->infinite_pre_extrap = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_InfiniteClipPostExtrapolation") == 0) {
                            tl_track_out->infinite_post_extrap = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_TrackOffset") == 0) {
                            tl_track_out->track_offset_mode = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_PostPlaybackState") == 0) {
                            tl_track_out->activation_post_playback = static_cast<int32_t>(raw);
                        }
                    } else if (tl_track_out && tl_track_out->kind == TimelineTrackKind::Audio &&
                               depth == 1 && std::strcmp(f.name, "volume") == 0) {
                        const float v = read_f32();
                        if (std::isfinite(v)) tl_track_out->audio_volume = std::clamp(v, 0.0f, 1.0f);
                    }
                    if (active_tl_clip && depth == 1) {
                        if (std::strcmp(f.name, "m_Start") == 0) {
                            const double v = read_f64();
                            if (std::isfinite(v)) active_tl_clip->start = v;
                        } else if (std::strcmp(f.name, "m_Duration") == 0) {
                            const double v = read_f64();
                            if (std::isfinite(v)) active_tl_clip->duration = v;
                        } else if (std::strcmp(f.name, "m_ClipIn") == 0) {
                            const double v = read_f64();
                            if (std::isfinite(v)) active_tl_clip->clip_in = v;
                        } else if (std::strcmp(f.name, "m_TimeScale") == 0) {
                            const double v = read_f64();
                            if (std::isfinite(v) && v > 0.0) active_tl_clip->time_scale = v;
                        } else if (std::strcmp(f.name, "m_PreExtrapolationMode") == 0) {
                            active_tl_clip->pre_extrap = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_PostExtrapolationMode") == 0) {
                            active_tl_clip->post_extrap = static_cast<int32_t>(raw);
                        }
                    }
                    if (track_layout && depth == 0) {
                        if (std::strcmp(f.name, "m_ChildAlignment") == 0) {
                            owner_nat->layout_group.child_alignment = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_Spacing") == 0) {
                            owner_nat->layout_group.spacing = read_f32();
                        } else if (std::strcmp(f.name, "m_ChildForceExpandWidth") == 0) {
                            owner_nat->layout_group.force_expand_width = (raw != 0);
                        } else if (std::strcmp(f.name, "m_ChildForceExpandHeight") == 0) {
                            owner_nat->layout_group.force_expand_height = (raw != 0);
                        } else if (std::strcmp(f.name, "m_ChildControlWidth") == 0) {
                            owner_nat->layout_group.control_width = (raw != 0);
                        } else if (std::strcmp(f.name, "m_ChildControlHeight") == 0) {
                            owner_nat->layout_group.control_height = (raw != 0);
                        } else if (std::strcmp(f.name, "m_ReverseArrangement") == 0) {
                            owner_nat->layout_group.reverse_arrangement = (raw != 0);
                        } else if (std::strcmp(f.name, "m_Constraint") == 0) {
                            owner_nat->layout_group.constraint = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_ConstraintCount") == 0) {
                            owner_nat->layout_group.constraint_count = static_cast<int32_t>(raw);
                        }
                    }
                    if (track_scaler && depth == 0) {
                        if (std::strcmp(f.name, "m_UiScaleMode") == 0) {
                            owner_nat->canvas_scale_mode = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_ScreenMatchMode") == 0) {
                            owner_nat->canvas_screen_match_mode = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_MatchWidthOrHeight") == 0) {
                            owner_nat->canvas_match_wh = std::clamp(read_f32(), 0.0f, 1.0f);
                        } else if (std::strcmp(f.name, "m_ReferencePixelsPerUnit") == 0) {
                            const float rppu = read_f32();
                            if (rppu > 0.0f) owner_nat->canvas_ref_pixels_per_unit = rppu;
                        }
                    }
                    if (track_fitter && depth == 0) {
                        if (std::strcmp(f.name, "m_HorizontalFit") == 0) {
                            owner_nat->content_fit_h = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_VerticalFit") == 0) {
                            owner_nat->content_fit_v = static_cast<int32_t>(raw);
                        }
                    }
                    if (track_layout_elem && depth == 0) {
                        if (std::strcmp(f.name, "m_IgnoreLayout") == 0) {
                            owner_nat->layout_elem.ignore_layout = (raw != 0);
                        } else if (std::strcmp(f.name, "m_MinWidth") == 0) {
                            owner_nat->layout_elem.min_width = read_f32();
                        } else if (std::strcmp(f.name, "m_MinHeight") == 0) {
                            owner_nat->layout_elem.min_height = read_f32();
                        } else if (std::strcmp(f.name, "m_PreferredWidth") == 0) {
                            owner_nat->layout_elem.preferred_width = read_f32();
                        } else if (std::strcmp(f.name, "m_PreferredHeight") == 0) {
                            owner_nat->layout_elem.preferred_height = read_f32();
                        } else if (std::strcmp(f.name, "m_FlexibleWidth") == 0) {
                            owner_nat->layout_elem.flexible_width = read_f32();
                        } else if (std::strcmp(f.name, "m_FlexibleHeight") == 0) {
                            owner_nat->layout_elem.flexible_height = read_f32();
                        }
                    }
                    if (track_ui && depth == 0) {
                        if (std::strcmp(f.name, "m_RaycastTarget") == 0) {
                            owner_nat->ui_raycast_target = (raw != 0);
                        } else if (!owner_nat->ui_is_raw_image) {
                            if (std::strcmp(f.name, "m_Type") == 0) {
                                owner_nat->ui_image_type = static_cast<int32_t>(raw);
                            } else if (std::strcmp(f.name, "m_PreserveAspect") == 0) {
                                owner_nat->ui_preserve_aspect = (raw != 0);
                            } else if (std::strcmp(f.name, "m_FillAmount") == 0) {
                                owner_nat->ui_fill_amount = std::clamp(read_f32(), 0.0f, 1.0f);
                            } else if (std::strcmp(f.name, "m_FillMethod") == 0) {
                                owner_nat->ui_fill_method = static_cast<int32_t>(raw);
                            } else if (std::strcmp(f.name, "m_FillOrigin") == 0) {
                                owner_nat->ui_fill_origin = static_cast<int32_t>(raw);
                            }
                        }
                    }
                    if (track_mask && depth == 0 && std::strcmp(f.name, "m_ShowMaskGraphic") == 0) {
                        owner_nat->ui_show_mask_graphic = (raw != 0);
                    }
                    if (track_shadow && depth == 0 &&
                        std::strcmp(f.name, "m_UseGraphicAlpha") == 0) {
                        owner_nat->ui_use_graphic_alpha = (raw != 0);
                    }
                    if (track_text) {
                        if (depth == 0 && std::strcmp(f.name, "m_fontSize") == 0) {
                            owner_nat->ui_is_tmp = true;
                            owner_nat->ui_font_size = read_f32();
                        } else if (depth == 1 && std::strcmp(f.name, "m_FontSize") == 0) {
                            owner_nat->ui_font_size = static_cast<float>(static_cast<int32_t>(raw));
                        } else if (depth == 0 && std::strcmp(f.name, "m_textAlignment") == 0) {
                            owner_nat->ui_is_tmp = true;
                            const int32_t a = static_cast<int32_t>(raw);
                            if (a != 65535 && a > 0) owner_nat->ui_text_alignment = a;
                        } else if (depth == 0 && std::strcmp(f.name, "m_HorizontalAlignment") == 0) {
                            owner_nat->ui_is_tmp = true;
                            const int32_t h = static_cast<int32_t>(raw);
                            const int32_t prev_v =
                                (owner_nat->ui_text_alignment > 0)
                                    ? (owner_nat->ui_text_alignment & 0xFF00)
                                    : 512;
                            if (h > 0) owner_nat->ui_text_alignment = (prev_v ? prev_v : 512) | h;
                        } else if (depth == 0 && std::strcmp(f.name, "m_VerticalAlignment") == 0) {
                            owner_nat->ui_is_tmp = true;
                            const int32_t v = static_cast<int32_t>(raw);
                            const int32_t prev_h =
                                (owner_nat->ui_text_alignment > 0)
                                    ? (owner_nat->ui_text_alignment & 0x00FF)
                                    : 2;
                            if (v > 0) owner_nat->ui_text_alignment = v | (prev_h ? prev_h : 2);
                        } else if (depth == 1 && std::strcmp(f.name, "m_Alignment") == 0) {
                            owner_nat->ui_text_alignment = static_cast<int32_t>(raw);
                        } else if (depth == 0 && std::strcmp(f.name, "m_enableWordWrapping") == 0) {
                            owner_nat->ui_is_tmp = true;
                            owner_nat->ui_text_wrap = (raw != 0);
                        } else if (depth == 0 && std::strcmp(f.name, "m_TextWrappingMode") == 0) {
                            owner_nat->ui_is_tmp = true;
                            owner_nat->ui_text_wrap = (raw != 0);
                        } else if (depth == 0 && std::strcmp(f.name, "m_overflowMode") == 0) {
                            owner_nat->ui_is_tmp = true;
                            owner_nat->ui_text_overflow_h = static_cast<int32_t>(raw);
                        } else if (depth == 1 && std::strcmp(f.name, "m_HorizontalOverflow") == 0) {
                            owner_nat->ui_text_overflow_h = static_cast<int32_t>(raw);
                            owner_nat->ui_text_wrap = (raw == 0);
                        } else if (depth == 1 && std::strcmp(f.name, "m_VerticalOverflow") == 0) {
                            owner_nat->ui_text_overflow_v = static_cast<int32_t>(raw);
                        }
                    }
                }
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw, sz) ==
                    PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            }
        }
        return true;
    };

    bool ok = read_object_fields(root_cls, target_obj, 0);
    if (ok) {
        maybe_record_after_deserialize(root_cls, target_obj);
    }
    if (ok && saw_serialize_reference && r.remaining() >= 8u) {
        auto ver_r = r.read_i32();
        auto cnt_r = r.read_u32();
        if (!ver_r || !cnt_r || (ver_r.value() != 1 && ver_r.value() != 2) ||
            cnt_r.value() > 100000u) {
            ok = false;
            stop_reason = "bad_serref_registry";
        } else {
            const int32_t reg_ver = ver_r.value();
            const uint32_t ref_count = cnt_r.value();
            std::unordered_map<int64_t, proscenia_vm_object_t> rid_map;
            for (uint32_t ri = 0; ri < ref_count && ok; ++ri) {
                int64_t rid = static_cast<int64_t>(ri);
                if (reg_ver == 2) {
                    auto rid_r = r.read_i64();
                    if (!rid_r) {
                        ok = false;
                        stop_reason = "eof_serref_entry_rid";
                        break;
                    }
                    rid = rid_r.value();
                }
                auto cls_name_r = r.read_aligned_string();
                auto ns_r = r.read_aligned_string();
                auto asm_r = r.read_aligned_string();
                if (!cls_name_r || !ns_r || !asm_r) {
                    ok = false;
                    stop_reason = "eof_serref_type";
                    break;
                }
                std::string asm_name = std::move(asm_r.value());
                if (asm_name.size() > 4u && asm_name.ends_with(".dll")) {
                    asm_name.resize(asm_name.size() - 4u);
                }
                if (rid < 0 || cls_name_r.value().empty()) {
                    continue;
                }
                const proscenia_vm_class_t ref_cls =
                    resolve_class(host, asm_name, ns_r.value(), cls_name_r.value());
                if (ref_cls == PROSCENIA_VM_HANDLE_NULL) {
                    ok = false;
                    stop_reason = "serref_class_not_found:" + asm_name + "/" + ns_r.value() + "." +
                                  cls_name_r.value();
                    break;
                }
                proscenia_vm_object_t ref_obj = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->create_object(host, ref_cls, &ref_obj, out_err) !=
                        PROSCENIA_SCRIPT_OK ||
                    ref_obj == PROSCENIA_VM_HANDLE_NULL) {
                    ok = false;
                    stop_reason = "serref_alloc:" + cls_name_r.value();
                    break;
                }
                pin_temp_obj(ref_obj);
                invoke_ctor_if_present(ref_cls, ref_obj);
                if (!read_object_fields(ref_cls, ref_obj, 1)) {
                    ok = false;
                    break;
                }
                maybe_record_after_deserialize(ref_cls, ref_obj);
                rid_map.emplace(rid, ref_obj);
                ++fields_set;
            }
            if (ok) {
                for (const auto& patch : pending_ref_patches) {
                    proscenia_vm_object_t val_obj = PROSCENIA_VM_HANDLE_NULL;
                    if (patch.rid >= 0) {
                        if (auto it = rid_map.find(patch.rid); it != rid_map.end()) {
                            val_obj = it->second;
                        }
                    }
                    if (host->vtable->set_field_data) {
                        (void)host->vtable->set_field_data(host, patch.target, patch.field_id,
                                                           PROSCENIA_FIELD_SERIALIZABLE_CLASS,
                                                           &val_obj, sizeof(val_obj));
                    }
                }
                for (const auto& lpatch : pending_list_ref_patches) {
                    std::vector<proscenia_value_t> vals(lpatch.rids.size());
                    for (size_t i = 0; i < lpatch.rids.size(); ++i) {
                        vals[i].kind = PROSCENIA_VAL_OBJECT;
                        vals[i].as.obj = PROSCENIA_VM_HANDLE_NULL;
                        if (lpatch.rids[i] >= 0) {
                            if (auto it = rid_map.find(lpatch.rids[i]); it != rid_map.end()) {
                                vals[i].as.obj = it->second;
                            }
                        }
                    }
                    if (host->vtable->set_field_list_or_array) {
                        (void)host->vtable->set_field_list_or_array(
                            host, lpatch.target, lpatch.field_id, lpatch.container_kind,
                            lpatch.elem_class, PROSCENIA_FIELD_SERIALIZABLE_CLASS, vals.data(),
                            vals.size());
                    }
                }
            }
        }
    }
    if (ok && !after_deserialize_targets.empty()) {
        for (const auto& t : after_deserialize_targets) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, t.gh, &obj) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL) {
                char oad_err[256] = {};
                proscenia_error_buf_t eb{oad_err, sizeof(oad_err)};
                if (host->vtable->invoke_method(host, t.method, obj, 0u, nullptr, nullptr, &eb) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                "OnAfterDeserialize warning (" + type_label + "): " + oad_err);
                }
            }
        }
    }
    if (host->vtable->release_handle) {
        for (const auto& t : after_deserialize_targets) {
            host->vtable->release_handle(host, t.gh);
        }
    }
    after_deserialize_targets.clear();
    release_temp_handles();
    const size_t consumed = total_bytes - r.remaining();
    if (!ok || r.remaining() != 0) {
        log_message(LogLevel::Warning,
                    "Deserialize partial " + type_label + " fields=" +
                        std::to_string(fields_set) + " bytes=" + std::to_string(consumed) + "/" +
                        std::to_string(total_bytes) +
                        (stop_reason.empty() ? "" : (" stop=" + stop_reason)));
    } else {
        log_message(LogLevel::Info,
                    "Deserialize ok " + type_label + " fields=" + std::to_string(fields_set) +
                        " (" + std::to_string(consumed) + " bytes)");
    }
}

Result<NativeAssetObject*> UnityObjectBridge::materialize_object(
    proscenia_script_host_t* host, const ResolvedAssetRef& ref, proscenia_error_buf_t* out_err, int depth,
    std::unordered_map<std::string, NativeAssetObject*>* clone_cache) {
    if (!ref.file || !ref.object || !assets_ || !host || !host->vtable) {
        return Result<NativeAssetObject*>::fail(ErrorCode::InvalidArgument,
                                                "Invalid asset ref for materialize_object");
    }
    if (depth > 32) {
        return Result<NativeAssetObject*>::fail(ErrorCode::FormatError,
                                                "Asset hierarchy nesting limit exceeded");
    }
    const bool be = ref.file->file.header.big_endian;
    const int32_t cid = ref.object->class_id;
    bool use_clone_cache = false;
    if (clone_cache) {
        if (cid == 1 || cid == 4 || cid == 20 || cid == 23 || cid == 33 || cid == 50 ||
            cid == 54 || cid == 58 || cid == 60 || cid == 61 || cid == 64 || cid == 65 ||
            cid == 66 || cid == 68 || cid == 70 || cid == 81 || cid == 82 || cid == 95 ||
            cid == 96 || cid == 108 || cid == 111 || cid == 120 || cid == 135 || cid == 136 ||
            cid == 137 || cid == 198 || cid == 199 || cid == 212 || cid == 222 || cid == 223 ||
            cid == 224 || cid == 225 || cid == 320 || cid == 328 || cid == 331 ||
            cid == 156049354 || cid == 1839735485 || cid == 483693784) {
            use_clone_cache = true;
        } else if (cid == 114) {
            if (auto mb_hdr = decode_mono_behaviour_header(ref.payload, be);
                mb_hdr && mb_hdr.value().game_object.path_id != 0) {
                use_clone_cache = true;
            }
        }
    }
    const std::string asset_key = ref.file->key + "#" + std::to_string(ref.object->path_id);
    if (use_clone_cache) {
        if (auto it = clone_cache->find(asset_key); it != clone_cache->end()) {
            return Result<NativeAssetObject*>::ok(it->second);
        }
    } else if (auto it = by_asset_key_.find(asset_key); it != by_asset_key_.end()) {
        return Result<NativeAssetObject*>::ok(it->second);
    }

    auto register_asset = [&](NativeAssetObject* nat) {
        nat->file_key = ref.file->key;
        nat->path_id = ref.object->path_id;
        if (use_clone_cache) {
            clone_cache->emplace(asset_key, nat);
        } else {
            by_asset_key_.emplace(asset_key, nat);
        }
        return Result<NativeAssetObject*>::ok(nat);
    };

    if (cid == 49 && cls_text_asset_ != PROSCENIA_VM_HANDLE_NULL) {
        auto ta_r = decode_text_asset(ref.payload, be);
        if (!ta_r) {
            return Result<NativeAssetObject*>::fail(ta_r.error().code, ta_r.error().message);
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls_text_asset_, &vm_obj, out_err) !=
            PROSCENIA_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate TextAsset");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, ta_r.value().name);
        nat->text_bytes = std::move(ta_r.value().script);
        return register_asset(nat);
    }

    if (cid == 1 && cls_game_object_ != PROSCENIA_VM_HANDLE_NULL) {
        auto go_r = decode_game_object(ref.payload, be);
        if (!go_r) {
            return Result<NativeAssetObject*>::fail(go_r.error().code, go_r.error().message);
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls_game_object_, &vm_obj, out_err) !=
            PROSCENIA_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate GameObject");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, go_r.value().name);
        nat->active_self = go_r.value().is_active;
        nat->layer = go_r.value().layer;
        nat->tag = go_r.value().tag;
        nat->tag_name = resolve_tag_name(nat->tag);
        nat->tag_name_utf16 = utf8_to_utf16_basic(nat->tag_name);
        nat->is_prefab_template = !is_scene_file_key(ref.file->key);
        if (!nat->is_prefab_template && current_materializing_scene_handle_ > 0) {
            nat->scene_handle = current_materializing_scene_handle_;
        }
        // Register before recursing into components so back-pointers (Component.gameObject) hit cache.
        (void)register_asset(nat);

        for (const auto& comp_pptr : go_r.value().components) {
            if (comp_pptr.path_id == 0) continue;
            auto comp_ref_r = assets_->resolve_pptr(*ref.file, comp_pptr);
            if (!comp_ref_r) continue;
            auto comp_nat_r =
                materialize_object(host, comp_ref_r.value(), out_err, depth + 1, clone_cache);
            if (!comp_nat_r || !comp_nat_r.value()) continue;
            NativeAssetObject* comp_nat = comp_nat_r.value();
            if (!comp_nat->owner_go) comp_nat->owner_go = nat;
            if (!nat->transform && (comp_nat->class_id == 4 || comp_nat->class_id == 224)) {
                nat->transform = comp_nat;
            }
            if (comp_nat->owner_go == nat) {
                comp_nat->is_prefab_template = nat->is_prefab_template;
                if (!nat->is_prefab_template && nat->scene_handle > 0) {
                    comp_nat->scene_handle = nat->scene_handle;
                }
            }
            nat->components.push_back(comp_nat);
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    if ((cid == 4 || cid == 224) && cls_transform_ != PROSCENIA_VM_HANDLE_NULL) {
        TransformAsset tr{};
        RectTransformAsset rtr_meta{};
        bool has_rtr = false;
        if (cid == 4) {
            auto tr_r = decode_transform(ref.payload, be);
            if (!tr_r) {
                return Result<NativeAssetObject*>::fail(tr_r.error().code, tr_r.error().message);
            }
            tr = std::move(tr_r.value());
        } else {
            auto rtr_r = decode_rect_transform(ref.payload, be);
            if (!rtr_r) {
                return Result<NativeAssetObject*>::fail(rtr_r.error().code, rtr_r.error().message);
            }
            rtr_meta = std::move(rtr_r.value());
            tr = rtr_meta.transform;
            has_rtr = true;
        }
        const proscenia_vm_class_t cls =
            (cid == 224 && cls_rect_transform_ != PROSCENIA_VM_HANDLE_NULL) ? cls_rect_transform_
                                                                         : cls_transform_;
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls, &vm_obj, out_err) != PROSCENIA_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate Transform");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, {});
        nat->local_position = tr.local_position;
        nat->local_rotation = tr.local_rotation;
        nat->local_scale = tr.local_scale;
        if (has_rtr) {
            nat->anchor_min = rtr_meta.anchor_min;
            nat->anchor_max = rtr_meta.anchor_max;
            nat->anchored_position = rtr_meta.anchored_position;
            nat->size_delta = rtr_meta.size_delta;
            nat->pivot = rtr_meta.pivot;
        }
        (void)register_asset(nat);

        if (tr.game_object.path_id != 0) {
            if (auto go_ref = assets_->resolve_pptr(*ref.file, tr.game_object); go_ref) {
                if (auto go_nat = materialize_object(host, go_ref.value(), out_err, depth + 1,
                                                     clone_cache);
                    go_nat) {
                    nat->owner_go = go_nat.value();
                    nat->name_utf8 = go_nat.value()->name_utf8;
                    nat->name_utf16 = go_nat.value()->name_utf16;
                    if (!go_nat.value()->transform) go_nat.value()->transform = nat;
                }
            }
        }
        for (const auto& ch_pptr : tr.children) {
            if (ch_pptr.path_id == 0) continue;
            if (auto ch_ref = assets_->resolve_pptr(*ref.file, ch_pptr); ch_ref) {
                if (auto ch_nat = materialize_object(host, ch_ref.value(), out_err, depth + 1,
                                                     clone_cache);
                    ch_nat) {
                    ch_nat.value()->parent = nat;
                    nat->children.push_back(ch_nat.value());
                }
            }
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    if (cid == 114) {
        auto mb_r = decode_mono_behaviour_header(ref.payload, be);
        if (!mb_r) {
            return Result<NativeAssetObject*>::fail(mb_r.error().code, mb_r.error().message);
        }
        auto ms_r = assets_->resolve_mono_script(*ref.file, mb_r.value().script);
        if (!ms_r) {
            return Result<NativeAssetObject*>::fail(ms_r.error().code, ms_r.error().message);
        }
        const auto& ms = ms_r.value();
        const std::string asm_name =
            ms.assembly_name.empty() ? std::string("Assembly-CSharp") : ms.assembly_name;
        const auto cls = resolve_class(host, asm_name, ms.namespace_name, ms.class_name);
        if (cls == PROSCENIA_VM_HANDLE_NULL) {
            return Result<NativeAssetObject*>::fail(
                ErrorCode::NotFound, "Managed class not found: " + ms.namespace_name + "." +
                                         ms.class_name + " [" + asm_name + "]");
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls, &vm_obj, out_err) != PROSCENIA_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate script object");
        }
        // Run parameterless .ctor so inline field initializers execute on ScriptableObject /
        // MonoBehaviour subclasses.
        if (host->vtable->find_method && host->vtable->invoke_method) {
            proscenia_vm_method_t ctor = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, ".ctor", 0u, &ctor) == PROSCENIA_SCRIPT_OK &&
                ctor != PROSCENIA_VM_HANDLE_NULL) {
                char ctor_err[512] = {};
                proscenia_error_buf_t cerr{ctor_err, sizeof(ctor_err)};
                if (host->vtable->invoke_method(host, ctor, vm_obj, 0u, nullptr, nullptr, &cerr) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                "Script .ctor warning for " + ms.class_name + ": " + ctor_err);
                }
            }
        }
        std::string obj_name = mb_r.value().name.empty() ? ms.name : mb_r.value().name;
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, std::move(obj_name));
        nat->enabled = mb_r.value().enabled;
        nat->execution_order = ms.execution_order;
        nat->script_full_name =
            ms.namespace_name.empty() ? ms.class_name : (ms.namespace_name + "." + ms.class_name);
        (void)register_asset(nat);
        if (mb_r.value().custom_data_offset < ref.payload.size()) {
            deserialize_managed_fields(host, vm_obj, ref, mb_r.value().custom_data_offset,
                                       nat->script_full_name, out_err, nat, clone_cache);
        }
        if (mb_r.value().game_object.path_id != 0) {
            if (auto go_ref = assets_->resolve_pptr(*ref.file, mb_r.value().game_object); go_ref) {
                if (auto go_nat = materialize_object(host, go_ref.value(), out_err, depth + 1,
                                                     clone_cache);
                    go_nat) {
                    nat->owner_go = go_nat.value();
                    nat->is_prefab_template = go_nat.value()->is_prefab_template;
                    if (nat->name_utf8.empty()) {
                        nat->name_utf8 = go_nat.value()->name_utf8;
                        nat->name_utf16 = go_nat.value()->name_utf16;
                    }
                }
            }
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    proscenia_vm_class_t fallback_cls = PROSCENIA_VM_HANDLE_NULL;
    if (cid == 20) fallback_cls = cls_camera_;
    else if (cid == 223) fallback_cls = cls_canvas_;
    else if (cid == 225) fallback_cls = cls_canvas_group_;
    else if (cid == 222) fallback_cls = cls_canvas_renderer_;
    else if (cid == 241) fallback_cls = cls_audio_mixer_;
    else if (cid == 243) fallback_cls = cls_audio_mixer_group_;
    else if (cid == 83) fallback_cls = cls_audio_clip_;
    else if (cid == 82) fallback_cls = cls_audio_source_;
    else if (cid == 81) fallback_cls = cls_audio_listener_;
    else if (cid == 28) fallback_cls = cls_texture2d_;
    else if (cid == 84) {
        fallback_cls =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "RenderTexture");
    }
    else if (cid == 328) {
        fallback_cls =
            resolve_class(host, "UnityEngine.VideoModule", "UnityEngine.Video", "VideoPlayer");
    }
    else if (cid == 329) {
        fallback_cls =
            resolve_class(host, "UnityEngine.VideoModule", "UnityEngine.Video", "VideoClip");
    }
    else if (cid == 213) fallback_cls = cls_sprite_;
    else if (cid == 212) fallback_cls = cls_sprite_renderer_;
    else if (cid == 331 && cls_sprite_mask_ != PROSCENIA_VM_HANDLE_NULL) {
        fallback_cls = cls_sprite_mask_;
    }
    else if (cid == 23) fallback_cls = cls_mesh_renderer_;
    else if (cid == 33) fallback_cls = cls_mesh_filter_;
    else if (cid == 43) fallback_cls = cls_mesh_;
    else if (cid == 21) fallback_cls = cls_material_;
    else if (cid == 48) fallback_cls = cls_shader_;
    else if (cid == 128) fallback_cls = cls_font_;
    else if (cid == 687078895) {
        fallback_cls =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine.U2D", "SpriteAtlas");
    }
    else if (cid == 95 && cls_animator_ != PROSCENIA_VM_HANDLE_NULL) fallback_cls = cls_animator_;
    else if (cid == 91 && cls_runtime_anim_ctrl_ != PROSCENIA_VM_HANDLE_NULL) {
        fallback_cls = cls_runtime_anim_ctrl_;
    } else if (cid == 74 && cls_animation_clip_ != PROSCENIA_VM_HANDLE_NULL) {
        fallback_cls = cls_animation_clip_;
    } else if (cid == 50) {
        fallback_cls =
            resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine", "Rigidbody2D");
    } else if (cid == 58) {
        fallback_cls =
            resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine", "CircleCollider2D");
    } else if (cid == 60) {
        fallback_cls =
            resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine", "PolygonCollider2D");
    } else if (cid == 61) {
        fallback_cls =
            resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine", "BoxCollider2D");
    } else if (cid == 66) {
        fallback_cls = resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine",
                                     "CompositeCollider2D");
    } else if (cid == 68) {
        fallback_cls =
            resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine", "EdgeCollider2D");
    } else if (cid == 70) {
        fallback_cls =
            resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine", "CapsuleCollider2D");
    } else if (cid == 198) {
        fallback_cls = resolve_class(host, "UnityEngine.ParticleSystemModule", "UnityEngine",
                                     "ParticleSystem");
    } else if (cid == 199) {
        fallback_cls = resolve_class(host, "UnityEngine.ParticleSystemModule", "UnityEngine",
                                     "ParticleSystemRenderer");
    } else if (cid == 120) {
        fallback_cls =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "LineRenderer");
    } else if (cid == 96) {
        fallback_cls =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "TrailRenderer");
    } else if (cid == 62) {
        fallback_cls = resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine",
                                     "PhysicsMaterial2D");
    } else if (cid == 156049354) {
        fallback_cls = resolve_class(host, "UnityEngine.GridModule", "UnityEngine", "Grid");
    } else if (cid == 1839735485) {
        fallback_cls = resolve_class(host, "UnityEngine.TilemapModule", "UnityEngine.Tilemaps",
                                     "Tilemap");
    } else if (cid == 483693784) {
        fallback_cls = resolve_class(host, "UnityEngine.TilemapModule", "UnityEngine.Tilemaps",
                                     "TilemapRenderer");
    } else fallback_cls = cls_component_;

    if (fallback_cls != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, fallback_cls, &vm_obj, out_err) == PROSCENIA_SCRIPT_OK) {
            NativeAssetObject* nat = attach_native(host, vm_obj, cid, {});
            // Register in clone_cache / by_asset_key_ BEFORE recursing into owner_go or referenced
            // assets so cyclic component <-> GameObject PPtrs never instantiate duplicates.
            (void)register_asset(nat);
            if (cid == 21) {
                if (auto mat_r = decode_material(ref.payload, ref.file->file.unity_version, be);
                    mat_r) {
                    const auto& mat = mat_r.value();
                    nat->name_utf8 = mat.name;
                    nat->name_utf16 = utf8_to_utf16_basic(mat.name);
                    if (mat.shader.path_id != 0) {
                        if (auto sref = assets_->resolve_pptr(*ref.file, mat.shader); sref) {
                            const bool sbe = sref.value().file
                                                 ? sref.value().file->file.header.big_endian
                                                 : be;
                            const auto smeta = probe_shader_metadata(sref.value().payload, sbe);
                            nat->mat_shader_name = smeta.name;
                            nat->mat_blend_mode = static_cast<int32_t>(smeta.blend);
                            nat->mat_has_explicit_blend = smeta.has_explicit_blend;
                        }
                    }
                    auto& slots = material_textures_[nat];
                    auto& sslots = material_tex_scales_[nat];
                    auto& oslots = material_tex_offsets_[nat];
                    for (const auto& te : mat.tex_envs) {
                        const int32_t pid = intern_shader_prop_id(te.name);
                        if (std::fabs(te.scale.x - 1.0f) > 1e-4f ||
                            std::fabs(te.scale.y - 1.0f) > 1e-4f) {
                            sslots.emplace_back(pid, te.scale);
                        }
                        if (std::fabs(te.offset.x) > 1e-4f || std::fabs(te.offset.y) > 1e-4f) {
                            oslots.emplace_back(pid, te.offset);
                        }
                        if (te.texture.path_id == 0) continue;
                        if (auto tref = assets_->resolve_pptr(*ref.file, te.texture); tref) {
                            if (auto tnat = materialize_object(host, tref.value(), out_err,
                                                               depth + 1, clone_cache);
                                tnat && tnat.value()) {
                                slots.emplace_back(pid, tnat.value());
                            }
                        }
                    }
                    if (!mat.ints.empty()) {
                        auto& islots = material_ints_[nat];
                        for (const auto& [k, v] : mat.ints) {
                            islots.emplace_back(intern_shader_prop_id(k), v);
                        }
                    }
                    if (!mat.floats.empty()) {
                        auto& fslots = material_floats_[nat];
                        for (const auto& [k, v] : mat.floats) {
                            fslots.emplace_back(intern_shader_prop_id(k), v);
                        }
                    }
                    if (!mat.colors.empty()) {
                        auto& cslots = material_colors_[nat];
                        for (const auto& [k, v] : mat.colors) {
                            cslots.emplace_back(intern_shader_prop_id(k), v);
                        }
                    }
                }
            } else if (cid == 241) {
                // Public Unity AudioMixerController / AudioMixer (class_id 241) layout.
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
                PPtr output_grp_pp{}, master_grp_pp{}, start_snap_pp{};
                std::vector<PPtr> snap_pptrs;
                bool hdr_ok = read_pptr_raw(r, output_grp_pp) && read_pptr_raw(r, master_grp_pp);
                if (hdr_ok) {
                    if (auto sc = r.read_u32(); sc && sc.value() <= 256u) {
                        snap_pptrs.reserve(sc.value());
                        for (uint32_t i = 0; i < sc.value(); ++i) {
                            PPtr sp{};
                            if (!read_pptr_raw(r, sp)) {
                                hdr_ok = false;
                                break;
                            }
                            snap_pptrs.push_back(sp);
                        }
                    } else {
                        hdr_ok = false;
                    }
                }
                if (hdr_ok) {
                    hdr_ok = read_pptr_raw(r, start_snap_pp);
                }
                if (hdr_ok) {
                    (void)r.read_f32(); // m_SuspendThreshold
                    (void)r.read_u8();  // m_EnableSuspend
                    (void)r.align(4u);
                    (void)r.read_i32(); // m_UpdateMode
                }

                NativeAudioMixerData mdata{};
                if (hdr_ok && r.remaining() >= 4u) {
                    bool ok = true;
                    // groups
                    auto gcnt = r.read_u32();
                    if (!gcnt || gcnt.value() > 512u) ok = false;
                    if (ok) {
                        mdata.groups.reserve(gcnt.value());
                        for (uint32_t i = 0; i < gcnt.value(); ++i) {
                            auto p_idx = r.read_i32();
                            auto v_idx = r.read_u32();
                            auto pt_idx = r.read_u32();
                            auto mu = r.read_u8();
                            (void)r.read_u8(); // solo
                            (void)r.read_u8(); // bypassEffects
                            (void)r.read_u8(); // pad
                            if (!p_idx || !v_idx || !pt_idx || !mu) {
                                ok = false;
                                break;
                            }
                            NativeAudioMixerData::GroupEntry ge{};
                            ge.parent_index = p_idx.value();
                            ge.volume_index = v_idx.value();
                            ge.pitch_index = pt_idx.value();
                            ge.mute = (mu.value() != 0u);
                            mdata.groups.push_back(std::move(ge));
                        }
                    }
                    // groupGUIDs
                    if (ok) {
                        auto gg_cnt = r.read_u32();
                        if (!gg_cnt || gg_cnt.value() > 512u) {
                            ok = false;
                        } else {
                            for (uint32_t i = 0; i < gg_cnt.value(); ++i) {
                                auto gb = r.read_bytes(16u);
                                if (!gb) {
                                    ok = false;
                                    break;
                                }
                                if (i < mdata.groups.size()) {
                                    std::memcpy(mdata.groups[i].guid.data(), gb.value().data(), 16u);
                                }
                            }
                        }
                    }
                    // effects
                    if (ok) {
                        auto ecnt = r.read_u32();
                        if (!ecnt || ecnt.value() > 1024u) {
                            ok = false;
                        } else {
                            for (uint32_t i = 0; i < ecnt.value(); ++i) {
                                if (!r.skip(20u)) {
                                    ok = false;
                                    break;
                                }
                                (void)r.read_u8(); // bypass
                                (void)r.align(4u);
                                auto pcnt = r.read_u32();
                                if (!pcnt || pcnt.value() > 512u ||
                                    !r.skip(static_cast<size_t>(pcnt.value()) * 4u)) {
                                    ok = false;
                                    break;
                                }
                            }
                        }
                    }
                    // effectGUIDs + numSideChainBuffers
                    if (ok) {
                        auto eg_cnt = r.read_u32();
                        if (!eg_cnt || eg_cnt.value() > 1024u ||
                            !r.skip(static_cast<size_t>(eg_cnt.value()) * 16u) ||
                            !r.read_u32()) {
                            ok = false;
                        }
                    }
                    // snapshots
                    size_t start_snap_idx = 0u;
                    if (start_snap_pp.path_id != 0) {
                        for (size_t i = 0; i < snap_pptrs.size(); ++i) {
                            if (snap_pptrs[i].file_id == start_snap_pp.file_id &&
                                snap_pptrs[i].path_id == start_snap_pp.path_id) {
                                start_snap_idx = i;
                                break;
                            }
                        }
                    }
                    if (ok) {
                        auto scnt = r.read_u32();
                        if (!scnt || scnt.value() > 256u) {
                            ok = false;
                        } else {
                            for (uint32_t i = 0; i < scnt.value(); ++i) {
                                if (!r.read_u32()) { // nameHash
                                    ok = false;
                                    break;
                                }
                                auto vcnt = r.read_u32();
                                if (!vcnt || vcnt.value() > 4096u) {
                                    ok = false;
                                    break;
                                }
                                std::vector<float> vals;
                                if (i == start_snap_idx) vals.reserve(vcnt.value());
                                for (uint32_t vi = 0; vi < vcnt.value(); ++vi) {
                                    auto fv = r.read_f32();
                                    if (!fv) {
                                        ok = false;
                                        break;
                                    }
                                    if (i == start_snap_idx) vals.push_back(fv.value());
                                }
                                if (!ok) break;
                                if (i == start_snap_idx) {
                                    mdata.default_values = std::move(vals);
                                }
                                auto tt_cnt = r.read_u32();
                                if (!tt_cnt || tt_cnt.value() > 4096u ||
                                    !r.skip(static_cast<size_t>(tt_cnt.value()) * 4u)) {
                                    ok = false;
                                    break;
                                }
                                auto ti_cnt = r.read_u32();
                                if (!ti_cnt || ti_cnt.value() > 4096u ||
                                    !r.skip(static_cast<size_t>(ti_cnt.value()) * 4u)) {
                                    ok = false;
                                    break;
                                }
                            }
                        }
                    }
                    // snapshotGUIDs
                    if (ok) {
                        auto sg_cnt = r.read_u32();
                        if (!sg_cnt || sg_cnt.value() > 256u ||
                            !r.skip(static_cast<size_t>(sg_cnt.value()) * 16u)) {
                            ok = false;
                        }
                    }
                    // groupNameBuffer (NUL-separated names aligned to 4)
                    if (ok) {
                        auto gnb_len = r.read_u32();
                        if (!gnb_len || gnb_len.value() > 65536u) {
                            ok = false;
                        } else {
                            auto gnb = r.read_bytes(gnb_len.value());
                            if (!gnb) {
                                ok = false;
                            } else {
                                (void)r.align(4u);
                                size_t gi = 0u;
                                size_t pos = 0u;
                                const auto buf = gnb.value();
                                while (gi < mdata.groups.size() && pos < buf.size()) {
                                    size_t end = pos;
                                    while (end < buf.size() && buf[end] != 0u) ++end;
                                    if (end > pos) {
                                        mdata.groups[gi].name.assign(
                                            reinterpret_cast<const char*>(buf.data() + pos),
                                            end - pos);
                                    }
                                    pos = end + 1u;
                                    ++gi;
                                }
                            }
                        }
                    }
                    // snapshotNameBuffer + pluginEffectNameBuffer
                    for (int bi = 0; bi < 2 && ok; ++bi) {
                        auto blen = r.read_u32();
                        if (!blen || blen.value() > 65536u || !r.skip(blen.value())) {
                            ok = false;
                            break;
                        }
                        (void)r.align(4u);
                    }
                    // exposedParameterNames (CRC32) + exposedParameterIndices
                    if (ok && r.remaining() >= 8u) {
                        auto pn_cnt = r.read_u32();
                        std::vector<uint32_t> pnames;
                        if (pn_cnt && pn_cnt.value() <= 1024u) {
                            pnames.reserve(pn_cnt.value());
                            for (uint32_t i = 0; i < pn_cnt.value(); ++i) {
                                auto nv = r.read_u32();
                                if (!nv) {
                                    ok = false;
                                    break;
                                }
                                pnames.push_back(nv.value());
                            }
                        } else {
                            ok = false;
                        }
                        if (ok) {
                            auto pi_cnt = r.read_u32();
                            if (pi_cnt && pi_cnt.value() <= 1024u) {
                                const uint32_t n =
                                    std::min(pi_cnt.value(), static_cast<uint32_t>(pnames.size()));
                                for (uint32_t i = 0; i < pi_cnt.value(); ++i) {
                                    auto iv = r.read_u32();
                                    if (!iv) {
                                        ok = false;
                                        break;
                                    }
                                    if (i < n) {
                                        mdata.exposed_crc_to_param_index[pnames[i]] = iv.value();
                                    }
                                }
                            }
                        }
                    }
                }
                // Insert BEFORE recursing into m_MasterGroup so cyclic AudioMixerGroup ->
                // AudioMixer links bind directly into this map entry.
                auto [mit, _] = audio_mixers_.insert_or_assign(nat, std::move(mdata));
                if (master_grp_pp.path_id != 0) {
                    if (auto gref = assets_->resolve_pptr(*ref.file, master_grp_pp); gref) {
                        if (auto gnat = materialize_object(host, gref.value(), out_err, depth + 1);
                            gnat && gnat.value()) {
                            mit->second.master_group = gnat.value();
                            gnat.value()->audio_mixer_owner = nat;
                        }
                    }
                }
                // Wire parent pointers from serialized group parent indices when missing.
                for (auto& g : mit->second.groups) {
                    if (g.group_obj && !g.group_obj->audio_mixer_parent_group &&
                        g.parent_index >= 0 &&
                        static_cast<size_t>(g.parent_index) < mit->second.groups.size()) {
                        g.group_obj->audio_mixer_parent_group =
                            mit->second.groups[static_cast<size_t>(g.parent_index)].group_obj;
                    }
                }
                log_message(LogLevel::Info,
                            "[AUDIO] Materialized AudioMixer \"" + nat->name_utf8 + "\" groups=" +
                                std::to_string(mit->second.groups.size()) + " exposed=" +
                                std::to_string(mit->second.exposed_crc_to_param_index.size()));
            } else if (cid == 243) {
                // Public Unity AudioMixerGroupController / AudioMixerGroup (class_id 243).
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
                PPtr mixer_pp{};
                const bool has_mixer = read_pptr_raw(r, mixer_pp);
                if (auto gb = r.read_bytes(16u); gb) {
                    std::memcpy(nat->audio_mixer_group_guid.data(), gb.value().data(), 16u);
                    nat->audio_mixer_group_has_guid = true;
                }
                std::vector<PPtr> child_pptrs;
                if (auto ccnt = r.read_u32(); ccnt && ccnt.value() <= 256u) {
                    child_pptrs.reserve(ccnt.value());
                    for (uint32_t i = 0; i < ccnt.value(); ++i) {
                        PPtr cp{};
                        if (!read_pptr_raw(r, cp)) break;
                        child_pptrs.push_back(cp);
                    }
                }
                NativeAssetObject* mixer_nat = nullptr;
                if (has_mixer && mixer_pp.path_id != 0) {
                    if (auto mref = assets_->resolve_pptr(*ref.file, mixer_pp); mref) {
                        if (auto mn = materialize_object(host, mref.value(), out_err, depth + 1);
                            mn && mn.value()) {
                            mixer_nat = mn.value();
                            nat->audio_mixer_owner = mixer_nat;
                            if (auto mit = audio_mixers_.find(mixer_nat);
                                mit != audio_mixers_.end()) {
                                auto& md = mit->second;
                                if (std::find(md.group_objects.begin(), md.group_objects.end(),
                                              nat) == md.group_objects.end()) {
                                    md.group_objects.push_back(nat);
                                }
                                int32_t matched_idx = -1;
                                if (nat->audio_mixer_group_has_guid) {
                                    for (size_t gi = 0; gi < md.groups.size(); ++gi) {
                                        if (md.groups[gi].guid == nat->audio_mixer_group_guid) {
                                            matched_idx = static_cast<int32_t>(gi);
                                            break;
                                        }
                                    }
                                }
                                if (matched_idx < 0 && !nat->name_utf8.empty()) {
                                    for (size_t gi = 0; gi < md.groups.size(); ++gi) {
                                        if (md.groups[gi].group_obj == nullptr &&
                                            md.groups[gi].name == nat->name_utf8) {
                                            matched_idx = static_cast<int32_t>(gi);
                                            break;
                                        }
                                    }
                                }
                                if (matched_idx >= 0) {
                                    nat->audio_mixer_group_index = matched_idx;
                                    md.groups[static_cast<size_t>(matched_idx)].group_obj = nat;
                                }
                            }
                        }
                    }
                }
                for (const auto& cp : child_pptrs) {
                    if (cp.path_id == 0) continue;
                    if (auto cref = assets_->resolve_pptr(*ref.file, cp); cref) {
                        if (auto cn = materialize_object(host, cref.value(), out_err, depth + 1);
                            cn && cn.value()) {
                            cn.value()->audio_mixer_parent_group = nat;
                            if (mixer_nat && !cn.value()->audio_mixer_owner) {
                                cn.value()->audio_mixer_owner = mixer_nat;
                            }
                        }
                    }
                }
            } else if (cid == 82) {
                // Public Unity AudioSource (class_id 82). Guard optional trailing fields so
                // compact test fixtures (m_GameObject + m_Enabled) preserve default properties.
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                PPtr go_pp{};
                if (read_pptr_raw(r, go_pp) && go_pp.path_id != 0) {
                    if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pp); go_ref) {
                        if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                               depth + 1, clone_cache);
                            go_nat && go_nat.value()) {
                            nat->owner_go = go_nat.value();
                        }
                    }
                }
                if (auto en_r = r.read_u8(); en_r) {
                    nat->enabled = (en_r.value() != 0u);
                    (void)r.align(4u);
                }
                PPtr mixer_grp_pp{};
                if (r.remaining() >= 12u && read_pptr_raw(r, mixer_grp_pp) &&
                    mixer_grp_pp.path_id != 0) {
                    if (auto gref = assets_->resolve_pptr(*ref.file, mixer_grp_pp); gref) {
                        if (auto gnat =
                                materialize_object(host, gref.value(), out_err, depth + 1);
                            gnat && gnat.value()) {
                            nat->audio_output_mixer_group = gnat.value();
                        }
                    }
                }
                PPtr clip_pp{};
                if (r.remaining() >= 12u && read_pptr_raw(r, clip_pp) && clip_pp.path_id != 0) {
                    if (auto cref = assets_->resolve_pptr(*ref.file, clip_pp); cref) {
                        if (auto cnat =
                                materialize_object(host, cref.value(), out_err, depth + 1);
                            cnat && cnat.value()) {
                            nat->bound_clip = cnat.value();
                        }
                    }
                }
                if (r.remaining() >= 1u) {
                    (void)r.read_u8(); // m_PlayOnAwake
                    (void)r.align(4u);
                }
                if (r.remaining() >= 4u) {
                    if (auto vr = r.read_f32();
                        vr && std::isfinite(vr.value()) && vr.value() >= 0.0f &&
                        vr.value() <= 10.0f) {
                        nat->audio_volume = vr.value();
                    }
                }
                if (r.remaining() >= 4u) {
                    if (auto pr = r.read_f32();
                        pr && std::isfinite(pr.value()) && pr.value() >= -3.0f &&
                        pr.value() <= 3.0f) {
                        nat->audio_pitch = pr.value();
                    }
                }
                if (r.remaining() >= 1u) {
                    if (auto lr = r.read_u8(); lr) nat->audio_loop = (lr.value() != 0u);
                }
                if (r.remaining() >= 1u) {
                    if (auto mr = r.read_u8(); mr) nat->audio_mute = (mr.value() != 0u);
                }
            } else if (cid == 329) {
                if (auto vc_r = decode_video_clip(ref.payload, ref.file->file.unity_version, be);
                    vc_r) {
                    const auto& vc = vc_r.value();
                    nat->name_utf8 = vc.name;
                    nat->name_utf16 = utf8_to_utf16_basic(vc.name);
                    nat->vc_original_path = vc.original_path;
                    nat->vc_original_path_utf16 = utf8_to_utf16_basic(vc.original_path);
                    nat->vc_source_file_key = ref.file->key;
                    nat->vc_resource_source = vc.resource_source;
                    nat->vc_resource_offset = vc.resource_offset;
                    nat->vc_resource_size = vc.resource_size;
                    nat->vc_width = vc.width;
                    nat->vc_height = vc.height;
                    nat->vc_pixel_aspect_num = vc.pixel_aspect_ratio_num;
                    nat->vc_pixel_aspect_den = vc.pixel_aspect_ratio_den;
                    nat->vc_frame_rate = vc.frame_rate;
                    nat->vc_frame_count = vc.frame_count;
                    nat->vc_srgb = vc.srgb;
                    nat->vc_audio_channels = vc.audio_channel_counts;
                    nat->vc_audio_sample_rates = vc.audio_sample_rates;
                }
            } else if (cid == 328) {
                if (auto vp_r = decode_video_player(ref.payload, ref.file->file.unity_version, be);
                    vp_r) {
                    const auto& vp = vp_r.value();
                    auto resolve_pptr_nat = [&](const PPtr& pp) -> NativeAssetObject* {
                        if (pp.path_id == 0) return nullptr;
                        if (auto pr = assets_->resolve_pptr(*ref.file, pp); pr) {
                            if (auto pnat = materialize_object(host, pr.value(), out_err,
                                                               depth + 1, clone_cache);
                                pnat && pnat.value()) {
                                return pnat.value();
                            }
                        }
                        return nullptr;
                    };
                    if (auto* go = resolve_pptr_nat(vp.game_object)) nat->owner_go = go;
                    nat->enabled = vp.enabled;
                    nat->vp_clip = resolve_pptr_nat(vp.video_clip);
                    nat->vp_target_camera_alpha = vp.target_camera_alpha;
                    nat->vp_target_camera = resolve_pptr_nat(vp.target_camera);
                    nat->vp_target_texture = resolve_pptr_nat(vp.target_texture);
                    nat->vp_target_material_renderer = resolve_pptr_nat(vp.target_material_renderer);
                    nat->vp_target_material_property = vp.target_material_property.empty()
                                                           ? std::string("_MainTex")
                                                           : vp.target_material_property;
                    nat->vp_target_material_property_utf16 =
                        utf8_to_utf16_basic(nat->vp_target_material_property);
                    nat->vp_render_mode = vp.render_mode;
                    nat->vp_aspect_ratio = vp.aspect_ratio;
                    nat->vp_data_source = vp.data_source;
                    nat->vp_playback_speed = vp.playback_speed;
                    nat->vp_audio_output_mode = vp.audio_output_mode;
                    if (!vp.target_audio_sources.empty()) {
                        nat->vp_target_audio_source = resolve_pptr_nat(vp.target_audio_sources[0]);
                    }
                    if (!vp.direct_audio_volumes.empty()) {
                        nat->vp_direct_volume = vp.direct_audio_volumes[0];
                    }
                    nat->vp_url = vp.url;
                    nat->vp_url_utf16 = utf8_to_utf16_basic(vp.url);
                    if (!vp.enabled_audio_tracks.empty()) {
                        nat->vp_audio_track_enabled = (vp.enabled_audio_tracks[0] != 0u);
                    }
                    if (!vp.direct_audio_mutes.empty()) {
                        nat->vp_direct_mute = (vp.direct_audio_mutes[0] != 0u);
                    }
                    nat->vp_controlled_audio_track_count = vp.controlled_audio_track_count;
                    nat->vp_play_on_awake = vp.play_on_awake;
                    nat->vp_skip_on_drop = vp.skip_on_drop;
                    nat->vp_loop = vp.looping;
                    nat->vp_wait_for_first_frame = vp.wait_for_first_frame;
                    if (nat->vp_clip) {
                        nat->vp_width = nat->vp_clip->vc_width;
                        nat->vp_height = nat->vp_clip->vc_height;
                        nat->vp_frame_count = nat->vp_clip->vc_frame_count;
                        nat->vp_frame_rate = static_cast<float>(nat->vp_clip->vc_frame_rate);
                        nat->vp_length = (nat->vp_clip->vc_frame_rate > 0.0)
                                             ? (static_cast<double>(nat->vp_clip->vc_frame_count) /
                                                nat->vp_clip->vc_frame_rate)
                                             : 0.0;
                        nat->vp_audio_track_count =
                            static_cast<uint16_t>(nat->vp_clip->vc_audio_channels.size());
                    }
                }
            } else if (cid == 83) {
                if (auto am_r = decode_audio_clip_meta(ref.payload, be); am_r) {
                    const auto& am = am_r.value();
                    nat->name_utf8 = am.name;
                    nat->name_utf16 = utf8_to_utf16_basic(am.name);
                    nat->audio_length = am.length_seconds;
                    nat->audio_channels = am.channels;
                    nat->audio_frequency = am.frequency;
                    nat->audio_samples =
                        (am.frequency > 0 && am.length_seconds > 0.0f)
                            ? static_cast<int32_t>(
                                  std::llround(static_cast<double>(am.frequency) *
                                               static_cast<double>(am.length_seconds)))
                            : 0;
                    nat->audio_source_file_key = ref.file->key;
                    nat->audio_resource_source = am.resource_source;
                    nat->audio_resource_offset = am.resource_offset;
                    nat->audio_resource_size = am.resource_size;
                }
            } else if (cid == 128) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
            } else if (cid == 84) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
                nat->rt_width = 1280;
                nat->rt_height = 720;
            } else if (cid == 28) {
                if (auto tm_r = decode_texture2d_meta(ref.payload, ref.file->file.unity_version, be);
                    tm_r) {
                    const auto& tm = tm_r.value();
                    nat->name_utf8 = tm.name;
                    nat->name_utf16 = utf8_to_utf16_basic(tm.name);
                    nat->rt_width = tm.width;
                    nat->rt_height = tm.height;
                    nat->tex_unity_format = tm.texture_format;
                }
            } else if (cid == 213) {
                if (auto sp_r = decode_sprite(ref.payload, be); sp_r) {
                    const auto& sp = sp_r.value();
                    nat->name_utf8 = sp.name;
                    nat->name_utf16 = utf8_to_utf16_basic(sp.name);
                    nat->sprite_rect = sp.rect;
                    nat->sprite_border = sp.border;
                    nat->sprite_pivot = sp.pivot;
                    nat->sprite_pixels_to_units =
                        sp.pixels_to_units > 0.0f ? sp.pixels_to_units : 100.0f;
                    auto attach_sprite_tex = [&](const LoadedSerializedFile& owner_sf,
                                                 const PPtr& tex_pptr) {
                        if (tex_pptr.path_id == 0) return;
                        if (auto tref = assets_->resolve_pptr(owner_sf, tex_pptr);
                            tref && tref.value().file && tref.value().object &&
                            tref.value().object->class_id == 28) {
                            nat->sprite_tex_file_key = tref.value().file->key;
                            nat->sprite_tex_path_id = tref.value().object->path_id;
                            if (auto tm_r = decode_texture2d_meta(
                                    tref.value().payload, tref.value().file->file.unity_version,
                                    tref.value().file->file.header.big_endian);
                                tm_r) {
                                nat->sprite_tex_w =
                                    static_cast<uint32_t>(std::max(0, tm_r.value().width));
                                nat->sprite_tex_h =
                                    static_cast<uint32_t>(std::max(0, tm_r.value().height));
                            }
                            if (auto tnat = materialize_object(host, tref.value(), out_err,
                                                               depth + 1);
                                tnat && tnat.value()) {
                                nat->sprite_texture = tnat.value();
                            }
                        }
                    };
                    if (sp.texture.path_id != 0) {
                        attach_sprite_tex(*ref.file, sp.texture);
                    } else if (sp.sprite_atlas.path_id != 0) {
                        if (auto aref = assets_->resolve_pptr(*ref.file, sp.sprite_atlas);
                            aref && aref.value().file && aref.value().object &&
                            aref.value().object->class_id == 687078895) {
                            if (auto atlas_r = decode_sprite_atlas(
                                    aref.value().payload, aref.value().file->file.unity_version,
                                    aref.value().file->file.header.big_endian);
                                atlas_r) {
                                const auto& atlas = atlas_r.value();
                                const SpriteAtlasData* matched = nullptr;
                                for (const auto& [rdk, sdata] : atlas.render_data_map) {
                                    if (rdk == sp.render_data_key) {
                                        matched = &sdata;
                                        break;
                                    }
                                }
                                if (!matched) {
                                    for (size_t i = 0; i < atlas.packed_sprite_names.size() &&
                                                       i < atlas.render_data_map.size();
                                         ++i) {
                                        if (atlas.packed_sprite_names[i] == sp.name) {
                                            matched = &atlas.render_data_map[i].second;
                                            break;
                                        }
                                    }
                                }
                                if (matched && matched->texture.path_id != 0) {
                                    nat->sprite_rect = matched->texture_rect;
                                    attach_sprite_tex(*aref.value().file, matched->texture);
                                }
                            }
                        }
                    }
                }
            } else if (cid == 225) {
                if (auto cg_r = decode_canvas_group(ref.payload, be); cg_r) {
                    const auto& cg = cg_r.value();
                    nat->enabled = cg.enabled;
                    nat->canvas_alpha = cg.alpha;
                    nat->canvas_interactable = cg.interactable;
                    nat->canvas_blocks_raycasts = cg.blocks_raycasts;
                    nat->canvas_ignore_parent_groups = cg.ignore_parent_groups;
                }
            } else if (cid == 23) {
                if (auto mr_r = decode_mesh_renderer(ref.payload, ref.file->file.unity_version, be);
                    mr_r) {
                    const auto& mr = mr_r.value();
                    nat->enabled = mr.enabled;
                    nat->renderer_enabled = mr.enabled;
                    nat->sorting_layer_id = mr.sorting_layer_id;
                    nat->sorting_order = static_cast<int32_t>(mr.sorting_order);
                    if (mr.game_object.path_id != 0) {
                        if (auto go_ref = assets_->resolve_pptr(*ref.file, mr.game_object); go_ref) {
                            if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                go_nat && go_nat.value()) {
                                nat->owner_go = go_nat.value();
                            }
                        }
                    }
                    for (const auto& mp : mr.materials) {
                        if (mp.path_id == 0) continue;
                        if (auto m_ref = assets_->resolve_pptr(*ref.file, mp); m_ref) {
                            if (auto m_nat =
                                    materialize_object(host, m_ref.value(), out_err, depth + 1);
                                m_nat && m_nat.value()) {
                                nat->renderer_materials.push_back(m_nat.value());
                            }
                        }
                    }
                } else {
                    BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                    auto fid_r = r.read_i32();
                    auto pid_r = r.read_i64();
                    if (fid_r && pid_r && pid_r.value() != 0) {
                        const PPtr go_pptr{fid_r.value(), pid_r.value()};
                        if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pptr); go_ref) {
                            if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                go_nat && go_nat.value()) {
                                nat->owner_go = go_nat.value();
                            }
                        }
                    }
                }
            } else if (cid == 33) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                auto fid_r = r.read_i32();
                auto pid_r = r.read_i64();
                if (fid_r && pid_r && pid_r.value() != 0) {
                    const PPtr go_pptr{fid_r.value(), pid_r.value()};
                    if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pptr); go_ref) {
                        if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                               depth + 1, clone_cache);
                            go_nat && go_nat.value()) {
                            nat->owner_go = go_nat.value();
                        }
                    }
                }
                auto mfid_r = r.read_i32();
                auto mpid_r = r.read_i64();
                if (mfid_r && mpid_r && mpid_r.value() != 0) {
                    const PPtr mesh_pptr{mfid_r.value(), mpid_r.value()};
                    if (auto m_ref = assets_->resolve_pptr(*ref.file, mesh_pptr); m_ref) {
                        if (auto m_nat = materialize_object(host, m_ref.value(), out_err,
                                                            depth + 1, clone_cache);
                            m_nat && m_nat.value()) {
                            nat->mesh_filter_mesh = m_nat.value();
                        }
                    } else if (mesh_pptr.file_id > 0) {
                        // Synthesize standard mathematical Unity built-in primitive meshes when
                        // MeshFilter references unity default resources (clean-room geometry).
                        const size_t ext_idx = static_cast<size_t>(mesh_pptr.file_id - 1);
                        std::string ext_low;
                        if (ext_idx < ref.file->file.externals.size()) {
                            ext_low = ref.file->file.externals[ext_idx].path_name;
                            std::transform(ext_low.begin(), ext_low.end(), ext_low.begin(),
                                           [](unsigned char c) {
                                               return static_cast<char>(std::tolower(c));
                                           });
                        }
                        const bool is_builtin_res =
                            ext_low.find("unity default resources") != std::string::npos ||
                            ext_low.find("unity_builtin_extra") != std::string::npos;
                        const int64_t bpid = mesh_pptr.path_id;
                        if (is_builtin_res &&
                            (bpid == 10210 || bpid == 10209 || bpid == 10202 || bpid == 10207)) {
                            auto bit = builtin_meshes_.find(bpid);
                            NativeAssetObject* bmesh = nullptr;
                            if (bit != builtin_meshes_.end()) {
                                bmesh = bit->second;
                            } else {
                                std::string bname = "BuiltinMesh";
                                NativeMeshData bmd{};
                                if (bpid == 10210) {
                                    // Built-in Quad: 1x1 on XY facing -Z, UVs [0,1]^2.
                                    bname = "Quad";
                                    bmd.positions = {
                                        Vec3{-0.5f, -0.5f, 0.0f}, Vec3{0.5f, -0.5f, 0.0f},
                                        Vec3{-0.5f, 0.5f, 0.0f},  Vec3{0.5f, 0.5f, 0.0f},
                                    };
                                    bmd.uvs = {
                                        Vec2{0.0f, 0.0f}, Vec2{1.0f, 0.0f},
                                        Vec2{0.0f, 1.0f}, Vec2{1.0f, 1.0f},
                                    };
                                    bmd.indices = {0u, 2u, 3u, 0u, 3u, 1u};
                                } else if (bpid == 10209) {
                                    // Built-in Plane: 10x10 on XZ facing +Y (4x4 subdivided grid).
                                    bname = "Plane";
                                    constexpr int kDiv = 4;
                                    for (int iz = 0; iz <= kDiv; ++iz) {
                                        const float tz = static_cast<float>(iz) / kDiv;
                                        const float z = -5.0f + 10.0f * tz;
                                        for (int ix = 0; ix <= kDiv; ++ix) {
                                            const float tx = static_cast<float>(ix) / kDiv;
                                            const float x = -5.0f + 10.0f * tx;
                                            bmd.positions.push_back(Vec3{x, 0.0f, z});
                                            bmd.uvs.push_back(Vec2{1.0f - tx, 1.0f - tz});
                                        }
                                    }
                                    const uint32_t stride = kDiv + 1;
                                    for (uint32_t iz = 0; iz < kDiv; ++iz) {
                                        for (uint32_t ix = 0; ix < kDiv; ++ix) {
                                            const uint32_t a = iz * stride + ix;
                                            const uint32_t b = a + 1u;
                                            const uint32_t c = (iz + 1u) * stride + ix;
                                            const uint32_t d = c + 1u;
                                            bmd.indices.push_back(a);
                                            bmd.indices.push_back(c);
                                            bmd.indices.push_back(d);
                                            bmd.indices.push_back(a);
                                            bmd.indices.push_back(d);
                                            bmd.indices.push_back(b);
                                        }
                                    }
                                } else if (bpid == 10202) {
                                    // Built-in Cube: 1x1x1 centered at origin.
                                    bname = "Cube";
                                    const auto add_face = [&](Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3) {
                                        const uint32_t base =
                                            static_cast<uint32_t>(bmd.positions.size());
                                        bmd.positions.push_back(p0);
                                        bmd.positions.push_back(p1);
                                        bmd.positions.push_back(p2);
                                        bmd.positions.push_back(p3);
                                        bmd.uvs.push_back(Vec2{0.0f, 0.0f});
                                        bmd.uvs.push_back(Vec2{1.0f, 0.0f});
                                        bmd.uvs.push_back(Vec2{0.0f, 1.0f});
                                        bmd.uvs.push_back(Vec2{1.0f, 1.0f});
                                        bmd.indices.push_back(base + 0u);
                                        bmd.indices.push_back(base + 2u);
                                        bmd.indices.push_back(base + 3u);
                                        bmd.indices.push_back(base + 0u);
                                        bmd.indices.push_back(base + 3u);
                                        bmd.indices.push_back(base + 1u);
                                    };
                                    add_face({-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f},
                                             {-0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, -0.5f});
                                    add_face({0.5f, -0.5f, 0.5f}, {-0.5f, -0.5f, 0.5f},
                                             {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f});
                                    add_face({-0.5f, -0.5f, 0.5f}, {-0.5f, -0.5f, -0.5f},
                                             {-0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, -0.5f});
                                    add_face({0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, 0.5f},
                                             {0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, 0.5f});
                                    add_face({-0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, -0.5f},
                                             {-0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f});
                                    add_face({-0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, 0.5f},
                                             {-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f});
                                } else if (bpid == 10207) {
                                    // Built-in Sphere: radius 0.5 UV sphere.
                                    bname = "Sphere";
                                    constexpr int kRings = 12;
                                    constexpr int kSegs = 20;
                                    constexpr float kPi = 3.14159265358979323846f;
                                    for (int r = 0; r <= kRings; ++r) {
                                        const float v = static_cast<float>(r) / kRings;
                                        const float phi = v * kPi;
                                        const float y = 0.5f * std::cos(phi);
                                        const float rad = 0.5f * std::sin(phi);
                                        for (int s = 0; s <= kSegs; ++s) {
                                            const float u = static_cast<float>(s) / kSegs;
                                            const float theta = u * 2.0f * kPi;
                                            bmd.positions.push_back(
                                                Vec3{rad * std::cos(theta), y,
                                                     rad * std::sin(theta)});
                                            bmd.uvs.push_back(Vec2{u, 1.0f - v});
                                        }
                                    }
                                    const uint32_t stride = kSegs + 1;
                                    for (uint32_t r = 0; r < kRings; ++r) {
                                        for (uint32_t s = 0; s < kSegs; ++s) {
                                            const uint32_t a = r * stride + s;
                                            const uint32_t b = a + 1u;
                                            const uint32_t c = (r + 1u) * stride + s;
                                            const uint32_t d = c + 1u;
                                            bmd.indices.push_back(a);
                                            bmd.indices.push_back(b);
                                            bmd.indices.push_back(d);
                                            bmd.indices.push_back(a);
                                            bmd.indices.push_back(d);
                                            bmd.indices.push_back(c);
                                        }
                                    }
                                }
                                if (!bmd.positions.empty() && bmd.indices.size() >= 3u) {
                                    bmd.sub_meshes.emplace_back(
                                        0u, static_cast<uint32_t>(bmd.indices.size()));
                                    proscenia_vm_object_t m_vm = PROSCENIA_VM_HANDLE_NULL;
                                    if (cls_mesh_ != PROSCENIA_VM_HANDLE_NULL && host &&
                                        host->vtable->create_object) {
                                        (void)host->vtable->create_object(host, cls_mesh_, &m_vm,
                                                                          out_err);
                                    }
                                    bmesh = attach_native(host, m_vm, 43, bname);
                                    meshes_[bmesh] = std::move(bmd);
                                    builtin_meshes_[bpid] = bmesh;
                                }
                            }
                            if (bmesh) nat->mesh_filter_mesh = bmesh;
                        }
                    }
                }
            } else if (cid == 43) {
                if (auto m_r = decode_mesh(ref.payload, ref.file->file.unity_version, be); m_r) {
                    const auto& ma = m_r.value();
                    if (!ma.name.empty()) nat->name_utf8 = ma.name;
                    std::vector<uint8_t> streamed_vb;
                    std::span<const uint8_t> vb = ma.inline_vertex_data;
                    if (vb.empty() && !ma.stream_data.path.empty() && ma.stream_data.size > 0u) {
                        auto slice_r = assets_->read_stream_slice(
                            ma.stream_data.path, ma.stream_data.offset, ma.stream_data.size);
                        if (!slice_r && slice_r.error().code == ErrorCode::NotFound) {
                            slice_r = assets_->read_stream_slice(
                                ref.file->key + ".resS", ma.stream_data.offset, ma.stream_data.size);
                        }
                        if (slice_r) {
                            streamed_vb = std::move(slice_r.value());
                            vb = streamed_vb;
                        }
                    }
                    if (!vb.empty()) {
                        NativeMeshData md{};
                        unpack_mesh_asset_geometry(ma, vb, ref.file->file.unity_version,
                                                   md.positions, md.uvs, md.colors, md.indices,
                                                   &md.sub_meshes);
                        if (!md.positions.empty() && md.indices.size() >= 3u) {
                            meshes_[nat] = std::move(md);
                        }
                    }
                }
            } else if (cid == 20) {
                if (auto cm_r = decode_camera(ref.payload, ref.file->file.unity_version, be);
                    cm_r) {
                    const auto& cm = cm_r.value();
                    nat->enabled = cm.enabled;
                    nat->cam_clear_flags = static_cast<int32_t>(cm.clear_flags);
                    nat->cam_bg_color = cm.background_color;
                    nat->cam_rect = cm.normalized_viewport;
                    nat->cam_near = cm.near_clip;
                    nat->cam_far = cm.far_clip;
                    nat->cam_fov = cm.field_of_view;
                    nat->cam_ortho = cm.orthographic;
                    nat->cam_ortho_size = cm.orthographic_size;
                    nat->cam_depth = cm.depth;
                    nat->cam_culling_mask = static_cast<int32_t>(cm.culling_mask);
                    if (cm.target_texture.path_id != 0) {
                        if (auto rt_ref = assets_->resolve_pptr(*ref.file, cm.target_texture);
                            rt_ref) {
                            if (auto rt_nat = materialize_object(host, rt_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                rt_nat && rt_nat.value()) {
                                nat->cam_target_texture = rt_nat.value();
                            }
                        }
                    }
                    if (cm.game_object.path_id != 0) {
                        if (auto go_ref = assets_->resolve_pptr(*ref.file, cm.game_object);
                            go_ref) {
                            if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                go_nat && go_nat.value()) {
                                nat->owner_go = go_nat.value();
                            }
                        }
                    }
                }
            } else if (cid == 223) {
                if (auto cv_r = decode_canvas(ref.payload, ref.file->file.unity_version, be);
                    cv_r) {
                    const auto& cv = cv_r.value();
                    nat->enabled = cv.enabled;
                    nat->canvas_render_mode = cv.render_mode;
                    nat->canvas_plane_distance = cv.plane_distance;
                    nat->canvas_override_sorting = cv.override_sorting;
                    nat->canvas_sorting_layer_id = cv.sorting_layer_id;
                    nat->canvas_sorting_order = static_cast<int32_t>(cv.sorting_order);
                    if (cv.camera.path_id != 0) {
                        if (auto cam_ref = assets_->resolve_pptr(*ref.file, cv.camera); cam_ref) {
                            if (auto cam_nat = materialize_object(host, cam_ref.value(), out_err,
                                                                  depth + 1, clone_cache);
                                cam_nat && cam_nat.value()) {
                                nat->canvas_world_camera = cam_nat.value();
                            }
                        }
                    }
                }
            } else if (cid == 212) {
                if (auto sr_r = decode_sprite_renderer(ref.payload, ref.file->file.unity_version,
                                                       be);
                    sr_r) {
                    const auto& sr = sr_r.value();
                    nat->enabled = sr.enabled;
                    nat->renderer_enabled = sr.enabled;
                    nat->sorting_layer_id = sr.sorting_layer_id;
                    nat->sorting_order = static_cast<int32_t>(sr.sorting_order);
                    nat->sr_color = sr.color;
                    nat->sr_flip_x = sr.flip_x;
                    nat->sr_flip_y = sr.flip_y;
                    nat->sr_draw_mode = sr.draw_mode;
                    nat->sr_mask_interaction = sr.mask_interaction;
                    if (sr.draw_mode != 0 && sr.size.x > 0.0f && sr.size.y > 0.0f) {
                        nat->sr_size = sr.size;
                        nat->sr_has_size = true;
                    }
                    for (const auto& mp : sr.materials) {
                        if (mp.path_id == 0) continue;
                        if (auto m_ref = assets_->resolve_pptr(*ref.file, mp); m_ref) {
                            if (auto m_nat =
                                    materialize_object(host, m_ref.value(), out_err, depth + 1);
                                m_nat && m_nat.value()) {
                                nat->renderer_materials.push_back(m_nat.value());
                            }
                        }
                    }
                    if (sr.game_object.path_id != 0) {
                        if (auto go_ref = assets_->resolve_pptr(*ref.file, sr.game_object);
                            go_ref) {
                            if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                go_nat && go_nat.value()) {
                                nat->owner_go = go_nat.value();
                            }
                        }
                    }
                    if (sr.sprite.path_id != 0) {
                        if (auto sp_ref = assets_->resolve_pptr(*ref.file, sr.sprite); sp_ref) {
                            if (auto sp_nat =
                                    materialize_object(host, sp_ref.value(), out_err, depth + 1);
                                sp_nat && sp_nat.value()) {
                                nat->sr_sprite = sp_nat.value();
                            }
                        } else {
                            // Built-in Unity white sprite PPtr (e.g. unity_builtin_extra Square)
                            // intentionally unbundled per clean-room policy; render solid tinted quad.
                            nat->sr_builtin_white_sprite = true;
                        }
                    }
                }
            } else if (cid == 320) {
                // Public Unity PlayableDirector (class_id 320):
                // m_GameObject(PPtr), m_Enabled(u8, align4), m_PlayableAsset(PPtr),
                // m_InitialState(i32: 0=Paused, 1=Playing), m_WrapMode(i32),
                // m_DirectorUpdateMode(i32), m_InitialTime(f64).
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                auto fid_r = r.read_i32();
                auto pid_r = r.read_i64();
                auto en_r = r.read_u8();
                if (fid_r && pid_r && pid_r.value() != 0) {
                    const PPtr go_pptr{fid_r.value(), pid_r.value()};
                    if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pptr); go_ref) {
                        if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                               depth + 1, clone_cache);
                            go_nat && go_nat.value()) {
                            nat->owner_go = go_nat.value();
                        }
                    }
                }
                if (en_r) nat->enabled = (en_r.value() != 0);
                if (r.align(4u) && r.remaining() >= 24u) {
                    auto pa_fid = r.read_i32();
                    auto pa_pid = r.read_i64();
                    auto init_st = r.read_i32();
                    auto wrap_m = r.read_i32();
                    auto upd_m = r.read_i32();
                    if (pa_fid && pa_pid && pa_pid.value() != 0) {
                        if (auto pa_ref = assets_->resolve_pptr(*ref.file,
                                                                PPtr{pa_fid.value(), pa_pid.value()});
                            pa_ref) {
                            if (auto pa_nat = materialize_object(host, pa_ref.value(), out_err,
                                                                   depth + 1);
                                pa_nat && pa_nat.value()) {
                                nat->pd_playable_asset = pa_nat.value();
                            }
                        }
                    }
                    if (init_st) nat->pd_play_on_awake = (init_st.value() != 0);
                    if (wrap_m) nat->pd_wrap_mode = wrap_m.value();
                    if (upd_m) nat->pd_time_update_mode = upd_m.value();
                    if (r.remaining() >= 8u) {
                        if (auto it_bits = r.read_u64()) {
                            double itime = 0.0;
                            const uint64_t b = it_bits.value();
                            std::memcpy(&itime, &b, sizeof(double));
                            if (std::isfinite(itime)) nat->pd_initial_time = itime;
                        }
                    }
                    // Public Unity PlayableDirector m_SceneBindings: vector<{PPtr key, PPtr value}>.
                    // Key is the shared TrackAsset inside m_PlayableAsset (no clone_cache);
                    // Value is the bound scene/prefab Animator or GameObject (uses clone_cache).
                    if (r.remaining() >= 4u) {
                        auto sb_cnt = r.read_u32();
                        if (sb_cnt && sb_cnt.value() <= 512u &&
                            r.remaining() >= static_cast<size_t>(sb_cnt.value()) * 24u) {
                            auto& bindings = pd_scene_bindings_[nat];
                            bindings.clear();
                            bindings.reserve(sb_cnt.value());
                            for (uint32_t bi = 0; bi < sb_cnt.value(); ++bi) {
                                PPtr key_pp{}, val_pp{};
                                if (!read_pptr_raw(r, key_pp) || !read_pptr_raw(r, val_pp)) {
                                    break;
                                }
                                NativeAssetObject* key_nat = nullptr;
                                NativeAssetObject* val_nat = nullptr;
                                if (key_pp.path_id != 0) {
                                    if (auto kref = assets_->resolve_pptr(*ref.file, key_pp);
                                        kref) {
                                        if (auto kn = materialize_object(host, kref.value(),
                                                                         out_err, depth + 1);
                                            kn && kn.value()) {
                                            key_nat = kn.value();
                                        }
                                    }
                                }
                                if (val_pp.path_id != 0) {
                                    if (auto vref = assets_->resolve_pptr(*ref.file, val_pp);
                                        vref) {
                                        if (auto vn = materialize_object(host, vref.value(),
                                                                         out_err, depth + 1,
                                                                         clone_cache);
                                            vn && vn.value()) {
                                            val_nat = vn.value();
                                        }
                                    }
                                }
                                if (key_nat || val_nat) {
                                    bindings.push_back(DirectorSceneBinding{key_nat, val_nat});
                                }
                            }
                        }
                    }
                    // Public Unity PlayableDirector m_ExposedReferences (ExposedReferenceTable):
                    // map<PropertyName(aligned string), PPtr<Object>>.
                    if (r.remaining() >= 4u) {
                        auto er_cnt = r.read_u32();
                        if (er_cnt && er_cnt.value() <= 512u) {
                            auto& exp_refs = pd_exposed_references_[nat];
                            exp_refs.clear();
                            exp_refs.reserve(er_cnt.value());
                            for (uint32_t ei = 0; ei < er_cnt.value(); ++ei) {
                                auto exp_name = r.read_aligned_string();
                                PPtr val_pp{};
                                if (!exp_name || !read_pptr_raw(r, val_pp)) {
                                    break;
                                }
                                NativeAssetObject* val_nat = nullptr;
                                if (val_pp.path_id != 0) {
                                    if (auto vref = assets_->resolve_pptr(*ref.file, val_pp);
                                        vref) {
                                        if (auto vn = materialize_object(host, vref.value(),
                                                                         out_err, depth + 1,
                                                                         clone_cache);
                                            vn && vn.value()) {
                                            val_nat = vn.value();
                                        }
                                    }
                                }
                                const int32_t exp_id =
                                    exp_name.value().empty()
                                        ? 0
                                        : static_cast<int32_t>(unity_crc32(exp_name.value()));
                                if (exp_id != 0) {
                                    exp_refs.push_back(DirectorExposedReference{exp_id, val_nat});
                                }
                            }
                        }
                    }
                }
            } else if (cid == 331) {
                if (auto sm_r = decode_sprite_mask(ref.payload, ref.file->file.unity_version, be);
                    sm_r) {
                    const auto& sm = sm_r.value();
                    nat->enabled = sm.enabled;
                    nat->renderer_enabled = sm.enabled;
                    nat->sm_alpha_cutoff = sm.alpha_cutoff;
                    nat->sm_custom_range = sm.is_custom_range_active;
                    nat->sm_front_sorting_layer_id = sm.front_sorting_layer_id;
                    nat->sm_back_sorting_layer_id = sm.back_sorting_layer_id;
                    nat->sm_front_sorting_order = static_cast<int32_t>(sm.front_sorting_order);
                    nat->sm_back_sorting_order = static_cast<int32_t>(sm.back_sorting_order);
                    if (sm.game_object.path_id != 0) {
                        if (auto go_ref = assets_->resolve_pptr(*ref.file, sm.game_object);
                            go_ref) {
                            if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                go_nat && go_nat.value()) {
                                nat->owner_go = go_nat.value();
                            }
                        }
                    }
                    if (sm.sprite.path_id != 0) {
                        if (auto sp_ref = assets_->resolve_pptr(*ref.file, sm.sprite); sp_ref) {
                            if (auto sp_nat =
                                    materialize_object(host, sp_ref.value(), out_err, depth + 1);
                                sp_nat && sp_nat.value()) {
                                nat->sr_sprite = sp_nat.value();
                            }
                        } else {
                            nat->sr_builtin_white_sprite = true;
                        }
                    }
                }
            } else if (cid == 74) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                NativeAnimClipData clip{};
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
                if (auto leg = r.read_u8(); leg) clip.legacy = (leg.value() != 0);
                (void)r.read_u8(); // m_Compressed
                (void)r.read_u8(); // m_UseHighQualityCurve
                (void)r.align(4u);
                bool hdr_ok = true;
                for (int ci = 0; ci < 7; ++ci) {
                    auto cnt = r.read_u32();
                    if (!cnt || cnt.value() != 0u) {
                        hdr_ok = false;
                        break;
                    }
                }
                if (hdr_ok) {
                    if (auto sr_r = r.read_f32(); sr_r && sr_r.value() > 0.0f) {
                        clip.sample_rate = sr_r.value();
                    }
                    // Parse Unity ClipMuscleConstant + AnimationClipBindingConstant when
                    // legacy curve arrays are empty (standard Mecanim / Live2D clips).
                    (void)r.read_i32(); // m_WrapMode
                    (void)r.skip(24u);  // m_Bounds
                    // m_MuscleClipSize is the runtime in-memory ClipMuscleConstant allocation size
                    // (can exceed serialized payload size on compact clips), so validate against
                    // actual remaining bytes per field rather than capping msz_r by payload size.
                    if (auto msz_r = r.read_u32(); msz_r) {
                        bool mok = static_cast<bool>(
                            r.skip(40u + 12u + 16u)); // m_RootX + m_LookAtPos + m_LookAtWeight
                        auto goals_r = mok ? r.read_u32() : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                        if (goals_r && goals_r.value() <= 16u) {
                            mok = static_cast<bool>(
                                r.skip(static_cast<size_t>(goals_r.value()) * 64u));
                        } else {
                            mok = false;
                        }
                        for (int hi = 0; hi < 2 && mok; ++hi) {
                            mok = static_cast<bool>(r.skip(40u)); // m_GrabX
                            auto d_r = mok ? r.read_u32() : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                            mok = d_r && d_r.value() <= 256u &&
                                  r.skip(static_cast<size_t>(d_r.value()) * 4u + 16u);
                        }
                        auto dof_r = mok ? r.read_u32() : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                        mok = dof_r && dof_r.value() <= 1024u &&
                              r.skip(static_cast<size_t>(dof_r.value()) * 4u);
                        auto tdof_r = mok ? r.read_u32() : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                        mok = tdof_r && tdof_r.value() <= 1024u &&
                              r.skip(static_cast<size_t>(tdof_r.value()) * 12u + 4u * 40u + 12u);
                        auto sc_words_r = mok ? r.read_u32() : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                        if (mok && sc_words_r && sc_words_r.value() <= 65536u &&
                            r.remaining() >= static_cast<size_t>(sc_words_r.value()) * 4u + 4u) {
                            const size_t sc_off = r.position();
                            const size_t sc_words = sc_words_r.value();
                            (void)r.skip(sc_words * 4u);
                            auto sc_cw_r = r.read_u32();
                            clip.streamed_curve_count = sc_cw_r ? (sc_cw_r.value() & 0xFFFFu) : 0u;
                            clip.streamed_discrete_count =
                                sc_cw_r ? ((sc_cw_r.value() >> 16u) & 0xFFFFu) : 0u;
                            // Decode StreamedClip frames: [float time, u32 numKeys, (u32 idx, float[4]) * numKeys]
                            size_t wi = 0;
                            while (wi + 2u <= sc_words) {
                                uint32_t tw = 0, nk = 0;
                                std::memcpy(&tw, ref.payload.data() + sc_off + wi * 4u, 4);
                                std::memcpy(&nk, ref.payload.data() + sc_off + (wi + 1u) * 4u, 4);
                                float ft = 0.0f;
                                std::memcpy(&ft, &tw, 4);
                                wi += 2u;
                                if (nk > 4096u || wi + static_cast<size_t>(nk) * 5u > sc_words) {
                                    break;
                                }
                                NativeAnimClipData::StreamedFrame fr{};
                                fr.time = ft;
                                fr.keys.reserve(nk);
                                for (uint32_t ki = 0; ki < nk; ++ki) {
                                    NativeAnimClipData::StreamedKey sk{};
                                    std::memcpy(&sk.curve_idx,
                                                ref.payload.data() + sc_off + wi * 4u, 4);
                                    std::memcpy(sk.coeff,
                                                ref.payload.data() + sc_off + (wi + 1u) * 4u, 16);
                                    wi += 5u;
                                    fr.keys.push_back(sk);
                                }
                                clip.streamed_frames.push_back(std::move(fr));
                                if (clip.streamed_frames.size() >= 16384u) break;
                            }
                            auto dc_fc = r.read_i32();
                            auto dc_cc = r.read_u32();
                            auto dc_sr = r.read_f32();
                            auto dc_bg = r.read_f32();
                            auto dc_sc = r.read_u32();
                            if (dc_fc && dc_cc && dc_sr && dc_bg && dc_sc &&
                                dc_sc.value() <= 262144u &&
                                r.remaining() >= static_cast<size_t>(dc_sc.value()) * 4u) {
                                clip.dense_frame_count = dc_fc.value();
                                clip.dense_curve_count = dc_cc.value();
                                clip.dense_sample_rate = dc_sr.value() > 0.0f ? dc_sr.value() : 30.0f;
                                clip.dense_begin_time = dc_bg.value();
                                clip.dense_samples.resize(dc_sc.value());
                                std::memcpy(clip.dense_samples.data(),
                                            ref.payload.data() + r.position(),
                                            static_cast<size_t>(dc_sc.value()) * 4u);
                                (void)r.skip(static_cast<size_t>(dc_sc.value()) * 4u);
                                auto cc_cnt = r.read_u32();
                                if (cc_cnt && cc_cnt.value() <= 65536u &&
                                    r.remaining() >= static_cast<size_t>(cc_cnt.value()) * 4u) {
                                    clip.const_curves.resize(cc_cnt.value());
                                    std::memcpy(clip.const_curves.data(),
                                                ref.payload.data() + r.position(),
                                                static_cast<size_t>(cc_cnt.value()) * 4u);
                                    (void)r.skip(static_cast<size_t>(cc_cnt.value()) * 4u);
                                    // Unity < 2018.3 serialized Clip.m_Binding (ValueArrayConstant:
                                    // u32 count + count * 16B) immediately after m_ConstantClip
                                    // before ClipMuscleConstant.m_StartTime.
                                    const auto& ver = ref.file->file.unity_version;
                                    const bool has_clip_binding =
                                        (ver.major > 0u) &&
                                        (ver.major < 2018u || (ver.major == 2018u && ver.minor < 3u));
                                    bool clip_binding_ok = true;
                                    if (has_clip_binding) {
                                        auto b_cnt = r.read_u32();
                                        if (b_cnt && b_cnt.value() <= 65536u &&
                                            r.remaining() >=
                                                static_cast<size_t>(b_cnt.value()) * 16u) {
                                            (void)r.skip(static_cast<size_t>(b_cnt.value()) * 16u);
                                        } else {
                                            clip_binding_ok = false;
                                        }
                                    }
                                    if (!clip_binding_ok) {
                                        // Skip malformed Clip.m_Binding rather than misaligning.
                                    } else {
                                    auto t0 = r.read_f32();
                                    auto t1 = r.read_f32();
                                    if (t0) clip.start_time = t0.value();
                                    if (t1) clip.stop_time = t1.value();
                                    bool tok = static_cast<bool>(r.skip(16u));
                                    auto idx_c = tok ? r.read_u32() : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                                    tok = idx_c && idx_c.value() <= 65536u &&
                                          r.skip(static_cast<size_t>(idx_c.value()) * 4u);
                                    auto vd_c = tok ? r.read_u32() : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                                    tok = vd_c && vd_c.value() <= 65536u &&
                                          r.skip(static_cast<size_t>(vd_c.value()) * 8u);
                                    auto rp_c = tok ? r.read_u32() : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                                    tok = rp_c && rp_c.value() <= 65536u &&
                                          r.skip(static_cast<size_t>(rp_c.value()) * 4u);
                                    if (tok && r.remaining() >= 12u) {
                                        (void)r.read_u8(); // m_Mirror
                                        if (auto lt = r.read_u8(); lt) {
                                            clip.looping = (lt.value() != 0);
                                        }
                                        (void)r.skip(9u);
                                        (void)r.align(4u);
                                        auto gb_cnt = r.read_u32();
                                        if (gb_cnt && gb_cnt.value() <= 4096u &&
                                            r.remaining() >=
                                                static_cast<size_t>(gb_cnt.value()) * 28u) {
                                            clip.bindings.reserve(gb_cnt.value());
                                            for (uint32_t gi = 0; gi < gb_cnt.value(); ++gi) {
                                                NativeAnimClipData::GenericBinding gb{};
                                                auto ph = r.read_u32();
                                                auto ah = r.read_u32();
                                                PPtr sp{};
                                                const bool sok = read_pptr_raw(r, sp);
                                                auto tid = r.read_i32();
                                                auto ct = r.read_u8(); // customType
                                                auto is_pptr = r.read_u8();
                                                auto is_int = r.read_u8();
                                                (void)r.read_u8(); // isSerializeReferenceCurve
                                                if (!ph || !ah || !sok || !tid || !ct || !is_pptr ||
                                                    !is_int) {
                                                    clip.bindings.clear();
                                                    break;
                                                }
                                                gb.path_hash = ph.value();
                                                gb.attr_hash = ah.value();
                                                gb.type_id = tid.value();
                                                gb.custom_type = ct.value();
                                                gb.is_pptr = is_pptr.value();
                                                gb.is_int = is_int.value();
                                                clip.bindings.push_back(gb);
                                            }
                                            if (!clip.bindings.empty()) {
                                                auto pm_cnt = r.read_u32();
                                                if (pm_cnt && pm_cnt.value() <= 4096u &&
                                                    r.remaining() >=
                                                        static_cast<size_t>(pm_cnt.value()) * 12u) {
                                                    clip.pptr_curve_mapping.reserve(pm_cnt.value());
                                                    for (uint32_t pi = 0; pi < pm_cnt.value();
                                                         ++pi) {
                                                        PPtr pp{};
                                                        if (!read_pptr_raw(r, pp)) break;
                                                        NativeAssetObject* mapped = nullptr;
                                                        if (pp.path_id != 0) {
                                                            if (auto pr = assets_->resolve_pptr(
                                                                    *ref.file, pp);
                                                                pr) {
                                                                if (auto pm = materialize_object(
                                                                        host, pr.value(), out_err,
                                                                        depth + 1);
                                                                    pm && pm.value()) {
                                                                    mapped = pm.value();
                                                                }
                                                            }
                                                        }
                                                        clip.pptr_curve_mapping.push_back(mapped);
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    }
                                }
                            }
                        }
                    }
                }
                // Parse m_Events at the exact end of AnimationClip payload.
                const size_t total = ref.payload.size();
                auto try_parse_events = [&](size_t start_off, std::vector<NativeAnimEvent>& out) {
                    if (start_off + 4u > total) return false;
                    BinaryReader er(ref.payload.subspan(start_off),
                                    be ? ByteOrder::Big : ByteOrder::Little);
                    auto cnt_r = er.read_u32();
                    if (!cnt_r || cnt_r.value() > 256u) return false;
                    std::vector<NativeAnimEvent> evs;
                    evs.reserve(cnt_r.value());
                    for (uint32_t ei = 0; ei < cnt_r.value(); ++ei) {
                        NativeAnimEvent ev{};
                        auto t = er.read_f32();
                        auto fn = er.read_aligned_string();
                        auto ds = er.read_aligned_string();
                        PPtr op{};
                        if (!t || !fn || !ds || !read_pptr_raw(er, op)) return false;
                        auto fp = er.read_f32();
                        auto ip = er.read_i32();
                        auto mo = er.read_i32();
                        if (!fp || !ip || !mo) return false;
                        if (!std::isfinite(t.value()) || t.value() < -1.0f || t.value() > 10000.0f) {
                            return false;
                        }
                        if (fn.value().empty() || fn.value().size() > 128u ||
                            (mo.value() != 0 && mo.value() != 1)) {
                            return false;
                        }
                        for (char ch : fn.value()) {
                            const auto uch = static_cast<unsigned char>(ch);
                            if (uch < 32u || uch > 126u) return false;
                        }
                        ev.time = t.value();
                        ev.function_name = std::move(fn.value());
                        ev.string_param = std::move(ds.value());
                        ev.float_param = fp.value();
                        ev.int_param = ip.value();
                        ev.msg_options = mo.value();
                        evs.push_back(std::move(ev));
                    }
                    if (er.remaining() != 0u) return false;
                    out = std::move(evs);
                    return true;
                };
                if (total >= 4u) {
                    const size_t min_start = total > 16384u ? (total - 16384u) : 0u;
                    for (size_t off = total - 4u; off >= min_start; off -= 4u) {
                        std::vector<NativeAnimEvent> evs;
                        if (try_parse_events(off, evs)) {
                            // Verify count == 0 only when the preceding field makes sense, or
                            // accept any non-empty validated m_Events array.
                            if (!evs.empty() || off == total - 4u) {
                                clip.events = std::move(evs);
                                break;
                            }
                        }
                        if (off < 4u) break;
                    }
                }
                anim_clips_[nat] = std::move(clip);
            } else if (cid == 91) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
                NativeAnimControllerData ctrl{};
                const auto read_u32_at = [&](size_t off, uint32_t& out_v) -> bool {
                    if (off + 4u > ref.payload.size()) return false;
                    BinaryReader tr(ref.payload.subspan(off, 4u),
                                    be ? ByteOrder::Big : ByteOrder::Little);
                    auto v = tr.read_u32();
                    if (!v) return false;
                    out_v = v.value();
                    return true;
                };
                const auto read_pptr_at = [&](size_t off, PPtr& out_pp) -> bool {
                    if (off + 12u > ref.payload.size()) return false;
                    BinaryReader tr(ref.payload.subspan(off, 12u),
                                    be ? ByteOrder::Big : ByteOrder::Little);
                    return read_pptr_raw(tr, out_pp);
                };
                // Register early so self-referential lookups stay safe.
                (void)register_asset(nat);
                // Parse m_Controller layers, state machines, states, and m_TOS string table.
                {
                    struct LayerTmp {
                        uint32_t sm_idx = 0;
                        float def_weight = 1.0f;
                    };
                    std::vector<LayerTmp> layers;
                    auto ctrl_sz_r = r.read_u32();
                    auto layer_cnt_r = ctrl_sz_r ? r.read_u32()
                                                 : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                    bool cok = layer_cnt_r && layer_cnt_r.value() <= 64u;
                    for (uint32_t li = 0; li < (cok ? layer_cnt_r.value() : 0u); ++li) {
                        auto smi = r.read_u32();
                        (void)r.read_u32(); // syncedLayerIndex
                        if (!smi || !r.skip(12u)) { cok = false; break; }
                        auto skel = r.read_u32();
                        if (!skel || skel.value() > 4096u ||
                            !r.skip(static_cast<size_t>(skel.value()) * 8u)) {
                            cok = false; break;
                        }
                        (void)r.read_u32(); // binding
                        (void)r.read_i32(); // blendingMode
                        auto dw = r.read_f32();
                        if (!dw || !r.skip(2u)) { cok = false; break; }
                        (void)r.align(4u);
                        layers.push_back({smi.value(), dw.value()});
                    }
                    auto sm_cnt_r = cok ? r.read_u32()
                                        : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                    cok = cok && sm_cnt_r && sm_cnt_r.value() <= 64u;
                    auto parse_transition = [&](NativeAnimTransition& out_tr) -> bool {
                        auto cc = r.read_u32();
                        if (!cc || cc.value() > 128u) return false;
                        out_tr.conditions.reserve(cc.value());
                        for (uint32_t c = 0; c < cc.value(); ++c) {
                            auto cmode = r.read_u32();
                            auto eid = r.read_u32();
                            auto ethresh = r.read_f32();
                            auto cexit = r.read_f32();
                            if (!cmode || !eid || !ethresh || !cexit) return false;
                            out_tr.conditions.push_back(
                                NativeAnimCondition{cmode.value(), eid.value(), ethresh.value()});
                        }
                        auto dst = r.read_u32();
                        auto fpid = r.read_u32();
                        auto tid = r.read_u32();
                        auto uid = r.read_u32();
                        auto tdur = r.read_f32();
                        auto toff = r.read_f32();
                        auto texit = r.read_f32();
                        if (!dst || !fpid || !tid || !uid || !tdur || !toff || !texit) return false;
                        auto has_exit = r.read_u8();
                        auto has_fixed = r.read_u8();
                        if (!has_exit || !has_fixed) return false;
                        (void)r.align(4u);
                        auto int_src = r.read_i32();
                        auto ord_int = r.read_u8();
                        auto can_self = r.read_u8();
                        if (!int_src || !ord_int || !can_self) return false;
                        (void)r.align(4u);
                        out_tr.dst_state = dst.value();
                        out_tr.duration = tdur.value();
                        out_tr.offset = toff.value();
                        out_tr.exit_time = texit.value();
                        out_tr.has_exit_time = (has_exit.value() != 0u);
                        out_tr.can_transition_to_self = (can_self.value() != 0u);
                        return true;
                    };
                    std::vector<std::vector<NativeAnimState>> sm_states;
                    std::vector<std::vector<NativeAnimTransition>> sm_any_trs;
                    std::vector<int32_t> sm_defaults;
                    for (uint32_t si = 0; si < (cok ? sm_cnt_r.value() : 0u); ++si) {
                        auto st_cnt_r = r.read_u32();
                        if (!st_cnt_r || st_cnt_r.value() > 2048u) { cok = false; break; }
                        std::vector<NativeAnimState> sts;
                        sts.reserve(st_cnt_r.value());
                        for (uint32_t k = 0; k < st_cnt_r.value() && cok; ++k) {
                            auto tr_cnt = r.read_u32();
                            if (!tr_cnt || tr_cnt.value() > 512u) { cok = false; break; }
                            std::vector<NativeAnimTransition> st_trs;
                            st_trs.reserve(tr_cnt.value());
                            for (uint32_t t = 0; t < tr_cnt.value() && cok; ++t) {
                                NativeAnimTransition tr{};
                                if (!parse_transition(tr)) {
                                    cok = false;
                                    break;
                                }
                                st_trs.push_back(std::move(tr));
                            }
                            auto bti_cnt = cok ? r.read_u32()
                                               : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                            if (!bti_cnt || bti_cnt.value() > 256u ||
                                !r.skip(static_cast<size_t>(bti_cnt.value()) * 4u)) {
                                cok = false; break;
                            }
                            auto bt_cnt = r.read_u32();
                            if (!bt_cnt || bt_cnt.value() > 256u) { cok = false; break; }
                            int32_t first_clip = -1;
                            for (uint32_t b = 0; b < bt_cnt.value() && cok; ++b) {
                                auto nd_cnt = r.read_u32();
                                if (!nd_cnt || nd_cnt.value() > 256u) { cok = false; break; }
                                for (uint32_t nd = 0; nd < nd_cnt.value() && cok; ++nd) {
                                    if (!r.skip(12u)) { cok = false; break; }
                                    auto chc = r.read_u32();
                                    if (!chc || chc.value() > 256u ||
                                        !r.skip(static_cast<size_t>(chc.value()) * 4u)) {
                                        cok = false; break;
                                    }
                                    auto thc = r.read_u32();
                                    if (!thc || thc.value() > 256u ||
                                        !r.skip(static_cast<size_t>(thc.value()) * 4u)) {
                                        cok = false; break;
                                    }
                                    auto cpc = r.read_u32();
                                    if (!cpc || cpc.value() > 256u ||
                                        !r.skip(static_cast<size_t>(cpc.value()) * 8u)) {
                                        cok = false; break;
                                    }
                                    auto cmc = r.read_u32();
                                    if (!cmc || cmc.value() > 256u ||
                                        !r.skip(static_cast<size_t>(cmc.value()) * 4u)) {
                                        cok = false; break;
                                    }
                                    auto pvc = r.read_u32();
                                    if (!pvc || pvc.value() > 4096u ||
                                        !r.skip(static_cast<size_t>(pvc.value()) * 8u)) {
                                        cok = false; break;
                                    }
                                    auto pmc = r.read_u32();
                                    if (!pmc || pmc.value() > 4096u ||
                                        !r.skip(static_cast<size_t>(pmc.value()) * 4u)) {
                                        cok = false; break;
                                    }
                                    auto nbc = r.read_u32();
                                    if (!nbc || nbc.value() > 256u) { cok = false; break; }
                                    for (uint32_t nb = 0; nb < nbc.value() && cok; ++nb) {
                                        auto nc = r.read_u32();
                                        if (!nc || nc.value() > 256u ||
                                            !r.skip(static_cast<size_t>(nc.value()) * 4u)) {
                                            cok = false; break;
                                        }
                                    }
                                    auto bdc = cok ? r.read_u32()
                                                   : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                                    if (!bdc || bdc.value() > 256u ||
                                        !r.skip(static_cast<size_t>(bdc.value()) * 4u + 1u)) {
                                        cok = false; break;
                                    }
                                    (void)r.align(4u);
                                    auto cid_r = r.read_u32();
                                    if (!cid_r || !r.skip(9u)) { cok = false; break; }
                                    (void)r.align(4u);
                                    if (b == 0u && nd == 0u && cid_r.value() != 0xFFFFFFFFu) {
                                        first_clip = static_cast<int32_t>(cid_r.value());
                                    }
                                }
                            }
                            if (!cok) break;
                            auto name_id = r.read_u32();
                            (void)r.read_u32(); // path_id
                            auto full_id = r.read_u32();
                            if (!name_id || !full_id || !r.skip(20u)) { cok = false; break; }
                            auto spd = r.read_f32();
                            (void)r.read_f32(); // cycleOffset
                            (void)r.read_u8();  // ikOnFeet
                            (void)r.read_u8();  // writeDefaultValues
                            auto lp = r.read_u8();
                            (void)r.read_u8();  // mirror
                            (void)r.align(4u);
                            if (!spd || !lp) { cok = false; break; }
                            NativeAnimState st{};
                            st.name_hash = name_id.value();
                            st.full_path_hash = full_id.value();
                            st.speed = spd.value();
                            st.clip_index = first_clip;
                            st.loop = (lp.value() != 0);
                            st.transitions = std::move(st_trs);
                            sts.push_back(std::move(st));
                        }
                        auto any_cnt = cok ? r.read_u32()
                                           : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                        if (!any_cnt || any_cnt.value() > 512u) { cok = false; break; }
                        std::vector<NativeAnimTransition> any_trs;
                        any_trs.reserve(any_cnt.value());
                        for (uint32_t t = 0; t < any_cnt.value() && cok; ++t) {
                            NativeAnimTransition tr{};
                            if (!parse_transition(tr)) {
                                cok = false;
                                break;
                            }
                            any_trs.push_back(std::move(tr));
                        }
                        auto sel_cnt = cok ? r.read_u32()
                                           : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                        if (!sel_cnt || sel_cnt.value() > 512u) { cok = false; break; }
                        for (uint32_t s = 0; s < sel_cnt.value() && cok; ++s) {
                            auto trc = r.read_u32();
                            if (!trc || trc.value() > 512u) { cok = false; break; }
                            for (uint32_t t = 0; t < trc.value() && cok; ++t) {
                                (void)r.read_u32();
                                auto cc = r.read_u32();
                                if (!cc || cc.value() > 128u ||
                                    !r.skip(static_cast<size_t>(cc.value()) * 16u)) {
                                    cok = false; break;
                                }
                            }
                            if (!r.read_u32() || !r.skip(1u)) { cok = false; break; }
                            (void)r.align(4u);
                        }
                        auto def_st = cok ? r.read_u32()
                                          : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                        auto sync_lc = cok ? r.read_u32()
                                           : Result<uint32_t>::fail(ErrorCode::FormatError, "");
                        if (!def_st || !sync_lc) { cok = false; break; }
                        sm_states.push_back(std::move(sts));
                        sm_any_trs.push_back(std::move(any_trs));
                        sm_defaults.push_back(static_cast<int32_t>(def_st.value()));
                    }
                    if (cok && !layers.empty()) {
                        ctrl.layer_default_weights.resize(layers.size(), 1.0f);
                        ctrl.default_state_by_layer.resize(layers.size(), 0);
                        ctrl.any_transitions_by_layer.resize(layers.size());
                        for (size_t li = 0; li < layers.size(); ++li) {
                            // Ensure layer 0 defaults to 1.0 if authored as 0 (Unity base layer semantics).
                            ctrl.layer_default_weights[li] =
                                (li == 0u) ? 1.0f : layers[li].def_weight;
                            const uint32_t smi = layers[li].sm_idx;
                            if (smi < sm_states.size()) {
                                const int32_t base = static_cast<int32_t>(ctrl.states.size());
                                const uint32_t sm_st_count =
                                    static_cast<uint32_t>(sm_states[smi].size());
                                const int32_t d = sm_defaults[smi];
                                ctrl.default_state_by_layer[li] =
                                    (d >= 0 && static_cast<size_t>(d) < sm_states[smi].size())
                                        ? (base + d)
                                        : base;
                                if (li == 0u) ctrl.default_state_index = ctrl.default_state_by_layer[li];
                                for (auto st : sm_states[smi]) {
                                    st.layer_index = static_cast<int32_t>(li);
                                    for (auto& tr : st.transitions) {
                                        if (tr.dst_state < sm_st_count) {
                                            tr.dst_state += static_cast<uint32_t>(base);
                                        }
                                    }
                                    ctrl.states.push_back(std::move(st));
                                }
                                if (smi < sm_any_trs.size()) {
                                    auto any_copy = sm_any_trs[smi];
                                    for (auto& tr : any_copy) {
                                        if (tr.dst_state < sm_st_count) {
                                            tr.dst_state += static_cast<uint32_t>(base);
                                        }
                                    }
                                    ctrl.any_transitions_by_layer[li] = std::move(any_copy);
                                }
                            }
                        }
                        // Parse m_Values + m_DefaultValues (version-aware ValueConstant size:
                        // 12 bytes on Unity >= 5.5, 16 bytes on older Unity) and m_TOS.
                        const auto& ver = ref.file->file.unity_version;
                        const bool value_const_12b =
                            (ver.major == 0u || ver.major >= 2017u ||
                             (ver.major == 5u && ver.minor >= 5u));
                        const bool pos_scale_16b =
                            (ver.major > 0u &&
                             (ver.major < 5u || (ver.major == 5u && ver.minor < 4u)));
                        auto skip_vec = [&](size_t elem_sz, bool align_after = false) -> bool {
                            auto c = r.read_u32();
                            if (!c || c.value() > 65536u ||
                                !r.skip(static_cast<size_t>(c.value()) * elem_sz)) {
                                return false;
                            }
                            if (align_after) (void)r.align(4u);
                            return true;
                        };
                        struct RawParam {
                            uint32_t id = 0;
                            uint32_t type = 0;
                            uint32_t idx = 0;
                        };
                        std::vector<RawParam> raw_params;
                        bool params_ok = true;
                        if (auto vcnt = r.read_u32(); vcnt && vcnt.value() <= 4096u) {
                            raw_params.reserve(vcnt.value());
                            for (uint32_t vi = 0; vi < vcnt.value(); ++vi) {
                                auto id_r = r.read_u32();
                                if (!value_const_12b) (void)r.read_u32(); // m_TypeID
                                auto ty_r = r.read_u32();
                                auto ix_r = r.read_u32();
                                if (!id_r || !ty_r || !ix_r) {
                                    params_ok = false;
                                    break;
                                }
                                raw_params.push_back({id_r.value(), ty_r.value(), ix_r.value()});
                            }
                        } else {
                            params_ok = false;
                        }
                        if (params_ok &&
                            skip_vec(pos_scale_16b ? 16u : 12u) && // m_PositionValues
                            skip_vec(16u) &&                       // m_QuaternionValues
                            skip_vec(pos_scale_16b ? 16u : 12u)) { // m_ScaleValues
                            std::vector<float> def_floats;
                            std::vector<int32_t> def_ints;
                            std::vector<uint8_t> def_bools;
                            bool val_ok = true;
                            if (auto fc = r.read_u32(); fc && fc.value() <= 65536u) {
                                def_floats.reserve(fc.value());
                                for (uint32_t i = 0; i < fc.value(); ++i) {
                                    auto fv = r.read_f32();
                                    if (!fv) { val_ok = false; break; }
                                    def_floats.push_back(fv.value());
                                }
                            } else {
                                val_ok = false;
                            }
                            if (val_ok) {
                                if (auto ic = r.read_u32(); ic && ic.value() <= 65536u) {
                                    def_ints.reserve(ic.value());
                                    for (uint32_t i = 0; i < ic.value(); ++i) {
                                        auto iv = r.read_i32();
                                        if (!iv) { val_ok = false; break; }
                                        def_ints.push_back(iv.value());
                                    }
                                } else {
                                    val_ok = false;
                                }
                            }
                            if (val_ok) {
                                if (auto bc = r.read_u32(); bc && bc.value() <= 65536u) {
                                    def_bools.reserve(bc.value());
                                    for (uint32_t i = 0; i < bc.value(); ++i) {
                                        auto bv = r.read_u8();
                                        if (!bv) { val_ok = false; break; }
                                        def_bools.push_back(bv.value());
                                    }
                                    (void)r.align(4u);
                                } else {
                                    val_ok = false;
                                }
                            }
                            if (val_ok) {
                                ctrl.params.reserve(raw_params.size());
                                for (const auto& rp : raw_params) {
                                    NativeAnimParamDef pd{};
                                    pd.id = rp.id;
                                    pd.type = rp.type;
                                    if (rp.type == 1u && rp.idx < def_floats.size()) {
                                        pd.def_float = def_floats[rp.idx];
                                    } else if (rp.type == 3u && rp.idx < def_ints.size()) {
                                        pd.def_int = def_ints[rp.idx];
                                    } else if ((rp.type == 4u || rp.type == 9u) &&
                                               rp.idx < def_bools.size()) {
                                        pd.def_bool = (def_bools[rp.idx] != 0u);
                                    }
                                    ctrl.params.push_back(pd);
                                }
                                if (auto tos_cnt = r.read_u32();
                                    tos_cnt && tos_cnt.value() <= 8192u) {
                                    for (uint32_t ti = 0; ti < tos_cnt.value(); ++ti) {
                                        auto hk = r.read_u32();
                                        auto sv = r.read_aligned_string();
                                        if (!hk || !sv) break;
                                        ctrl.tos.emplace(hk.value(), std::move(sv.value()));
                                    }
                                }
                            }
                        }
                    }
                }
                const size_t sz = ref.payload.size();
                if (sz >= 20u) {
                    // Unity 2018+ AnimatorController tail:
                    // m_AnimationClips, m_StateMachineBehaviourVectorDescription (ranges, indices),
                    // m_StateMachineBehaviours, m_MultiThreadedStateMachine (u32 0/1).
                    const size_t end_after_mt = sz - 4u;
                    uint32_t mt_flag = 0;
                    if (read_u32_at(end_after_mt, mt_flag) && (mt_flag == 0u || mt_flag == 1u)) {
                        // Validate all 4 trailing vectors jointly so upper 32-bit zero words of
                        // 64-bit path_ids cannot be mistaken for zero-length arrays.
                        std::vector<PPtr> smb_pptrs;
                        std::vector<PPtr> clip_pptrs;
                        bool tail_ok = false;
                        for (uint32_t smb_cnt = 0u; smb_cnt <= 64u && !tail_ok; ++smb_cnt) {
                            const size_t smb_need = 4u + static_cast<size_t>(smb_cnt) * 12u;
                            if (smb_need > end_after_mt) break;
                            const size_t smb_off = end_after_mt - smb_need;
                            uint32_t stored_smb = 0;
                            if (!read_u32_at(smb_off, stored_smb) || stored_smb != smb_cnt) {
                                continue;
                            }
                            std::vector<PPtr> tmp_smb;
                            tmp_smb.reserve(smb_cnt);
                            bool smb_ok = true;
                            for (uint32_t i = 0; i < smb_cnt; ++i) {
                                PPtr pp{};
                                if (!read_pptr_at(smb_off + 4u + i * 12u, pp)) {
                                    smb_ok = false;
                                    break;
                                }
                                if (pp.path_id == 0) {
                                    smb_ok = false;
                                    break;
                                }
                                auto rr = assets_->resolve_pptr(*ref.file, pp);
                                if (!rr || !rr.value().object ||
                                    rr.value().object->class_id != 114) {
                                    smb_ok = false;
                                    break;
                                }
                                tmp_smb.push_back(pp);
                            }
                            if (!smb_ok) continue;

                            const uint32_t idx_max = (smb_cnt == 0u) ? 0u : 4096u;
                            for (uint32_t idx_cnt = 0u; idx_cnt <= idx_max && !tail_ok; ++idx_cnt) {
                                const size_t idx_need = 4u + static_cast<size_t>(idx_cnt) * 4u;
                                if (idx_need > smb_off) break;
                                const size_t idx_off = smb_off - idx_need;
                                uint32_t stored_idx = 0;
                                if (!read_u32_at(idx_off, stored_idx) || stored_idx != idx_cnt) {
                                    continue;
                                }
                                bool idx_ok = true;
                                for (uint32_t i = 0; i < idx_cnt; ++i) {
                                    uint32_t iv = 0;
                                    if (!read_u32_at(idx_off + 4u + i * 4u, iv) || iv >= smb_cnt) {
                                        idx_ok = false;
                                        break;
                                    }
                                }
                                if (!idx_ok) continue;

                                const uint32_t rng_max = (idx_cnt == 0u) ? 0u : 4096u;
                                for (uint32_t rng_cnt = 0u; rng_cnt <= rng_max && !tail_ok; ++rng_cnt) {
                                    const size_t rng_need = 4u + static_cast<size_t>(rng_cnt) * 16u;
                                    if (rng_need > idx_off) break;
                                    const size_t rng_off = idx_off - rng_need;
                                    uint32_t stored_rng = 0;
                                    if (!read_u32_at(rng_off, stored_rng) || stored_rng != rng_cnt) {
                                        continue;
                                    }
                                    bool rng_ok = true;
                                    for (uint32_t i = 0; i < rng_cnt; ++i) {
                                        uint32_t s_idx = 0, s_cnt = 0;
                                        if (!read_u32_at(rng_off + 4u + i * 16u + 8u, s_idx) ||
                                            !read_u32_at(rng_off + 4u + i * 16u + 12u, s_cnt) ||
                                            s_cnt == 0u ||
                                            static_cast<uint64_t>(s_idx) + s_cnt > idx_cnt) {
                                            rng_ok = false;
                                            break;
                                        }
                                    }
                                    if (!rng_ok) continue;

                                    for (uint32_t clip_cnt = 1u; clip_cnt <= 4096u; ++clip_cnt) {
                                        const size_t clip_need =
                                            4u + static_cast<size_t>(clip_cnt) * 12u;
                                        if (clip_need > rng_off) break;
                                        const size_t clip_off = rng_off - clip_need;
                                        uint32_t stored_clip = 0;
                                        if (!read_u32_at(clip_off, stored_clip) ||
                                            stored_clip != clip_cnt) {
                                            continue;
                                        }
                                        std::vector<PPtr> tmp_clips;
                                        tmp_clips.reserve(clip_cnt);
                                        bool clips_ok = true;
                                        for (uint32_t i = 0; i < clip_cnt; ++i) {
                                            PPtr pp{};
                                            if (!read_pptr_at(clip_off + 4u + i * 12u, pp)) {
                                                clips_ok = false;
                                                break;
                                            }
                                            if (pp.path_id != 0) {
                                                auto rr = assets_->resolve_pptr(*ref.file, pp);
                                                if (!rr || !rr.value().object ||
                                                    rr.value().object->class_id != 74) {
                                                    clips_ok = false;
                                                    break;
                                                }
                                            }
                                            tmp_clips.push_back(pp);
                                        }
                                        if (clips_ok) {
                                            smb_pptrs = std::move(tmp_smb);
                                            clip_pptrs = std::move(tmp_clips);
                                            tail_ok = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (tail_ok) {
                            for (const auto& cpp : clip_pptrs) {
                                NativeAssetObject* cnat = nullptr;
                                if (cpp.path_id != 0) {
                                    if (auto cr = assets_->resolve_pptr(*ref.file, cpp); cr) {
                                        if (auto cm = materialize_object(host, cr.value(), out_err,
                                                                         depth + 1);
                                            cm && cm.value()) {
                                            cnat = cm.value();
                                        }
                                    }
                                }
                                ctrl.clips.push_back(cnat);
                            }
                            for (const auto& spp : smb_pptrs) {
                                if (spp.path_id == 0) continue;
                                if (auto sr_ref = assets_->resolve_pptr(*ref.file, spp); sr_ref) {
                                    if (auto sm = materialize_object(host, sr_ref.value(), out_err,
                                                                     depth + 1);
                                        sm && sm.value()) {
                                        ctrl.behaviours.push_back(sm.value());
                                    }
                                }
                            }
                        }
                    }
                }
                anim_controllers_[nat] = std::move(ctrl);
                return Result<NativeAssetObject*>::ok(nat);
            } else if (cid == 95) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                PPtr go_pp{}, avatar_pp{}, ctrl_pp{};
                (void)read_pptr_raw(r, go_pp);
                if (auto en = r.read_u8(); en) nat->enabled = (en.value() != 0);
                (void)r.align(4u);
                (void)read_pptr_raw(r, avatar_pp);
                (void)read_pptr_raw(r, ctrl_pp);
                (void)register_asset(nat);
                if (go_pp.path_id != 0) {
                    if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pp); go_ref) {
                        if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                             depth + 1, clone_cache);
                            go_nat && go_nat.value()) {
                            nat->owner_go = go_nat.value();
                            nat->name_utf8 = go_nat.value()->name_utf8;
                            nat->name_utf16 = go_nat.value()->name_utf16;
                        }
                    }
                }
                NativeAnimatorState ast{};
                if (ctrl_pp.path_id != 0) {
                    if (auto c_ref = assets_->resolve_pptr(*ref.file, ctrl_pp); c_ref) {
                        if (auto c_nat =
                                materialize_object(host, c_ref.value(), out_err, depth + 1);
                            c_nat && c_nat.value()) {
                            ast.controller = c_nat.value();
                            if (auto cit = anim_controllers_.find(c_nat.value());
                                cit != anim_controllers_.end()) {
                                ast.cur_state_index = cit->second.default_state_index;
                                if (!cit->second.default_state_by_layer.empty()) {
                                    ast.cur_state_by_layer = cit->second.default_state_by_layer;
                                    ast.state_time_by_layer.assign(
                                        cit->second.default_state_by_layer.size(), 0.0f);
                                    ast.layer_weights = cit->second.layer_default_weights;
                                }
                                for (const auto& pd : cit->second.params) {
                                    if (pd.type == 1u) {
                                        ast.param_floats[pd.id] = pd.def_float;
                                    } else if (pd.type == 3u) {
                                        ast.param_ints[pd.id] = pd.def_int;
                                    } else if (pd.type == 4u) {
                                        ast.param_bools[pd.id] = pd.def_bool;
                                    } else if (pd.type == 9u && pd.def_bool) {
                                        ast.param_triggers.insert(pd.id);
                                    }
                                }
                            }
                        }
                    }
                }
                if (ast.layer_weights.empty()) ast.layer_weights.push_back(1.0f);
                if (ast.cur_state_by_layer.empty()) {
                    ast.cur_state_by_layer.push_back(ast.cur_state_index);
                    ast.state_time_by_layer.push_back(0.0f);
                }
                animators_[nat] = std::move(ast);
                return Result<NativeAssetObject*>::ok(nat);
            } else if (cid == 50) {
                // Unity Rigidbody2D (class_id 50) binary layout (Unity 2018.x - 6000.x).
                const auto& ver = ref.file->file.unity_version;
                const bool has_layer_overrides =
                    (ver.major > 2022u) || (ver.major == 2022u && ver.minor >= 2u);
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                PPtr go_pp{}, mat_pp{};
                (void)read_pptr_raw(r, go_pp);
                if (auto bt = r.read_i32(); bt) nat->rb2d_body_type = bt.value();
                if (auto sim = r.read_u8(); sim) nat->rb2d_simulated = (sim.value() != 0u);
                (void)r.read_u8(); // m_UseFullKinematicContacts
                (void)r.read_u8(); // m_UseAutoMass
                (void)r.align(4u);
                if (auto m = r.read_f32(); m && std::isfinite(m.value())) nat->rb2d_mass = m.value();
                if (auto d = r.read_f32(); d && std::isfinite(d.value())) nat->rb2d_drag = d.value();
                if (auto ad = r.read_f32(); ad && std::isfinite(ad.value())) {
                    nat->rb2d_angular_drag = ad.value();
                }
                if (auto gs = r.read_f32(); gs && std::isfinite(gs.value())) {
                    nat->rb2d_gravity_scale = gs.value();
                }
                (void)read_pptr_raw(r, mat_pp);
                if (has_layer_overrides && r.remaining() >= 24u) {
                    (void)r.skip(8u); // m_IncludeLayers, m_ExcludeLayers
                }
                (void)r.read_i32(); // m_Interpolate
                (void)r.read_i32(); // m_SleepingMode
                (void)r.read_i32(); // m_CollisionDetection
                if (auto c = r.read_i32(); c) nat->rb2d_constraints = c.value();
                if (go_pp.path_id != 0 && !nat->owner_go) {
                    if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pp); go_ref) {
                        if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                             depth + 1, clone_cache);
                            go_nat && go_nat.value()) {
                            nat->owner_go = go_nat.value();
                            nat->name_utf8 = go_nat.value()->name_utf8;
                            nat->name_utf16 = go_nat.value()->name_utf16;
                        }
                    }
                }
                return Result<NativeAssetObject*>::ok(nat);
            } else if (cid == 58 || cid == 60 || cid == 61 || cid == 66 || cid == 68 || cid == 70) {
                // Unity Collider2D family (Unity 5.6 - 6000.x; 2022.2+ adds 7 layer masks = 28B).
                const auto& ver = ref.file->file.unity_version;
                const bool has_layer_overrides =
                    (ver.major > 2022u) || (ver.major == 2022u && ver.minor >= 2u);
                const bool has_used_by_composite =
                    (ver.major == 0u) || (ver.major > 5u) || (ver.major == 5u && ver.minor >= 6u);
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                PPtr go_pp{}, mat_pp{};
                (void)read_pptr_raw(r, go_pp);
                if (auto en = r.read_u8(); en) nat->enabled = (en.value() != 0u);
                (void)r.align(4u);
                (void)r.read_f32(); // m_Density
                (void)read_pptr_raw(r, mat_pp);
                if (has_layer_overrides && r.remaining() >= 40u) {
                    // m_IncludeLayers, m_ExcludeLayers, m_LayerOverridePriority,
                    // m_ForceSendLayers, m_ForceReceiveLayers, m_ContactCaptureLayers,
                    // m_CallbackLayers (7 * 4 bytes)
                    (void)r.skip(28u);
                }
                if (auto trig = r.read_u8(); trig) nat->col2d_is_trigger = (trig.value() != 0u);
                if (auto eff = r.read_u8(); eff) nat->col2d_used_by_effector = (eff.value() != 0u);
                if (has_used_by_composite) (void)r.read_u8(); // m_UsedByComposite
                (void)r.align(4u);
                auto ox = r.read_f32();
                auto oy = r.read_f32();
                if (ox && oy && std::isfinite(ox.value()) && std::isfinite(oy.value())) {
                    nat->col2d_offset = Vec2{ox.value(), oy.value()};
                }
                if (cid == 58) { // CircleCollider2D
                    if (auto rad = r.read_f32(); rad && std::isfinite(rad.value())) {
                        nat->col2d_radius = std::max(0.0f, rad.value());
                    }
                } else if (cid == 61) { // BoxCollider2D
                    if (r.remaining() >= 68u) {
                        (void)r.skip(52u); // m_SpriteTilingProperty
                        (void)r.read_u8(); // m_AutoTiling
                        (void)r.align(4u);
                    }
                    auto sx = r.read_f32();
                    auto sy = r.read_f32();
                    if (sx && sy && std::isfinite(sx.value()) && std::isfinite(sy.value())) {
                        nat->col2d_size = Vec2{std::max(0.0f, sx.value()), std::max(0.0f, sy.value())};
                    }
                } else if (cid == 70) { // CapsuleCollider2D
                    auto sx = r.read_f32();
                    auto sy = r.read_f32();
                    if (sx && sy && std::isfinite(sx.value()) && std::isfinite(sy.value())) {
                        nat->col2d_size = Vec2{std::max(0.0f, sx.value()), std::max(0.0f, sy.value())};
                    }
                } else if (cid == 60) { // PolygonCollider2D
                    if (r.remaining() >= 60u) {
                        (void)r.skip(52u); // m_SpriteTilingProperty
                        (void)r.read_u8(); // m_AutoTiling
                        (void)r.align(4u);
                    }
                    if (auto pc = r.read_u32(); pc && pc.value() <= 256u) {
                        std::vector<std::vector<Vec2>> paths;
                        paths.reserve(pc.value());
                        bool ok = true;
                        for (uint32_t pi = 0; pi < pc.value() && ok; ++pi) {
                            auto ptc = r.read_u32();
                            if (!ptc || ptc.value() > 4096u ||
                                r.remaining() < static_cast<size_t>(ptc.value()) * 8u) {
                                ok = false;
                                break;
                            }
                            std::vector<Vec2> pts;
                            pts.reserve(ptc.value());
                            for (uint32_t k = 0; k < ptc.value(); ++k) {
                                auto px = r.read_f32();
                                auto py = r.read_f32();
                                if (!px || !py) { ok = false; break; }
                                pts.push_back(Vec2{px.value(), py.value()});
                            }
                            if (ok) paths.push_back(std::move(pts));
                        }
                        if (ok && !paths.empty()) {
                            bridge_detail::set_poly2d_paths(this, nat, std::move(paths));
                        }
                    }
                }
                if (go_pp.path_id != 0 && !nat->owner_go) {
                    if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pp); go_ref) {
                        if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                             depth + 1, clone_cache);
                            go_nat && go_nat.value()) {
                            nat->owner_go = go_nat.value();
                            nat->name_utf8 = go_nat.value()->name_utf8;
                            nat->name_utf16 = go_nat.value()->name_utf16;
                        }
                    }
                }
                return Result<NativeAssetObject*>::ok(nat);
            }
            return register_asset(nat);
        }
    }

    return Result<NativeAssetObject*>::fail(
        ErrorCode::Unsupported, "Unmaterialized class_id=" + std::to_string(cid));
}

NativeAssetObject* UnityObjectBridge::clone_hierarchy(proscenia_script_host_t* host,
                                                      NativeAssetObject* src,
                                                      NativeAssetObject* new_parent_tr,
                                                      proscenia_error_buf_t* out_err,
                                                      bool awaken) {
    if (!host || !host->vtable || !assets_ || !src) return src;
    const bool want_transform = (src->class_id == 4 || src->class_id == 224);
    NativeAssetObject* src_go = (src->class_id == 1) ? src : src->owner_go;
    if (!src_go || src_go->file_key.empty() || src_go->path_id == 0) return src;

    auto sf_r = assets_->load_file(src_go->file_key);
    if (!sf_r || !sf_r.value()) return src;
    auto ref_r = assets_->find_object(*sf_r.value(), src_go->path_id);
    if (!ref_r) return src;

    std::unordered_map<std::string, NativeAssetObject*> clone_cache;
    auto cloned_r = materialize_object(host, ref_r.value(), out_err, 0, &clone_cache);
    if (!cloned_r || !cloned_r.value()) return src;
    NativeAssetObject* cloned_go = cloned_r.value();
    mark_hierarchy_prefab(cloned_go, false);

    // Copy runtime-added components (e.g. Canvas / CanvasGroup / GraphicRaycaster / DropdownItem
    // added by TMP_Dropdown.SetupTemplate) across the cloned subtree, remapping any UnityEngine
    // Object field references pointing inside the original subtree onto their cloned counterparts.
    std::unordered_map<const NativeAssetObject*, NativeAssetObject*> orig_to_clone;
    if (host->vtable->resolve_handle && host->vtable->get_object_class &&
        host->vtable->create_object) {
        std::vector<std::pair<proscenia_vm_object_t, proscenia_vm_object_t>> copied_pairs;
        std::unordered_set<NativeAssetObject*> visited;
        auto copy_runtime_comps = [&](auto&& fn, const NativeAssetObject* orig_go) -> void {
            if (!orig_go || !visited.insert(const_cast<NativeAssetObject*>(orig_go)).second) {
                return;
            }
            if (!orig_go->file_key.empty() && orig_go->path_id != 0) {
                const std::string key =
                    orig_go->file_key + "#" + std::to_string(orig_go->path_id);
                if (auto it = clone_cache.find(key); it != clone_cache.end() && it->second) {
                    NativeAssetObject* dst_go = it->second;
                    // Per Unity Object.Instantiate public docs, cloning a live scene object
                    // preserves its current runtime activeSelf, Transform/RectTransform state,
                    // and component enabled/Canvas/CanvasGroup flags (e.g. TMP_Dropdown
                    // activating Template and enabling layout components before Instantiate).
                    dst_go->active_self = orig_go->active_self;
                    orig_to_clone.emplace(orig_go, dst_go);
                    if (orig_go->transform && dst_go->transform) {
                        orig_to_clone.emplace(orig_go->transform, dst_go->transform);
                        auto* st = orig_go->transform;
                        auto* dt = dst_go->transform;
                        dt->local_position = st->local_position;
                        dt->local_rotation = st->local_rotation;
                        dt->local_scale = st->local_scale;
                        if (st->class_id == 224 && dt->class_id == 224) {
                            dt->anchor_min = st->anchor_min;
                            dt->anchor_max = st->anchor_max;
                            dt->anchored_position = st->anchored_position;
                            dt->size_delta = st->size_delta;
                            dt->pivot = st->pivot;
                        }
                    }
                    // Map serialized components by asset identity first so references stay exact
                    // even when cloning a previously cloned object, and mirror runtime flags.
                    for (const auto* sc : orig_go->components) {
                        if (!sc || sc->file_key.empty() || sc->path_id == 0) continue;
                        for (auto* dc : dst_go->components) {
                            if (dc && dc->file_key == sc->file_key && dc->path_id == sc->path_id) {
                                dc->enabled = sc->enabled;
                                if (sc->class_id == 223 && dc->class_id == 223) {
                                    dc->canvas_override_sorting = sc->canvas_override_sorting;
                                    dc->canvas_sorting_order = sc->canvas_sorting_order;
                                    dc->canvas_sorting_layer_id = sc->canvas_sorting_layer_id;
                                } else if (sc->class_id == 225 && dc->class_id == 225) {
                                    dc->canvas_alpha = sc->canvas_alpha;
                                    dc->canvas_interactable = sc->canvas_interactable;
                                    dc->canvas_blocks_raycasts = sc->canvas_blocks_raycasts;
                                } else if (sc->class_id == 50 && dc->class_id == 50) {
                                    dc->rb2d_simulated = sc->rb2d_simulated;
                                    dc->rb2d_body_type = sc->rb2d_body_type;
                                } else if ((sc->class_id == 58 || sc->class_id == 60 ||
                                            sc->class_id == 61 || sc->class_id == 66 ||
                                            sc->class_id == 68 || sc->class_id == 70) &&
                                           dc->class_id == sc->class_id) {
                                    dc->col2d_is_trigger = sc->col2d_is_trigger;
                                }
                                orig_to_clone.emplace(sc, dc);
                                break;
                            }
                        }
                    }
                    for (const auto* sc : orig_go->components) {
                        if (!sc || !sc->file_key.empty() || sc->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                            continue;
                        }
                        proscenia_vm_object_t s_obj = PROSCENIA_VM_HANDLE_NULL;
                        proscenia_vm_class_t s_cls = PROSCENIA_VM_HANDLE_NULL;
                        proscenia_vm_object_t c_obj = PROSCENIA_VM_HANDLE_NULL;
                        if (host->vtable->resolve_handle(host, sc->gc_handle, &s_obj) !=
                                PROSCENIA_SCRIPT_OK ||
                            s_obj == PROSCENIA_VM_HANDLE_NULL ||
                            host->vtable->get_object_class(host, s_obj, &s_cls) !=
                                PROSCENIA_SCRIPT_OK ||
                            s_cls == PROSCENIA_VM_HANDLE_NULL ||
                            host->vtable->create_object(host, s_cls, &c_obj, out_err) !=
                                PROSCENIA_SCRIPT_OK ||
                            c_obj == PROSCENIA_VM_HANDLE_NULL) {
                            continue;
                        }
                        NativeAssetObject* cc =
                            attach_native(host, c_obj, sc->class_id, dst_go->name_utf8);
                        if (sc->class_id == 114 && host->vtable->find_method &&
                            host->vtable->invoke_method) {
                            proscenia_vm_method_t ctor = PROSCENIA_VM_HANDLE_NULL;
                            if (host->vtable->find_method(host, s_cls, ".ctor", 0u, &ctor) ==
                                    PROSCENIA_SCRIPT_OK &&
                                ctor != PROSCENIA_VM_HANDLE_NULL) {
                                char cbuf[256] = {};
                                proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                                (void)host->vtable->invoke_method(host, ctor, c_obj, 0u, nullptr,
                                                                  nullptr, &cerr);
                            }
                        }
                        cc->owner_go = dst_go;
                        cc->enabled = sc->enabled;
                        cc->script_full_name = sc->script_full_name;
                        cc->is_button = sc->is_button;
                        cc->is_toggle = sc->is_toggle;
                        cc->is_dropdown = sc->is_dropdown;
                        cc->is_slider = sc->is_slider;
                        cc->is_scroll_rect = sc->is_scroll_rect;
                        cc->is_pointer_handler = sc->is_pointer_handler;
                        cc->pointer_handler_mask = sc->pointer_handler_mask;
                        cc->ui_has_graphic = sc->ui_has_graphic;
                        cc->ui_is_raw_image = sc->ui_is_raw_image;
                        cc->ui_has_text = sc->ui_has_text;
                        cc->ui_is_tmp = sc->ui_is_tmp;
                        cc->ui_font_asset = sc->ui_font_asset;
                        cc->ui_font_name = sc->ui_font_name;
                        cc->ui_has_mask = sc->ui_has_mask;
                        cc->ui_has_rect_mask_2d = sc->ui_has_rect_mask_2d;
                        cc->canvas_sorting_order = sc->canvas_sorting_order;
                        cc->canvas_sorting_layer_id = sc->canvas_sorting_layer_id;
                        cc->canvas_override_sorting = sc->canvas_override_sorting;
                        cc->canvas_alpha = sc->canvas_alpha;
                        cc->canvas_interactable = sc->canvas_interactable;
                        cc->canvas_blocks_raycasts = sc->canvas_blocks_raycasts;
                        cc->mesh_filter_mesh = sc->mesh_filter_mesh;
                        cc->renderer_materials = sc->renderer_materials;
                        cc->renderer_enabled = sc->renderer_enabled;
                        cc->sorting_layer_id = sc->sorting_layer_id;
                        cc->sorting_order = sc->sorting_order;
                        cc->sr_sprite = sc->sr_sprite;
                        cc->sr_color = sc->sr_color;
                        cc->sr_flip_x = sc->sr_flip_x;
                        cc->sr_flip_y = sc->sr_flip_y;
                        cc->sr_size = sc->sr_size;
                        cc->sr_has_size = sc->sr_has_size;
                        cc->sr_draw_mode = sc->sr_draw_mode;
                        cc->sr_mask_interaction = sc->sr_mask_interaction;
                        cc->sr_builtin_white_sprite = sc->sr_builtin_white_sprite;
                        cc->sm_alpha_cutoff = sc->sm_alpha_cutoff;
                        cc->sm_custom_range = sc->sm_custom_range;
                        cc->sm_front_sorting_layer_id = sc->sm_front_sorting_layer_id;
                        cc->rb2d_velocity = sc->rb2d_velocity;
                        cc->rb2d_body_type = sc->rb2d_body_type;
                        cc->rb2d_simulated = sc->rb2d_simulated;
                        cc->rb2d_mass = sc->rb2d_mass;
                        cc->rb2d_drag = sc->rb2d_drag;
                        cc->rb2d_angular_drag = sc->rb2d_angular_drag;
                        cc->rb2d_gravity_scale = sc->rb2d_gravity_scale;
                        cc->rb2d_constraints = sc->rb2d_constraints;
                        cc->col2d_is_trigger = sc->col2d_is_trigger;
                        cc->col2d_used_by_effector = sc->col2d_used_by_effector;
                        cc->col2d_offset = sc->col2d_offset;
                        cc->col2d_size = sc->col2d_size;
                        cc->col2d_radius = sc->col2d_radius;
                        cc->sm_back_sorting_layer_id = sc->sm_back_sorting_layer_id;
                        cc->sm_front_sorting_order = sc->sm_front_sorting_order;
                        cc->sm_back_sorting_order = sc->sm_back_sorting_order;
                        cc->cam_type = sc->cam_type;
                        dst_go->components.push_back(cc);
                        orig_to_clone.emplace(sc, cc);
                        copied_pairs.emplace_back(s_obj, c_obj);
                    }
                }
            }
            if (orig_go->transform) {
                for (const auto* ch : orig_go->transform->children) {
                    if (ch && ch->owner_go) fn(fn, ch->owner_go);
                }
            }
        };
        copy_runtime_comps(copy_runtime_comps, src_go);

        if (host->vtable->get_serializable_fields && host->vtable->get_field_ptr &&
            host->vtable->set_field_data) {
            for (const auto& [s_obj, c_obj] : copied_pairs) {
                proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->get_object_class(host, s_obj, &cls) != PROSCENIA_SCRIPT_OK ||
                    cls == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                size_t cnt = 0;
                if (host->vtable->get_serializable_fields(host, cls, nullptr, 0, &cnt) !=
                        PROSCENIA_SCRIPT_OK ||
                    cnt == 0) {
                    continue;
                }
                std::vector<proscenia_field_desc_t> flds(cnt);
                if (host->vtable->get_serializable_fields(host, cls, flds.data(), cnt, &cnt) !=
                    PROSCENIA_SCRIPT_OK) {
                    continue;
                }
                for (const auto& f : flds) {
                    if (f.kind != PROSCENIA_FIELD_UNITY_OBJECT || !f.name) continue;
                    void* ref_raw = nullptr;
                    if (host->vtable->get_field_ptr(host, s_obj, f.name, &ref_raw) !=
                            PROSCENIA_SCRIPT_OK ||
                        !ref_raw) {
                        continue;
                    }
                    proscenia_vm_object_t ref_obj =
                        static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(ref_raw));
                    void* cached = nullptr;
                    if (host->vtable->get_field_ptr(host, ref_obj, "m_CachedPtr", &cached) ==
                            PROSCENIA_SCRIPT_OK &&
                        cached) {
                        if (const auto* orig_ref = find_native(cached)) {
                            if (auto mit = orig_to_clone.find(orig_ref);
                                mit != orig_to_clone.end() && mit->second &&
                                mit->second->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                                proscenia_vm_object_t mapped = PROSCENIA_VM_HANDLE_NULL;
                                if (host->vtable->resolve_handle(host, mit->second->gc_handle,
                                                                 &mapped) == PROSCENIA_SCRIPT_OK) {
                                    ref_obj = mapped;
                                }
                            }
                        }
                    }
                    (void)host->vtable->set_field_data(host, c_obj, f.field_id, f.kind, &ref_obj,
                                                       sizeof(ref_obj));
                }
            }
        }
    }

    if (new_parent_tr && cloned_go->transform && cloned_go->transform != new_parent_tr) {
        cloned_go->transform->parent = new_parent_tr;
        new_parent_tr->children.push_back(cloned_go->transform);
    }
    if (awaken) {
        awaken_hierarchy_immediate(host, cloned_go);
    }
    if (src->class_id != 1) {
        if (auto mit = orig_to_clone.find(src); mit != orig_to_clone.end() && mit->second) {
            return mit->second;
        }
    }
    if (want_transform && cloned_go->transform) return cloned_go->transform;
    return cloned_go;
}

proscenia_vm_object_t UnityObjectBridge::load_asset_bundle_from_file(
    proscenia_script_host_t* h, const std::string& raw_path, proscenia_error_buf_t* out_err) {
    if (!h || raw_path.empty() || !h->vtable || !h->vtable->create_object) {
        return PROSCENIA_VM_HANDLE_NULL;
    }
    std::string path = raw_path;
    std::replace(path.begin(), path.end(), '\\', '/');
    auto dir_r = AssetBundleDirectory::parse_file(path);
    if (!dir_r) {
        log_message(LogLevel::Warning,
                    "[AB] LoadFromFile failed: " + path + " (" + dir_r.error().message + ")");
        return PROSCENIA_VM_HANDLE_NULL;
    }
    proscenia_vm_class_t cls_ab =
        resolve_class(h, "UnityEngine.AssetBundleModule", "UnityEngine", "AssetBundle");
    if (cls_ab == PROSCENIA_VM_HANDLE_NULL) {
        cls_ab = resolve_class(h, "UnityEngine", "UnityEngine", "AssetBundle");
    }
    if (cls_ab == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_VM_HANDLE_NULL;
    }
    proscenia_vm_object_t ab_obj = PROSCENIA_VM_HANDLE_NULL;
    if (h->vtable->create_object(h, cls_ab, &ab_obj, out_err) != PROSCENIA_SCRIPT_OK ||
        ab_obj == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_VM_HANDLE_NULL;
    }
    NativeAssetObject* ab_nat = attach_native(h, ab_obj, 142, path);
    auto loaded = std::make_unique<LoadedAssetBundle>();
    loaded->path = path;
    const auto& dir = dir_r.value();
    const AssetBundleNodeInfo* main_node = nullptr;
    for (const auto& n : dir.nodes) {
        std::string np = n.path;
        std::transform(np.begin(), np.end(), np.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (np.ends_with(".ress") || np.ends_with(".resource")) continue;
        main_node = &n;
        break;
    }
    constexpr uint64_t kMaxBundleNodeBytes = 64ull * 1024ull * 1024ull;
    if (main_node && main_node->size <= kMaxBundleNodeBytes) {
        auto raw_r = dir.extract_node_from_file(path, main_node->path);
        if (raw_r) {
            auto sf_r = SerializedFile::parse(raw_r.value());
            if (sf_r) {
                if (assets_) {
                    auto reg_r = assets_->register_bundle_file(
                        main_node->path, path, dir, std::move(raw_r.value()),
                        std::move(sf_r.value()));
                    if (reg_r) {
                        loaded->sf_ptr = reg_r.value();
                        loaded->loaded_sf = true;
                    }
                } else {
                    loaded->sf_owner.key = path;
                    loaded->sf_owner.full_path = path;
                    loaded->sf_owner.raw_bytes = std::move(raw_r.value());
                    loaded->sf_owner.file = std::move(sf_r.value());
                    loaded->sf_owner.object_index.reserve(loaded->sf_owner.file.objects.size());
                    for (size_t i = 0; i < loaded->sf_owner.file.objects.size(); ++i) {
                        const auto& o = loaded->sf_owner.file.objects[i];
                        loaded->sf_owner.object_index.emplace(o.path_id, i);
                    }
                    loaded->loaded_sf = true;
                }
                const LoadedSerializedFile& sf_ref =
                    loaded->sf_ptr ? *loaded->sf_ptr : loaded->sf_owner;
                const ByteOrder bo =
                    sf_ref.file.header.big_endian ? ByteOrder::Big : ByteOrder::Little;
                for (const auto& o : sf_ref.file.objects) {
                    if (o.class_id != 142) continue;
                    auto pl_r = sf_ref.file.object_payload(sf_ref.raw_bytes, o);
                    if (!pl_r) continue;
                    BinaryReader r(pl_r.value(), bo);
                    auto nm_len = r.read_u32();
                    if (!nm_len || nm_len.value() > 16u * 1024u * 1024u) continue;
                    if (!r.skip(nm_len.value()) || !r.align(4u)) continue;
                    auto preload_cnt = r.read_u32();
                    if (!preload_cnt || preload_cnt.value() > 1000000u) continue;
                    if (!r.skip(static_cast<size_t>(preload_cnt.value()) * 12u)) continue;
                    auto cont_cnt = r.read_u32();
                    if (!cont_cnt || cont_cnt.value() > 1000000u) continue;
                    loaded->container.reserve(cont_cnt.value());
                    for (uint32_t ci = 0; ci < cont_cnt.value(); ++ci) {
                        auto k_len = r.read_u32();
                        if (!k_len || k_len.value() > 65536u) break;
                        auto k_bytes = r.read_bytes(k_len.value());
                        if (!k_bytes || !r.align(4u)) break;
                        std::string key(reinterpret_cast<const char*>(k_bytes.value().data()),
                                        k_bytes.value().size());
                        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
                            return static_cast<char>(std::tolower(c));
                        });
                        (void)r.read_i32(); // preloadIndex
                        (void)r.read_i32(); // preloadSize
                        auto fid = r.read_i32();
                        auto pid = r.read_i64();
                        if (!fid || !pid) break;
                        loaded->container.emplace_back(std::move(key),
                                                       PPtr{fid.value(), pid.value()});
                    }
                    break;
                }
            }
        }
    }
    const size_t n_entries = loaded->container.size();
    const size_t n_objs =
        (loaded->sf_ptr ? loaded->sf_ptr->file.objects.size() : loaded->sf_owner.file.objects.size());
    asset_bundles_.emplace(ab_nat, std::move(loaded));
    log_message(LogLevel::Info, "[AB] LoadFromFile ok: " + path + " (UnityFS v" +
                                    std::to_string(dir.header.format_version) +
                                    ", objs=" + std::to_string(n_objs) +
                                    ", container=" + std::to_string(n_entries) + ")");
    return ab_obj;
}

proscenia_vm_object_t UnityObjectBridge::load_asset_from_bundle_by_id(
    proscenia_script_host_t* h, const NativeAssetObject* ab_nat, int64_t target_pid,
    std::string_view req_name, proscenia_vm_object_t req_type, proscenia_error_buf_t* out_err) {
    if (!h || !ab_nat || target_pid == 0) return PROSCENIA_VM_HANDLE_NULL;
    auto ab_it = asset_bundles_.find(ab_nat);
    if (ab_it != asset_bundles_.end() && ab_it->second && ab_it->second->loaded_sf) {
        auto* ab = ab_it->second.get();
        const LoadedSerializedFile& sf_ref = ab->sf_ptr ? *ab->sf_ptr : ab->sf_owner;
        const auto& sf = sf_ref.file;
        const ByteOrder bo = sf.header.big_endian ? ByteOrder::Big : ByteOrder::Little;
        if (auto cit = ab->cached_assets.find(target_pid);
            cit != ab->cached_assets.end() && cit->second != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->resolve_handle) {
            proscenia_vm_object_t cached = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, cit->second, &cached) == PROSCENIA_SCRIPT_OK &&
                cached != PROSCENIA_VM_HANDLE_NULL) {
                return cached;
            }
        }
        if (auto oit = sf_ref.object_index.find(target_pid); oit != sf_ref.object_index.end()) {
            const auto& o = sf.objects[oit->second];
            auto pl_r = sf.object_payload(sf_ref.raw_bytes, o);
            if (pl_r) {
                const auto pl = pl_r.value();
                proscenia_vm_object_t created = PROSCENIA_VM_HANDLE_NULL;
                if (o.class_id == 290) { // AssetBundleManifest
                    BinaryReader r(pl, bo);
                    auto st = std::make_unique<AssetBundleManifestState>();
                    auto read_s = [&r](std::string& out) -> bool {
                        auto n = r.read_u32();
                        if (!n || n.value() > 16u * 1024u * 1024u) return false;
                        auto bs = r.read_bytes(n.value());
                        if (!bs) return false;
                        out.assign(reinterpret_cast<const char*>(bs.value().data()),
                                   bs.value().size());
                        return static_cast<bool>(r.align(4u));
                    };
                    std::string mname;
                    bool ok = read_s(mname);
                    uint32_t names_cnt = 0;
                    if (ok) {
                        auto c = r.read_u32();
                        ok = c.has_value() && c.value() <= 1000000u;
                        if (ok) names_cnt = c.value();
                    }
                    for (uint32_t i = 0; ok && i < names_cnt; ++i) {
                        auto bid = r.read_i32();
                        std::string bname;
                        if (!bid || !read_s(bname)) {
                            ok = false;
                            break;
                        }
                        std::string low = ab_lower_ascii(bname);
                        st->all_names.push_back(bname);
                        st->id_by_name.emplace(std::move(low), bid.value());
                        st->name_by_id.emplace(bid.value(), std::move(bname));
                    }
                    uint32_t var_cnt = 0;
                    if (ok) {
                        auto c = r.read_u32();
                        ok = c.has_value() && c.value() <= 1000000u;
                        if (ok) var_cnt = c.value();
                    }
                    for (uint32_t i = 0; ok && i < var_cnt; ++i) {
                        auto vid = r.read_i32();
                        if (!vid) {
                            ok = false;
                            break;
                        }
                        if (auto nit = st->name_by_id.find(vid.value());
                            nit != st->name_by_id.end()) {
                            st->variant_names.push_back(nit->second);
                        }
                    }
                    uint32_t info_cnt = 0;
                    if (ok) {
                        auto c = r.read_u32();
                        ok = c.has_value() && c.value() <= 1000000u;
                        if (ok) info_cnt = c.value();
                    }
                    for (uint32_t i = 0; ok && i < info_cnt; ++i) {
                        auto bid = r.read_i32();
                        auto hb = r.read_bytes(16u);
                        auto dc = r.read_u32();
                        if (!bid || !hb || !dc || dc.value() > 100000u) {
                            ok = false;
                            break;
                        }
                        std::array<uint8_t, 16> h128{};
                        std::memcpy(h128.data(), hb.value().data(), 16u);
                        st->hash_by_id.emplace(bid.value(), h128);
                        std::vector<int32_t> deps;
                        deps.reserve(dc.value());
                        for (uint32_t di = 0; di < dc.value(); ++di) {
                            auto d = r.read_i32();
                            if (!d) {
                                ok = false;
                                break;
                            }
                            deps.push_back(d.value());
                        }
                        st->deps_by_id.emplace(bid.value(), std::move(deps));
                    }
                    if (ok && h->vtable->create_object) {
                        proscenia_vm_class_t cls_m = resolve_class(
                            h, "UnityEngine.AssetBundleModule", "UnityEngine",
                            "AssetBundleManifest");
                        if (cls_m != PROSCENIA_VM_HANDLE_NULL &&
                            h->vtable->create_object(h, cls_m, &created, out_err) ==
                                PROSCENIA_SCRIPT_OK &&
                            created != PROSCENIA_VM_HANDLE_NULL) {
                            NativeAssetObject* mnat = attach_native(h, created, 290, mname);
                            const size_t cnt = st->all_names.size();
                            asset_bundle_manifests_.emplace(mnat, std::move(st));
                            log_message(LogLevel::Info,
                                        "[AB] Loaded AssetBundleManifest bundles=" +
                                            std::to_string(cnt));
                        }
                    }
                } else if (o.class_id == 114) { // MonoBehaviour / ScriptableObject
                    // Delegate to materialize_object so cross-bundle MonoScript externals
                    // (e.g. Unity Addressables *_monoscripts.bundle) resolve via AssetDatabase.
                    ResolvedAssetRef ref{&sf_ref, &o, pl};
                    if (auto mat_r = materialize_object(h, ref, out_err);
                        mat_r && mat_r.value() &&
                        mat_r.value()->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                        h->vtable->resolve_handle) {
                        (void)h->vtable->resolve_handle(h, mat_r.value()->gc_handle, &created);
                        log_message(LogLevel::Info,
                                    "[AB] Loaded ScriptableObject " +
                                        mat_r.value()->script_full_name + " (" +
                                        mat_r.value()->name_utf8 + ")");
                    } else if (!mat_r) {
                        log_message(LogLevel::Warning,
                                    "[AB] Failed to load ScriptableObject \"" +
                                        std::string(req_name) + "\": " + mat_r.error().message);
                    }
                } else if (o.class_id == 49 && cls_text_asset_ != PROSCENIA_VM_HANDLE_NULL) {
                    auto ta_r = decode_text_asset(pl, sf.header.big_endian);
                    if (ta_r && h->vtable->create_object &&
                        h->vtable->create_object(h, cls_text_asset_, &created, out_err) ==
                            PROSCENIA_SCRIPT_OK &&
                        created != PROSCENIA_VM_HANDLE_NULL) {
                        NativeAssetObject* nat =
                            attach_native(h, created, 49, ta_r.value().name);
                        nat->text_bytes.assign(ta_r.value().script.begin(),
                                               ta_r.value().script.end());
                    }
                } else if (o.class_id == 1 || o.class_id == 21 || o.class_id == 28 ||
                           o.class_id == 43 || o.class_id == 48 || o.class_id == 74 ||
                           o.class_id == 83 || o.class_id == 91 || o.class_id == 128 ||
                           o.class_id == 213 || o.class_id == 329 || o.class_id == 687078895) {
                    ResolvedAssetRef ref{&sf_ref, &o, pl};
                    if (auto mat_r = materialize_object(h, ref, out_err);
                        mat_r && mat_r.value() &&
                        mat_r.value()->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                        h->vtable->resolve_handle) {
                        (void)h->vtable->resolve_handle(h, mat_r.value()->gc_handle, &created);
                        log_message(LogLevel::Info,
                                    "[AB] Materialized class_id=" + std::to_string(o.class_id) +
                                        " (" + mat_r.value()->name_utf8 + ") from " + sf_ref.key);
                    }
                } else {
                    log_message(LogLevel::Info,
                                "[AB] Unhandled class_id=" + std::to_string(o.class_id) +
                                    " for \"" + std::string(req_name) + "\" in " + ab->path);
                }
                if (created != PROSCENIA_VM_HANDLE_NULL) {
                    if (h->vtable->retain_handle) {
                        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                        if (h->vtable->retain_handle(h, created, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                            gh != PROSCENIA_VM_HANDLE_NULL) {
                            ab->cached_assets.emplace(target_pid, gh);
                        }
                    }
                    return created;
                }
            }
        }
    }
    (void)req_type;
    return PROSCENIA_VM_HANDLE_NULL;
}

proscenia_vm_object_t UnityObjectBridge::load_asset_from_bundle(
    proscenia_script_host_t* h, const NativeAssetObject* ab_nat, std::string_view req_name,
    proscenia_vm_object_t req_type, proscenia_error_buf_t* out_err) {
    if (!h || !ab_nat) return PROSCENIA_VM_HANDLE_NULL;
    std::string name_lower = ab_lower_ascii(req_name);
    std::replace(name_lower.begin(), name_lower.end(), '\\', '/');

    auto ab_it = asset_bundles_.find(ab_nat);
    if (ab_it != asset_bundles_.end() && ab_it->second && ab_it->second->loaded_sf) {
        auto* ab = ab_it->second.get();
        int64_t target_pid = 0;
        if (!name_lower.empty()) {
            for (const auto& [k, pp] : ab->container) {
                if (pp.file_id == 0 && k == name_lower) {
                    target_pid = pp.path_id;
                    break;
                }
            }
            if (target_pid == 0) {
                for (const auto& [k, pp] : ab->container) {
                    if (pp.file_id != 0) continue;
                    const auto sl = k.find_last_of('/');
                    const std::string_view base = (sl == std::string::npos)
                                                      ? std::string_view(k)
                                                      : std::string_view(k).substr(sl + 1u);
                    if (base == name_lower) {
                        target_pid = pp.path_id;
                        break;
                    }
                    const auto dot = base.find_last_of('.');
                    if (dot != std::string_view::npos && base.substr(0u, dot) == name_lower) {
                        target_pid = pp.path_id;
                        break;
                    }
                }
            }
        } else if (!ab->container.empty() && ab->container.front().second.file_id == 0) {
            target_pid = ab->container.front().second.path_id;
        }
        if (target_pid != 0) {
            proscenia_vm_object_t loaded =
                load_asset_from_bundle_by_id(h, ab_nat, target_pid, req_name, req_type, out_err);
            if (loaded != PROSCENIA_VM_HANDLE_NULL) return loaded;
        }
    }
    // Fallback: lightweight placeholder for VideoClip requests so huge UnityFS video bundles
    // (hundreds of MB) don't get buffered into RAM when no video decoder backend is attached.
    if (req_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object_from_type) {
        proscenia_vm_object_t asset_obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_from_type(h, req_type, &asset_obj, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            asset_obj != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_class_t acls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_fc = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class && h->vtable->find_method &&
                h->vtable->get_object_class(h, asset_obj, &acls) == PROSCENIA_SCRIPT_OK && acls &&
                h->vtable->find_method(h, acls, "get_frameCount", 0u, &m_fc) ==
                    PROSCENIA_SCRIPT_OK &&
                m_fc != PROSCENIA_VM_HANDLE_NULL) {
                (void)attach_native(
                    h, asset_obj, 329,
                    req_name.empty() ? ab_nat->name_utf8 : std::string(req_name));
                log_message(LogLevel::Info, "[AB] LoadAsset VideoClip \"" + std::string(req_name) +
                                                "\" from " + ab_nat->name_utf8);
                return asset_obj;
            }
        }
    }
    return PROSCENIA_VM_HANDLE_NULL;
}


} // namespace proscenia
