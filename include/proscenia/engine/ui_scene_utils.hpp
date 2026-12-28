#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "proscenia/core/math.hpp"
#include "proscenia/engine/ui_layout.hpp"

namespace proscenia {

struct NativeAssetObject;

// Platform-independent 2D/UI/scene utilities shared across player targets (macOS, Android, etc.).
// Keeps Unity UGUI/Canvas/RectTransform/Transform/Text alignment and hit-testing behavior aligned.

std::string to_lower_ascii(std::string_view s);
std::string strip_rich_text_tags(std::string_view in);
struct RichTextColor {
    uint8_t r = 255u;
    uint8_t g = 255u;
    uint8_t b = 255u;
    uint8_t has_override = 0u; // 1 when inside an explicit <color=...> or <#...> tag.
};
struct RichTextSize {
    float value = 1.0f;   // scale factor (mode=1), absolute font units (mode=2), delta (mode=3).
    uint8_t mode = 0u;    // 0=inherit, 1=relative (% / em), 2=absolute, 3=delta (+/-).
};
struct RichTextAlpha {
    std::string clean;
    std::vector<uint8_t> char_alpha;       // One entry per UTF-8 codepoint in `clean` (excluding '\r').
    std::vector<RichTextColor> char_color; // One entry per UTF-8 codepoint in `clean` (excluding '\r').
    std::vector<RichTextSize> char_size;   // One entry per UTF-8 codepoint in `clean` (excluding '\r').
    bool has_alpha = false;                // True if any emitted codepoint has alpha < 255.
    bool has_color = false;                // True if any visible codepoint has an inline <color> override.
    bool has_size = false;                 // True if any visible codepoint has an inline <size> override.
    bool uniform_color = false;            // True if every visible codepoint shares one identical override RGB.
    uint8_t uniform_r = 255u;
    uint8_t uniform_g = 255u;
    uint8_t uniform_b = 255u;
};
// Strips rich-text tags (like strip_rich_text_tags) while tracking TextMeshPro / UGUI
// <alpha=#X/#XX>, <color=...>, and <#RGB/#RGBA/#RRGGBB/#RRGGBBAA> per-codepoint styles.
// Basis: public Unity UGUI Rich Text and TextMeshPro Rich Text documentation.
RichTextAlpha parse_rich_text_alpha(std::string_view in);
// Quantizes 0..255 per-codepoint alpha into 17 deterministic buckets (isolating 0 and 255)
// and returns an RLE-encoded cache key suffix so typewriter fades reuse cached textures safely.
std::string quantize_and_encode_alpha_key(const std::vector<uint8_t>& char_alpha,
                                          std::vector<uint8_t>& out_quantized);
std::string normalize_font_key(std::string_view s);

struct UiTextAlign {
    int32_t horiz = 1; // 0=Left, 1=Center, 2=Right, 3=Justified
    int32_t vert = 1;  // 0=Top, 1=Middle, 2=Bottom
};

// Maps UnityEngine.TextAnchor (0..8) or TMPro.TextAlignmentOptions flags into alignment indices.
// Basis: public UnityEngine.TextAnchor and TMPro.TextAlignmentOptions documentation.
UiTextAlign map_text_alignment_full(int32_t unity_align, bool is_tmp) noexcept;
bool is_tmp_text_component(const NativeAssetObject& comp) noexcept;

Rect intersect_rect(const Rect& a, const Rect& b) noexcept;
float quat_to_screen_rotation_rad(const Quat& q) noexcept;

// Normalizes pointer coordinates against a Slider track honoring UnityEngine.UI.Slider.Direction:
// 0=LeftToRight, 1=RightToLeft, 2=BottomToTop, 3=TopToBottom (top-down screen coordinates).
float compute_slider_norm(const Rect& track, int32_t dir, float gx, float gy) noexcept;

// Double-precision column-major 4x4 transform matching Unity Y-up TRS order so BackToFrontZ
// deltas and nested 3D rotations remain accurate across targets.
struct Mat4d {
    double m[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    static Mat4d trs(const Vec3& t, const Quat& q, const Vec3& s) noexcept;
    static Mat4d mul(const Mat4d& a, const Mat4d& b) noexcept;
    void transform_point(double px, double py, double pz, double& ox, double& oy,
                         double& oz) const noexcept;
    double wx() const noexcept { return m[12]; }
    double wy() const noexcept { return m[13]; }
    double wz() const noexcept { return m[14]; }
};

Mat4d compute_world_mat4d(const NativeAssetObject* go) noexcept;
bool is_hierarchy_active(const NativeAssetObject* go) noexcept;
void compute_world_trs_2d(const NativeAssetObject* go, float& wx, float& wy, float& wz, float& sx,
                          float& sy, float& rot_rad) noexcept;

struct UiHitEntry {
    const NativeAssetObject* comp = nullptr; // nullptr = opaque/raycast blocker
    bool is_pointer_only = false;
    bool is_slider = false;
    bool is_scroll_rect = false;
    int32_t slider_dir = 0;
    Rect rect{};
    Rect value_rect{}; // slider track bounds used for [0, 1] normalization
    std::string name;
    const NativeAssetObject* owner_go = nullptr;
    uint8_t pointer_mask = 0u;
};

// Returns true if `node` (or a non-interactive, non-Canvas descendant within depth <= 2) holds an
// enabled Graphic with raycastTarget enabled, matching Unity UGUI GraphicRaycaster bubbling rules.
bool has_raycast_graphic_for_handler(const NativeAssetObject* node, int depth = 0) noexcept;

// Inserts a pointer-handler hit entry honoring GraphicRaycaster ordering:
// - Graphic-backed handlers (including direct-child Graphic containers) push at the foreground.
// - Non-Graphic Canvas roots are skipped so they never steal clicks.
// - Non-Graphic background catch-all receivers insert at `canvas_hits_start` (above lower
//   Canvases, below foreground buttons/modals in the same or higher Canvases).
void insert_ui_pointer_hit(std::vector<UiHitEntry>& ui_hits, size_t canvas_hits_start,
                           const NativeAssetObject* comp, bool go_has_canvas, const Rect& hit_rect,
                           std::string_view go_name);

struct UiClickTarget {
    bool hit = false;
    bool blocked = false;
    std::string blocked_name;
    const NativeAssetObject* primary_comp = nullptr;
    bool primary_slider = false;
    int32_t primary_slider_dir = 0;
    Rect primary_value_rect{};
    std::string hit_name;
    std::vector<const NativeAssetObject*> pointer_comps;
    const NativeAssetObject* hit_go = nullptr;
};

// Resolves a screen-space pointer down event against `ui_hits` (topmost first).
// Matches Unity ExecuteEvents ordering: primary UGUI control (Button/Toggle/Dropdown/Slider)
// updates before sibling IPointer*Handler / EventTrigger callbacks; hitting a child graphic or
// hover-only handler bubbles up to the nearest ancestor Selectable or press/click handler.
UiClickTarget resolve_ui_click_target(const std::vector<UiHitEntry>& ui_hits, float gx, float gy);

// Collects the ancestor chain of Selectables and hover-capable pointer handlers starting from the
// topmost UI raycast hit at `(gx, gy)`, matching Unity ExecuteEvents OnPointerEnter/Exit bubbling.
std::vector<const NativeAssetObject*> collect_ui_hover_comps(const std::vector<UiHitEntry>& ui_hits,
                                                             float gx, float gy);

// Resolves the topmost active ScrollRect entry containing `(gx, gy)` for mouse-wheel OnScroll.
const NativeAssetObject* resolve_ui_scroll_target(const std::vector<UiHitEntry>& ui_hits, float gx,
                                                  float gy) noexcept;

struct RootCanvasItem {
    const NativeAssetObject* cv = nullptr;
    const NativeAssetObject* go = nullptr;
    float cam_depth = 0.0f;
    int32_t sorting_layer_id = 0;
    int32_t sorting_order = 0;
    int32_t render_mode = 0;
    float sort_depth = 0.0f;
    float anc_alpha = 1.0f;
    bool anc_interact = true;
    bool anc_blocks = true;
};

struct DeferredOverlayCanvas {
    const NativeAssetObject* go = nullptr;
    Rect parent_rect{};
    Rect rect{};
    int32_t sorting_order = 0;
    float alpha = 1.0f;
    bool interact = true;
    bool blocks = true;
    float rot = 0.0f;
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    bool flip_x = false;
    bool flip_y = false;
    float cam_depth = 0.0f;
    int32_t sorting_layer_id = 0;
};

// Collects active, visible root Canvases with CanvasGroup ancestor propagation and sorts them by
// (camera depth, sortingLayerID, sortingOrder, planeDistance/localPosition.z descending).
std::vector<RootCanvasItem> collect_sorted_root_canvases(
    const std::vector<std::unique_ptr<NativeAssetObject>>& objects);

// Computes effective UI scale from CanvasScaler ScaleWithScreenSize (MatchWidthOrHeight log2 lerp,
// Expand min, or Shrink max) falling back to vh / 1080.0f, clamped to >= 0.1f.
float compute_canvas_scale_factor(const NativeAssetObject* canvas_go, float vw, float vh) noexcept;

// Centered aspect-fit presentation geometry locking a game canvas aspect ratio inside an
// arbitrary physical display/window framebuffer (e.g. 16:9 game on 16:10 MacBook or 21:9 display).
struct AspectFitPresentation {
    uint32_t render_width = 1280u;  // Pixel width of locked-aspect render canvas
    uint32_t render_height = 720u;  // Pixel height of locked-aspect render canvas
    Rect present_rect{};            // Centered aspect-fit rect inside physical display (top-down px)
    bool letterboxed = false;       // True when present_rect is a strict sub-rect of physical display
};

// Computes centered aspect-fit presentation inside `phys_w x phys_h` preserving `ref_w / ref_h`.
// `render_width x render_height` tracks `present_rect` pixel dimensions (clamped to `max_rt_dim`
// proportionally) so Retina/fullscreen stays sharp while keeping exact aspect ratio.
AspectFitPresentation compute_aspect_fit_presentation(uint32_t phys_w, uint32_t phys_h,
                                                      uint32_t ref_w, uint32_t ref_h,
                                                      uint32_t max_rt_dim = 4096u) noexcept;

// Fits a requested windowed size into usable display bounds while preserving `req_w / req_h`.
void compute_aspect_fit_window_size(int32_t req_w, int32_t req_h, int32_t max_w, int32_t max_h,
                                    int32_t& out_w, int32_t& out_h) noexcept;

// Maps a top-down physical framebuffer point into `[0, render_width] x [0, render_height]`.
// Returns true iff the point lies inside `pres.present_rect` (outside black letterbox bars).
bool map_physical_to_canvas_point(const AspectFitPresentation& pres, float phys_x, float phys_y,
                                  float& out_gx, float& out_gy) noexcept;

// Returns CanvasScaler.referencePixelsPerUnit (default 100.0f) for Sprite/Image layout sizing.
float compute_canvas_ref_ppu(const NativeAssetObject* canvas_go) noexcept;

// Computes UnityEngine.UI.Image preferred size in screen pixels for ContentSizeFitter/LayoutGroup:
// sprite.rect.size * (referencePixelsPerUnit / sprite.pixelsPerUnit) * ui_scale.
Vec2 compute_image_preferred_size(const NativeAssetObject* sprite, float ref_ppu,
                                  float ui_scale) noexcept;

Rect compute_rect_transform_scaled(const NativeAssetObject* tr, const Rect& parent_rect, float sx,
                                   float sy) noexcept;

struct UiTransformScaleResult {
    Rect rect{};
    bool flip_x = false;
    bool flip_y = false;
};

// Applies a RectTransform's local_scale (including negative-axis mirroring across its pivot) and
// reflects the resulting rect inside `parent_rect` when an ancestor is already mirrored.
// Basis: public UnityEngine.RectTransform pivot + Transform.localScale mirroring semantics.
UiTransformScaleResult apply_ui_rect_local_scale(const Rect& unscaled_rect, const Rect& parent_rect,
                                                 const Vec2& pivot, const Vec3& local_scale,
                                                 bool parent_flip_x, bool parent_flip_y) noexcept;

// Flips a top-down UV rect along X and/or Y while preserving texel coverage.
Rect apply_ui_uv_flip(const Rect& uv, bool flip_x, bool flip_y) noexcept;

LayoutElementSpec get_game_object_layout_element(const NativeAssetObject* go) noexcept;

} // namespace proscenia
