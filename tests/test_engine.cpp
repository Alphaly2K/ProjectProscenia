#include "test_harness.hpp"

#include "mock_script_backend.h"
#include "unitas/assets/asset_database.hpp"
#include "unitas/engine/runtime.hpp"
#include "unitas/engine/scene_loader.hpp"
#include "unitas/engine/ui_layout.hpp"
#include "unitas/engine/unity_object_bridge.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

void e_u8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }
void e_u16_le(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}
void e_u32_le(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void e_u64_le(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void e_u32_be(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 3; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void e_u64_be(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 7; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void e_f32_le(std::vector<uint8_t>& b, float v) {
    uint32_t raw = 0;
    std::memcpy(&raw, &v, sizeof(raw));
    e_u32_le(b, raw);
}
void e_cstr(std::vector<uint8_t>& b, const std::string& s) {
    for (char c : s) b.push_back(static_cast<uint8_t>(c));
    b.push_back(0);
}
void e_astr(std::vector<uint8_t>& b, const std::string& s) {
    e_u32_le(b, static_cast<uint32_t>(s.size()));
    for (char c : s) b.push_back(static_cast<uint8_t>(c));
    while ((b.size() % 4) != 0) b.push_back(0);
}
void e_zeros(std::vector<uint8_t>& b, size_t n) {
    for (size_t i = 0; i < n; ++i) b.push_back(0);
}

struct ObjSpec {
    int64_t path_id;
    int32_t class_id;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_sf_v22(const std::vector<ObjSpec>& objs,
                                  const std::vector<std::string>& externals) {
    std::vector<int32_t> type_cids;
    std::vector<int32_t> obj_tidx;
    for (const auto& o : objs) {
        int32_t found = -1;
        for (size_t i = 0; i < type_cids.size(); ++i) {
            if (type_cids[i] == o.class_id) {
                found = static_cast<int32_t>(i);
                break;
            }
        }
        if (found < 0) {
            found = static_cast<int32_t>(type_cids.size());
            type_cids.push_back(o.class_id);
        }
        obj_tidx.push_back(found);
    }

    std::vector<uint8_t> meta;
    e_cstr(meta, "6000.3.11f1");
    e_u32_le(meta, 19); // StandaloneWindows64
    e_u8(meta, 0);      // no TypeTree
    e_u32_le(meta, static_cast<uint32_t>(type_cids.size()));
    for (int32_t cid : type_cids) {
        e_u32_le(meta, static_cast<uint32_t>(cid));
        e_u8(meta, 0);
        e_u16_le(meta, 0xFFFFu);
        if (cid == 114) e_zeros(meta, 16);
        e_zeros(meta, 16);
    }
    std::vector<uint8_t> data;
    e_u32_le(meta, static_cast<uint32_t>(objs.size()));
    for (size_t i = 0; i < objs.size(); ++i) {
        while ((meta.size() % 4) != 0) e_u8(meta, 0);
        const uint64_t start = data.size();
        data.insert(data.end(), objs[i].payload.begin(), objs[i].payload.end());
        while ((data.size() % 8) != 0) e_u8(data, 0);
        e_u64_le(meta, static_cast<uint64_t>(objs[i].path_id));
        e_u64_le(meta, start);
        e_u32_le(meta, static_cast<uint32_t>(objs[i].payload.size()));
        e_u32_le(meta, static_cast<uint32_t>(obj_tidx[i]));
    }
    e_u32_le(meta, 0); // script types
    e_u32_le(meta, static_cast<uint32_t>(externals.size()));
    for (const auto& ext : externals) {
        e_cstr(meta, "");
        e_zeros(meta, 16);
        e_u32_le(meta, 0);
        e_cstr(meta, ext);
    }

    const uint64_t data_off = 48u + meta.size();
    std::vector<uint8_t> file;
    e_u32_be(file, 0);
    e_u32_be(file, 0);
    e_u32_be(file, 22);
    e_u32_be(file, 0);
    e_u8(file, 0);
    e_zeros(file, 3);
    e_u32_be(file, static_cast<uint32_t>(meta.size()));
    e_u64_be(file, data_off + data.size());
    e_u64_be(file, data_off);
    e_u64_be(file, 0);
    file.insert(file.end(), meta.begin(), meta.end());
    file.insert(file.end(), data.begin(), data.end());
    return file;
}

void write_bin(const fs::path& p, const std::vector<uint8_t>& b) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

} // namespace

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

    unitas::test::register_test("engine.scene_loader_resolves_external_script", [] {
        const fs::path dir = fs::temp_directory_path() / "unitas_scene_loader_test";
        std::error_code ec;
        fs::remove_all(dir, ec);

        // MonoScript inside globalgamemanagers.assets
        std::vector<uint8_t> ms;
        e_astr(ms, "TitleController");
        e_u32_le(ms, 0);
        e_zeros(ms, 16);
        e_astr(ms, "TitleController");
        e_astr(ms, "Game.UI");
        e_astr(ms, "Assembly-CSharp");
        write_bin(dir / "globalgamemanagers.assets", build_sf_v22({{50, 115, ms}}, {}));

        // GameObject (id=1), Transform (id=2), MonoBehaviour (id=3 -> external 1, path 50)
        std::vector<uint8_t> go;
        e_u32_le(go, 2);
        e_u32_le(go, 0); e_u64_le(go, 2);
        e_u32_le(go, 0); e_u64_le(go, 3);
        e_u32_le(go, 0);
        e_astr(go, "TitleRoot");
        e_u16_le(go, 0);
        e_u8(go, 1);

        std::vector<uint8_t> tr;
        e_u32_le(tr, 0); e_u64_le(tr, 1);
        e_f32_le(tr, 0); e_f32_le(tr, 0); e_f32_le(tr, 0); e_f32_le(tr, 1);
        e_f32_le(tr, 1.5f); e_f32_le(tr, 2.5f); e_f32_le(tr, -3.5f);
        e_f32_le(tr, 1); e_f32_le(tr, 1); e_f32_le(tr, 1);
        e_u32_le(tr, 0);
        e_u32_le(tr, 0); e_u64_le(tr, 0);

        std::vector<uint8_t> mb;
        e_u32_le(mb, 0); e_u64_le(mb, 1);
        e_u32_le(mb, 1);
        e_u32_le(mb, 1); e_u64_le(mb, 50);
        e_astr(mb, "");

        write_bin(dir / "level0", build_sf_v22({{1, 1, go}, {2, 4, tr}, {3, 114, mb}},
                                               {"globalgamemanagers.assets"}));

        unitas::AssetDatabase db(dir.string());
        unitas::SceneWorld world;
        auto res = unitas::load_scene_into_world(db, "level0", world);
        UNITAS_EXPECT(res.has_value());
        if (res.has_value()) {
            UNITAS_EXPECT(res.value().game_objects == 1u);
            UNITAS_EXPECT(res.value().transforms == 1u);
            UNITAS_EXPECT(res.value().behaviours == 1u);
            UNITAS_EXPECT(res.value().unresolved_scripts == 0u);
            const auto gid = world.find_game_object_by_name("TitleRoot");
            UNITAS_EXPECT(gid != unitas::kNullInstanceId);
            const auto* wtr = world.transform_of(gid);
            UNITAS_EXPECT(wtr != nullptr);
            if (wtr) {
                const auto wp = world.world_position(wtr->id);
                UNITAS_EXPECT_NEAR(wp.x, 1.5f, 1e-5f);
                UNITAS_EXPECT_NEAR(wp.y, 2.5f, 1e-5f);
                UNITAS_EXPECT_NEAR(wp.z, -3.5f, 1e-5f);
            }
            const auto bids = world.behaviour_ids();
            UNITAS_EXPECT(bids.size() == 1u);
            if (bids.size() == 1u) {
                const auto* slot = world.find_behaviour(bids[0]);
                UNITAS_EXPECT(slot != nullptr &&
                              slot->type_name == "Game.UI.TitleController [Assembly-CSharp]");
            }
        }
        fs::remove_all(dir, ec);
    });

    unitas::test::register_test("engine.ui_layout_and_null_submit", [] {
        const unitas::Rect parent{0.0f, 0.0f, 1280.0f, 720.0f};
        // Full-stretch RectTransform with zero sizeDelta fills the entire parent.
        unitas::UiRectInput stretch{};
        stretch.anchor_min = {0.0f, 0.0f};
        stretch.anchor_max = {1.0f, 1.0f};
        stretch.size_delta = {0.0f, 0.0f};
        stretch.pivot = {0.5f, 0.5f};
        const auto sr = unitas::solve_rect_transform(parent, stretch);
        UNITAS_EXPECT_NEAR(sr.x, 0.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(sr.y, 0.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(sr.width, 1280.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(sr.height, 720.0f, 1e-4f);

        // Centered 200x100 box shifted (+40, +20) in Unity Y-up space -> screen Y moves up (-20).
        unitas::UiRectInput centered{};
        centered.anchor_min = {0.5f, 0.5f};
        centered.anchor_max = {0.5f, 0.5f};
        centered.anchored_position = {40.0f, 20.0f};
        centered.size_delta = {200.0f, 100.0f};
        centered.pivot = {0.5f, 0.5f};
        const auto cr = unitas::solve_rect_transform(parent, centered);
        UNITAS_EXPECT_NEAR(cr.x, 580.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(cr.y, 290.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(cr.width, 200.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(cr.height, 100.0f, 1e-4f);

        UNITAS_EXPECT_NEAR(unitas::combine_canvas_group_alpha(0.5f, 0.8f, false), 0.4f, 1e-5f);
        UNITAS_EXPECT_NEAR(unitas::combine_canvas_group_alpha(0.5f, 0.8f, true), 0.8f, 1e-5f);

        // Unity Sprite.rect is bottom-left pixel coordinates; top-down UV must invert Y.
        const auto uv_top = unitas::sprite_rect_to_top_down_uv(
            unitas::Rect{10.0f, 50.0f, 40.0f, 50.0f}, 100u, 100u);
        UNITAS_EXPECT_NEAR(uv_top.x, 0.10f, 1e-5f);
        UNITAS_EXPECT_NEAR(uv_top.y, 0.00f, 1e-5f);
        UNITAS_EXPECT_NEAR(uv_top.width, 0.40f, 1e-5f);
        UNITAS_EXPECT_NEAR(uv_top.height, 0.50f, 1e-5f);
        const auto uv_bot = unitas::sprite_rect_to_top_down_uv(
            unitas::Rect{0.0f, 0.0f, 50.0f, 25.0f}, 100u, 100u);
        UNITAS_EXPECT_NEAR(uv_bot.y, 0.75f, 1e-5f);
        UNITAS_EXPECT_NEAR(uv_bot.height, 0.25f, 1e-5f);
        const auto uv_zero = unitas::sprite_rect_to_top_down_uv(
            unitas::Rect{0.0f, 0.0f, 10.0f, 10.0f}, 0u, 0u);
        UNITAS_EXPECT_NEAR(uv_zero.width, 1.0f, 1e-5f);

        // VerticalLayoutGroup stacking with padding and spacing.
        unitas::LayoutGroupSpec vlg{};
        vlg.kind = unitas::LayoutGroupKind::Vertical;
        vlg.padding_left = 10.0f;
        vlg.padding_top = 20.0f;
        vlg.spacing = 8.0f;
        vlg.child_alignment = 1; // UpperCenter
        vlg.force_expand_width = false;
        vlg.force_expand_height = false;
        const auto vrects = unitas::solve_layout_group_children(
            unitas::Rect{100.0f, 50.0f, 220.0f, 300.0f}, vlg,
            {{100.0f, 40.0f}, {100.0f, 40.0f}});
        UNITAS_EXPECT(vrects.size() == 2u);
        UNITAS_EXPECT_NEAR(vrects[0].x, 165.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(vrects[0].y, 70.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(vrects[1].y, 118.0f, 1e-4f);

        // GridLayoutGroup 2 fixed columns.
        unitas::LayoutGroupSpec glg{};
        glg.kind = unitas::LayoutGroupKind::Grid;
        glg.cell_size = {50.0f, 30.0f};
        glg.grid_spacing = {10.0f, 5.0f};
        glg.constraint = 1;
        glg.constraint_count = 2;
        const auto grects = unitas::solve_layout_group_children(
            unitas::Rect{0.0f, 0.0f, 200.0f, 200.0f}, glg,
            {{0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}});
        UNITAS_EXPECT(grects.size() == 3u);
        UNITAS_EXPECT_NEAR(grects[0].x, 0.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(grects[1].x, 60.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(grects[2].x, 0.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(grects[2].y, 35.0f, 1e-4f);

        // HorizontalLayoutGroup with flexible weights distributes extra space proportionally.
        unitas::LayoutGroupSpec hlg{};
        hlg.kind = unitas::LayoutGroupKind::Horizontal;
        hlg.spacing = 10.0f;
        hlg.control_width = true;
        hlg.control_height = true;
        hlg.force_expand_width = false;
        hlg.force_expand_height = true;
        const auto hflex = unitas::solve_layout_group_children(
            unitas::Rect{0.0f, 0.0f, 410.0f, 50.0f}, hlg,
            {{100.0f, 20.0f}, {100.0f, 20.0f}}, {{1.0f, 0.0f}, {3.0f, 0.0f}});
        UNITAS_EXPECT(hflex.size() == 2u);
        UNITAS_EXPECT_NEAR(hflex[0].width, 150.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(hflex[1].x, 160.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(hflex[1].width, 250.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(hflex[0].height, 50.0f, 1e-4f);

        // HorizontalLayoutGroup shrinks children proportionally on overflow.
        const auto hshrink = unitas::solve_layout_group_children(
            unitas::Rect{0.0f, 0.0f, 210.0f, 40.0f}, hlg,
            {{100.0f, 20.0f}, {300.0f, 20.0f}});
        UNITAS_EXPECT(hshrink.size() == 2u);
        UNITAS_EXPECT_NEAR(hshrink[0].width, 50.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(hshrink[1].width, 150.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(hshrink[1].x, 60.0f, 1e-4f);

        // 9-slice produces 9 sub-quads with exact corner sizing and top-down UVs.
        std::vector<unitas::UiQuadItem> slice_quads;
        unitas::append_nine_slice_quads(
            slice_quads, 7u, unitas::Rect{10.0f, 20.0f, 100.0f, 60.0f},
            unitas::Rect{0.0f, 0.0f, 16.0f, 16.0f}, unitas::Vec4{4.0f, 3.0f, 5.0f, 2.0f},
            16u, 16u, 2.0f, unitas::Color{1.0f, 1.0f, 1.0f, 1.0f}, 1.0f, 0.0f);
        UNITAS_EXPECT(slice_quads.size() == 9u);
        // Top-left corner: w = 4*2 = 8, h = 2*2 = 4.
        UNITAS_EXPECT_NEAR(slice_quads[0].screen_rect.x, 10.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(slice_quads[0].screen_rect.y, 20.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(slice_quads[0].screen_rect.width, 8.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(slice_quads[0].screen_rect.height, 4.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(slice_quads[0].uv.width, 0.25f, 1e-4f);
        UNITAS_EXPECT_NEAR(slice_quads[0].uv.height, 0.125f, 1e-4f);
        // Bottom-right corner: w = 5*2 = 10, h = 3*2 = 6.
        UNITAS_EXPECT_NEAR(slice_quads[8].screen_rect.x, 100.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(slice_quads[8].screen_rect.y, 74.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(slice_quads[8].screen_rect.width, 10.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(slice_quads[8].screen_rect.height, 6.0f, 1e-4f);

        // Undersized dest rect clamps borders proportionally and collapses center slices.
        std::vector<unitas::UiQuadItem> clamped_quads;
        unitas::append_nine_slice_quads(
            clamped_quads, 7u, unitas::Rect{0.0f, 0.0f, 9.0f, 5.0f},
            unitas::Rect{0.0f, 0.0f, 16.0f, 16.0f}, unitas::Vec4{4.0f, 3.0f, 5.0f, 2.0f},
            16u, 16u, 2.0f, unitas::Color{1.0f, 1.0f, 1.0f, 1.0f}, 1.0f, 0.0f);
        UNITAS_EXPECT(clamped_quads.size() == 4u);
        UNITAS_EXPECT_NEAR(clamped_quads[0].screen_rect.width, 4.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(clamped_quads[0].screen_rect.height, 2.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(clamped_quads[3].screen_rect.width, 5.0f, 1e-4f);
        UNITAS_EXPECT_NEAR(clamped_quads[3].screen_rect.height, 3.0f, 1e-4f);

        unitas::NullRenderBackend null_rb;
        UNITAS_EXPECT(null_rb.initialize(1280u, 720u).has_value());
        std::vector<unitas::UiQuadItem> items{
            {1u, cr, {0, 0, 1, 1}, {1, 1, 1, 1}, 0.5f},
            {2u, sr, {0, 0, 1, 1}, {1, 1, 1, 0.0f}, 1.0f}, // skipped (zero alpha)
        };
        unitas::submit_ui_quads(null_rb, items);
        UNITAS_EXPECT(null_rb.quads_drawn() == 1u);
    });

    unitas::test::register_test("engine.transform_find_relative_paths", [] {
        auto make_node = [](const char16_t* name, bool active) {
            unitas::NativeAssetObject go{};
            unitas::NativeAssetObject tr{};
            go.class_id = 1;
            go.name_utf16 = name;
            go.active_self = active;
            tr.class_id = 4;
            tr.name_utf16 = name;
            return std::pair<unitas::NativeAssetObject, unitas::NativeAssetObject>{
                std::move(go), std::move(tr)};
        };
        auto [root_go, root_tr] = make_node(u"Root", true);
        auto [ui_go, ui_tr] = make_node(u"UI", true);
        auto [modal_go, modal_tr] = make_node(u"Modal", true);
        auto [hidden_go, hidden_tr] = make_node(u"Hidden", false);

        root_go.transform = &root_tr; root_tr.owner_go = &root_go;
        ui_go.transform = &ui_tr; ui_tr.owner_go = &ui_go;
        modal_go.transform = &modal_tr; modal_tr.owner_go = &modal_go;
        hidden_go.transform = &hidden_tr; hidden_tr.owner_go = &hidden_go;

        ui_tr.parent = &root_tr; root_tr.children.push_back(&ui_tr);
        hidden_tr.parent = &root_tr; root_tr.children.push_back(&hidden_tr);
        modal_tr.parent = &ui_tr; ui_tr.children.push_back(&modal_tr);

        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&root_go, u"", false) == &root_tr);
        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&root_tr, u"UI/Modal", false) == &modal_tr);
        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&modal_tr, u"/UI/Modal", false) == nullptr);
        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&modal_tr, u"..", false) == &ui_tr);
        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&root_tr, u"UI/./Modal/../Modal", false) == &modal_tr);
        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&root_tr, u"Hidden", false) == &hidden_tr);
        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&root_tr, u"Hidden", true) == nullptr);
        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&root_tr, u"UI/Missing", false) == nullptr);
        UNITAS_EXPECT(unitas::UnityObjectBridge::find_relative_transform(&root_tr, u"../../Escape", false) == nullptr);
    });
}
