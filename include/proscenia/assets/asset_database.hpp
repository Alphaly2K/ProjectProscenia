#pragma once

#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/serialized_file.hpp"
#include "proscenia/assets/texture_decoder.hpp"
#include "proscenia/core/result.hpp"

#include <cstdint>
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

    // Loads and caches a SerializedFile by relative name (case-insensitive basename lookup).
    [[nodiscard]] Result<const LoadedSerializedFile*> load_file(const std::string& name_or_path);

    [[nodiscard]] Result<ResolvedAssetRef> find_object(const LoadedSerializedFile& file,
                                                       int64_t path_id) const;

    [[nodiscard]] Result<ResolvedAssetRef> resolve_pptr(const LoadedSerializedFile& owner,
                                                        const PPtr& pptr);

    [[nodiscard]] Result<MonoScriptAsset> resolve_mono_script(const LoadedSerializedFile& owner,
                                                              const PPtr& script_pptr);

    // Parses BuildSettings + ResourceManager from globalgamemanagers if present.
    [[nodiscard]] Result<void> load_global_indices();
    [[nodiscard]] const std::vector<std::string>& build_scenes() const noexcept {
        return build_scenes_;
    }
    [[nodiscard]] Result<ResolvedAssetRef> load_resource(const std::string& resource_path_lower);
    [[nodiscard]] std::vector<ResolvedAssetRef> load_resources(
        const std::string& resource_path_lower);
    [[nodiscard]] size_t resource_entry_count() const noexcept { return resource_total_entries_; }

    // Bounded range read from a sidecar stream file (*.resS / *.resource).
    [[nodiscard]] Result<std::vector<uint8_t>> read_stream_slice(const std::string& stream_path,
                                                                 uint64_t offset,
                                                                 uint64_t size) const;

    [[nodiscard]] Result<DecodedImageRgba8> decode_texture_rgba8(
        const LoadedSerializedFile& owner, const Texture2DMeta& meta,
        std::span<const uint8_t> object_payload = {}) const;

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
};

} // namespace proscenia
