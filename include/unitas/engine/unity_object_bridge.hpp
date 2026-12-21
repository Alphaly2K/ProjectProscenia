#pragma once

#include "unitas/assets/asset_database.hpp"
#include "unitas/core/result.hpp"
#include "unitas/script_abi/unitas_script_host.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace unitas {

// Stable native header pointed to by UnityEngine.Object.m_CachedPtr.
// Offset 8 holds int32_t instance_id so managed unsafe pointer reads match
// GetOffsetOfInstanceIDInCPlusPlusObject() == 8.
struct NativeAssetObject {
    uint64_t magic = 0x554E495441534F42ULL; // "UNITASOB"
    int32_t instance_id = 0;
    int32_t class_id = 0;
    std::string name_utf8;
    std::u16string name_utf16;
    std::vector<uint8_t> text_bytes;
    unitas_vm_gc_handle_t gc_handle = UNITAS_VM_HANDLE_NULL;
};

static_assert(offsetof(NativeAssetObject, instance_id) == 8u,
              "instance_id must sit at byte offset 8 for UnityEngine.Object compatibility");

// Bridges UnityEngine.Object, TextAsset, and ResourcesAPIInternal::Load across the pure C11 ABI.
class UnityObjectBridge {
public:
    UnityObjectBridge() = default;
    ~UnityObjectBridge();

    UnityObjectBridge(const UnityObjectBridge&) = delete;
    UnityObjectBridge& operator=(const UnityObjectBridge&) = delete;

    [[nodiscard]] Result<void> register_icalls(unitas_script_host_t* host,
                                               AssetDatabase* assets,
                                               unitas_vm_assembly_t core_module_assembly);
    void release_all(unitas_script_host_t* host);

    [[nodiscard]] size_t loaded_object_count() const noexcept { return objects_.size(); }

    // Finds a native object header pointer if it belongs to this bridge.
    [[nodiscard]] const NativeAssetObject* find_native(const void* cached_ptr) const noexcept;

private:
    AssetDatabase* assets_ = nullptr;
    unitas_vm_assembly_t core_module_ = UNITAS_VM_HANDLE_NULL;
    unitas_vm_class_t cls_text_asset_ = UNITAS_VM_HANDLE_NULL;
    int32_t next_instance_id_ = 1;
    std::vector<std::unique_ptr<NativeAssetObject>> objects_;
    std::unordered_map<const void*, const NativeAssetObject*> by_ptr_;
    std::unordered_map<std::string, const NativeAssetObject*> by_resource_key_;
};

} // namespace unitas
