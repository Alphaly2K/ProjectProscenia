#include "proscenia/engine/scene_world.hpp"

#include <algorithm>

namespace proscenia {

InstanceId SceneWorld::create_game_object(std::string name) {
    const InstanceId go_id = objects_.allocate(EngineObjectKind::GameObject, name);
    const InstanceId tr_id = objects_.allocate(EngineObjectKind::Transform, name);

    GameObjectNode node{};
    node.id = go_id;
    node.transform_id = tr_id;
    node.name = std::move(name);
    node.active_self = true;
    game_objects_.emplace(go_id, std::move(node));

    TransformState tr{};
    tr.id = tr_id;
    tr.owner_go = go_id;
    transforms_.emplace(tr_id, std::move(tr));

    return go_id;
}

GameObjectNode* SceneWorld::find_game_object(InstanceId go_id) noexcept {
    if (!objects_.is_alive(go_id)) {
        return nullptr;
    }
    auto it = game_objects_.find(go_id);
    return it == game_objects_.end() ? nullptr : &it->second;
}

const GameObjectNode* SceneWorld::find_game_object(InstanceId go_id) const noexcept {
    if (!objects_.is_alive(go_id)) {
        return nullptr;
    }
    auto it = game_objects_.find(go_id);
    return it == game_objects_.end() ? nullptr : &it->second;
}

InstanceId SceneWorld::find_game_object_by_name(const std::string& name) const noexcept {
    for (const auto& [id, node] : game_objects_) {
        if (objects_.is_alive(id) && node.name == name) {
            return id;
        }
    }
    return kNullInstanceId;
}

TransformState* SceneWorld::find_transform(InstanceId transform_id) noexcept {
    if (!objects_.is_alive(transform_id)) {
        return nullptr;
    }
    auto it = transforms_.find(transform_id);
    return it == transforms_.end() ? nullptr : &it->second;
}

const TransformState* SceneWorld::find_transform(InstanceId transform_id) const noexcept {
    if (!objects_.is_alive(transform_id)) {
        return nullptr;
    }
    auto it = transforms_.find(transform_id);
    return it == transforms_.end() ? nullptr : &it->second;
}

TransformState* SceneWorld::transform_of(InstanceId go_id) noexcept {
    auto* go = find_game_object(go_id);
    if (!go) {
        return nullptr;
    }
    return find_transform(go->transform_id);
}

bool SceneWorld::is_descendant_of(InstanceId node, InstanceId possible_ancestor) const noexcept {
    InstanceId cur = node;
    while (cur != kNullInstanceId) {
        if (cur == possible_ancestor) {
            return true;
        }
        const auto* tr = find_transform(cur);
        if (!tr) {
            break;
        }
        cur = tr->parent;
    }
    return false;
}

void SceneWorld::detach_from_parent(TransformState& tr) {
    if (tr.parent == kNullInstanceId) {
        return;
    }
    if (auto* old_parent = find_transform(tr.parent)) {
        auto& ch = old_parent->children;
        ch.erase(std::remove(ch.begin(), ch.end(), tr.id), ch.end());
    }
    tr.parent = kNullInstanceId;
}

bool SceneWorld::set_parent(InstanceId child_transform, InstanceId new_parent_transform) {
    auto* child = find_transform(child_transform);
    if (!child) {
        return false;
    }
    if (new_parent_transform != kNullInstanceId) {
        if (!find_transform(new_parent_transform)) {
            return false;
        }
        if (is_descendant_of(new_parent_transform, child_transform)) {
            return false; // Prevent cycles.
        }
    }
    if (child->parent == new_parent_transform) {
        return true;
    }
    detach_from_parent(*child);
    child->parent = new_parent_transform;
    if (new_parent_transform != kNullInstanceId) {
        if (auto* parent = find_transform(new_parent_transform)) {
            parent->children.push_back(child_transform);
        }
    }
    mark_subtree_dirty(child_transform);
    return true;
}

void SceneWorld::mark_subtree_dirty(InstanceId transform_id) {
    auto* tr = find_transform(transform_id);
    if (!tr || tr->dirty) {
        return;
    }
    tr->dirty = true;
    for (InstanceId child_id : tr->children) {
        mark_subtree_dirty(child_id);
    }
}

void SceneWorld::recompute_world(InstanceId transform_id) {
    auto* tr = find_transform(transform_id);
    if (!tr || !tr->dirty) {
        return;
    }
    const Mat4 local = Mat4::trs(tr->local_position, tr->local_rotation, tr->local_scale);
    if (tr->parent != kNullInstanceId) {
        recompute_world(tr->parent);
        if (const auto* p = find_transform(tr->parent)) {
            tr->world_matrix = p->world_matrix * local;
        } else {
            tr->world_matrix = local;
        }
    } else {
        tr->world_matrix = local;
    }
    tr->dirty = false;
}

void SceneWorld::set_local_position(InstanceId transform_id, const Vec3& pos) {
    auto* tr = find_transform(transform_id);
    if (!tr) {
        return;
    }
    tr->local_position = pos;
    mark_subtree_dirty(transform_id);
}

void SceneWorld::set_local_rotation(InstanceId transform_id, const Quat& rot) {
    auto* tr = find_transform(transform_id);
    if (!tr) {
        return;
    }
    tr->local_rotation = rot;
    mark_subtree_dirty(transform_id);
}

void SceneWorld::set_local_scale(InstanceId transform_id, const Vec3& scale) {
    auto* tr = find_transform(transform_id);
    if (!tr) {
        return;
    }
    tr->local_scale = scale;
    mark_subtree_dirty(transform_id);
}

Mat4 SceneWorld::world_matrix(InstanceId transform_id) {
    recompute_world(transform_id);
    const auto* tr = find_transform(transform_id);
    return tr ? tr->world_matrix : Mat4::identity();
}

Vec3 SceneWorld::world_position(InstanceId transform_id) {
    const Mat4 m = world_matrix(transform_id);
    return {m.m[12], m.m[13], m.m[14]};
}

void SceneWorld::set_active(InstanceId go_id, bool active) {
    if (auto* go = find_game_object(go_id)) {
        go->active_self = active;
    }
}

bool SceneWorld::active_in_hierarchy(InstanceId go_id) const noexcept {
    const auto* go = find_game_object(go_id);
    if (!go || !go->active_self) {
        return false;
    }
    const auto* tr = find_transform(go->transform_id);
    while (tr && tr->parent != kNullInstanceId) {
        const auto* parent_tr = find_transform(tr->parent);
        if (!parent_tr) {
            break;
        }
        const auto* parent_go = find_game_object(parent_tr->owner_go);
        if (!parent_go || !parent_go->active_self) {
            return false;
        }
        tr = parent_tr;
    }
    return true;
}

InstanceId SceneWorld::add_behaviour(InstanceId go_id, std::string type_name) {
    auto* go = find_game_object(go_id);
    if (!go) {
        return kNullInstanceId;
    }
    const InstanceId comp_id = objects_.allocate(EngineObjectKind::MonoBehaviour, type_name);
    BehaviourSlot slot{};
    slot.component_id = comp_id;
    slot.owner_go = go_id;
    slot.type_name = std::move(type_name);
    behaviours_.emplace(comp_id, std::move(slot));
    behaviour_order_.push_back(comp_id);
    go->behaviours.push_back(comp_id);
    return comp_id;
}

BehaviourSlot* SceneWorld::find_behaviour(InstanceId component_id) noexcept {
    if (!objects_.is_alive(component_id)) {
        return nullptr;
    }
    auto it = behaviours_.find(component_id);
    return it == behaviours_.end() ? nullptr : &it->second;
}

const BehaviourSlot* SceneWorld::find_behaviour(InstanceId component_id) const noexcept {
    if (!objects_.is_alive(component_id)) {
        return nullptr;
    }
    auto it = behaviours_.find(component_id);
    return it == behaviours_.end() ? nullptr : &it->second;
}

std::vector<InstanceId> SceneWorld::behaviour_ids() const {
    return behaviour_order_;
}

void SceneWorld::collect_subtree_ids(InstanceId go_id, std::vector<InstanceId>& out_gos) const {
    const auto* go = find_game_object(go_id);
    if (!go) {
        return;
    }
    out_gos.push_back(go_id);
    if (const auto* tr = find_transform(go->transform_id)) {
        for (InstanceId child_tr : tr->children) {
            if (const auto* c = find_transform(child_tr)) {
                collect_subtree_ids(c->owner_go, out_gos);
            }
        }
    }
}

void SceneWorld::destroy_game_object_deferred(InstanceId go_id) {
    std::vector<InstanceId> subtree;
    collect_subtree_ids(go_id, subtree);
    for (InstanceId id : subtree) {
        if (const auto* go = find_game_object(id)) {
            for (InstanceId comp_id : go->behaviours) {
                objects_.mark_destroy_deferred(comp_id);
            }
            objects_.mark_destroy_deferred(go->transform_id);
            objects_.mark_destroy_deferred(id);
        }
    }
}

std::vector<InstanceId> SceneWorld::flush_destroys() {
    auto destroyed = objects_.flush_deferred_destroys();
    for (InstanceId id : destroyed) {
        if (auto tr_it = transforms_.find(id); tr_it != transforms_.end()) {
            detach_from_parent(tr_it->second);
            transforms_.erase(tr_it);
        }
        game_objects_.erase(id);
        behaviours_.erase(id);
        behaviour_order_.erase(
            std::remove(behaviour_order_.begin(), behaviour_order_.end(), id),
            behaviour_order_.end());
    }
    return destroyed;
}

} // namespace proscenia
