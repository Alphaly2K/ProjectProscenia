#include "proscenia/assets/asset_database.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/lz4_block.hpp"
#include "proscenia/assets/lzma_block.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>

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

bool AssetDatabase::unregister_bundle_file(const std::string& file_key_or_name) {
    const std::string key = to_lower_ascii(basename_of(file_key_or_name));
    if (key.empty()) return false;
    auto it = files_.find(key);
    if (it == files_.end()) return false;

    std::string archive_prefix;
    if (it->second) {
        const auto sep = it->second->full_path.rfind("::");
        if (sep != std::string::npos) {
            archive_prefix = it->second->full_path.substr(0u, sep);
        }
    }
    files_.erase(it);

    if (!archive_prefix.empty()) {
        const std::string prefix_match = archive_prefix + "::";
        bool still_referenced = false;
        for (const auto& [k, f] : files_) {
            (void)k;
            if (f && f->full_path.starts_with(prefix_match)) {
                still_referenced = true;
                break;
            }
        }
        if (!still_referenced) {
            for (auto mit = bundle_mounts_.begin(); mit != bundle_mounts_.end();) {
                const MountedUnityFs* raw = mit->get();
                if (raw && raw->archive_path == archive_prefix) {
                    for (auto pit = bundle_stream_by_path_.begin();
                         pit != bundle_stream_by_path_.end();) {
                        if (pit->second == raw) pit = bundle_stream_by_path_.erase(pit);
                        else ++pit;
                    }
                    for (auto bit = bundle_stream_by_base_.begin();
                         bit != bundle_stream_by_base_.end();) {
                        if (bit->second == raw) bit = bundle_stream_by_base_.erase(bit);
                        else ++bit;
                    }
                    mit = bundle_mounts_.erase(mit);
                } else {
                    ++mit;
                }
            }
        }
    }
    return true;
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

std::vector<ResolvedAssetRef> AssetDatabase::load_resources_prefix(
    const std::string& prefix_lower) {
    std::vector<ResolvedAssetRef> out;
    if (ggm_key_.empty()) {
        return out;
    }
    auto ggm_it = files_.find(ggm_key_);
    if (ggm_it == files_.end()) {
        return out;
    }
    std::string prefix = to_lower_ascii(prefix_lower);
    for (char& ch : prefix) {
        if (ch == '\\') ch = '/';
    }
    while (!prefix.empty() && prefix.back() == '/') {
        prefix.pop_back();
    }
    const std::string prefix_slash = prefix.empty() ? std::string{} : (prefix + "/");
    for (const auto& [k, pptrs] : resource_map_) {
        if (!prefix.empty() && k != prefix && !k.starts_with(prefix_slash)) {
            continue;
        }
        for (const auto& pptr : pptrs) {
            if (auto r = resolve_pptr(*ggm_it->second, pptr); r) {
                out.push_back(r.value());
            }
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

namespace {

class FileStreamReader final : public StreamReader {
public:
    FileStreamReader(std::ifstream ifs, uint64_t base_offset, uint64_t length)
        : ifs_(std::move(ifs)), base_offset_(base_offset), length_(length) {}

    [[nodiscard]] uint64_t size() const noexcept override { return length_; }

    [[nodiscard]] size_t read_at(uint64_t offset, uint8_t* dst, size_t len) override {
        if (!dst || len == 0u || offset >= length_) return 0u;
        const uint64_t avail = length_ - offset;
        const size_t to_read =
            (static_cast<uint64_t>(len) > avail) ? static_cast<size_t>(avail) : len;
        std::lock_guard<std::mutex> lock(mu_);
        ifs_.clear();
        ifs_.seekg(static_cast<std::streamoff>(base_offset_ + offset), std::ios::beg);
        if (!ifs_) return 0u;
        ifs_.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(to_read));
        const auto got = ifs_.gcount();
        return got > 0 ? static_cast<size_t>(got) : 0u;
    }

private:
    std::mutex mu_;
    std::ifstream ifs_;
    uint64_t base_offset_ = 0;
    uint64_t length_ = 0;
};

class UnityFsStreamReader final : public StreamReader {
public:
    struct BlockSpan {
        uint64_t uncomp_start = 0;
        uint64_t uncomp_end = 0;
        uint64_t comp_offset = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        BundleCompressionKind compression = BundleCompressionKind::None;
    };

    UnityFsStreamReader(std::ifstream ifs, uint64_t archive_size,
                        const AssetBundleDirectory& dir, uint64_t node_offset,
                        uint64_t base_offset, uint64_t length)
        : ifs_(std::move(ifs)),
          archive_size_(archive_size),
          node_offset_(node_offset),
          base_offset_(base_offset),
          length_(length) {
        blocks_.reserve(dir.blocks.size());
        uint64_t cc = dir.data_offset;
        uint64_t uc = 0;
        for (const auto& blk : dir.blocks) {
            BlockSpan bs{};
            bs.uncomp_start = uc;
            bs.uncomp_end = uc + blk.uncompressed_size;
            bs.comp_offset = cc;
            bs.comp_size = blk.compressed_size;
            bs.uncomp_size = blk.uncompressed_size;
            bs.compression = blk.compression();
            blocks_.push_back(bs);
            cc += blk.compressed_size;
            uc = bs.uncomp_end;
        }
    }

    [[nodiscard]] uint64_t size() const noexcept override { return length_; }

    [[nodiscard]] size_t read_at(uint64_t offset, uint8_t* dst, size_t len) override {
        if (!dst || len == 0u || offset >= length_ || blocks_.empty()) return 0u;
        const uint64_t avail = length_ - offset;
        const size_t to_read =
            (static_cast<uint64_t>(len) > avail) ? static_cast<size_t>(avail) : len;
        const uint64_t want_start = node_offset_ + base_offset_ + offset;
        const uint64_t want_end = want_start + static_cast<uint64_t>(to_read);

        std::lock_guard<std::mutex> lock(mu_);
        // Binary search for the first block whose uncomp_end > want_start.
        auto it = std::upper_bound(
            blocks_.begin(), blocks_.end(), want_start,
            [](uint64_t pos, const BlockSpan& b) { return pos < b.uncomp_end; });
        if (it == blocks_.end()) return 0u;

        size_t total_copied = 0u;
        for (; it != blocks_.end() && it->uncomp_start < want_end; ++it) {
            const uint64_t copy_start = std::max(it->uncomp_start, want_start);
            const uint64_t copy_end = std::min(it->uncomp_end, want_end);
            const size_t copy_len = static_cast<size_t>(copy_end - copy_start);
            if (copy_len == 0u) continue;
            if (it->comp_offset > archive_size_ ||
                it->comp_size > archive_size_ - it->comp_offset) {
                break;
            }
            if (it->compression == BundleCompressionKind::None) {
                const uint64_t rel_off = copy_start - it->uncomp_start;
                ifs_.clear();
                ifs_.seekg(static_cast<std::streamoff>(it->comp_offset + rel_off), std::ios::beg);
                if (!ifs_) break;
                ifs_.read(reinterpret_cast<char*>(dst + total_copied),
                          static_cast<std::streamsize>(copy_len));
                const auto got = ifs_.gcount();
                if (got <= 0) break;
                total_copied += static_cast<size_t>(got);
                if (static_cast<size_t>(got) < copy_len) break;
            } else {
                const size_t blk_idx = static_cast<size_t>(it - blocks_.begin());
                if (cached_blk_idx_ != blk_idx) {
                    comp_scratch_.resize(it->comp_size);
                    ifs_.clear();
                    ifs_.seekg(static_cast<std::streamoff>(it->comp_offset), std::ios::beg);
                    if (!ifs_) break;
                    if (!comp_scratch_.empty()) {
                        ifs_.read(reinterpret_cast<char*>(comp_scratch_.data()),
                                  static_cast<std::streamsize>(comp_scratch_.size()));
                        if (!ifs_) break;
                    }
                    Result<std::vector<uint8_t>> dec_r =
                        (it->compression == BundleCompressionKind::Lz4 ||
                         it->compression == BundleCompressionKind::Lz4Hc)
                            ? decompress_lz4_block(comp_scratch_, it->uncomp_size)
                            : ((it->compression == BundleCompressionKind::Lzma)
                                   ? decompress_lzma_block(comp_scratch_, it->uncomp_size)
                                   : Result<std::vector<uint8_t>>::fail(
                                         ErrorCode::Unsupported,
                                         "Unsupported UnityFS block compression"));
                    if (!dec_r || dec_r.value().size() < it->uncomp_size) break;
                    cached_blk_bytes_ = std::move(dec_r.value());
                    cached_blk_idx_ = blk_idx;
                }
                const size_t rel_off = static_cast<size_t>(copy_start - it->uncomp_start);
                if (rel_off + copy_len > cached_blk_bytes_.size()) break;
                std::memcpy(dst + total_copied, cached_blk_bytes_.data() + rel_off, copy_len);
                total_copied += copy_len;
            }
        }
        return total_copied;
    }

private:
    std::mutex mu_;
    std::ifstream ifs_;
    uint64_t archive_size_ = 0;
    uint64_t node_offset_ = 0;
    uint64_t base_offset_ = 0;
    uint64_t length_ = 0;
    std::vector<BlockSpan> blocks_;
    std::vector<uint8_t> comp_scratch_;
    size_t cached_blk_idx_ = std::numeric_limits<size_t>::max();
    std::vector<uint8_t> cached_blk_bytes_;
};

} // namespace

Result<std::unique_ptr<StreamReader>> AssetDatabase::open_stream_reader(
    const std::string& stream_path, uint64_t base_offset, uint64_t byte_length) const {
    const std::string full = resolve_disk_path(stream_path);
    if (!full.empty()) {
        std::ifstream ifs(full, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) {
            return Result<std::unique_ptr<StreamReader>>::fail(
                ErrorCode::IoError, "Failed to open stream file: " + full);
        }
        const auto end_pos = ifs.tellg();
        if (end_pos < 0) {
            return Result<std::unique_ptr<StreamReader>>::fail(
                ErrorCode::IoError, "Failed to stat stream file: " + full);
        }
        const uint64_t file_size = static_cast<uint64_t>(end_pos);
        if (base_offset > file_size) {
            return Result<std::unique_ptr<StreamReader>>::fail(
                ErrorCode::FormatError, "Stream base offset out of bounds: " + stream_path);
        }
        const uint64_t avail = file_size - base_offset;
        const uint64_t len = (byte_length == 0u || byte_length > avail) ? avail : byte_length;
        return Result<std::unique_ptr<StreamReader>>::ok(
            std::make_unique<FileStreamReader>(std::move(ifs), base_offset, len));
    }

    const std::string base_lower = to_lower_ascii(basename_of(stream_path));
    if (is_builtin_unity_resource(base_lower)) {
        return Result<std::unique_ptr<StreamReader>>::fail(
            ErrorCode::Unsupported,
            "Built-in Unity resource file intentionally not bundled: " + stream_path);
    }

    auto open_from_mount = [&](const MountedUnityFs* mount)
        -> Result<std::unique_ptr<StreamReader>> {
        if (!mount) {
            return Result<std::unique_ptr<StreamReader>>::fail(
                ErrorCode::NotFound, "Stream mount missing: " + stream_path);
        }
        const AssetBundleNodeInfo* node = mount->find_node(stream_path);
        if (!node) {
            return Result<std::unique_ptr<StreamReader>>::fail(
                ErrorCode::NotFound, "Stream node not found: " + stream_path);
        }
        std::ifstream ifs(mount->archive_path, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) {
            return Result<std::unique_ptr<StreamReader>>::fail(
                ErrorCode::IoError, "Failed to open UnityFS archive: " + mount->archive_path);
        }
        const auto end_pos = ifs.tellg();
        if (end_pos < 0) {
            return Result<std::unique_ptr<StreamReader>>::fail(
                ErrorCode::IoError, "Failed to stat UnityFS archive: " + mount->archive_path);
        }
        if (base_offset > node->size) {
            return Result<std::unique_ptr<StreamReader>>::fail(
                ErrorCode::FormatError, "UnityFS stream base offset out of bounds: " + stream_path);
        }
        const uint64_t avail = node->size - base_offset;
        const uint64_t len = (byte_length == 0u || byte_length > avail) ? avail : byte_length;
        return Result<std::unique_ptr<StreamReader>>::ok(std::make_unique<UnityFsStreamReader>(
            std::move(ifs), static_cast<uint64_t>(end_pos), mount->directory, node->offset,
            base_offset, len));
    };

    ensure_unity3d_mounted();
    if (unity3d_ && unity3d_->find_node(stream_path)) {
        return open_from_mount(unity3d_.get());
    }
    const std::string norm_path = normalize_lower_path(stream_path);
    if (auto it = bundle_stream_by_path_.find(norm_path);
        it != bundle_stream_by_path_.end() && it->second) {
        return open_from_mount(it->second);
    }
    if (auto it = bundle_stream_by_base_.find(base_lower);
        it != bundle_stream_by_base_.end() && it->second) {
        return open_from_mount(it->second);
    }
    return Result<std::unique_ptr<StreamReader>>::fail(
        ErrorCode::NotFound, "Stream file not found: " + stream_path);
}

namespace {

struct SelectedMip {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint64_t byte_offset = 0u;
};

SelectedMip select_mip_for_max_dim(uint32_t w, uint32_t h, int32_t mip_count, int32_t fmt,
                                   uint32_t max_dim, bool require_block_aligned) noexcept {
    SelectedMip sel{w, h, 0u};
    if (max_dim == 0u || mip_count <= 1) return sel;
    int32_t level = 0;
    while ((sel.width > max_dim || sel.height > max_dim) && (level + 1) < mip_count) {
        const size_t level_bytes = expected_texture_mip0_bytes(sel.width, sel.height, fmt);
        if (level_bytes == 0u) break;
        const uint32_t nw = std::max<uint32_t>(1u, sel.width >> 1u);
        const uint32_t nh = std::max<uint32_t>(1u, sel.height >> 1u);
        if (require_block_aligned && ((nw % 4u) != 0u || (nh % 4u) != 0u)) break;
        sel.byte_offset += static_cast<uint64_t>(level_bytes);
        sel.width = nw;
        sel.height = nh;
        ++level;
    }
    return sel;
}

void downsample_rgba8_to_max_dim(DecodedImageRgba8& img, uint32_t max_dim) {
    if (max_dim == 0u) return;
    while ((img.width > max_dim || img.height > max_dim) && (img.width > 1u || img.height > 1u)) {
        const uint32_t nw = std::max<uint32_t>(1u, img.width >> 1u);
        const uint32_t nh = std::max<uint32_t>(1u, img.height >> 1u);
        std::vector<uint8_t> dst(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 4u, 0u);
        for (uint32_t y = 0u; y < nh; ++y) {
            const uint32_t sy0 = std::min(y * 2u, img.height - 1u);
            const uint32_t sy1 = std::min(sy0 + 1u, img.height - 1u);
            for (uint32_t x = 0u; x < nw; ++x) {
                const uint32_t sx0 = std::min(x * 2u, img.width - 1u);
                const uint32_t sx1 = std::min(sx0 + 1u, img.width - 1u);
                const size_t p00 = (static_cast<size_t>(sy0) * img.width + sx0) * 4u;
                const size_t p10 = (static_cast<size_t>(sy0) * img.width + sx1) * 4u;
                const size_t p01 = (static_cast<size_t>(sy1) * img.width + sx0) * 4u;
                const size_t p11 = (static_cast<size_t>(sy1) * img.width + sx1) * 4u;
                const size_t d = (static_cast<size_t>(y) * nw + x) * 4u;
                for (size_t c = 0u; c < 4u; ++c) {
                    const uint32_t sum = static_cast<uint32_t>(img.pixels[p00 + c]) +
                                         static_cast<uint32_t>(img.pixels[p10 + c]) +
                                         static_cast<uint32_t>(img.pixels[p01 + c]) +
                                         static_cast<uint32_t>(img.pixels[p11 + c]);
                    dst[d + c] = static_cast<uint8_t>((sum + 2u) >> 2u);
                }
            }
        }
        img.width = nw;
        img.height = nh;
        img.pixels = std::move(dst);
    }
}

} // namespace

Result<TranscodedCompressedMip0> AssetDatabase::extract_texture_mip0(
    const LoadedSerializedFile& owner, const Texture2DMeta& meta,
    std::span<const uint8_t> object_payload, uint32_t max_dim) const {
    if (meta.width <= 0 || meta.height <= 0) {
        return Result<TranscodedCompressedMip0>::fail(ErrorCode::FormatError,
                                                      "Texture2D has invalid dimensions");
    }
    const int32_t fmt = meta.texture_format;
    const bool is_raw_bcn = (fmt == 10 || fmt == 12 || fmt == 25);
    const bool is_crunch = (fmt == 28 || fmt == 29);
    if (!is_raw_bcn && !is_crunch) {
        return Result<TranscodedCompressedMip0>::fail(
            ErrorCode::Unsupported,
            "Texture2D format is not GPU-compressed BCn: " + std::to_string(fmt));
    }
    const uint32_t w = static_cast<uint32_t>(meta.width);
    const uint32_t h = static_cast<uint32_t>(meta.height);
    if (is_crunch && max_dim > 0u && (w > max_dim || h > max_dim)) {
        return Result<TranscodedCompressedMip0>::fail(
            ErrorCode::Unsupported,
            "Crunch texture exceeds max_dim; fallback to RGBA8 downsample");
    }
    const SelectedMip sel =
        is_raw_bcn ? select_mip_for_max_dim(w, h, meta.mip_count, fmt, max_dim, true)
                   : SelectedMip{w, h, 0u};
    if (is_raw_bcn && max_dim > 0u && (sel.width > max_dim || sel.height > max_dim)) {
        return Result<TranscodedCompressedMip0>::fail(
            ErrorCode::Unsupported,
            "Compressed Texture2D has no mip level fitting max_dim; fallback to RGBA8 downsample");
    }
    const size_t mip_bytes =
        is_raw_bcn ? expected_texture_mip0_bytes(sel.width, sel.height, fmt) : 0u;
    if (is_raw_bcn && mip_bytes == 0u) {
        return Result<TranscodedCompressedMip0>::fail(
            ErrorCode::FormatError, "Invalid compressed Texture2D mip byte size");
    }

    if (!meta.stream_data.path.empty() && meta.stream_data.size > 0) {
        uint64_t read_off = meta.stream_data.offset;
        uint64_t read_size = meta.stream_data.size;
        if (is_raw_bcn) {
            if (sel.byte_offset + static_cast<uint64_t>(mip_bytes) > read_size) {
                return Result<TranscodedCompressedMip0>::fail(
                    ErrorCode::FormatError,
                    "Compressed Texture2D stream slice smaller than selected mip size");
            }
            read_off += sel.byte_offset;
            read_size = static_cast<uint64_t>(mip_bytes);
        }
        auto slice_r = read_stream_slice(meta.stream_data.path, read_off, read_size);
        if (!slice_r && slice_r.error().code == ErrorCode::NotFound) {
            slice_r = read_stream_slice(owner.key + ".resS", read_off, read_size);
        }
        if (!slice_r) {
            return Result<TranscodedCompressedMip0>::fail(slice_r.error().code,
                                                          slice_r.error().message);
        }
        if (is_raw_bcn) {
            if (slice_r.value().size() < mip_bytes) {
                return Result<TranscodedCompressedMip0>::fail(
                    ErrorCode::FormatError, "Compressed Texture2D stream read truncated");
            }
            slice_r.value().resize(mip_bytes);
            return Result<TranscodedCompressedMip0>::ok(
                TranscodedCompressedMip0{sel.width, sel.height, fmt, std::move(slice_r.value())});
        }
        return extract_compressed_mip0_blocks(slice_r.value(), w, h, fmt);
    }

    if (meta.image_data_size > 0 && !object_payload.empty() &&
        meta.image_data_offset <= object_payload.size() &&
        meta.image_data_size <= object_payload.size() - meta.image_data_offset) {
        auto inline_bytes = object_payload.subspan(meta.image_data_offset, meta.image_data_size);
        if (is_raw_bcn && sel.byte_offset > 0u) {
            if (sel.byte_offset + mip_bytes > inline_bytes.size()) {
                return Result<TranscodedCompressedMip0>::fail(
                    ErrorCode::FormatError,
                    "Inline compressed Texture2D smaller than selected mip size");
            }
            inline_bytes = inline_bytes.subspan(static_cast<size_t>(sel.byte_offset), mip_bytes);
        }
        return extract_compressed_mip0_blocks(inline_bytes, sel.width, sel.height, fmt);
    }
    return Result<TranscodedCompressedMip0>::fail(
        ErrorCode::FormatError, "Texture2D has neither valid stream data nor inline payload: " +
                                    meta.name);
}

bool AssetDatabase::stream_texture_mip0_strips(
    const LoadedSerializedFile& owner, const Texture2DMeta& meta, uint32_t max_dim,
    size_t max_chunk_bytes,
    const std::function<bool(uint32_t width, uint32_t height, int32_t unity_format,
                             size_t total_bytes)>& begin_fn,
    const CompressedStripFn& strip_fn) const {
    if (!begin_fn || !strip_fn || meta.width <= 0 || meta.height <= 0) return false;
    const int32_t fmt = meta.texture_format;
    // Only stream raw block-compressed BC1/BC3/BC7 textures stored in a sidecar stream file.
    if (fmt != 10 && fmt != 12 && fmt != 25) return false;
    if (meta.stream_data.path.empty() || meta.stream_data.size == 0u) return false;

    const uint32_t w = static_cast<uint32_t>(meta.width);
    const uint32_t h = static_cast<uint32_t>(meta.height);
    if ((w % 4u) != 0u || (h % 4u) != 0u) return false;
    const SelectedMip sel = select_mip_for_max_dim(w, h, meta.mip_count, fmt, max_dim, true);
    if (max_dim > 0u && (sel.width > max_dim || sel.height > max_dim)) return false;
    if ((sel.width % 4u) != 0u || (sel.height % 4u) != 0u) return false;

    const size_t mip_bytes = expected_texture_mip0_bytes(sel.width, sel.height, fmt);
    if (mip_bytes == 0u || sel.byte_offset + static_cast<uint64_t>(mip_bytes) > meta.stream_data.size) {
        return false;
    }
    const size_t block_bytes = (fmt == 10) ? 8u : 16u;
    const size_t block_row_bytes = (static_cast<size_t>(sel.width) / 4u) * block_bytes;
    const size_t total_block_rows = static_cast<size_t>(sel.height) / 4u;
    if (block_row_bytes == 0u || max_chunk_bytes < block_row_bytes) return false;
    const size_t rows_per_chunk = std::max<size_t>(1u, max_chunk_bytes / block_row_bytes);

    std::string stream_path = meta.stream_data.path;
    const uint64_t base_off = meta.stream_data.offset + sel.byte_offset;
    // Probe fallback sidecar name once before calling begin_fn.
    auto test_r = read_stream_slice(stream_path, base_off, block_row_bytes);
    if (!test_r && test_r.error().code == ErrorCode::NotFound) {
        stream_path = owner.key + ".resS";
        test_r = read_stream_slice(stream_path, base_off, block_row_bytes);
    }
    if (!test_r || test_r.value().size() < block_row_bytes) return false;

    if (!begin_fn(sel.width, sel.height, fmt, mip_bytes)) return false;

    size_t block_row = 0u;
    while (block_row < total_block_rows) {
        const size_t chunk_block_rows = std::min(rows_per_chunk, total_block_rows - block_row);
        const size_t chunk_bytes = chunk_block_rows * block_row_bytes;
        const uint64_t off = base_off + static_cast<uint64_t>(block_row) * block_row_bytes;
        auto slice_r = read_stream_slice(stream_path, off, chunk_bytes);
        if (!slice_r || slice_r.value().size() < chunk_bytes) return false;
        const uint32_t y_off = static_cast<uint32_t>(block_row * 4u);
        const uint32_t h_rows = static_cast<uint32_t>(chunk_block_rows * 4u);
        if (!strip_fn(y_off, h_rows, std::span<const uint8_t>(slice_r.value().data(), chunk_bytes))) {
            return false;
        }
        block_row += chunk_block_rows;
    }
    return true;
}

Result<DecodedImageRgba8> AssetDatabase::decode_texture_rgba8(
    const LoadedSerializedFile& owner, const Texture2DMeta& meta,
    std::span<const uint8_t> object_payload, uint32_t max_dim) const {
    if (meta.width <= 0 || meta.height <= 0) {
        return Result<DecodedImageRgba8>::fail(ErrorCode::FormatError,
                                               "Texture2D has invalid dimensions");
    }
    const uint32_t w = static_cast<uint32_t>(meta.width);
    const uint32_t h = static_cast<uint32_t>(meta.height);
    const bool is_crunch = (meta.texture_format == 28 || meta.texture_format == 29);
    const SelectedMip sel =
        (!is_crunch) ? select_mip_for_max_dim(w, h, meta.mip_count, meta.texture_format, max_dim,
                                              false)
                     : SelectedMip{w, h, 0u};
    if (!meta.stream_data.path.empty() && meta.stream_data.size > 0) {
        uint64_t read_off = meta.stream_data.offset;
        uint64_t read_size = meta.stream_data.size;
        if (!is_crunch) {
            const size_t mip_bytes =
                expected_texture_mip0_bytes(sel.width, sel.height, meta.texture_format);
            if (mip_bytes > 0u && sel.byte_offset + static_cast<uint64_t>(mip_bytes) <= read_size) {
                read_off += sel.byte_offset;
                read_size = static_cast<uint64_t>(mip_bytes);
            }
        }
        auto slice_r = read_stream_slice(meta.stream_data.path, read_off, read_size);
        // Handle renamed sidecar patch files (e.g. "foo-sharedassets0.assets.resS").
        if (!slice_r && slice_r.error().code == ErrorCode::NotFound) {
            slice_r = read_stream_slice(owner.key + ".resS", read_off, read_size);
        }
        if (!slice_r) {
            return Result<DecodedImageRgba8>::fail(slice_r.error().code, slice_r.error().message);
        }
        auto dec_r = decode_texture_to_rgba8(slice_r.value(), sel.width, sel.height,
                                             meta.texture_format);
        if (dec_r) {
            flip_rgba8_rows_in_place(dec_r.value());
            downsample_rgba8_to_max_dim(dec_r.value(), max_dim);
        }
        return dec_r;
    }
    if (meta.image_data_size > 0 && !object_payload.empty() &&
        meta.image_data_offset <= object_payload.size() &&
        meta.image_data_size <= object_payload.size() - meta.image_data_offset) {
        auto inline_bytes = object_payload.subspan(meta.image_data_offset, meta.image_data_size);
        uint32_t dec_w = w;
        uint32_t dec_h = h;
        if (!is_crunch && sel.byte_offset > 0u) {
            const size_t mip_bytes =
                expected_texture_mip0_bytes(sel.width, sel.height, meta.texture_format);
            if (mip_bytes > 0u && sel.byte_offset + mip_bytes <= inline_bytes.size()) {
                inline_bytes =
                    inline_bytes.subspan(static_cast<size_t>(sel.byte_offset), mip_bytes);
                dec_w = sel.width;
                dec_h = sel.height;
            }
        }
        auto dec_r = decode_texture_to_rgba8(inline_bytes, dec_w, dec_h, meta.texture_format);
        if (dec_r) {
            flip_rgba8_rows_in_place(dec_r.value());
            downsample_rgba8_to_max_dim(dec_r.value(), max_dim);
        }
        return dec_r;
    }
    return Result<DecodedImageRgba8>::fail(
        ErrorCode::FormatError, "Texture2D has neither valid stream data nor inline payload: " +
                                    meta.name);
}

size_t AssetDatabase::total_raw_bytes() const noexcept {
    size_t total = 0u;
    for (const auto& [k, f] : files_) {
        (void)k;
        if (f) total += f->raw_bytes.size();
    }
    return total;
}

void AssetDatabase::dump_memory_stats() const {
    size_t total_raw = 0u;
    size_t total_objs = 0u;
    std::vector<std::pair<size_t, std::string>> largest;
    largest.reserve(files_.size());
    for (const auto& [k, f] : files_) {
        if (!f) continue;
        total_raw += f->raw_bytes.size();
        total_objs += f->file.objects.size();
        largest.emplace_back(f->raw_bytes.size(), k + " (" + f->full_path + ")");
    }
    std::sort(largest.begin(), largest.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    size_t mount_blocks = 0u;
    for (const auto& m : bundle_mounts_) {
        if (m) mount_blocks += m->directory.blocks.size();
    }
    std::printf("[MEM-ASSETS] files=%zu raw=%.2fMB objs=%zu mounts=%zu mount_blocks=%zu\n",
                files_.size(), static_cast<double>(total_raw) / (1024.0 * 1024.0), total_objs,
                bundle_mounts_.size(), mount_blocks);
    const size_t top = std::min<size_t>(10u, largest.size());
    for (size_t i = 0; i < top; ++i) {
        if (largest[i].first < 256u * 1024u) break;
        std::printf("  [MEM-ASSETS-FILE] %.2fMB %s\n",
                    static_cast<double>(largest[i].first) / (1024.0 * 1024.0),
                    largest[i].second.c_str());
    }
}

} // namespace proscenia
