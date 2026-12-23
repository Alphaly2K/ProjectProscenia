#include "proscenia/assets/asset_database.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/binary_reader.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace proscenia {

namespace {

// Public Unity Texture2D convention stores serialized mip rows bottom-to-top
// (row 0 = bottom edge). Convert to top-down RGBA8 so Metal/UI top-left UVs display upright.
void flip_rgba8_rows_in_place(DecodedImageRgba8& img) noexcept {
    if (img.width == 0u || img.height <= 1u) return;
    const size_t row_bytes = static_cast<size_t>(img.width) * 4u;
    if (img.pixels.size() < row_bytes * static_cast<size_t>(img.height)) return;
    for (uint32_t y = 0; y < img.height / 2u; ++y) {
        uint8_t* top = img.pixels.data() + static_cast<size_t>(y) * row_bytes;
        uint8_t* bot = img.pixels.data() + static_cast<size_t>(img.height - 1u - y) * row_bytes;
        std::swap_ranges(top, top + row_bytes, bot);
    }
}

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string basename_of(const std::string& ref) {
    std::string cleaned = ref;
    const auto slash = cleaned.find_last_of("/\\");
    if (slash != std::string::npos) {
        cleaned = cleaned.substr(slash + 1u);
    }
    return cleaned;
}

bool is_builtin_unity_resource(const std::string& lower_name) noexcept {
    return lower_name == "unity default resources" || lower_name == "unity_builtin_extra";
}

std::string normalize_lower_path(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

} // namespace

struct AssetDatabase::MountedUnityFs {
    std::string archive_path;
    AssetBundleDirectory directory;
    std::unordered_map<std::string, size_t> node_by_base;
    std::unordered_map<std::string, size_t> node_by_path;

    [[nodiscard]] const AssetBundleNodeInfo* find_node(const std::string& ref_path) const {
        const std::string norm_path = normalize_lower_path(ref_path);
        if (auto it = node_by_path.find(norm_path); it != node_by_path.end()) {
            return &directory.nodes[it->second];
        }
        const std::string base_key = to_lower_ascii(basename_of(ref_path));
        if (auto it = node_by_base.find(base_key); it != node_by_base.end()) {
            return &directory.nodes[it->second];
        }
        return nullptr;
    }
};

AssetDatabase::AssetDatabase(std::string data_dir_utf8) : data_dir_(std::move(data_dir_utf8)) {}
AssetDatabase::~AssetDatabase() = default;
AssetDatabase::AssetDatabase(AssetDatabase&&) noexcept = default;
AssetDatabase& AssetDatabase::operator=(AssetDatabase&&) noexcept = default;

void AssetDatabase::ensure_unity3d_mounted() const {
    if (unity3d_checked_) {
        return;
    }
    unity3d_checked_ = true;

    const std::string bundle_path = resolve_disk_path("data.unity3d");
    if (bundle_path.empty()) {
        return;
    }
    auto dir_r = AssetBundleDirectory::parse_file(bundle_path);
    if (!dir_r) {
        return;
    }
    auto mounted = std::make_unique<MountedUnityFs>();
    mounted->archive_path = bundle_path;
    mounted->directory = std::move(dir_r.value());
    mounted->node_by_base.reserve(mounted->directory.nodes.size());
    mounted->node_by_path.reserve(mounted->directory.nodes.size());
    for (size_t i = 0; i < mounted->directory.nodes.size(); ++i) {
        const auto& node = mounted->directory.nodes[i];
        mounted->node_by_path.emplace(normalize_lower_path(node.path), i);
        mounted->node_by_base.emplace(to_lower_ascii(basename_of(node.path)), i);
    }
    unity3d_ = std::move(mounted);
}

std::string AssetDatabase::resolve_disk_path(const std::string& ref_path) const {
    const std::string base = basename_of(ref_path);
    const fs::path direct = fs::path(data_dir_) / base;
    std::error_code ec;
    if (fs::is_regular_file(direct, ec)) {
        return direct.string();
    }
    const fs::path in_resources = fs::path(data_dir_) / "Resources" / base;
    if (fs::is_regular_file(in_resources, ec)) {
        return in_resources.string();
    }
    // Case-insensitive scan in data_dir_ for Windows filenames on case-sensitive systems.
    const std::string target_lower = to_lower_ascii(base);
    for (const auto& entry : fs::directory_iterator(data_dir_, ec)) {
        if (ec) break;
        if (entry.is_regular_file() &&
            to_lower_ascii(entry.path().filename().string()) == target_lower) {
            return entry.path().string();
        }
    }
    return {};
}

Result<const LoadedSerializedFile*> AssetDatabase::load_file(const std::string& name_or_path) {
    const std::string base = basename_of(name_or_path);
    const std::string key = to_lower_ascii(base);
    if (auto it = files_.find(key); it != files_.end()) {
        return Result<const LoadedSerializedFile*>::ok(it->second.get());
    }
    if (is_builtin_unity_resource(key)) {
        return Result<const LoadedSerializedFile*>::fail(
            ErrorCode::Unsupported,
            "Built-in Unity resource file intentionally not bundled: " + base);
    }

    std::string source_label;
    std::vector<uint8_t> raw_bytes;
    const std::string full = resolve_disk_path(name_or_path);
    if (!full.empty()) {
        auto raw_r = read_file_bytes(full);
        if (!raw_r) {
            return Result<const LoadedSerializedFile*>::fail(raw_r.error().code,
                                                             raw_r.error().message);
        }
        source_label = full;
        raw_bytes = std::move(raw_r.value());
    } else {
        ensure_unity3d_mounted();
        const AssetBundleNodeInfo* node = unity3d_ ? unity3d_->find_node(name_or_path) : nullptr;
        if (!node) {
            return Result<const LoadedSerializedFile*>::fail(
                ErrorCode::NotFound, "SerializedFile not found in data dir: " + base);
        }
        auto node_r = unity3d_->directory.extract_node_from_file(unity3d_->archive_path, node->path);
        if (!node_r) {
            return Result<const LoadedSerializedFile*>::fail(node_r.error().code,
                                                             node_r.error().message);
        }
        source_label = unity3d_->archive_path + "::" + node->path;
        raw_bytes = std::move(node_r.value());
    }

    auto sf_r = SerializedFile::parse(raw_bytes);
    if (!sf_r) {
        return Result<const LoadedSerializedFile*>::fail(sf_r.error().code, sf_r.error().message);
    }

    auto entry = std::make_unique<LoadedSerializedFile>();
    entry->key = key;
    entry->full_path = std::move(source_label);
    entry->raw_bytes = std::move(raw_bytes);
    entry->file = std::move(sf_r.value());
    entry->object_index.reserve(entry->file.objects.size());
    for (size_t i = 0; i < entry->file.objects.size(); ++i) {
        entry->object_index.emplace(entry->file.objects[i].path_id, i);
    }

    const LoadedSerializedFile* raw_ptr = entry.get();
    files_.emplace(key, std::move(entry));
    return Result<const LoadedSerializedFile*>::ok(raw_ptr);
}

Result<const LoadedSerializedFile*> AssetDatabase::register_bundle_file(
    const std::string& main_node_path, const std::string& archive_path,
    AssetBundleDirectory directory, std::vector<uint8_t> raw_bytes, SerializedFile file) {
    const std::string key = to_lower_ascii(basename_of(main_node_path));
    if (key.empty()) {
        return Result<const LoadedSerializedFile*>::fail(ErrorCode::InvalidArgument,
                                                         "AssetBundle main node path is empty");
    }
    if (auto it = files_.find(key); it != files_.end() && it->second) {
        return Result<const LoadedSerializedFile*>::ok(it->second.get());
    }
    auto mounted = std::make_unique<MountedUnityFs>();
    mounted->archive_path = archive_path;
    mounted->directory = std::move(directory);
    mounted->node_by_base.reserve(mounted->directory.nodes.size());
    mounted->node_by_path.reserve(mounted->directory.nodes.size());
    for (size_t i = 0; i < mounted->directory.nodes.size(); ++i) {
        const auto& node = mounted->directory.nodes[i];
        const std::string norm_path = normalize_lower_path(node.path);
        const std::string base_key = to_lower_ascii(basename_of(node.path));
        mounted->node_by_path.emplace(norm_path, i);
        mounted->node_by_base.emplace(base_key, i);
        bundle_stream_by_path_.emplace(norm_path, mounted.get());
        bundle_stream_by_base_.emplace(base_key, mounted.get());
    }
    bundle_mounts_.push_back(std::move(mounted));

    auto entry = std::make_unique<LoadedSerializedFile>();
    entry->key = key;
    entry->full_path = archive_path + "::" + main_node_path;
    entry->raw_bytes = std::move(raw_bytes);
    entry->file = std::move(file);
    entry->object_index.reserve(entry->file.objects.size());
    for (size_t i = 0; i < entry->file.objects.size(); ++i) {
        entry->object_index.emplace(entry->file.objects[i].path_id, i);
    }
    const LoadedSerializedFile* raw_ptr = entry.get();
    files_.emplace(key, std::move(entry));
    return Result<const LoadedSerializedFile*>::ok(raw_ptr);
}

Result<ResolvedAssetRef> AssetDatabase::find_object(const LoadedSerializedFile& file,
                                                    int64_t path_id) const {
    auto it = file.object_index.find(path_id);
    if (it == file.object_index.end()) {
        return Result<ResolvedAssetRef>::fail(
            ErrorCode::NotFound, "Object path_id not found: " + std::to_string(path_id));
    }
    const auto& obj = file.file.objects[it->second];
    auto payload_r = file.file.object_payload(file.raw_bytes, obj);
    if (!payload_r) {
        return Result<ResolvedAssetRef>::fail(payload_r.error().code, payload_r.error().message);
    }
    return Result<ResolvedAssetRef>::ok(ResolvedAssetRef{&file, &obj, payload_r.value()});
}

Result<ResolvedAssetRef> AssetDatabase::resolve_pptr(const LoadedSerializedFile& owner,
                                                     const PPtr& pptr) {
    if (pptr.path_id == 0) {
        return Result<ResolvedAssetRef>::fail(ErrorCode::NotFound, "Null PPtr");
    }
    if (pptr.file_id == 0) {
        return find_object(owner, pptr.path_id);
    }
    if (pptr.file_id < 0 || static_cast<size_t>(pptr.file_id - 1) >= owner.file.externals.size()) {
        return Result<ResolvedAssetRef>::fail(ErrorCode::FormatError,
                                              "PPtr file_id out of externals range");
    }
    const auto& ext = owner.file.externals[static_cast<size_t>(pptr.file_id - 1)];
    auto target_r = load_file(ext.path_name);
    if (!target_r) {
        return Result<ResolvedAssetRef>::fail(target_r.error().code, target_r.error().message);
    }
    return find_object(*target_r.value(), pptr.path_id);
}

Result<MonoScriptAsset> AssetDatabase::resolve_mono_script(const LoadedSerializedFile& owner,
                                                           const PPtr& script_pptr) {
    auto ref_r = resolve_pptr(owner, script_pptr);
    if (!ref_r) {
        return Result<MonoScriptAsset>::fail(ref_r.error().code, ref_r.error().message);
    }
    if (ref_r.value().object->class_id != 115) {
        return Result<MonoScriptAsset>::fail(ErrorCode::FormatError,
                                             "PPtr target is not a MonoScript (class 115)");
    }
    return decode_mono_script(ref_r.value().payload, ref_r.value().file->file.header.big_endian);
}

Result<void> AssetDatabase::load_global_indices() {
    auto ggm_r = load_file("globalgamemanagers");
    if (!ggm_r) {
        return Result<void>::fail(ggm_r.error().code, ggm_r.error().message);
    }
    const auto* ggm = ggm_r.value();
    ggm_key_ = ggm->key;
    resource_map_.clear();
    resource_total_entries_ = 0;
    build_scenes_.clear();

    for (const auto& obj : ggm->file.objects) {
        auto payload_r = ggm->file.object_payload(ggm->raw_bytes, obj);
        if (!payload_r) continue;
        if (obj.class_id == 141) {
            if (auto bs = decode_build_settings(payload_r.value(), ggm->file.header.big_endian);
                bs) {
                build_scenes_ = std::move(bs.value().scenes);
            }
        } else if (obj.class_id == 147) {
            if (auto rm = decode_resource_manager(payload_r.value(), ggm->file.header.big_endian);
                rm) {
                for (const auto& [path, pptr] : rm.value().entries) {
                    resource_map_[to_lower_ascii(path)].push_back(pptr);
                    ++resource_total_entries_;
                }
            }
        }
    }
    return Result<void>::ok();
}

Result<ResolvedAssetRef> AssetDatabase::load_resource(const std::string& resource_path_lower) {
    auto all = load_resources(resource_path_lower);
    if (all.empty()) {
        return Result<ResolvedAssetRef>::fail(ErrorCode::NotFound,
                                              "Resource path not found: " + resource_path_lower);
    }
    return Result<ResolvedAssetRef>::ok(all.front());
}

std::vector<ResolvedAssetRef> AssetDatabase::load_resources(
    const std::string& resource_path_lower) {
    std::vector<ResolvedAssetRef> out;
    if (ggm_key_.empty()) {
        return out;
    }
    auto ggm_it = files_.find(ggm_key_);
    if (ggm_it == files_.end()) {
        return out;
    }
    const std::string key = to_lower_ascii(resource_path_lower);
    auto it = resource_map_.find(key);
    if (it == resource_map_.end()) {
        return out;
    }
    out.reserve(it->second.size());
    for (const auto& pptr : it->second) {
        if (auto r = resolve_pptr(*ggm_it->second, pptr); r) {
            out.push_back(r.value());
        }
    }
    return out;
}

Result<std::vector<uint8_t>> AssetDatabase::read_stream_slice(const std::string& stream_path,
                                                              uint64_t offset,
                                                              uint64_t size) const {
    constexpr uint64_t kMaxSlice = 128u * 1024u * 1024u;
    if (size > kMaxSlice) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Stream slice exceeds safety cap");
    }
    const std::string full = resolve_disk_path(stream_path);
    if (full.empty()) {
        const std::string base_lower = to_lower_ascii(basename_of(stream_path));
        if (is_builtin_unity_resource(base_lower)) {
            return Result<std::vector<uint8_t>>::fail(
                ErrorCode::Unsupported,
                "Built-in Unity resource file intentionally not bundled: " + stream_path);
        }
        ensure_unity3d_mounted();
        if (unity3d_) {
            if (const AssetBundleNodeInfo* node = unity3d_->find_node(stream_path)) {
                return unity3d_->directory.extract_node_range_from_file(
                    unity3d_->archive_path, node->path, offset, size);
            }
        }
        const std::string norm_path = normalize_lower_path(stream_path);
        if (auto it = bundle_stream_by_path_.find(norm_path);
            it != bundle_stream_by_path_.end() && it->second) {
            if (const AssetBundleNodeInfo* node = it->second->find_node(stream_path)) {
                return it->second->directory.extract_node_range_from_file(
                    it->second->archive_path, node->path, offset, size);
            }
        }
        if (auto it = bundle_stream_by_base_.find(base_lower);
            it != bundle_stream_by_base_.end() && it->second) {
            if (const AssetBundleNodeInfo* node = it->second->find_node(stream_path)) {
                return it->second->directory.extract_node_range_from_file(
                    it->second->archive_path, node->path, offset, size);
            }
        }
        return Result<std::vector<uint8_t>>::fail(ErrorCode::NotFound,
                                                  "Stream file not found: " + stream_path);
    }
    std::ifstream ifs(full, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Failed to open stream file: " + full);
    }
    const auto end_pos = ifs.tellg();
    if (end_pos < 0) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Failed to stat stream file: " + full);
    }
    const uint64_t file_size = static_cast<uint64_t>(end_pos);
    if (offset > file_size || size > file_size - offset) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "Stream slice out of bounds: " + stream_path);
    }
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    ifs.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!buf.empty()) {
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        if (!ifs) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                      "Failed reading stream slice: " + full);
        }
    }
    return Result<std::vector<uint8_t>>::ok(std::move(buf));
}

Result<DecodedImageRgba8> AssetDatabase::decode_texture_rgba8(
    const LoadedSerializedFile& owner, const Texture2DMeta& meta,
    std::span<const uint8_t> object_payload) const {
    if (meta.width <= 0 || meta.height <= 0) {
        return Result<DecodedImageRgba8>::fail(ErrorCode::FormatError,
                                               "Texture2D has invalid dimensions");
    }
    if (!meta.stream_data.path.empty() && meta.stream_data.size > 0) {
        auto slice_r = read_stream_slice(meta.stream_data.path, meta.stream_data.offset,
                                         meta.stream_data.size);
        // Handle renamed sidecar patch files (e.g. "foo-sharedassets0.assets.resS").
        if (!slice_r && slice_r.error().code == ErrorCode::NotFound) {
            slice_r = read_stream_slice(owner.key + ".resS", meta.stream_data.offset,
                                        meta.stream_data.size);
        }
        if (!slice_r) {
            return Result<DecodedImageRgba8>::fail(slice_r.error().code, slice_r.error().message);
        }
        auto dec_r = decode_texture_to_rgba8(slice_r.value(), static_cast<uint32_t>(meta.width),
                                             static_cast<uint32_t>(meta.height),
                                             meta.texture_format);
        if (dec_r) {
            flip_rgba8_rows_in_place(dec_r.value());
        }
        return dec_r;
    }
    if (meta.image_data_size > 0 && !object_payload.empty() &&
        meta.image_data_offset <= object_payload.size() &&
        meta.image_data_size <= object_payload.size() - meta.image_data_offset) {
        auto inline_bytes = object_payload.subspan(meta.image_data_offset, meta.image_data_size);
        auto dec_r = decode_texture_to_rgba8(inline_bytes, static_cast<uint32_t>(meta.width),
                                             static_cast<uint32_t>(meta.height),
                                             meta.texture_format);
        if (dec_r) {
            flip_rgba8_rows_in_place(dec_r.value());
        }
        return dec_r;
    }
    return Result<DecodedImageRgba8>::fail(
        ErrorCode::FormatError, "Texture2D has neither valid stream data nor inline payload: " +
                                    meta.name);
}

} // namespace proscenia
