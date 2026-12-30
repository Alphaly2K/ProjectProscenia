#pragma once

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/serialized_file.hpp"
#include "proscenia/assets/texture_decoder.hpp"
#include "proscenia/core/result.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace proscenia {

struct LoadedSerializedFile {
    std::string key;       // Lowercased filename relative to data_dir
    std::string full_path;
    std::vector<uint8_t> raw_bytes;
    SerializedFile file;
    std::unordered_map<int64_t, size_t> object_index; // path_id -> index in file.objects
};

struct ResolvedAssetRef {
    const LoadedSerializedFile* file = nullptr;
    const SerializedObjectInfo* object = nullptr;
    std::span<const uint8_t> payload;
};

// Seekable streaming reader for sidecar files and UnityFS stream nodes (*.resS / *.resource).
class StreamReader {
public:
    virtual ~StreamReader() = default;
    [[nodiscard]] virtual uint64_t size() const noexcept = 0;
    [[nodiscard]] virtual size_t read_at(uint64_t offset, uint8_t* dst, size_t len) = 0;
};

// Manages lazy loading, PPtr resolution, MonoScript lookup, ResourceManager index,
// and bounded streaming reads from *.resS / *.resource sidecars inside a *_Data folder.
class AssetDatabase {
public:
    explicit AssetDatabase(std::string data_dir_utf8);
    ~AssetDatabase();
    AssetDatabase(AssetDatabase&&) noexcept;
    AssetDatabase& operator=(AssetDatabase&&) noexcept;
    AssetDatabase(const AssetDatabase&) = delete;
    AssetDatabase& operator=(const AssetDatabase&) = delete;

    [[nodiscard]] const std::string& data_dir() const noexcept { return data_dir_; }
    [[nodiscard]] int32_t target_platform() const noexcept {
        if (!ggm_key_.empty()) {
            if (auto it = files_.find(ggm_key_);
                it != files_.end() && it->second && it->second->file.target_platform > 0) {
                return it->second->file.target_platform;
            }
        }
        for (const auto& [k, f] : files_) {
            (void)k;
            if (f && f->file.target_platform > 0) return f->file.target_platform;
        }
        return 0;
    }

    // Loads and caches a SerializedFile by relative name (case-insensitive basename lookup).
    [[nodiscard]] Result<const LoadedSerializedFile*> load_file(const std::string& name_or_path);

    [[nodiscard]] Result<ResolvedAssetRef> find_object(const LoadedSerializedFile& file,
                                                       int64_t path_id) const;

    [[nodiscard]] Result<ResolvedAssetRef> resolve_pptr(const LoadedSerializedFile& owner,
                                                        const PPtr& pptr);

    [[nodiscard]] Result<MonoScriptAsset> resolve_mono_script(const LoadedSerializedFile& owner,
                                                              const PPtr& script_pptr);

    // Registers a SerializedFile extracted from a mounted AssetBundle along with its
    // sibling stream nodes (*.resS / *.resource) so PPtrs, textures, and audio streams
    // resolve identically to files in data_dir.
    [[nodiscard]] Result<const LoadedSerializedFile*> register_bundle_file(
        const std::string& main_node_path, const std::string& archive_path,
        AssetBundleDirectory directory, std::vector<uint8_t> raw_bytes, SerializedFile file);

    // Unregisters a previously registered AssetBundle SerializedFile and releases its mounted
    // archive metadata and raw_bytes buffer. Returns true if an entry was removed.
    bool unregister_bundle_file(const std::string& file_key_or_name);

    // Parses BuildSettings + ResourceManager from globalgamemanagers if present.
    [[nodiscard]] Result<void> load_global_indices();
    [[nodiscard]] const std::vector<std::string>& build_scenes() const noexcept {
        return build_scenes_;
    }
    [[nodiscard]] Result<ResolvedAssetRef> load_resource(const std::string& resource_path_lower);
    [[nodiscard]] std::vector<ResolvedAssetRef> load_resources(
        const std::string& resource_path_lower);
    [[nodiscard]] std::vector<ResolvedAssetRef> load_resources_prefix(
        const std::string& prefix_lower);
    [[nodiscard]] size_t resource_entry_count() const noexcept { return resource_total_entries_; }

    // Bounded range read from a sidecar stream file (*.resS / *.resource).
    [[nodiscard]] Result<std::vector<uint8_t>> read_stream_slice(const std::string& stream_path,
                                                                 uint64_t offset,
                                                                 uint64_t size) const;

    // Opens a seekable streaming reader over a sidecar file or UnityFS stream node without
    // buffering the full uncompressed node in memory.
    [[nodiscard]] Result<std::unique_ptr<StreamReader>> open_stream_reader(
        const std::string& stream_path, uint64_t base_offset = 0,
        uint64_t byte_length = 0) const;

    // Extracts raw GPU-ready compressed blocks (BC1=10, BC3=12, BC7=25, including Crunch
    // 28/29 transcoded directly to BC1/BC3) in Unity bottom-up row order without RGBA8 decode.
    // When max_dim > 0 and mip-0 exceeds max_dim, selects the first fitting mip level if present.
    [[nodiscard]] Result<TranscodedCompressedMip0> extract_texture_mip0(
        const LoadedSerializedFile& owner, const Texture2DMeta& meta,
        std::span<const uint8_t> object_payload = {}, uint32_t max_dim = 0u) const;

    // Streams raw GPU-ready BC1/BC3/BC7 mip-0 rows in block-aligned strips capped at
    // `max_chunk_bytes` so huge textures (32-128 MB) never allocate a single full-size CPU buffer.
    // Returns false when the format/source cannot be streamed (caller falls back to extract_texture_mip0).
    using CompressedStripFn = std::function<bool(uint32_t y_offset, uint32_t height_rows,
                                                 std::span<const uint8_t> strip_blocks)>;
    [[nodiscard]] bool stream_texture_mip0_strips(
        const LoadedSerializedFile& owner, const Texture2DMeta& meta, uint32_t max_dim,
        size_t max_chunk_bytes,
        const std::function<bool(uint32_t width, uint32_t height, int32_t unity_format,
                                 size_t total_bytes)>& begin_fn,
        const CompressedStripFn& strip_fn) const;

    [[nodiscard]] Result<DecodedImageRgba8> decode_texture_rgba8(
        const LoadedSerializedFile& owner, const Texture2DMeta& meta,
        std::span<const uint8_t> object_payload = {}, uint32_t max_dim = 0u) const;

    [[nodiscard]] size_t loaded_file_count() const noexcept { return files_.size(); }
    [[nodiscard]] size_t bundle_mount_count() const noexcept { return bundle_mounts_.size(); }
    [[nodiscard]] size_t total_raw_bytes() const noexcept;
    void dump_memory_stats() const;

private:
    struct MountedUnityFs;

    void ensure_unity3d_mounted() const;
    [[nodiscard]] std::string resolve_disk_path(const std::string& ref_path) const;

    std::string data_dir_;
    std::unordered_map<std::string, std::unique_ptr<LoadedSerializedFile>> files_;
    std::unordered_map<std::string, std::vector<PPtr>> resource_map_;
    size_t resource_total_entries_ = 0;
    std::string ggm_key_;
    std::vector<std::string> build_scenes_;
    mutable bool unity3d_checked_ = false;
    mutable std::unique_ptr<MountedUnityFs> unity3d_;
    std::vector<std::unique_ptr<MountedUnityFs>> bundle_mounts_;
    std::unordered_map<std::string, const MountedUnityFs*> bundle_stream_by_path_;
    std::unordered_map<std::string, const MountedUnityFs*> bundle_stream_by_base_;
};

} // namespace proscenia
