#include "proscenia/engine/freetype_text_rasterizer.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/serialized_file.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_GLYPH_H
#include FT_TRUETYPE_IDS_H

#if defined(PROSCENIA_HAS_HARFBUZZ)
#include <hb-ft.h>
#include <hb.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace proscenia {

namespace {

constexpr float kPad = 4.0f;
constexpr float kMinFontPx = 10.0f;
constexpr float kMaxFontPx = 320.0f;
constexpr float kMinStyledPx = 8.0f;
constexpr float kMaxStyledPx = 256.0f;
constexpr size_t kMaxCachedGlyphs = 4096u;
constexpr size_t kMaxCachedGlyphBytes = 16u * 1024u * 1024u;

struct DecodedCp {
    uint32_t cp = 0;
    size_t orig_idx = 0; // Matches parse_rich_text_alpha codepoint index (excludes '\r').
};

std::vector<DecodedCp> decode_utf8(std::string_view s) {
    std::vector<DecodedCp> out;
    out.reserve(s.size());
    size_t i = 0;
    size_t orig = 0;
    while (i < s.size()) {
        const uint8_t c0 = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0xFFFDu;
        size_t adv = 1u;
        if (c0 < 0x80u) {
            cp = c0;
            adv = 1u;
        } else if ((c0 & 0xE0u) == 0xC0u && i + 1u < s.size()) {
            const uint8_t c1 = static_cast<uint8_t>(s[i + 1u]);
            if ((c1 & 0xC0u) == 0x80u) {
                cp = ((static_cast<uint32_t>(c0 & 0x1Fu) << 6u) |
                      static_cast<uint32_t>(c1 & 0x3Fu));
                if (cp < 0x80u) cp = 0xFFFDu;
                adv = 2u;
            }
        } else if ((c0 & 0xF0u) == 0xE0u && i + 2u < s.size()) {
            const uint8_t c1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t c2 = static_cast<uint8_t>(s[i + 2u]);
            if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u) {
                cp = ((static_cast<uint32_t>(c0 & 0x0Fu) << 12u) |
                      (static_cast<uint32_t>(c1 & 0x3Fu) << 6u) |
                      static_cast<uint32_t>(c2 & 0x3Fu));
                if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0xFFFDu;
                adv = 3u;
            }
        } else if ((c0 & 0xF8u) == 0xF0u && i + 3u < s.size()) {
            const uint8_t c1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t c2 = static_cast<uint8_t>(s[i + 2u]);
            const uint8_t c3 = static_cast<uint8_t>(s[i + 3u]);
            if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u && (c3 & 0xC0u) == 0x80u) {
                cp = ((static_cast<uint32_t>(c0 & 0x07u) << 18u) |
                      (static_cast<uint32_t>(c1 & 0x3Fu) << 12u) |
                      (static_cast<uint32_t>(c2 & 0x3Fu) << 6u) |
                      static_cast<uint32_t>(c3 & 0x3Fu));
                if (cp < 0x10000u || cp > 0x10FFFFu) cp = 0xFFFDu;
                adv = 4u;
            }
        }
        i += adv;
        if (cp == '\r') continue;
        out.push_back(DecodedCp{cp, orig});
        ++orig;
    }
    return out;
}

bool is_whitespace(uint32_t cp) noexcept {
    return cp == ' ' || cp == '\t' || cp == 0x3000u;
}

bool is_cjk_breakable(uint32_t cp) noexcept {
    // Kana, CJK Unified Ideographs, CJK Extensions A/B, Hangul Syllables, CJK Compatibility,
    // Fullwidth forms, and general CJK symbols/punctuation.
    return (cp >= 0x2E80u && cp <= 0x9FFFu) || (cp >= 0xAC00u && cp <= 0xD7AFu) ||
           (cp >= 0xF900u && cp <= 0xFAFFu) || (cp >= 0xFE30u && cp <= 0xFE4Fu) ||
           (cp >= 0xFF00u && cp <= 0xFFEFu) || (cp >= 0x20000u && cp <= 0x2FA1Fu);
}

bool is_no_line_start(uint32_t cp) noexcept {
    // Common Japanese/Chinese closing punctuation & small kana that should not start a wrapped line.
    switch (cp) {
        case 0x3001u: // 、
        case 0x3002u: // 。
        case 0x3009u: // 〉
        case 0x300Bu: // 》
        case 0x300Du: // 」
        case 0x300Fu: // 』
        case 0x3011u: // 】
        case 0x3015u: // 〕
        case 0x3017u: // 〗
        case 0x3019u: // 〙
        case 0x301Bu: // 〛
        case 0x3041u: // ぁ
        case 0x3043u: // ぃ
        case 0x3045u: // ぅ
        case 0x3047u: // ぇ
        case 0x3049u: // ぉ
        case 0x3063u: // っ
        case 0x3083u: // ゃ
        case 0x3085u: // ゅ
        case 0x3087u: // ょ
        case 0x30A1u: // ァ
        case 0x30A3u: // ィ
        case 0x30A5u: // ゥ
        case 0x30A7u: // ェ
        case 0x30A9u: // ォ
        case 0x30C3u: // ッ
        case 0x30E3u: // ャ
        case 0x30E5u: // ュ
        case 0x30E7u: // ョ
        case 0x30FCu: // ー
        case 0xFF01u: // ！
        case 0xFF09u: // ）
        case 0xFF0Cu: // ，
        case 0xFF0Eu: // ．
        case 0xFF1Au: // ：
        case 0xFF1Bu: // ；
        case 0xFF1Fu: // ？
        case 0xFF3Du: // ］
        case 0xFF5Du: // ｝
        case ')':
        case ']':
        case '}':
        case ',':
        case '.':
        case '!':
        case '?':
        case ':':
        case ';':
            return true;
        default:
            return false;
    }
}

bool wants_serif_fallback(std::string_view norm) noexcept {
    return norm.find("mincho") != std::string_view::npos ||
           norm.find("serif") != std::string_view::npos ||
           norm.find("song") != std::string_view::npos ||
           norm.find("ming") != std::string_view::npos ||
           norm.find("myungjo") != std::string_view::npos;
}

bool file_exists_regular(const char* path) noexcept {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

struct GlyphKey {
    uint32_t face_id = 0;
    uint32_t glyph_index = 0;
    int32_t size_26_6 = 0;

    bool operator==(const GlyphKey& o) const noexcept {
        return face_id == o.face_id && glyph_index == o.glyph_index && size_26_6 == o.size_26_6;
    }
};

struct GlyphKeyHash {
    size_t operator()(const GlyphKey& k) const noexcept {
        uint64_t h = static_cast<uint64_t>(k.face_id) * 0x9E3779B97F4A7C15ULL;
        h ^= static_cast<uint64_t>(k.glyph_index) + 0x9E3779B97F4A7C15ULL + (h << 6u) + (h >> 2u);
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.size_26_6)) + 0x9E3779B97F4A7C15ULL +
             (h << 6u) + (h >> 2u);
        return static_cast<size_t>(h);
    }
};

struct CachedGlyph {
    int32_t left = 0;
    int32_t top = 0;
    int32_t width = 0;
    int32_t rows = 0;
    std::vector<uint8_t> alpha; // Tight width * rows grayscale coverage [0..255]
};

struct FaceEntry {
    uint32_t id = 0;
    FT_Face face = nullptr;
#if defined(PROSCENIA_HAS_HARFBUZZ)
    hb_font_t* hb_font = nullptr;
#endif
    int32_t cur_size_26_6 = -1;
    std::unique_ptr<std::vector<uint8_t>> owned_bytes; // Non-null for memory-loaded fonts

    FaceEntry() = default;
    ~FaceEntry() {
#if defined(PROSCENIA_HAS_HARFBUZZ)
        if (hb_font) {
            hb_font_destroy(hb_font);
            hb_font = nullptr;
        }
#endif
        if (face) {
            FT_Done_Face(face);
            face = nullptr;
        }
    }
    FaceEntry(const FaceEntry&) = delete;
    FaceEntry& operator=(const FaceEntry&) = delete;
};

struct FallbackSlot {
    std::string path;
    bool attempted = false;
    std::unique_ptr<FaceEntry> entry;
};

struct ShapedGlyph {
    FaceEntry* face = nullptr;
    uint32_t glyph_index = 0;
    int32_t size_26_6 = 0;
    size_t orig_idx = 0;
    float x_offset = 0.0f;
    float y_offset = 0.0f;
    float x_advance = 0.0f;
    uint32_t cp = 0; // Original codepoint (for justified space expansion)
};

struct RunMetrics {
    float ascent = 1.0f;
    float descent = 0.0f;
    float leading = 0.0f;
};

struct LayoutLine {
    std::vector<ShapedGlyph> glyphs;
    float width = 0.0f;
    float ascent = 1.0f;
    float descent = 0.0f;
    float leading = 0.0f;
    bool end_of_paragraph = true;
};

struct LayoutResult {
    std::vector<LayoutLine> lines;
    float max_width = 0.0f;
    float total_height = 0.0f;
    float eff_height = 0.0f; // Excludes trailing line leading on the last line.
    float tight_height = 0.0f;
};

// Ordered plain-file fallback font candidates across macOS, Linux, Android, and Windows.
// Zero platform UI framework APIs are used.
const char* const kSansFallbackPaths[] = {
    // macOS (Hiragino Kaku Gothic / PingFang / Hiragino Sans GB / STHeiti / Helvetica)
    "/System/Library/Fonts/\xe3\x83\x92\xe3\x83\xa9\xe3\x82\xad\xe3\x82\x99\xe3\x83\x8e\xe8\xa7\x92\xe3\x82\xb3\xe3\x82\x99\xe3\x82\xb7\xe3\x83\x83\xe3\x82\xaf W3.ttc",
    "/System/Library/Fonts/PingFang.ttc",
    "/System/Library/Fonts/Hiragino Sans GB.ttc",
    "/System/Library/Fonts/STHeiti Medium.ttc",
    "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
    "/System/Library/Fonts/Helvetica.ttc",
    "/System/Library/Fonts/CJKSymbolsFallback.ttc",
    // Linux
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJKjp-Regular.otf",
    "/usr/share/fonts/opentype/noto/NotoSansCJKsc-Regular.otf",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    // Android
    "/system/fonts/NotoSansCJK-Regular.ttc",
    "/system/fonts/DroidSansFallback.ttf",
    "/system/fonts/Roboto-Regular.ttf",
    // Windows
    "C:/Windows/Fonts/msyh.ttc",
    "C:/Windows/Fonts/msgothic.ttc",
    "C:/Windows/Fonts/meiryo.ttc",
    "C:/Windows/Fonts/segoeui.ttf",
};

const char* const kSerifFallbackPaths[] = {
    // macOS (Hiragino Mincho ProN / Songti / Times)
    "/System/Library/Fonts/\xe3\x83\x92\xe3\x83\xa9\xe3\x82\xad\xe3\x82\x99\xe3\x83\x8e\xe6\x98\x8e\xe6\x9c\x9d ProN.ttc",
    "/System/Library/Fonts/Supplemental/Songti.ttc",
    "/System/Library/Fonts/Supplemental/Times New Roman.ttf",
    "/System/Library/Fonts/Times.ttc",
    // Linux
    "/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSerifCJKjp-Regular.otf",
    "/usr/share/fonts/opentype/noto/NotoSerifCJKsc-Regular.otf",
    "/usr/share/fonts/truetype/noto/NotoSerif-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf",
    // Android
    "/system/fonts/NotoSerifCJK-Regular.ttc",
    "/system/fonts/NotoSerif-Regular.ttf",
    // Windows
    "C:/Windows/Fonts/simsun.ttc",
    "C:/Windows/Fonts/msmincho.ttc",
    "C:/Windows/Fonts/yumin.ttf",
    "C:/Windows/Fonts/times.ttf",
};

int32_t to_size_26_6(float px) noexcept {
    const float clamped = std::clamp(px, 4.0f, kMaxFontPx);
    return static_cast<int32_t>(std::lround(clamped * 64.0f));
}

} // namespace

struct FreeTypeTextRasterizer::Impl {
    FT_Library ft_lib = nullptr;
    mutable uint32_t next_face_id = 1u;
    mutable std::vector<std::unique_ptr<FaceEntry>> embedded_faces;
    mutable std::unordered_map<std::string, FaceEntry*> by_key;
    mutable std::vector<std::pair<std::string, std::string>> pending_font_bundles;
    mutable std::vector<FallbackSlot> sans_fallbacks;
    mutable std::vector<FallbackSlot> serif_fallbacks;

    using LruList = std::list<std::pair<GlyphKey, CachedGlyph>>;
    mutable LruList glyph_lru;
    mutable std::unordered_map<GlyphKey, LruList::iterator, GlyphKeyHash> glyph_map;
    mutable size_t glyph_bytes_total = 0u;

    Impl() {
        if (FT_Init_FreeType(&ft_lib) != 0) {
            ft_lib = nullptr;
            return;
        }
        discover_fallbacks();
    }

    ~Impl() {
        glyph_map.clear();
        glyph_lru.clear();
        embedded_faces.clear();
        sans_fallbacks.clear();
        serif_fallbacks.clear();
        by_key.clear();
        if (ft_lib) {
            FT_Done_FreeType(ft_lib);
            ft_lib = nullptr;
        }
    }

    void discover_fallbacks() {
        std::unordered_set<std::string> seen;
        auto scan = [&](const char* const* paths, size_t n, std::vector<FallbackSlot>& dst) {
            for (size_t i = 0; i < n; ++i) {
                const char* p = paths[i];
                if (!file_exists_regular(p)) continue;
                if (!seen.insert(p).second) continue;
                FallbackSlot slot{};
                slot.path = p;
                dst.push_back(std::move(slot));
            }
        };
        scan(kSansFallbackPaths, sizeof(kSansFallbackPaths) / sizeof(kSansFallbackPaths[0]),
             sans_fallbacks);
        scan(kSerifFallbackPaths, sizeof(kSerifFallbackPaths) / sizeof(kSerifFallbackPaths[0]),
             serif_fallbacks);
    }

    void init_hb_font(FaceEntry* entry) const {
#if defined(PROSCENIA_HAS_HARFBUZZ)
        if (!entry || !entry->face || entry->hb_font) return;
        entry->hb_font = hb_ft_font_create_referenced(entry->face);
#else
        (void)entry;
#endif
    }

    bool ensure_unicode_charmap(FT_Face face) const noexcept {
        if (!face) return false;
        if (face->charmap && face->charmap->encoding == FT_ENCODING_UNICODE) return true;
        if (FT_Select_Charmap(face, FT_ENCODING_UNICODE) == 0) return true;
        // Fallback: try Microsoft Unicode BMP/Full encodings if generic select failed.
        for (int i = 0; i < face->num_charmaps; ++i) {
            FT_CharMap cm = face->charmaps[i];
            if (cm->encoding == FT_ENCODING_UNICODE ||
                (cm->platform_id == TT_PLATFORM_MICROSOFT &&
                 (cm->encoding_id == TT_MS_ID_UNICODE_CS || cm->encoding_id == TT_MS_ID_UCS_4))) {
                if (FT_Set_Charmap(face, cm) == 0) return true;
            }
        }
        return face->charmap != nullptr;
    }

    bool set_face_size(FaceEntry* entry, int32_t size_26_6) const noexcept {
        if (!entry || !entry->face || size_26_6 <= 0) return false;
        if (entry->cur_size_26_6 == size_26_6) return true;
        FT_Error err = FT_Set_Char_Size(entry->face, 0, static_cast<FT_F26Dot6>(size_26_6), 72u,
                                        72u);
        if (err != 0) {
            const FT_UInt px_u = static_cast<FT_UInt>(std::max(1, (size_26_6 + 32) / 64));
            err = FT_Set_Pixel_Sizes(entry->face, 0u, px_u);
            if (err != 0) return false;
        }
        entry->cur_size_26_6 = size_26_6;
#if defined(PROSCENIA_HAS_HARFBUZZ)
        if (entry->hb_font) {
            hb_ft_font_changed(entry->hb_font);
        }
#endif
        return true;
    }

    RunMetrics face_metrics(FaceEntry* entry, int32_t size_26_6) const noexcept {
        RunMetrics m{};
        if (!entry || !entry->face || !set_face_size(entry, size_26_6)) {
            const float px = static_cast<float>(size_26_6) / 64.0f;
            m.ascent = px * 0.8f;
            m.descent = px * 0.2f;
            m.leading = 0.0f;
            return m;
        }
        const FT_Size_Metrics& sm = entry->face->size->metrics;
        const float px = static_cast<float>(size_26_6) / 64.0f;
        const float asc = static_cast<float>(sm.ascender) / 64.0f;
        const float desc = static_cast<float>(-sm.descender) / 64.0f;
        const float h = static_cast<float>(sm.height) / 64.0f;
        m.ascent = (asc > 0.5f) ? asc : px * 0.8f;
        m.descent = (desc >= 0.0f) ? desc : px * 0.2f;
        m.leading = std::max(0.0f, h - (m.ascent + m.descent));
        return m;
    }

    FaceEntry* open_fallback(FallbackSlot& slot) const {
        if (slot.attempted) return slot.entry.get();
        slot.attempted = true;
        if (!ft_lib) return nullptr;
        FT_Face face = nullptr;
        if (FT_New_Face(ft_lib, slot.path.c_str(), 0, &face) != 0 || !face) return nullptr;
        if (!ensure_unicode_charmap(face)) {
            FT_Done_Face(face);
            return nullptr;
        }
        auto entry = std::make_unique<FaceEntry>();
        entry->id = next_face_id++;
        entry->face = face;
        init_hb_font(entry.get());
        slot.entry = std::move(entry);
        return slot.entry.get();
    }

    void add_key(std::string_view raw, FaceEntry* entry) const {
        if (raw.empty() || !entry) return;
        std::string k = normalize_font_key(raw);
        if (!k.empty()) by_key.emplace(std::move(k), entry);
    }

    bool register_font_memory_impl(std::string_view name, const uint8_t* data, size_t size,
                                   const std::vector<std::string>* extra_names = nullptr,
                                   bool log_face = false) const {
        if (!ft_lib || !data || size == 0u ||
            size > static_cast<size_t>(std::numeric_limits<FT_Long>::max())) {
            return false;
        }
        auto buf = std::make_unique<std::vector<uint8_t>>(data, data + size);
        FT_Face face = nullptr;
        if (FT_New_Memory_Face(ft_lib, buf->data(), static_cast<FT_Long>(buf->size()), 0, &face) !=
                0 ||
            !face) {
            return false;
        }
        if (!ensure_unicode_charmap(face)) {
            FT_Done_Face(face);
            return false;
        }
        auto entry = std::make_unique<FaceEntry>();
        entry->id = next_face_id++;
        entry->face = face;
        entry->owned_bytes = std::move(buf);
        init_hb_font(entry.get());
        FaceEntry* ptr = entry.get();
        embedded_faces.push_back(std::move(entry));

        add_key(name, ptr);
        if (extra_names) {
            for (const auto& fn : *extra_names) add_key(fn, ptr);
        }
        if (face->family_name && face->family_name[0] != '\0') {
            add_key(face->family_name, ptr);
        }
        if (const char* ps = FT_Get_Postscript_Name(face); ps && ps[0] != '\0') {
            add_key(ps, ptr);
        }
        if (log_face) {
            std::printf("[FONT] FreeType embedded font name=\"%.*s\" family=\"%s\"\n",
                        static_cast<int>(name.size()), name.data(),
                        face->family_name ? face->family_name : "");
        }
        return true;
    }

    void try_load_matching_font_bundle(const std::string& norm_key) const {
        if (norm_key.size() < 4u || pending_font_bundles.empty()) return;
        for (auto it = pending_font_bundles.begin(); it != pending_font_bundles.end();) {
            if (it->first.find(norm_key) == std::string::npos) {
                ++it;
                continue;
            }
            const std::string bpath = it->second;
            it = pending_font_bundles.erase(it);
            auto dir_r = AssetBundleDirectory::parse_file(bpath);
            if (!dir_r) continue;
            const auto& dir = dir_r.value();
            for (const auto& node : dir.nodes) {
                if (node.path.ends_with(".resS") || node.path.ends_with(".resource")) continue;
                auto bytes_r = dir.extract_node_from_file(bpath, node.path);
                if (!bytes_r) continue;
                auto sf_r = SerializedFile::parse(bytes_r.value());
                if (!sf_r) continue;
                const auto& sf = sf_r.value();
                for (const auto& obj : sf.objects) {
                    if (obj.class_id != 128) continue;
                    auto pl_r = sf.object_payload(bytes_r.value(), obj);
                    if (!pl_r) continue;
                    auto fr = decode_font(pl_r.value(), sf.header.big_endian);
                    if (!fr || fr.value().font_data.empty()) continue;
                    const auto& fa = fr.value();
                    if (register_font_memory_impl(fa.name, fa.font_data.data(), fa.font_data.size(),
                                                  &fa.font_names, true)) {
                        if (!embedded_faces.empty() && !by_key.contains(norm_key)) {
                            by_key.emplace(norm_key, embedded_faces.back().get());
                        }
                    }
                }
            }
            if (by_key.contains(norm_key)) break;
        }
    }

    std::vector<FaceEntry*> build_face_chain(const std::string& preferred_name) const {
        std::vector<FaceEntry*> chain;
        std::unordered_set<uint32_t> seen;
        auto push_unique = [&](FaceEntry* e) {
            if (!e || !seen.insert(e->id).second) return;
            chain.push_back(e);
        };

        std::string norm;
        if (!preferred_name.empty()) {
            norm = normalize_font_key(preferred_name);
            auto it = by_key.find(norm);
            if (it == by_key.end()) {
                try_load_matching_font_bundle(norm);
                it = by_key.find(norm);
            }
            if (it != by_key.end()) {
                push_unique(it->second);
            }
        }

        const bool want_serif = wants_serif_fallback(norm);
        if (want_serif) {
            for (auto& slot : serif_fallbacks) push_unique(open_fallback(slot));
            for (auto& slot : sans_fallbacks) push_unique(open_fallback(slot));
        } else {
            for (auto& slot : sans_fallbacks) push_unique(open_fallback(slot));
            for (auto& slot : serif_fallbacks) push_unique(open_fallback(slot));
        }
        return chain;
    }

    FaceEntry* pick_face_for_cp(const std::vector<FaceEntry*>& chain, uint32_t cp) const noexcept {
        if (chain.empty()) return nullptr;
        if (cp == ' ' || cp == '\t') return chain.front();
        for (FaceEntry* e : chain) {
            if (FT_Get_Char_Index(e->face, static_cast<FT_ULong>(cp)) != 0u) return e;
        }
        return chain.front();
    }

    void shape_segment(FaceEntry* entry, int32_t size_26_6,
                       const std::vector<DecodedCp>& cps, size_t start, size_t count,
                       std::vector<ShapedGlyph>& out) const {
        if (!entry || !entry->face || count == 0u) return;
        if (!set_face_size(entry, size_26_6)) return;

#if defined(PROSCENIA_HAS_HARFBUZZ)
        if (entry->hb_font) {
            hb_buffer_t* hb_buf = hb_buffer_create();
            if (hb_buf) {
                hb_buffer_set_cluster_level(hb_buf, HB_BUFFER_CLUSTER_LEVEL_MONOTONE_CHARACTERS);
                for (size_t i = 0; i < count; ++i) {
                    hb_buffer_add(hb_buf, static_cast<hb_codepoint_t>(cps[start + i].cp),
                                  static_cast<unsigned int>(start + i));
                }
                hb_buffer_guess_segment_properties(hb_buf);
                hb_shape(entry->hb_font, hb_buf, nullptr, 0u);

                unsigned int g_count = 0u;
                const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(hb_buf, &g_count);
                const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(hb_buf, &g_count);
                for (unsigned int i = 0; i < g_count; ++i) {
                    const size_t seg_idx = std::min<size_t>(infos[i].cluster, cps.size() - 1u);
                    ShapedGlyph sg{};
                    sg.face = entry;
                    sg.glyph_index = infos[i].codepoint;
                    sg.size_26_6 = size_26_6;
                    sg.orig_idx = cps[seg_idx].orig_idx;
                    sg.x_offset = static_cast<float>(pos[i].x_offset) / 64.0f;
                    sg.y_offset = static_cast<float>(pos[i].y_offset) / 64.0f;
                    sg.x_advance = static_cast<float>(pos[i].x_advance) / 64.0f;
                    sg.cp = cps[seg_idx].cp;
                    out.push_back(sg);
                }
                hb_buffer_destroy(hb_buf);
                return;
            }
        }
#endif
        // FreeType-only fallback shaping (with legacy kerning table support).
        FT_UInt prev_gi = 0u;
        const bool has_kern = FT_HAS_KERNING(entry->face) != 0;
        for (size_t i = 0; i < count; ++i) {
            const uint32_t cp = cps[start + i].cp;
            const FT_UInt gi = FT_Get_Char_Index(entry->face, static_cast<FT_ULong>(cp));
            if (has_kern && prev_gi != 0u && gi != 0u) {
                FT_Vector delta{};
                if (FT_Get_Kerning(entry->face, prev_gi, gi, FT_KERNING_DEFAULT, &delta) == 0 &&
                    !out.empty()) {
                    out.back().x_advance += static_cast<float>(delta.x) / 64.0f;
                }
            }
            float adv = 0.0f;
            if (FT_Load_Glyph(entry->face, gi, FT_LOAD_DEFAULT) == 0) {
                adv = static_cast<float>(entry->face->glyph->advance.x) / 64.0f;
            }
            ShapedGlyph sg{};
            sg.face = entry;
            sg.glyph_index = gi;
            sg.size_26_6 = size_26_6;
            sg.orig_idx = cps[start + i].orig_idx;
            sg.x_advance = adv;
            sg.cp = cp;
            out.push_back(sg);
            prev_gi = gi;
        }
    }

    // Breaks a paragraph into wrapped lines matching word-aware Latin + character-level CJK rules.
    LayoutResult layout_text(const std::vector<DecodedCp>& cps,
                             const std::vector<FaceEntry*>& chain, float base_px,
                             float avail_w, const std::vector<float>* char_size_px,
                             float base_req_px) const {
        LayoutResult res{};
        if (chain.empty()) return res;

        const float scale_ratio = (base_req_px > 1.0f) ? (base_px / base_req_px) : 1.0f;
        const int32_t base_26_6 = to_size_26_6(base_px);
        const RunMetrics base_m = face_metrics(chain.front(), base_26_6);

        auto cp_size_26_6 = [&](size_t orig_idx) -> int32_t {
            if (!char_size_px || char_size_px->empty() || orig_idx >= char_size_px->size()) {
                return base_26_6;
            }
            const float req = (*char_size_px)[orig_idx];
            if (req <= 0.0f) return base_26_6;
            const float sub_px = std::clamp(req * scale_ratio, kMinStyledPx, kMaxStyledPx);
            // Quantize to 0.5px to maximize glyph cache hits and run coalescing.
            return to_size_26_6(std::round(sub_px * 2.0f) * 0.5f);
        };

        auto finish_line = [&](LayoutLine& line, bool is_para_end) {
            line.end_of_paragraph = is_para_end;
            // Trim trailing spaces at wrapped line breaks so center/right/justified align cleanly.
            if (!is_para_end) {
                while (!line.glyphs.empty() && is_whitespace(line.glyphs.back().cp)) {
                    line.width -= line.glyphs.back().x_advance;
                    line.glyphs.pop_back();
                }
            }
            if (line.width < 0.0f) line.width = 0.0f;
            if (line.glyphs.empty()) {
                line.ascent = base_m.ascent;
                line.descent = base_m.descent;
                line.leading = base_m.leading;
            } else {
                float max_a = 0.0f;
                float max_d = 0.0f;
                float max_l = 0.0f;
                FaceEntry* last_f = nullptr;
                int32_t last_sz = -1;
                for (const auto& g : line.glyphs) {
                    if (g.face == last_f && g.size_26_6 == last_sz) continue;
                    last_f = g.face;
                    last_sz = g.size_26_6;
                    const RunMetrics rm = face_metrics(g.face, g.size_26_6);
                    max_a = std::max(max_a, rm.ascent);
                    max_d = std::max(max_d, rm.descent);
                    max_l = std::max(max_l, rm.leading);
                }
                line.ascent = std::max(1.0f, max_a);
                line.descent = std::max(0.0f, max_d);
                line.leading = std::max(0.0f, max_l);
            }
            res.max_width = std::max(res.max_width, line.width);
            res.lines.push_back(std::move(line));
        };

        // Split into explicit paragraphs separated by '\n'.
        size_t pos = 0;
        while (pos <= cps.size()) {
            size_t nl = pos;
            while (nl < cps.size() && cps[nl].cp != '\n') ++nl;

            if (nl == pos) {
                LayoutLine empty{};
                finish_line(empty, true);
            } else {
                // Build atomic layout tokens (words for Latin, single codepoints for CJK/spaces).
                struct Cluster {
                    std::vector<ShapedGlyph> glyphs;
                    float width = 0.0f;
                    uint32_t first_cp = 0;
                    uint32_t last_cp = 0;
                    bool is_ws = false;
                    bool cjk = false;
                };

                // Extract paragraph codepoints and shape contiguous (face, size) segments.
                std::vector<DecodedCp> para_cps(cps.begin() + static_cast<ptrdiff_t>(pos),
                                                cps.begin() + static_cast<ptrdiff_t>(nl));
                std::vector<ShapedGlyph> shaped;
                shaped.reserve(para_cps.size());
                size_t seg_start = 0;
                while (seg_start < para_cps.size()) {
                    FaceEntry* f = pick_face_for_cp(chain, para_cps[seg_start].cp);
                    const int32_t sz = cp_size_26_6(para_cps[seg_start].orig_idx);
                    size_t seg_end = seg_start + 1u;
                    while (seg_end < para_cps.size()) {
                        FaceEntry* nf = pick_face_for_cp(chain, para_cps[seg_end].cp);
                        const int32_t nsz = cp_size_26_6(para_cps[seg_end].orig_idx);
                        if (nf != f || nsz != sz) break;
                        ++seg_end;
                    }
                    shape_segment(f, sz, para_cps, seg_start, seg_end - seg_start, shaped);
                    seg_start = seg_end;
                }

                // Group shaped glyphs into breakable tokens.
                std::vector<Cluster> tokens;
                for (size_t gi = 0; gi < shaped.size();) {
                    const uint32_t cp = shaped[gi].cp;
                    if (is_whitespace(cp)) {
                        Cluster tok{};
                        tok.first_cp = cp;
                        tok.last_cp = cp;
                        tok.is_ws = true;
                        tok.width = shaped[gi].x_advance;
                        tok.glyphs.push_back(shaped[gi]);
                        tokens.push_back(std::move(tok));
                        ++gi;
                    } else if (is_cjk_breakable(cp)) {
                        Cluster tok{};
                        tok.first_cp = cp;
                        tok.last_cp = cp;
                        tok.cjk = true;
                        // Keep all glyphs sharing the same orig_idx together (e.g. combining marks).
                        const size_t oi = shaped[gi].orig_idx;
                        while (gi < shaped.size() && shaped[gi].orig_idx == oi) {
                            tok.width += shaped[gi].x_advance;
                            tok.glyphs.push_back(shaped[gi]);
                            ++gi;
                        }
                        // Glue trailing closing punctuation to previous token when possible (kinsoku).
                        if (!tokens.empty() && !tokens.back().is_ws && is_no_line_start(cp) &&
                            tokens.back().glyphs.size() < 4u) {
                            tokens.back().width += tok.width;
                            tokens.back().last_cp = tok.last_cp;
                            tokens.back().glyphs.insert(tokens.back().glyphs.end(),
                                                        tok.glyphs.begin(), tok.glyphs.end());
                        } else {
                            tokens.push_back(std::move(tok));
                        }
                    } else {
                        Cluster tok{};
                        tok.first_cp = cp;
                        while (gi < shaped.size() && !is_whitespace(shaped[gi].cp) &&
                               !is_cjk_breakable(shaped[gi].cp)) {
                            tok.last_cp = shaped[gi].cp;
                            tok.width += shaped[gi].x_advance;
                            tok.glyphs.push_back(shaped[gi]);
                            ++gi;
                        }
                        tokens.push_back(std::move(tok));
                    }
                }

                // Greedy line packing with mid-word fallback for overlong Latin words.
                LayoutLine cur{};
                for (auto& tok : tokens) {
                    const bool fits = (cur.width + tok.width <= avail_w + 0.5f);
                    if (cur.glyphs.empty()) {
                        if (fits || tok.is_ws || tok.glyphs.size() <= 1u) {
                            cur.width += tok.width;
                            cur.glyphs.insert(cur.glyphs.end(), tok.glyphs.begin(),
                                              tok.glyphs.end());
                        } else {
                            // Break overlong single word mid-word so it never overflows silently.
                            for (const auto& g : tok.glyphs) {
                                if (!cur.glyphs.empty() &&
                                    cur.width + g.x_advance > avail_w + 0.5f) {
                                    finish_line(cur, false);
                                    cur = LayoutLine{};
                                }
                                cur.glyphs.push_back(g);
                                cur.width += g.x_advance;
                            }
                        }
                    } else if (fits || tok.is_ws) {
                        if (!fits && tok.is_ws) {
                            finish_line(cur, false);
                            cur = LayoutLine{};
                        } else {
                            cur.width += tok.width;
                            cur.glyphs.insert(cur.glyphs.end(), tok.glyphs.begin(),
                                              tok.glyphs.end());
                        }
                    } else {
                        finish_line(cur, false);
                        cur = LayoutLine{};
                        if (tok.width <= avail_w + 0.5f || tok.glyphs.size() <= 1u) {
                            cur.width += tok.width;
                            cur.glyphs.insert(cur.glyphs.end(), tok.glyphs.begin(),
                                              tok.glyphs.end());
                        } else {
                            for (const auto& g : tok.glyphs) {
                                if (!cur.glyphs.empty() &&
                                    cur.width + g.x_advance > avail_w + 0.5f) {
                                    finish_line(cur, false);
                                    cur = LayoutLine{};
                                }
                                cur.glyphs.push_back(g);
                                cur.width += g.x_advance;
                            }
                        }
                    }
                }
                finish_line(cur, true);
            }

            if (nl == cps.size()) break;
            pos = nl + 1u;
        }

        if (res.lines.empty()) {
            LayoutLine empty{};
            finish_line(empty, true);
        }

        float y = 0.0f;
        for (size_t i = 0; i < res.lines.size(); ++i) {
            const auto& l = res.lines[i];
            y += l.ascent + l.descent;
            if (i + 1u < res.lines.size()) {
                y += l.leading;
            }
        }
        res.tight_height = std::max(1.0f, y);
        const float last_leading = res.lines.back().leading;
        res.total_height = res.tight_height + last_leading;
        res.eff_height = res.tight_height;
        return res;
    }

    const CachedGlyph* get_cached_glyph(FaceEntry* entry, uint32_t glyph_index,
                                        int32_t size_26_6) const {
        if (!entry || !entry->face) return nullptr;
        const GlyphKey key{entry->id, glyph_index, size_26_6};
        if (auto it = glyph_map.find(key); it != glyph_map.end()) {
            // Move to front (MRU).
            glyph_lru.splice(glyph_lru.begin(), glyph_lru, it->second);
            return &it->second->second;
        }

        if (!set_face_size(entry, size_26_6)) return nullptr;
        if (FT_Load_Glyph(entry->face, glyph_index, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) != 0) {
            return nullptr;
        }
        const FT_GlyphSlot slot = entry->face->glyph;
        const FT_Bitmap& bm = slot->bitmap;

        CachedGlyph cg{};
        cg.left = slot->bitmap_left;
        cg.top = slot->bitmap_top;
        cg.width = static_cast<int32_t>(bm.width);
        cg.rows = static_cast<int32_t>(bm.rows);

        if (cg.width > 0 && cg.rows > 0 && bm.buffer) {
            const size_t n_px = static_cast<size_t>(cg.width) * static_cast<size_t>(cg.rows);
            cg.alpha.resize(n_px, 0u);
            for (int32_t r = 0; r < cg.rows; ++r) {
                const uint8_t* src_row =
                    bm.buffer + static_cast<ptrdiff_t>(r) * static_cast<ptrdiff_t>(bm.pitch);
                uint8_t* dst_row = cg.alpha.data() + static_cast<size_t>(r) *
                                                         static_cast<size_t>(cg.width);
                if (bm.pixel_mode == FT_PIXEL_MODE_GRAY) {
                    const uint32_t num_grays = bm.num_grays > 1u ? bm.num_grays : 256u;
                    if (num_grays == 256u) {
                        std::memcpy(dst_row, src_row, static_cast<size_t>(cg.width));
                    } else {
                        for (int32_t c = 0; c < cg.width; ++c) {
                            dst_row[c] = static_cast<uint8_t>(
                                (static_cast<uint32_t>(src_row[c]) * 255u) / (num_grays - 1u));
                        }
                    }
                } else if (bm.pixel_mode == FT_PIXEL_MODE_MONO) {
                    for (int32_t c = 0; c < cg.width; ++c) {
                        const uint8_t byte = src_row[c >> 3];
                        const uint8_t bit = static_cast<uint8_t>(0x80u >> (c & 7));
                        dst_row[c] = (byte & bit) ? 255u : 0u;
                    }
                } else if (bm.pixel_mode == FT_PIXEL_MODE_BGRA) {
                    for (int32_t c = 0; c < cg.width; ++c) {
                        dst_row[c] = src_row[c * 4 + 3];
                    }
                }
            }
        }

        const size_t entry_bytes = cg.alpha.size();
        while (!glyph_lru.empty() &&
               (glyph_lru.size() >= kMaxCachedGlyphs ||
                glyph_bytes_total + entry_bytes > kMaxCachedGlyphBytes)) {
            auto back_it = std::prev(glyph_lru.end());
            glyph_bytes_total -= back_it->second.alpha.size();
            glyph_map.erase(back_it->first);
            glyph_lru.pop_back();
        }

        glyph_lru.emplace_front(key, std::move(cg));
        glyph_map.emplace(key, glyph_lru.begin());
        glyph_bytes_total += entry_bytes;
        return &glyph_lru.begin()->second;
    }

    bool measure(const std::string& utf8, float px_size, float max_w,
                 const std::string& font_name, Vec2& out_size) const {
        out_size = Vec2{0.0f, 0.0f};
        if (!ft_lib || utf8.empty()) return false;
        const auto cps = decode_utf8(utf8);
        if (cps.empty()) return false;
        const auto chain = build_face_chain(font_name);
        if (chain.empty()) return false;

        const float font_px = std::clamp(px_size, kMinFontPx, kMaxFontPx);
        const float lim_w = (max_w > 16.0f) ? max_w : 4096.0f;
        const LayoutResult layout = layout_text(cps, chain, font_px, lim_w, nullptr, font_px);
        const RunMetrics base_m = face_metrics(chain.front(), to_size_26_6(font_px));
        const float min_h = base_m.ascent + base_m.descent + base_m.leading;
        out_size = Vec2{
            std::ceil(std::max(layout.max_width, 1.0f) + 8.0f),
            std::ceil(std::max(layout.total_height, min_h) + 8.0f),
        };
        return true;
    }

    bool rasterize(const std::string& utf8, float px_size, uint32_t max_w, uint32_t max_h,
                   int32_t horiz_align, const std::string& font_name,
                   std::vector<uint8_t>& out_pixels, uint32_t& out_w, uint32_t& out_h,
                   const std::vector<uint8_t>* char_alpha,
                   const std::vector<uint8_t>* char_rgba,
                   const std::vector<float>* char_size_px) const {
        out_w = 0u;
        out_h = 0u;
        if (!ft_lib || utf8.empty()) return false;
        const auto cps = decode_utf8(utf8);
        if (cps.empty()) return false;
        const auto chain = build_face_chain(font_name);
        if (chain.empty()) return false;

        const bool use_rgba =
            (char_rgba && !char_rgba->empty() && (char_rgba->size() % 4u == 0u));
        const bool use_alpha = (!use_rgba && char_alpha && !char_alpha->empty());
        const bool use_sizes = (char_size_px && !char_size_px->empty());

        const float box_w = static_cast<float>(std::max<uint32_t>(16u, max_w));
        const float box_h = static_cast<float>(std::max<uint32_t>(16u, max_h));
        const float avail_w = std::max(8.0f, box_w - kPad * 2.0f);
        const float avail_h = std::max(8.0f, box_h - kPad * 2.0f);
        const float base_req_px = std::clamp(px_size, kMinFontPx, kMaxFontPx);

        float cur_px = base_req_px;
        LayoutResult layout{};
        for (int attempt = 0; attempt < 12; ++attempt) {
            layout = layout_text(cps, chain, cur_px, avail_w, use_sizes ? char_size_px : nullptr,
                                 base_req_px);
            const bool fits =
                (layout.max_width <= avail_w + 0.5f) && (layout.eff_height <= avail_h + 0.5f);
            if (fits || cur_px <= 10.5f) break;
            cur_px = std::max(kMinFontPx, cur_px * 0.88f);
        }

        const uint32_t w = static_cast<uint32_t>(std::clamp<float>(
            std::ceil(std::max(layout.max_width + kPad * 2.0f, 12.0f)), 12.0f,
            static_cast<float>(std::min<uint32_t>(4096u, max_w))));
        const uint32_t h = static_cast<uint32_t>(std::clamp<float>(
            std::ceil(std::max(layout.tight_height + kPad * 2.0f, 16.0f)), 16.0f,
            static_cast<float>(std::min<uint32_t>(2048u, max_h))));
        const float draw_w = std::max(1.0f, static_cast<float>(w) - kPad * 2.0f);

        // Pre-fill straight-alpha white with alpha=0 to avoid dark bilinear fringes.
        const size_t total_pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
        out_pixels.resize(total_pixels * 4u);
        for (size_t i = 0; i < out_pixels.size(); i += 4u) {
            out_pixels[i + 0u] = 255u;
            out_pixels[i + 1u] = 255u;
            out_pixels[i + 2u] = 255u;
            out_pixels[i + 3u] = 0u;
        }

        const size_t n_rgba = use_rgba ? (char_rgba->size() / 4u) : 0u;
        const size_t n_alpha = use_alpha ? char_alpha->size() : 0u;

        float baseline_y = kPad;
        for (size_t li = 0; li < layout.lines.size(); ++li) {
            const auto& line = layout.lines[li];
            baseline_y += line.ascent;

            float pen_x = kPad;
            float extra_space = 0.0f;
            if (horiz_align == 0) {
                pen_x = kPad;
            } else if (horiz_align == 2) {
                pen_x = kPad + (draw_w - line.width);
            } else if (horiz_align == 3 && !line.end_of_paragraph) {
                size_t space_cnt = 0u;
                for (const auto& g : line.glyphs) {
                    if (g.cp == ' ') ++space_cnt;
                }
                if (space_cnt > 0u && draw_w > line.width) {
                    extra_space = (draw_w - line.width) / static_cast<float>(space_cnt);
                }
                pen_x = kPad;
            } else {
                pen_x = kPad + (draw_w - line.width) * 0.5f;
            }

            for (const auto& sg : line.glyphs) {
                if (sg.glyph_index != 0u && !is_whitespace(sg.cp)) {
                    const CachedGlyph* cg = get_cached_glyph(sg.face, sg.glyph_index, sg.size_26_6);
                    if (cg && cg->width > 0 && cg->rows > 0) {
                        uint8_t sr = 255u;
                        uint8_t sgr = 255u;
                        uint8_t sb = 255u;
                        uint8_t sa_char = 255u;
                        if (use_rgba && sg.orig_idx < n_rgba) {
                            sr = (*char_rgba)[sg.orig_idx * 4u + 0u];
                            sgr = (*char_rgba)[sg.orig_idx * 4u + 1u];
                            sb = (*char_rgba)[sg.orig_idx * 4u + 2u];
                            sa_char = (*char_rgba)[sg.orig_idx * 4u + 3u];
                        } else if (use_alpha && sg.orig_idx < n_alpha) {
                            sa_char = (*char_alpha)[sg.orig_idx];
                        }

                        if (sa_char > 0u) {
                            const int32_t gx0 =
                                static_cast<int32_t>(std::lround(pen_x + sg.x_offset)) + cg->left;
                            const int32_t gy0 =
                                static_cast<int32_t>(std::lround(baseline_y - sg.y_offset)) -
                                cg->top;

                            const int32_t x_begin = std::max<int32_t>(0, gx0);
                            const int32_t y_begin = std::max<int32_t>(0, gy0);
                            const int32_t x_end =
                                std::min<int32_t>(static_cast<int32_t>(w), gx0 + cg->width);
                            const int32_t y_end =
                                std::min<int32_t>(static_cast<int32_t>(h), gy0 + cg->rows);

                            for (int32_t py = y_begin; py < y_end; ++py) {
                                const size_t src_row =
                                    static_cast<size_t>(py - gy0) * static_cast<size_t>(cg->width);
                                uint8_t* dst_row =
                                    out_pixels.data() +
                                    static_cast<size_t>(py) * static_cast<size_t>(w) * 4u;
                                for (int32_t px = x_begin; px < x_end; ++px) {
                                    const uint32_t cov =
                                        cg->alpha[src_row + static_cast<size_t>(px - gx0)];
                                    if (cov == 0u) continue;
                                    const uint32_t sa = (cov * sa_char + 127u) / 255u;
                                    if (sa == 0u) continue;
                                    uint8_t* dst = dst_row + static_cast<size_t>(px) * 4u;
                                    const uint32_t da = dst[3];
                                    const uint32_t inv_sa = 255u - sa;
                                    const uint32_t out_a = sa + (da * inv_sa + 127u) / 255u;
                                    if (use_rgba) {
                                        if (out_a > 0u) {
                                            const uint32_t da_term = da * inv_sa;
                                            const uint32_t denom = out_a * 255u;
                                            const uint32_t r_num =
                                                sr * sa * 255u + dst[0] * da_term;
                                            const uint32_t g_num =
                                                sgr * sa * 255u + dst[1] * da_term;
                                            const uint32_t b_num =
                                                sb * sa * 255u + dst[2] * da_term;
                                            dst[0] = static_cast<uint8_t>(std::min<uint32_t>(
                                                255u, (r_num + denom / 2u) / denom));
                                            dst[1] = static_cast<uint8_t>(std::min<uint32_t>(
                                                255u, (g_num + denom / 2u) / denom));
                                            dst[2] = static_cast<uint8_t>(std::min<uint32_t>(
                                                255u, (b_num + denom / 2u) / denom));
                                        }
                                    }
                                    dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, out_a));
                                }
                            }
                        }
                    }
                }
                pen_x += sg.x_advance;
                if (extra_space > 0.0f && sg.cp == ' ') pen_x += extra_space;
            }

            baseline_y += line.descent;
            if (li + 1u < layout.lines.size()) baseline_y += line.leading;
        }

        out_w = w;
        out_h = h;
        return true;
    }
};

FreeTypeTextRasterizer::FreeTypeTextRasterizer() : impl_(std::make_unique<Impl>()) {}
FreeTypeTextRasterizer::~FreeTypeTextRasterizer() = default;

bool FreeTypeTextRasterizer::register_font_memory(std::string_view name, const uint8_t* data,
                                                  size_t size) {
    return impl_->register_font_memory_impl(name, data, size, nullptr, false);
}

size_t FreeTypeTextRasterizer::load_embedded_fonts(AssetDatabase& assets) {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(assets.data_dir(), ec)) {
        if (ec || !entry.is_regular_file()) continue;
        const std::string fname = entry.path().filename().string();
        if (!fname.ends_with(".assets")) continue;
        auto sf_r = assets.load_file(fname);
        if (!sf_r) continue;
        const auto* sf = sf_r.value();
        for (const auto& obj : sf->file.objects) {
            if (obj.class_id != 128) continue;
            auto pl_r = sf->file.object_payload(sf->raw_bytes, obj);
            if (!pl_r) continue;
            auto fr = decode_font(pl_r.value(), sf->file.header.big_endian);
            if (!fr || fr.value().font_data.empty()) continue;
            const auto& fa = fr.value();
            impl_->register_font_memory_impl(fa.name, fa.font_data.data(), fa.font_data.size(),
                                             &fa.font_names, true);
        }
    }
    const fs::path sa_dir = fs::path(assets.data_dir()) / "StreamingAssets";
    std::error_code sa_ec;
    if (fs::is_directory(sa_dir, sa_ec)) {
        for (const auto& entry : fs::recursive_directory_iterator(
                 sa_dir, fs::directory_options::skip_permission_denied, sa_ec)) {
            if (sa_ec || !entry.is_regular_file()) continue;
            const std::string fname = entry.path().filename().string();
            const std::string norm = normalize_font_key(fname);
            if (fname.ends_with(".bundle") && norm.find("font") != std::string::npos) {
                impl_->pending_font_bundles.emplace_back(norm, entry.path().string());
            }
        }
    }
    return impl_->embedded_faces.size();
}

size_t FreeTypeTextRasterizer::registered_font_key_count() const noexcept {
    return impl_->by_key.size();
}

size_t FreeTypeTextRasterizer::fallback_font_count() const noexcept {
    return impl_->sans_fallbacks.size() + impl_->serif_fallbacks.size();
}

bool FreeTypeTextRasterizer::measure(const std::string& utf8, float px_size, float max_w,
                                     const std::string& font_name, Vec2& out_size) const {
    return impl_->measure(utf8, px_size, max_w, font_name, out_size);
}

bool FreeTypeTextRasterizer::rasterize(const std::string& utf8, float px_size, uint32_t max_w,
                                       uint32_t max_h, int32_t horiz_align,
                                       const std::string& font_name,
                                       std::vector<uint8_t>& out_pixels, uint32_t& out_w,
                                       uint32_t& out_h,
                                       const std::vector<uint8_t>* char_alpha,
                                       const std::vector<uint8_t>* char_rgba,
                                       const std::vector<float>* char_size_px) const {
    return impl_->rasterize(utf8, px_size, max_w, max_h, horiz_align, font_name, out_pixels, out_w,
                            out_h, char_alpha, char_rgba, char_size_px);
}

TextRasterizerOps FreeTypeTextRasterizer::make_text_ops() const {
    TextRasterizerOps ops{};
    const Impl* impl_ptr = impl_.get();
    ops.has_embedded_font = [impl_ptr](std::string_view norm_key) -> bool {
        const std::string key(norm_key);
        if (impl_ptr->by_key.contains(key)) return true;
        impl_ptr->try_load_matching_font_bundle(key);
        return impl_ptr->by_key.contains(key);
    };
    ops.measure = [impl_ptr](std::string_view clean_utf8, float px_size, float max_w,
                             std::string_view font_name, Vec2& out_size) -> bool {
        return impl_ptr->measure(std::string(clean_utf8), px_size, max_w, std::string(font_name),
                                 out_size);
    };
    ops.rasterize = [impl_ptr](std::string_view clean_utf8, float px_size, uint32_t max_w,
                               uint32_t max_h, int32_t horiz_align, std::string_view font_name,
                               std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                               uint32_t& out_h) -> bool {
        return impl_ptr->rasterize(std::string(clean_utf8), px_size, max_w, max_h, horiz_align,
                                   std::string(font_name), out_rgba, out_w, out_h, nullptr, nullptr,
                                   nullptr);
    };
    ops.rasterize_alpha = [impl_ptr](std::string_view clean_utf8,
                                     const std::vector<uint8_t>& char_alpha, float px_size,
                                     uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                                     std::string_view font_name, std::vector<uint8_t>& out_rgba,
                                     uint32_t& out_w, uint32_t& out_h) -> bool {
        return impl_ptr->rasterize(std::string(clean_utf8), px_size, max_w, max_h, horiz_align,
                                   std::string(font_name), out_rgba, out_w, out_h, &char_alpha,
                                   nullptr, nullptr);
    };
    ops.rasterize_rgba = [impl_ptr](std::string_view clean_utf8,
                                    const std::vector<uint8_t>& char_rgba, float px_size,
                                    uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                                    std::string_view font_name, std::vector<uint8_t>& out_rgba,
                                    uint32_t& out_w, uint32_t& out_h) -> bool {
        return impl_ptr->rasterize(std::string(clean_utf8), px_size, max_w, max_h, horiz_align,
                                   std::string(font_name), out_rgba, out_w, out_h, nullptr,
                                   &char_rgba, nullptr);
    };
    ops.rasterize_styled = [impl_ptr](std::string_view clean_utf8,
                                      const std::vector<uint8_t>* char_alpha,
                                      const std::vector<uint8_t>* char_rgba,
                                      const std::vector<float>* char_size_px, float px_size,
                                      uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                                      std::string_view font_name, std::vector<uint8_t>& out_rgba,
                                      uint32_t& out_w, uint32_t& out_h) -> bool {
        return impl_ptr->rasterize(std::string(clean_utf8), px_size, max_w, max_h, horiz_align,
                                   std::string(font_name), out_rgba, out_w, out_h, char_alpha,
                                   char_rgba, char_size_px);
    };
    return ops;
}

} // namespace proscenia
