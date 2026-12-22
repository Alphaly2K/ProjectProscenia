#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace proscenia {

using InstanceId = uint64_t;
constexpr InstanceId kNullInstanceId = 0;

enum class EngineObjectKind : uint32_t {
    Unknown = 0,
    GameObject = 1,
    Transform = 2,
    Component = 3,
    MonoBehaviour = 4,
};

struct ObjectRecord {
    InstanceId id = kNullInstanceId;
    EngineObjectKind kind = EngineObjectKind::Unknown;
    std::string name;
    bool alive = false;
    bool pending_destroy = false;
};

// Manages engine object lifetimes with Unity-style fake-null and deferred Destroy() semantics
// (public Unity Object lifecycle contract: destroyed objects become falsy/null at end of frame,
// while DestroyImmediate removes them synchronously).
class ObjectStore {
public:
    InstanceId allocate(EngineObjectKind kind, std::string name);

    [[nodiscard]] bool is_alive(InstanceId id) const noexcept;
    [[nodiscard]] const ObjectRecord* find(InstanceId id) const noexcept;
    [[nodiscard]] ObjectRecord* find_mut(InstanceId id) noexcept;

    void mark_destroy_deferred(InstanceId id);
    bool destroy_immediate(InstanceId id);

    // Finalizes all deferred destroys scheduled before this flush point.
    // Returns the IDs that transitioned from alive to destroyed.
    std::vector<InstanceId> flush_deferred_destroys();

    [[nodiscard]] size_t alive_count() const noexcept { return alive_count_; }

private:
    InstanceId next_id_ = 1;
    size_t alive_count_ = 0;
    std::unordered_map<InstanceId, ObjectRecord> records_;
    std::vector<InstanceId> pending_destroys_;
};

} // namespace proscenia
