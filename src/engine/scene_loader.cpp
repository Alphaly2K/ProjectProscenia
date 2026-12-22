#include "proscenia/engine/scene_loader.hpp"

#include "proscenia/assets/object_decoders.hpp"

#include <unordered_map>
#include <vector>

namespace proscenia {

namespace {

struct PendingTransformLink {
    InstanceId child_tr_id = kNullInstanceId;
    int64_t father_path_id = 0;
};

} // namespace

Result<SceneLoadStats> load_scene_into_world(AssetDatabase& db, const std::string& scene_file_name,
                                             SceneWorld& world) {
    auto scene_r = db.load_file(scene_file_name);
    if (!scene_r) {
        return Result<SceneLoadStats>::fail(scene_r.error().code, scene_r.error().message);
    }
    const auto& sf = *scene_r.value();
    const bool be = sf.file.header.big_endian;

    SceneLoadStats stats{};
    std::unordered_map<int64_t, InstanceId> tr_map;
    std::vector<PendingTransformLink> links;

    // Pass 1: GameObjects.
    for (const auto& obj : sf.file.objects) {
        if (obj.class_id != 1) continue;
        auto payload_r = sf.file.object_payload(sf.raw_bytes, obj);
        auto go_r = payload_r ? decode_game_object(payload_r.value(), be)
                              : Result<GameObjectAsset>::fail(payload_r.error().code,
                                                              payload_r.error().message);
        if (!go_r) {
            ++stats.decode_errors;
            continue;
        }
        const InstanceId go_id = world.create_game_object(go_r.value().name);
        world.set_active(go_id, go_r.value().is_active);
        stats.go_map.emplace(obj.path_id, go_id);
        ++stats.game_objects;
    }

    // Pass 2: Transform / RectTransform state and deferred parent links.
    for (const auto& obj : sf.file.objects) {
        if (obj.class_id != 4 && obj.class_id != 224) continue;
        auto payload_r = sf.file.object_payload(sf.raw_bytes, obj);
        if (!payload_r) {
            ++stats.decode_errors;
            continue;
        }
        TransformAsset tr{};
        if (obj.class_id == 4) {
            auto r = decode_transform(payload_r.value(), be);
            if (!r) {
                ++stats.decode_errors;
                continue;
            }
            tr = std::move(r.value());
            ++stats.transforms;
        } else {
            auto r = decode_rect_transform(payload_r.value(), be);
            if (!r) {
                ++stats.decode_errors;
                continue;
            }
            tr = std::move(r.value().transform);
            ++stats.rect_transforms;
        }

        auto go_it = stats.go_map.find(tr.game_object.path_id);
        if (go_it == stats.go_map.end()) continue;
        auto* world_tr = world.transform_of(go_it->second);
        if (!world_tr) continue;
        world.set_local_position(world_tr->id, tr.local_position);
        world.set_local_rotation(world_tr->id, tr.local_rotation);
        world.set_local_scale(world_tr->id, tr.local_scale);
        tr_map.emplace(obj.path_id, world_tr->id);
        if (tr.father.file_id == 0 && tr.father.path_id != 0) {
            links.push_back(PendingTransformLink{world_tr->id, tr.father.path_id});
        }
    }

    for (const auto& link : links) {
        auto pit = tr_map.find(link.father_path_id);
        if (pit != tr_map.end()) {
            (void)world.set_parent(link.child_tr_id, pit->second);
        }
    }

    // Pass 3: Cameras (count/validation) and MonoBehaviour script bindings.
    for (const auto& obj : sf.file.objects) {
        auto payload_r = sf.file.object_payload(sf.raw_bytes, obj);
        if (!payload_r) continue;
        if (obj.class_id == 20) {
            if (decode_camera(payload_r.value(), sf.file.unity_version, be)) {
                ++stats.cameras;
            } else {
                ++stats.decode_errors;
            }
        } else if (obj.class_id == 114) {
            auto mb_r = decode_mono_behaviour_header(payload_r.value(), be);
            if (!mb_r) {
                ++stats.decode_errors;
                continue;
            }
            auto go_it = stats.go_map.find(mb_r.value().game_object.path_id);
            if (go_it == stats.go_map.end()) continue;

            std::string full_type = "UnresolvedScript";
            auto ms_r = db.resolve_mono_script(sf, mb_r.value().script);
            if (ms_r) {
                const auto& ms = ms_r.value();
                full_type = ms.namespace_name.empty()
                                ? ms.class_name
                                : (ms.namespace_name + "." + ms.class_name);
                full_type += " [" + ms.assembly_name + "]";
            } else {
                ++stats.unresolved_scripts;
            }

            const InstanceId comp_id = world.add_behaviour(go_it->second, std::move(full_type));
            if (auto* slot = world.find_behaviour(comp_id)) {
                slot->enabled = mb_r.value().enabled;
            }
            ++stats.behaviours;
        }
    }

    return Result<SceneLoadStats>::ok(std::move(stats));
}

} // namespace proscenia
