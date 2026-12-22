#pragma once

#include "proscenia/core/math.hpp"
#include "proscenia/engine/object_store.hpp"
#include "proscenia/script_abi/proscenia_script_host.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace proscenia {

struct TransformState {
    InstanceId id = kNullInstanceId;
    InstanceId owner_go = kNullInstanceId;
    InstanceId parent = kNullInstanceId;
    std::vector<InstanceId> children;

    Vec3 local_position = Vec3::zero();
    Quat local_rotation = Quat::identity();
    Vec3 local_scale = Vec3::one();

    Mat4 world_matrix = Mat4::identity();
    bool dirty = true;
};

struct BehaviourSlot {
    InstanceId component_id = kNullInstanceId;
    InstanceId owner_go = kNullInstanceId;
    std::string type_name;
    bool enabled = true;
    bool awake_called = false;
    bool start_called = false;
    bool on_enable_active = false;

    // Opaque VM GC handle (zero engine coupling to any concrete scripting runtime).
    proscenia_vm_gc_handle_t vm_handle = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t awake_method = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t on_enable_method = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t start_method = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t fixed_update_method = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t update_method = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t late_update_method = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t on_disable_method = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t on_destroy_method = PROSCENIA_VM_HANDLE_NULL;
};

struct GameObjectNode {
    InstanceId id = kNullInstanceId;
    InstanceId transform_id = kNullInstanceId;
    std::string name;
    bool active_self = true;
    std::vector<InstanceId> behaviours;
};

// Scene graph & component store independent of concrete rendering, audio, or scripting VMs.
class SceneWorld {
public:
    InstanceId create_game_object(std::string name);
    [[nodiscard]] GameObjectNode* find_game_object(InstanceId go_id) noexcept;
    [[nodiscard]] const GameObjectNode* find_game_object(InstanceId go_id) const noexcept;
    [[nodiscard]] InstanceId find_game_object_by_name(const std::string& name) const noexcept;

    [[nodiscard]] TransformState* find_transform(InstanceId transform_id) noexcept;
    [[nodiscard]] const TransformState* find_transform(InstanceId transform_id) const noexcept;
    [[nodiscard]] TransformState* transform_of(InstanceId go_id) noexcept;

    bool set_parent(InstanceId child_transform, InstanceId new_parent_transform);
    void set_local_position(InstanceId transform_id, const Vec3& pos);
    void set_local_rotation(InstanceId transform_id, const Quat& rot);
    void set_local_scale(InstanceId transform_id, const Vec3& scale);
    [[nodiscard]] Mat4 world_matrix(InstanceId transform_id);
    [[nodiscard]] Vec3 world_position(InstanceId transform_id);

    void set_active(InstanceId go_id, bool active);
    [[nodiscard]] bool active_in_hierarchy(InstanceId go_id) const noexcept;

    InstanceId add_behaviour(InstanceId go_id, std::string type_name);
    [[nodiscard]] BehaviourSlot* find_behaviour(InstanceId component_id) noexcept;
    [[nodiscard]] const BehaviourSlot* find_behaviour(InstanceId component_id) const noexcept;
    [[nodiscard]] std::vector<InstanceId> behaviour_ids() const;

    void destroy_game_object_deferred(InstanceId go_id);
    std::vector<InstanceId> flush_destroys();

    [[nodiscard]] ObjectStore& objects() noexcept { return objects_; }
    [[nodiscard]] const ObjectStore& objects() const noexcept { return objects_; }

private:
    void mark_subtree_dirty(InstanceId transform_id);
    void recompute_world(InstanceId transform_id);
    [[nodiscard]] bool is_descendant_of(InstanceId node, InstanceId possible_ancestor) const noexcept;
    void detach_from_parent(TransformState& tr);
    void collect_subtree_ids(InstanceId go_id, std::vector<InstanceId>& out_gos) const;

    ObjectStore objects_;
    std::unordered_map<InstanceId, GameObjectNode> game_objects_;
    std::unordered_map<InstanceId, TransformState> transforms_;
    std::unordered_map<InstanceId, BehaviourSlot> behaviours_;
    std::vector<InstanceId> behaviour_order_;
};

} // namespace proscenia
