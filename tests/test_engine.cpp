#include "test_harness.hpp"

#include "mock_script_backend.h"
#include "unitas/engine/runtime.hpp"

#include <string>
#include <utility>
#include <vector>

void register_engine_tests() {
    unitas::test::register_test("engine.object_store_deferred_destroy", [] {
        unitas::ObjectStore store;
        const auto id = store.allocate(unitas::EngineObjectKind::GameObject, "Hero");
        UNITAS_EXPECT(store.is_alive(id));
        UNITAS_EXPECT(store.alive_count() == 1u);

        store.mark_destroy_deferred(id);
        // Remains alive until end-of-frame flush (Unity deferred Destroy semantics).
        UNITAS_EXPECT(store.is_alive(id));

        const auto flushed = store.flush_deferred_destroys();
        UNITAS_EXPECT(flushed.size() == 1u && flushed[0] == id);
        UNITAS_EXPECT(!store.is_alive(id));
        UNITAS_EXPECT(store.find(id) == nullptr);
        UNITAS_EXPECT(store.alive_count() == 0u);
    });

    unitas::test::register_test("engine.transform_hierarchy_and_cycles", [] {
        unitas::SceneWorld world;
        const auto root = world.create_game_object("Root");
        const auto child = world.create_game_object("Child");
        auto* root_tr = world.transform_of(root);
        auto* child_tr = world.transform_of(child);
        UNITAS_EXPECT(root_tr && child_tr);

        UNITAS_EXPECT(world.set_parent(child_tr->id, root_tr->id));
        // Cycle must be rejected.
        UNITAS_EXPECT(!world.set_parent(root_tr->id, child_tr->id));

        world.set_local_position(root_tr->id, {10.0f, 2.0f, 0.0f});
        world.set_local_scale(root_tr->id, {2.0f, 2.0f, 2.0f});
        world.set_local_position(child_tr->id, {3.0f, 4.0f, 5.0f});

        const auto wp = world.world_position(child_tr->id);
        UNITAS_EXPECT_NEAR(wp.x, 16.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(wp.y, 10.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(wp.z, 10.0f, 1e-4f);

        world.set_active(root, false);
        UNITAS_EXPECT(!world.active_in_hierarchy(child));
        world.set_active(root, true);
        UNITAS_EXPECT(world.active_in_hierarchy(child));
    });

    unitas::test::register_test("engine.player_loop_lifecycle_order", [] {
        unitas_script_host_t* host = nullptr;
        UNITAS_EXPECT(unitas_mock_backend_descriptor()->create_host(&host, nullptr) ==
                      UNITAS_SCRIPT_OK);

        unitas::Runtime runtime(host);
        unitas::RuntimeConfig cfg;
        cfg.forbid_jit = true;
        UNITAS_EXPECT(runtime.initialize(cfg).has_value());

        unitas_vm_assembly_t asm_h = 0;
        UNITAS_EXPECT(host->vtable->load_assembly_bytes(host, "Game", nullptr, 0, &asm_h,
                                                        nullptr) == UNITAS_SCRIPT_OK);
        unitas_vm_class_t cls = 0;
        UNITAS_EXPECT(unitas_mock_register_class(host, asm_h, "Game", "Actor", &cls) ==
                      UNITAS_SCRIPT_OK);

        std::vector<std::string> events;
        std::pair<std::vector<std::string>*, const char*> p_awake{&events, "Awake"};
        std::pair<std::vector<std::string>*, const char*> p_en{&events, "OnEnable"};
        std::pair<std::vector<std::string>*, const char*> p_start{&events, "Start"};
        std::pair<std::vector<std::string>*, const char*> p_fix{&events, "FixedUpdate"};
        std::pair<std::vector<std::string>*, const char*> p_upd{&events, "Update"};
        std::pair<std::vector<std::string>*, const char*> p_late{&events, "LateUpdate"};
        std::pair<std::vector<std::string>*, const char*> p_dis{&events, "OnDisable"};
        std::pair<std::vector<std::string>*, const char*> p_des{&events, "OnDestroy"};

        auto reg = [&](const char* name,
                       std::pair<std::vector<std::string>*, const char*>* p,
                       unitas_vm_method_t& out_m) {
            return unitas_mock_register_method(
                host, cls, name, 0,
                +[](unitas_script_host_t*, unitas_vm_object_t, uint32_t, const unitas_value_t*,
                    unitas_value_t* out_res, void* ud) -> unitas_script_status_t {
                    auto* pair =
                        static_cast<std::pair<std::vector<std::string>*, const char*>*>(ud);
                    pair->first->push_back(pair->second);
                    if (out_res) out_res->kind = UNITAS_VAL_VOID;
                    return UNITAS_SCRIPT_OK;
                },
                p, &out_m);
        };

        const auto go = runtime.world().create_game_object("ActorGO");
        const auto comp = runtime.world().add_behaviour(go, "Game.Actor");
        auto* slot = runtime.world().find_behaviour(comp);
        UNITAS_EXPECT(slot != nullptr);

        UNITAS_EXPECT(reg("Awake", &p_awake, slot->awake_method) == UNITAS_SCRIPT_OK);
        UNITAS_EXPECT(reg("OnEnable", &p_en, slot->on_enable_method) == UNITAS_SCRIPT_OK);
        UNITAS_EXPECT(reg("Start", &p_start, slot->start_method) == UNITAS_SCRIPT_OK);
        UNITAS_EXPECT(reg("FixedUpdate", &p_fix, slot->fixed_update_method) == UNITAS_SCRIPT_OK);
        UNITAS_EXPECT(reg("Update", &p_upd, slot->update_method) == UNITAS_SCRIPT_OK);
        UNITAS_EXPECT(reg("LateUpdate", &p_late, slot->late_update_method) == UNITAS_SCRIPT_OK);
        UNITAS_EXPECT(reg("OnDisable", &p_dis, slot->on_disable_method) == UNITAS_SCRIPT_OK);
        UNITAS_EXPECT(reg("OnDestroy", &p_des, slot->on_destroy_method) == UNITAS_SCRIPT_OK);

        UNITAS_EXPECT(runtime.step_frame(0.02f).has_value());
        UNITAS_EXPECT(events.size() == 6u);
        if (events.size() == 6u) {
            UNITAS_EXPECT(events[0] == "Awake");
            UNITAS_EXPECT(events[1] == "OnEnable");
            UNITAS_EXPECT(events[2] == "Start");
            UNITAS_EXPECT(events[3] == "FixedUpdate");
            UNITAS_EXPECT(events[4] == "Update");
            UNITAS_EXPECT(events[5] == "LateUpdate");
        }

        runtime.world().destroy_game_object_deferred(go);
        UNITAS_EXPECT(runtime.step_frame(0.01f).has_value());
        UNITAS_EXPECT(events.size() == 10u);
        if (events.size() == 10u) {
            UNITAS_EXPECT(events[6] == "Update");
            UNITAS_EXPECT(events[7] == "LateUpdate");
            UNITAS_EXPECT(events[8] == "OnDisable");
            UNITAS_EXPECT(events[9] == "OnDestroy");
        }
        UNITAS_EXPECT(!runtime.world().objects().is_alive(go));

        runtime.shutdown();
        host->vtable->destroy(host);
    });
}
