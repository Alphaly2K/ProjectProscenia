#include "test_harness.hpp"

#include "mock_script_backend.h"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/engine/player_frame_renderer.hpp"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/scene_loader.hpp"
#include "proscenia/engine/tmp_sdf_font.hpp"
#include "proscenia/engine/ui_layout.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"
#include "proscenia/render/render_backend.hpp"

#include <cmath>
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
    proscenia::test::register_test("engine.object_store_deferred_destroy", [] {
        proscenia::ObjectStore store;
        const auto id = store.allocate(proscenia::EngineObjectKind::GameObject, "Hero");
        PROSCENIA_EXPECT(store.is_alive(id));
        PROSCENIA_EXPECT(store.alive_count() == 1u);

        store.mark_destroy_deferred(id);
        // Remains alive until end-of-frame flush (Unity deferred Destroy semantics).
        PROSCENIA_EXPECT(store.is_alive(id));

        const auto flushed = store.flush_deferred_destroys();
        PROSCENIA_EXPECT(flushed.size() == 1u && flushed[0] == id);
        PROSCENIA_EXPECT(!store.is_alive(id));
        PROSCENIA_EXPECT(store.find(id) == nullptr);
        PROSCENIA_EXPECT(store.alive_count() == 0u);
    });

    proscenia::test::register_test("engine.transform_hierarchy_and_cycles", [] {
        proscenia::SceneWorld world;
        const auto root = world.create_game_object("Root");
        const auto child = world.create_game_object("Child");
        auto* root_tr = world.transform_of(root);
        auto* child_tr = world.transform_of(child);
        PROSCENIA_EXPECT(root_tr && child_tr);

        PROSCENIA_EXPECT(world.set_parent(child_tr->id, root_tr->id));
        // Cycle must be rejected.
        PROSCENIA_EXPECT(!world.set_parent(root_tr->id, child_tr->id));

        world.set_local_position(root_tr->id, {10.0f, 2.0f, 0.0f});
        world.set_local_scale(root_tr->id, {2.0f, 2.0f, 2.0f});
        world.set_local_position(child_tr->id, {3.0f, 4.0f, 5.0f});

        const auto wp = world.world_position(child_tr->id);
        PROSCENIA_EXPECT_NEAR(wp.x, 16.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(wp.y, 10.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(wp.z, 10.0f, 1e-4f);

        world.set_active(root, false);
        PROSCENIA_EXPECT(!world.active_in_hierarchy(child));
        world.set_active(root, true);
        PROSCENIA_EXPECT(world.active_in_hierarchy(child));
    });

    proscenia::test::register_test("engine.player_loop_lifecycle_order", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                      PROSCENIA_SCRIPT_OK);

        proscenia::Runtime runtime(host);
        proscenia::RuntimeConfig cfg;
        cfg.forbid_jit = true;
        PROSCENIA_EXPECT(runtime.initialize(cfg).has_value());

        proscenia_vm_assembly_t asm_h = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "Game", nullptr, 0, &asm_h,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_h, "Game", "Actor", &cls) ==
                      PROSCENIA_SCRIPT_OK);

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
                       proscenia_vm_method_t& out_m) {
            return proscenia_mock_register_method(
                host, cls, name, 0,
                +[](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t, const proscenia_value_t*,
                    proscenia_value_t* out_res, void* ud) -> proscenia_script_status_t {
                    auto* pair =
                        static_cast<std::pair<std::vector<std::string>*, const char*>*>(ud);
                    pair->first->push_back(pair->second);
                    if (out_res) out_res->kind = PROSCENIA_VAL_VOID;
                    return PROSCENIA_SCRIPT_OK;
                },
                p, &out_m);
        };

        const auto go = runtime.world().create_game_object("ActorGO");
        const auto comp = runtime.world().add_behaviour(go, "Game.Actor");
        auto* slot = runtime.world().find_behaviour(comp);
        PROSCENIA_EXPECT(slot != nullptr);

        PROSCENIA_EXPECT(reg("Awake", &p_awake, slot->awake_method) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(reg("OnEnable", &p_en, slot->on_enable_method) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(reg("Start", &p_start, slot->start_method) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(reg("FixedUpdate", &p_fix, slot->fixed_update_method) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(reg("Update", &p_upd, slot->update_method) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(reg("LateUpdate", &p_late, slot->late_update_method) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(reg("OnDisable", &p_dis, slot->on_disable_method) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(reg("OnDestroy", &p_des, slot->on_destroy_method) == PROSCENIA_SCRIPT_OK);

        PROSCENIA_EXPECT(runtime.step_frame(0.02f).has_value());
        PROSCENIA_EXPECT(events.size() == 6u);
        if (events.size() == 6u) {
            PROSCENIA_EXPECT(events[0] == "Awake");
            PROSCENIA_EXPECT(events[1] == "OnEnable");
            PROSCENIA_EXPECT(events[2] == "Start");
            PROSCENIA_EXPECT(events[3] == "FixedUpdate");
            PROSCENIA_EXPECT(events[4] == "Update");
            PROSCENIA_EXPECT(events[5] == "LateUpdate");
        }

        runtime.world().destroy_game_object_deferred(go);
        PROSCENIA_EXPECT(runtime.step_frame(0.01f).has_value());
        PROSCENIA_EXPECT(events.size() == 10u);
        if (events.size() == 10u) {
            PROSCENIA_EXPECT(events[6] == "Update");
            PROSCENIA_EXPECT(events[7] == "LateUpdate");
            PROSCENIA_EXPECT(events[8] == "OnDisable");
            PROSCENIA_EXPECT(events[9] == "OnDestroy");
        }
        PROSCENIA_EXPECT(!runtime.world().objects().is_alive(go));

        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.scene_loader_resolves_external_script", [] {
        const fs::path dir = fs::temp_directory_path() / "proscenia_scene_loader_test";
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

        proscenia::AssetDatabase db(dir.string());
        proscenia::SceneWorld world;
        auto res = proscenia::load_scene_into_world(db, "level0", world);
        PROSCENIA_EXPECT(res.has_value());
        if (res.has_value()) {
            PROSCENIA_EXPECT(res.value().game_objects == 1u);
            PROSCENIA_EXPECT(res.value().transforms == 1u);
            PROSCENIA_EXPECT(res.value().behaviours == 1u);
            PROSCENIA_EXPECT(res.value().unresolved_scripts == 0u);
            const auto gid = world.find_game_object_by_name("TitleRoot");
            PROSCENIA_EXPECT(gid != proscenia::kNullInstanceId);
            const auto* wtr = world.transform_of(gid);
            PROSCENIA_EXPECT(wtr != nullptr);
            if (wtr) {
                const auto wp = world.world_position(wtr->id);
                PROSCENIA_EXPECT_NEAR(wp.x, 1.5f, 1e-5f);
                PROSCENIA_EXPECT_NEAR(wp.y, 2.5f, 1e-5f);
                PROSCENIA_EXPECT_NEAR(wp.z, -3.5f, 1e-5f);
            }
            const auto bids = world.behaviour_ids();
            PROSCENIA_EXPECT(bids.size() == 1u);
            if (bids.size() == 1u) {
                const auto* slot = world.find_behaviour(bids[0]);
                PROSCENIA_EXPECT(slot != nullptr &&
                              slot->type_name == "Game.UI.TitleController [Assembly-CSharp]");
            }
        }
        fs::remove_all(dir, ec);
    });

    proscenia::test::register_test("engine.ui_layout_and_null_submit", [] {
        const proscenia::Rect parent{0.0f, 0.0f, 1280.0f, 720.0f};
        // Full-stretch RectTransform with zero sizeDelta fills the entire parent.
        proscenia::UiRectInput stretch{};
        stretch.anchor_min = {0.0f, 0.0f};
        stretch.anchor_max = {1.0f, 1.0f};
        stretch.size_delta = {0.0f, 0.0f};
        stretch.pivot = {0.5f, 0.5f};
        const auto sr = proscenia::solve_rect_transform(parent, stretch);
        PROSCENIA_EXPECT_NEAR(sr.x, 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(sr.y, 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(sr.width, 1280.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(sr.height, 720.0f, 1e-4f);

        // Centered 200x100 box shifted (+40, +20) in Unity Y-up space -> screen Y moves up (-20).
        proscenia::UiRectInput centered{};
        centered.anchor_min = {0.5f, 0.5f};
        centered.anchor_max = {0.5f, 0.5f};
        centered.anchored_position = {40.0f, 20.0f};
        centered.size_delta = {200.0f, 100.0f};
        centered.pivot = {0.5f, 0.5f};
        const auto cr = proscenia::solve_rect_transform(parent, centered);
        PROSCENIA_EXPECT_NEAR(cr.x, 580.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(cr.y, 290.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(cr.width, 200.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(cr.height, 100.0f, 1e-4f);

        PROSCENIA_EXPECT_NEAR(proscenia::combine_canvas_group_alpha(0.5f, 0.8f, false), 0.4f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(proscenia::combine_canvas_group_alpha(0.5f, 0.8f, true), 0.8f, 1e-5f);

        // Unity Sprite.rect is bottom-left pixel coordinates; top-down UV must invert Y.
        const auto uv_top = proscenia::sprite_rect_to_top_down_uv(
            proscenia::Rect{10.0f, 50.0f, 40.0f, 50.0f}, 100u, 100u);
        PROSCENIA_EXPECT_NEAR(uv_top.x, 0.10f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(uv_top.y, 0.00f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(uv_top.width, 0.40f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(uv_top.height, 0.50f, 1e-5f);
        const auto uv_bot = proscenia::sprite_rect_to_top_down_uv(
            proscenia::Rect{0.0f, 0.0f, 50.0f, 25.0f}, 100u, 100u);
        PROSCENIA_EXPECT_NEAR(uv_bot.y, 0.75f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(uv_bot.height, 0.25f, 1e-5f);
        const auto uv_zero = proscenia::sprite_rect_to_top_down_uv(
            proscenia::Rect{0.0f, 0.0f, 10.0f, 10.0f}, 0u, 0u);
        PROSCENIA_EXPECT_NEAR(uv_zero.width, 1.0f, 1e-5f);

        // VerticalLayoutGroup stacking with padding and spacing.
        proscenia::LayoutGroupSpec vlg{};
        vlg.kind = proscenia::LayoutGroupKind::Vertical;
        vlg.padding_left = 10.0f;
        vlg.padding_top = 20.0f;
        vlg.spacing = 8.0f;
        vlg.child_alignment = 1; // UpperCenter
        vlg.force_expand_width = false;
        vlg.force_expand_height = false;
        const auto vrects = proscenia::solve_layout_group_children(
            proscenia::Rect{100.0f, 50.0f, 220.0f, 300.0f}, vlg,
            {{100.0f, 40.0f}, {100.0f, 40.0f}});
        PROSCENIA_EXPECT(vrects.size() == 2u);
        PROSCENIA_EXPECT_NEAR(vrects[0].x, 165.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(vrects[0].y, 70.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(vrects[1].y, 118.0f, 1e-4f);

        // GridLayoutGroup 2 fixed columns.
        proscenia::LayoutGroupSpec glg{};
        glg.kind = proscenia::LayoutGroupKind::Grid;
        glg.cell_size = {50.0f, 30.0f};
        glg.grid_spacing = {10.0f, 5.0f};
        glg.constraint = 1;
        glg.constraint_count = 2;
        const auto grects = proscenia::solve_layout_group_children(
            proscenia::Rect{0.0f, 0.0f, 200.0f, 200.0f}, glg,
            {{0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}});
        PROSCENIA_EXPECT(grects.size() == 3u);
        PROSCENIA_EXPECT_NEAR(grects[0].x, 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(grects[1].x, 60.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(grects[2].x, 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(grects[2].y, 35.0f, 1e-4f);

        // HorizontalLayoutGroup with flexible weights distributes extra space proportionally.
        proscenia::LayoutGroupSpec hlg{};
        hlg.kind = proscenia::LayoutGroupKind::Horizontal;
        hlg.spacing = 10.0f;
        hlg.control_width = true;
        hlg.control_height = true;
        hlg.force_expand_width = false;
        hlg.force_expand_height = true;
        const auto hflex = proscenia::solve_layout_group_children(
            proscenia::Rect{0.0f, 0.0f, 410.0f, 50.0f}, hlg,
            {{100.0f, 20.0f}, {100.0f, 20.0f}}, {{1.0f, 0.0f}, {3.0f, 0.0f}});
        PROSCENIA_EXPECT(hflex.size() == 2u);
        PROSCENIA_EXPECT_NEAR(hflex[0].width, 150.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(hflex[1].x, 160.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(hflex[1].width, 250.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(hflex[0].height, 50.0f, 1e-4f);

        // HorizontalLayoutGroup shrinks children proportionally on overflow.
        const auto hshrink = proscenia::solve_layout_group_children(
            proscenia::Rect{0.0f, 0.0f, 210.0f, 40.0f}, hlg,
            {{100.0f, 20.0f}, {300.0f, 20.0f}});
        PROSCENIA_EXPECT(hshrink.size() == 2u);
        PROSCENIA_EXPECT_NEAR(hshrink[0].width, 50.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(hshrink[1].width, 150.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(hshrink[1].x, 60.0f, 1e-4f);

        // 9-slice produces 9 sub-quads with exact corner sizing and top-down UVs.
        std::vector<proscenia::UiQuadItem> slice_quads;
        proscenia::append_nine_slice_quads(
            slice_quads, 7u, proscenia::Rect{10.0f, 20.0f, 100.0f, 60.0f},
            proscenia::Rect{0.0f, 0.0f, 16.0f, 16.0f}, proscenia::Vec4{4.0f, 3.0f, 5.0f, 2.0f},
            16u, 16u, 2.0f, proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f}, 1.0f, 0.0f);
        PROSCENIA_EXPECT(slice_quads.size() == 9u);
        // Top-left corner: w = 4*2 = 8, h = 2*2 = 4.
        PROSCENIA_EXPECT_NEAR(slice_quads[0].screen_rect.x, 10.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(slice_quads[0].screen_rect.y, 20.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(slice_quads[0].screen_rect.width, 8.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(slice_quads[0].screen_rect.height, 4.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(slice_quads[0].uv.width, 0.25f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(slice_quads[0].uv.height, 0.125f, 1e-4f);
        // Bottom-right corner: w = 5*2 = 10, h = 3*2 = 6.
        PROSCENIA_EXPECT_NEAR(slice_quads[8].screen_rect.x, 100.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(slice_quads[8].screen_rect.y, 74.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(slice_quads[8].screen_rect.width, 10.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(slice_quads[8].screen_rect.height, 6.0f, 1e-4f);

        // Undersized dest rect clamps borders proportionally and collapses center slices.
        std::vector<proscenia::UiQuadItem> clamped_quads;
        proscenia::append_nine_slice_quads(
            clamped_quads, 7u, proscenia::Rect{0.0f, 0.0f, 9.0f, 5.0f},
            proscenia::Rect{0.0f, 0.0f, 16.0f, 16.0f}, proscenia::Vec4{4.0f, 3.0f, 5.0f, 2.0f},
            16u, 16u, 2.0f, proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f}, 1.0f, 0.0f);
        PROSCENIA_EXPECT(clamped_quads.size() == 4u);
        PROSCENIA_EXPECT_NEAR(clamped_quads[0].screen_rect.width, 4.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(clamped_quads[0].screen_rect.height, 2.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(clamped_quads[3].screen_rect.width, 5.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(clamped_quads[3].screen_rect.height, 3.0f, 1e-4f);

        proscenia::NullRenderBackend null_rb;
        PROSCENIA_EXPECT(null_rb.initialize(1280u, 720u).has_value());
        std::vector<proscenia::UiQuadItem> items{
            {1u, cr, {0, 0, 1, 1}, {1, 1, 1, 1}, 0.5f},
            {2u, sr, {0, 0, 1, 1}, {1, 1, 1, 0.0f}, 1.0f}, // skipped (zero alpha)
        };
        proscenia::submit_ui_quads(null_rb, items);
        PROSCENIA_EXPECT(null_rb.quads_drawn() == 1u);
    });

    proscenia::test::register_test("engine.transform_find_relative_paths", [] {
        auto make_node = [](const char16_t* name, bool active) {
            proscenia::NativeAssetObject go{};
            proscenia::NativeAssetObject tr{};
            go.class_id = 1;
            go.name_utf16 = name;
            go.active_self = active;
            tr.class_id = 4;
            tr.name_utf16 = name;
            return std::pair<proscenia::NativeAssetObject, proscenia::NativeAssetObject>{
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

        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&root_go, u"", false) == &root_tr);
        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&root_tr, u"UI/Modal", false) == &modal_tr);
        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&modal_tr, u"/UI/Modal", false) == nullptr);
        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&modal_tr, u"..", false) == &ui_tr);
        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&root_tr, u"UI/./Modal/../Modal", false) == &modal_tr);
        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&root_tr, u"Hidden", false) == &hidden_tr);
        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&root_tr, u"Hidden", true) == nullptr);
        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&root_tr, u"UI/Missing", false) == nullptr);
        PROSCENIA_EXPECT(proscenia::UnityObjectBridge::find_relative_transform(&root_tr, u"../../Escape", false) == nullptr);
    });

    proscenia::test::register_test("engine.ui_scene_utils_text_math_and_transforms", [] {
        PROSCENIA_EXPECT(proscenia::to_lower_ascii("HeLLo-123") == "hello-123");
        PROSCENIA_EXPECT(proscenia::strip_rich_text_tags("<color=#fff>Hi<br/>All</color>  \n") ==
                         "Hi\nAll");
        const auto rta = proscenia::parse_rich_text_alpha(
            "<color=#6e6e6e><alpha=#ff>H<alpha=#80>i<alpha=#00>a<br/><color=#ffffff80>中</color>");
        PROSCENIA_EXPECT(rta.clean == "Hia\n中");
        PROSCENIA_EXPECT(rta.has_alpha);
        PROSCENIA_EXPECT(rta.has_color && !rta.uniform_color);
        PROSCENIA_EXPECT(rta.char_alpha.size() == 5u && rta.char_color.size() == 5u);
        PROSCENIA_EXPECT(rta.char_alpha[0] == 255u && rta.char_alpha[1] == 128u &&
                         rta.char_alpha[2] == 0u && rta.char_alpha[3] == 0u &&
                         rta.char_alpha[4] == 128u);
        PROSCENIA_EXPECT(rta.char_color[0].has_override == 1u && rta.char_color[0].r == 0x6eu &&
                         rta.char_color[0].g == 0x6eu && rta.char_color[0].b == 0x6eu);
        PROSCENIA_EXPECT(rta.char_color[4].has_override == 1u && rta.char_color[4].r == 0xffu &&
                         rta.char_color[4].g == 0xffu && rta.char_color[4].b == 0xffu);

        const auto rta_uniform =
            proscenia::parse_rich_text_alpha("<color=#6e6e6e><alpha=#ff>Hi <alpha=#40>all</color>");
        PROSCENIA_EXPECT(rta_uniform.clean == "Hi all");
        PROSCENIA_EXPECT(rta_uniform.has_alpha && rta_uniform.has_color &&
                         rta_uniform.uniform_color);
        PROSCENIA_EXPECT(rta_uniform.uniform_r == 0x6eu && rta_uniform.uniform_g == 0x6eu &&
                         rta_uniform.uniform_b == 0x6eu);

        const auto rta_nested = proscenia::parse_rich_text_alpha(
            "A<color=red>B<#00ff0080>C<alpha=#40>D</alpha>E</color>F</color>G");
        PROSCENIA_EXPECT(rta_nested.clean == "ABCDEFG");
        PROSCENIA_EXPECT(rta_nested.has_color && !rta_nested.uniform_color && rta_nested.has_alpha);
        PROSCENIA_EXPECT(rta_nested.char_color[0].has_override == 0u);
        PROSCENIA_EXPECT(rta_nested.char_color[1].has_override == 1u &&
                         rta_nested.char_color[1].r == 255u && rta_nested.char_color[1].g == 0u);
        PROSCENIA_EXPECT(rta_nested.char_color[2].g == 255u && rta_nested.char_alpha[2] == 128u);
        PROSCENIA_EXPECT(rta_nested.char_color[3].g == 255u && rta_nested.char_alpha[3] == 64u);
        // </alpha> restores enclosing <#00ff0080> alpha (128).
        PROSCENIA_EXPECT(rta_nested.char_color[4].g == 255u && rta_nested.char_alpha[4] == 128u);
        // Inner </color> restores <color=red> (255,0,0) and its alpha (255).
        PROSCENIA_EXPECT(rta_nested.char_color[5].r == 255u && rta_nested.char_color[5].g == 0u &&
                         rta_nested.char_alpha[5] == 255u);
        PROSCENIA_EXPECT(rta_nested.char_color[6].has_override == 0u &&
                         rta_nested.char_alpha[6] == 255u);

        std::vector<uint8_t> qa_zero, qa_one, qa_hi, qa_full;
        const std::string k_zero = proscenia::quantize_and_encode_alpha_key({0u, 128u, 255u}, qa_zero);
        const std::string k_one = proscenia::quantize_and_encode_alpha_key({1u, 128u, 255u}, qa_one);
        const std::string k_hi = proscenia::quantize_and_encode_alpha_key({0u, 128u, 254u}, qa_hi);
        const std::string k_full = proscenia::quantize_and_encode_alpha_key({255u, 255u}, qa_full);
        PROSCENIA_EXPECT(k_zero != k_one && k_zero != k_hi);
        PROSCENIA_EXPECT(qa_zero[0] == 0u && qa_zero[1] == 128u && qa_zero[2] == 255u);
        PROSCENIA_EXPECT(qa_one[0] > 0u && qa_hi[2] < 255u);
        PROSCENIA_EXPECT(k_full == "|a:gx2");

        const auto rta_opaque = proscenia::parse_rich_text_alpha("<alpha=#ff>Plain");
        PROSCENIA_EXPECT(rta_opaque.clean == "Plain" && !rta_opaque.has_alpha &&
                         !rta_opaque.has_color);
        PROSCENIA_EXPECT(proscenia::normalize_font_key("Noto Sans-JP_Regular SDF") ==
                         "notosansjpregular");

        const auto ugui_br = proscenia::map_text_alignment_full(8, false);
        PROSCENIA_EXPECT(ugui_br.horiz == 2 && ugui_br.vert == 2);
        const auto tmp_tj = proscenia::map_text_alignment_full(0x0108, true);
        PROSCENIA_EXPECT(tmp_tj.horiz == 3 && tmp_tj.vert == 0);
        const auto tmp_br = proscenia::map_text_alignment_full(0x0404, true);
        PROSCENIA_EXPECT(tmp_br.horiz == 2 && tmp_br.vert == 2);

        proscenia::NativeAssetObject txt_comp{};
        PROSCENIA_EXPECT(!proscenia::is_tmp_text_component(txt_comp));
        txt_comp.script_full_name = "TMPro.TextMeshProUGUI";
        PROSCENIA_EXPECT(proscenia::is_tmp_text_component(txt_comp));

        const proscenia::Rect track{100.0f, 50.0f, 200.0f, 100.0f};
        PROSCENIA_EXPECT_NEAR(proscenia::compute_slider_norm(track, 0, 150.0f, 0.0f), 0.25f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(proscenia::compute_slider_norm(track, 1, 150.0f, 0.0f), 0.75f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(proscenia::compute_slider_norm(track, 2, 0.0f, 75.0f), 0.75f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(proscenia::compute_slider_norm(track, 3, 0.0f, 75.0f), 0.25f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(
            proscenia::compute_slider_norm(proscenia::Rect{0, 0, 0, 0}, 0, 5.0f, 5.0f), 0.0f,
            1e-5f);

        const auto inter = proscenia::intersect_rect({10, 20, 50, 40}, {30, 30, 40, 50});
        PROSCENIA_EXPECT_NEAR(inter.x, 30.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(inter.y, 30.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(inter.width, 30.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(inter.height, 30.0f, 1e-4f);
        const auto disjoint = proscenia::intersect_rect({0, 0, 10, 10}, {20, 20, 10, 10});
        PROSCENIA_EXPECT_NEAR(disjoint.width, 0.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(disjoint.height, 0.0f, 1e-5f);

        const float half_pi_over_2 = 0.70710678f;
        const float rot = proscenia::quat_to_screen_rotation_rad(
            proscenia::Quat{0.0f, 0.0f, half_pi_over_2, half_pi_over_2});
        PROSCENIA_EXPECT_NEAR(rot, -1.5707963f, 1e-4f);

        proscenia::NativeAssetObject parent_go{}, parent_tr{}, child_go{}, child_tr{};
        parent_go.class_id = 1;
        parent_go.active_self = true;
        parent_go.transform = &parent_tr;
        parent_tr.class_id = 4;
        parent_tr.owner_go = &parent_go;
        parent_tr.local_position = {10.0f, 5.0f, 2.0f};
        parent_tr.local_scale = {2.0f, 3.0f, 1.0f};
        parent_tr.local_rotation = {0.0f, 0.0f, 0.0f, 1.0f};
        child_go.class_id = 1;
        child_go.active_self = true;
        child_go.transform = &child_tr;
        child_tr.class_id = 4;
        child_tr.owner_go = &child_go;
        child_tr.parent = &parent_tr;
        child_tr.local_position = {4.0f, -2.0f, 3.0f};
        child_tr.local_scale = {0.5f, 2.0f, 1.0f};
        child_tr.local_rotation = {0.0f, 0.0f, 0.0f, 1.0f};

        const auto wm = proscenia::compute_world_mat4d(&child_go);
        double ox = 0.0, oy = 0.0, oz = 0.0;
        wm.transform_point(2.0, 1.0, 0.0, ox, oy, oz);
        PROSCENIA_EXPECT_NEAR(static_cast<float>(ox), 20.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(static_cast<float>(oy), 5.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(static_cast<float>(oz), 5.0f, 1e-4f);

        float wx = 0, wy = 0, wz = 0, sx = 1, sy = 1, r2d = 0;
        proscenia::compute_world_trs_2d(&child_go, wx, wy, wz, sx, sy, r2d);
        PROSCENIA_EXPECT_NEAR(wx, 18.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(wy, -1.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(wz, 5.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(sx, 1.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(sy, 6.0f, 1e-4f);

        PROSCENIA_EXPECT(proscenia::is_hierarchy_active(&child_go));
        child_go.is_prefab_template = true;
        PROSCENIA_EXPECT(!proscenia::is_hierarchy_active(&child_go));
        child_go.is_prefab_template = false;
        parent_go.active_self = false;
        PROSCENIA_EXPECT(!proscenia::is_hierarchy_active(&child_go));
    });

    proscenia::test::register_test("engine.ui_scene_utils_hit_test_and_canvases", [] {
        proscenia::NativeAssetObject bg_go{}, bg_tr{}, bg_ptr{}, fg_go{}, fg_tr{}, fg_btn{},
            fg_ptr{}, fg_gfx{}, child_go{}, child_tr{}, child_gfx{}, cv_go{}, cv_tr{}, cv_ptr{};

        auto init_rt = [](proscenia::NativeAssetObject& go, proscenia::NativeAssetObject& tr,
                          const char* name) {
            go.class_id = 1;
            go.name_utf8 = name;
            go.active_self = true;
            go.transform = &tr;
            tr.class_id = 224;
            tr.owner_go = &go;
            tr.local_scale = {1.0f, 1.0f, 1.0f};
        };
        init_rt(bg_go, bg_tr, "CatchAll");
        init_rt(fg_go, fg_tr, "Button");
        init_rt(child_go, child_tr, "ButtonLabel");
        init_rt(cv_go, cv_tr, "CanvasRoot");

        bg_ptr.owner_go = &bg_go;
        bg_ptr.enabled = true;
        bg_ptr.is_pointer_handler = true;
        bg_go.components = {&bg_ptr};

        fg_btn.owner_go = &fg_go;
        fg_btn.enabled = true;
        fg_btn.is_button = true;
        fg_ptr.owner_go = &fg_go;
        fg_ptr.enabled = true;
        fg_ptr.is_pointer_handler = true;
        fg_gfx.owner_go = &child_go;
        fg_gfx.enabled = true;
        fg_gfx.ui_has_graphic = true;
        fg_gfx.ui_raycast_target = true;
        child_go.components = {&fg_gfx};
        child_tr.parent = &fg_tr;
        fg_tr.children = {&child_tr};
        fg_go.components = {&fg_btn, &fg_ptr};

        cv_ptr.owner_go = &cv_go;
        cv_ptr.enabled = true;
        cv_ptr.is_pointer_handler = true;
        cv_go.components = {&cv_ptr};

        // Direct-child raycast Graphic makes handler foreground-eligible; Canvas root skipped.
        PROSCENIA_EXPECT(!proscenia::has_raycast_graphic_for_handler(&bg_go));
        PROSCENIA_EXPECT(proscenia::has_raycast_graphic_for_handler(&fg_go));

        std::vector<proscenia::UiHitEntry> hits;
        hits.push_back(proscenia::UiHitEntry{&fg_btn, false, false, 0, {10, 10, 80, 40},
                                             {10, 10, 80, 40}, "Button"});
        proscenia::insert_ui_pointer_hit(hits, 0u, &bg_ptr, false, {0, 0, 200, 200}, "CatchAll");
        proscenia::insert_ui_pointer_hit(hits, 0u, &cv_ptr, true, {0, 0, 200, 200}, "CanvasRoot");
        PROSCENIA_EXPECT(hits.size() == 2u);
        PROSCENIA_EXPECT(hits[0].comp == &bg_ptr);
        PROSCENIA_EXPECT(hits[1].comp == &fg_btn);

        proscenia::insert_ui_pointer_hit(hits, 0u, &fg_ptr, false, {10, 10, 80, 40}, "Button");
        PROSCENIA_EXPECT(hits.size() == 3u && hits[2].comp == &fg_ptr);

        const auto btn_hit = proscenia::resolve_ui_click_target(hits, 20.0f, 20.0f);
        PROSCENIA_EXPECT(btn_hit.hit && !btn_hit.blocked && btn_hit.primary_comp == &fg_btn);
        PROSCENIA_EXPECT(btn_hit.pointer_comps.size() == 1u &&
                         btn_hit.pointer_comps[0] == &fg_ptr);

        const auto bg_hit = proscenia::resolve_ui_click_target(hits, 150.0f, 150.0f);
        PROSCENIA_EXPECT(bg_hit.hit && !bg_hit.blocked && bg_hit.primary_comp == nullptr);
        PROSCENIA_EXPECT(bg_hit.pointer_comps.size() == 1u &&
                         bg_hit.pointer_comps[0] == &bg_ptr);

        hits.push_back(
            proscenia::UiHitEntry{nullptr, false, false, 0, {0, 0, 50, 50}, {0, 0, 50, 50}, "Wall"});
        const auto blk = proscenia::resolve_ui_click_target(hits, 20.0f, 20.0f);
        PROSCENIA_EXPECT(blk.hit && blk.blocked && blk.blocked_name == "Wall");

        // collect_sorted_root_canvases + compute_canvas_scale_factor.
        std::vector<std::unique_ptr<proscenia::NativeAssetObject>> objs;
        auto mk = [&]() -> proscenia::NativeAssetObject* {
            objs.push_back(std::make_unique<proscenia::NativeAssetObject>());
            return objs.back().get();
        };
        auto* c1_go = mk();
        auto* c1_tr = mk();
        auto* c1_cv = mk();
        auto* c1_sc = mk();
        init_rt(*c1_go, *c1_tr, "CanvasA");
        c1_cv->class_id = 223;
        c1_cv->enabled = true;
        c1_cv->owner_go = c1_go;
        c1_cv->canvas_render_mode = 0;
        c1_cv->canvas_sorting_order = 10;
        c1_sc->class_id = 114;
        c1_sc->enabled = true;
        c1_sc->owner_go = c1_go;
        c1_sc->canvas_scale_mode = 1;
        c1_sc->canvas_ref_resolution = {1920.0f, 1080.0f};
        c1_sc->canvas_match_wh = 1.0f;
        c1_go->components = {c1_cv, c1_sc};

        auto* c2_go = mk();
        auto* c2_tr = mk();
        auto* c2_cv = mk();
        init_rt(*c2_go, *c2_tr, "CanvasB");
        c2_cv->class_id = 223;
        c2_cv->enabled = true;
        c2_cv->owner_go = c2_go;
        c2_cv->canvas_render_mode = 0;
        c2_cv->canvas_sorting_order = 2;
        c2_go->components = {c2_cv};

        auto* pref_go = mk();
        auto* pref_tr = mk();
        auto* pref_cv = mk();
        init_rt(*pref_go, *pref_tr, "PrefabCanvas");
        pref_go->is_prefab_template = true;
        pref_cv->class_id = 223;
        pref_cv->enabled = true;
        pref_cv->owner_go = pref_go;
        pref_go->components = {pref_cv};

        const auto sorted = proscenia::collect_sorted_root_canvases(objs);
        PROSCENIA_EXPECT(sorted.size() == 2u);
        PROSCENIA_EXPECT(sorted[0].go == c2_go && sorted[1].go == c1_go);

        PROSCENIA_EXPECT_NEAR(proscenia::compute_canvas_scale_factor(c1_go, 1280.0f, 720.0f),
                              720.0f / 1080.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(proscenia::compute_canvas_scale_factor(c1_go, 1280.0f, 10.0f), 0.1f,
                              1e-4f);
    });

    proscenia::test::register_test("engine.tmp_sdf_font_rasterizes_glyph", [] {
        proscenia::TmpSdfFont font{};
        font.name = "UnitSDF";
        font.pt_size = 32.0f;
        font.line_height = 40.0f;
        font.ascent = 28.0f;
        font.atlas_w = 64;
        font.atlas_h = 64;
        font.atlas_pad = 4;
        font.inline_atlas.assign(64u * 64u, 0u);
        // Paint a solid signed-distance square (alpha=255) inside the glyph rect [10..26, 10..26].
        for (size_t y = 12; y < 24; ++y) {
            for (size_t x = 12; x < 24; ++x) {
                font.inline_atlas[y * 64u + x] = 255u;
            }
        }
        font.atlas_data = font.inline_atlas.data();
        proscenia::TmpGlyph g{};
        g.w = 16.0f;
        g.h = 16.0f;
        g.bx = 0.0f;
        g.by = 16.0f;
        g.adv = 20.0f;
        g.rx = 10;
        g.ry = 10;
        g.rw = 16;
        g.rh = 16;
        font.glyphs.emplace(1u, g);
        font.char_to_glyph.emplace(U'A', 1u);

        proscenia::Vec2 sz{};
        PROSCENIA_EXPECT(font.measure("A", 32.0f, 128.0f, sz));
        PROSCENIA_EXPECT(sz.x >= 20.0f && sz.y >= 40.0f);
        PROSCENIA_EXPECT(!font.measure("?", 32.0f, 128.0f, sz));

        std::vector<uint8_t> rgba;
        uint32_t out_w = 0, out_h = 0;
        PROSCENIA_EXPECT(font.rasterize_rgba8("A", 32.0f, 128u, 128u, 1, rgba, out_w, out_h));
        PROSCENIA_EXPECT(out_w > 0u && out_h > 0u && rgba.size() == out_w * out_h * 4u);
        uint32_t opaque_px = 0;
        for (size_t i = 3; i < rgba.size(); i += 4) {
            if (rgba[i] > 200u) ++opaque_px;
        }
        PROSCENIA_EXPECT(opaque_px > 20u);

        // Verify per-codepoint alpha and RGB styling in TmpSdfFont::rasterize_rgba8.
        font.char_to_glyph.emplace(U'B', 1u);
        std::vector<uint8_t> rgba_styled;
        uint32_t sw = 0, sh = 0;
        const std::vector<uint8_t> alphas_hide{255u, 0u};
        const std::vector<uint8_t> rgbs{255u, 0u, 0u, 0u, 255u, 0u};
        PROSCENIA_EXPECT(font.rasterize_rgba8("AB", 32.0f, 128u, 128u, 0, rgba_styled, sw, sh,
                                              &alphas_hide, &rgbs));
        PROSCENIA_EXPECT(sw >= 40u && sh > 0u);
        uint32_t left_red = 0, right_vis = 0;
        for (uint32_t y = 0; y < sh; ++y) {
            for (uint32_t x = 0; x < sw; ++x) {
                const size_t o = (static_cast<size_t>(y) * sw + x) * 4u;
                if (x < 24u && rgba_styled[o + 3u] > 200u && rgba_styled[o + 0u] == 255u &&
                    rgba_styled[o + 1u] == 0u) {
                    ++left_red;
                }
                if (x >= 26u && rgba_styled[o + 3u] > 10u) {
                    ++right_vis;
                }
            }
        }
        PROSCENIA_EXPECT(left_red > 20u);
        PROSCENIA_EXPECT(right_vis == 0u);

        const std::vector<uint8_t> alphas_half{255u, 128u};
        PROSCENIA_EXPECT(font.rasterize_rgba8("AB", 32.0f, 128u, 128u, 0, rgba_styled, sw, sh,
                                              &alphas_half, &rgbs));
        uint32_t right_green_half = 0;
        for (uint32_t y = 0; y < sh; ++y) {
            for (uint32_t x = 26u; x < sw; ++x) {
                const size_t o = (static_cast<size_t>(y) * sw + x) * 4u;
                const uint8_t a = rgba_styled[o + 3u];
                if (a >= 100u && a <= 140u && rgba_styled[o + 0u] == 0u &&
                    rgba_styled[o + 1u] == 255u && rgba_styled[o + 2u] == 0u) {
                    ++right_green_half;
                }
            }
        }
        PROSCENIA_EXPECT(right_green_half > 20u);
    });

    proscenia::test::register_test("engine.player_frame_renderer_rich_text_color_and_alpha", [] {
        proscenia::AssetDatabase assets{""};
        proscenia::UnityObjectBridge bridge;
        proscenia::NullRenderBackend backend;

        int plain_calls = 0;
        int alpha_calls = 0;
        int rgba_calls = 0;
        std::vector<uint8_t> last_alpha;
        std::vector<uint8_t> last_rgba;

        proscenia::TextRasterizerOps ops{};
        ops.rasterize = [&](std::string_view, float, uint32_t, uint32_t, int32_t, std::string_view,
                            std::vector<uint8_t>& out, uint32_t& ow, uint32_t& oh) -> bool {
            ++plain_calls;
            ow = 8u;
            oh = 8u;
            out.assign(8u * 8u * 4u, 255u);
            return true;
        };
        ops.rasterize_alpha = [&](std::string_view, const std::vector<uint8_t>& ca, float, uint32_t,
                                  uint32_t, int32_t, std::string_view, std::vector<uint8_t>& out,
                                  uint32_t& ow, uint32_t& oh) -> bool {
            ++alpha_calls;
            last_alpha = ca;
            ow = 8u;
            oh = 8u;
            out.assign(8u * 8u * 4u, 255u);
            return true;
        };
        ops.rasterize_rgba = [&](std::string_view, const std::vector<uint8_t>& cr, float, uint32_t,
                                 uint32_t, int32_t, std::string_view, std::vector<uint8_t>& out,
                                 uint32_t& ow, uint32_t& oh) -> bool {
            ++rgba_calls;
            last_rgba = cr;
            ow = 8u;
            oh = 8u;
            out.assign(8u * 8u * 4u, 255u);
            return true;
        };

        proscenia::PlayerFrameRenderer renderer(assets, bridge, {}, std::move(ops));
        const proscenia::Color base{0.2f, 0.4f, 0.6f, 1.0f};

        // Uniform <color=#6e6e6e> keeps monochrome texture (baked_rgb=false) and sets uniform_rgb.
        bool baked = true;
        proscenia::Color uniform{-1.0f, -1.0f, -1.0f, 1.0f};
        const auto* t1 = renderer.get_or_create_text_tex(
            backend, "<color=#6e6e6e>Hello</color>", 24.0f, 200u, 60u, 0, nullptr, &base, &baked,
            &uniform);
        PROSCENIA_EXPECT(t1 != nullptr && !baked && plain_calls == 1 && rgba_calls == 0);
        PROSCENIA_EXPECT_NEAR(uniform.r, 0x6e / 255.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(uniform.g, 0x6e / 255.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(uniform.b, 0x6e / 255.0f, 1e-4f);

        // Alpha=0 and Alpha=1 must NOT collide in cache.
        const auto* t_a0 = renderer.get_or_create_text_tex(
            backend, "<alpha=#ff>A<alpha=#00>B", 24.0f, 200u, 60u, 0, nullptr, &base, &baked,
            &uniform);
        PROSCENIA_EXPECT(t_a0 != nullptr && alpha_calls == 1 && last_alpha.size() == 2u &&
                         last_alpha[1] == 0u);
        const auto* t_a1 = renderer.get_or_create_text_tex(
            backend, "<alpha=#ff>A<alpha=#01>B", 24.0f, 200u, 60u, 0, nullptr, &base, &baked,
            &uniform);
        PROSCENIA_EXPECT(t_a1 != nullptr && t_a1 != t_a0 && alpha_calls == 2 &&
                         last_alpha[1] > 0u);

        // Mixed inline colors invoke rasterize_rgba with base RGB on untagged chars and tag RGB on tagged chars.
        uniform = proscenia::Color{-1.0f, -1.0f, -1.0f, 1.0f};
        const auto* t_mix = renderer.get_or_create_text_tex(
            backend, "A<color=#ff0000>B</color>", 24.0f, 200u, 60u, 0, nullptr, &base, &baked,
            &uniform);
        PROSCENIA_EXPECT(t_mix != nullptr && baked && uniform.r < 0.0f && rgba_calls == 1);
        PROSCENIA_EXPECT(last_rgba.size() == 8u);
        // 'A' gets base RGB (51, 102, 153, 255); 'B' gets red (255, 0, 0, 255).
        PROSCENIA_EXPECT(last_rgba[0] == 51u && last_rgba[1] == 102u && last_rgba[2] == 153u &&
                         last_rgba[3] == 255u);
        PROSCENIA_EXPECT(last_rgba[4] == 255u && last_rgba[5] == 0u && last_rgba[6] == 0u &&
                         last_rgba[7] == 255u);

        renderer.destroy_gpu_resources(backend);
    });

    proscenia::test::register_test("engine.player_frame_renderer_culls_disabled_nested_canvas", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_core = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        proscenia_vm_class_t cls_tr = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);

        proscenia::AssetDatabase assets{""};
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
        proscenia::NullRenderBackend backend;

        proscenia_vm_object_t next_obj = 7000u;
        auto create_go = [&](const char* name) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t go_args[2]{};
            go_args[0].kind = PROSCENIA_VAL_OBJECT;
            go_args[0].as.obj = next_obj++;
            go_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            go_args[1].as.utf8 = {name, std::strlen(name)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2,
                                 go_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };

        // Root OptionsUI Canvas (enabled) with two nested page Canvases:
        // Page_Active (Canvas enabled=true) and Page_Hidden (Canvas enabled=false).
        auto* root_go = create_go("OptionsUI");
        auto* root_cv_holder = create_go("RootCv");
        auto* root_rt = root_go->transform;
        root_rt->class_id = 224;
        auto* root_cv = root_cv_holder->transform;
        root_cv->class_id = 223;
        root_cv->owner_go = root_go;
        root_cv->enabled = true;
        root_cv->canvas_render_mode = 0;
        root_go->components.push_back(root_cv);

        auto add_page = [&](const char* name, bool canvas_enabled) {
            auto* pg_go = create_go(name);
            auto* pg_cv_holder = create_go("PgCv");
            auto* pg_rt = pg_go->transform;
            pg_rt->class_id = 224;
            pg_rt->parent = root_rt;
            pg_rt->anchor_min = {0.0f, 0.0f};
            pg_rt->anchor_max = {1.0f, 1.0f};
            pg_rt->size_delta = {0.0f, 0.0f};
            auto* pg_cv = pg_cv_holder->transform;
            pg_cv->class_id = 223;
            pg_cv->owner_go = pg_go;
            pg_cv->enabled = canvas_enabled;
            pg_go->components.push_back(pg_cv);
            root_rt->children.push_back(pg_rt);

            auto* btn_go = create_go("TabButton");
            auto* btn_img_holder = create_go("TabBtnImg");
            auto* btn_rt = btn_go->transform;
            btn_rt->class_id = 224;
            btn_rt->parent = pg_rt;
            btn_rt->anchor_min = {0.0f, 0.0f};
            btn_rt->anchor_max = {0.0f, 0.0f};
            btn_rt->size_delta = {200.0f, 60.0f};
            auto* btn_img = btn_img_holder->transform;
            btn_img->class_id = 114;
            btn_img->owner_go = btn_go;
            btn_img->enabled = true;
            btn_img->is_button = true;
            btn_img->ui_has_graphic = true;
            btn_img->ui_color = {1.0f, 1.0f, 1.0f, 1.0f};
            btn_go->components.push_back(btn_img);
            pg_rt->children.push_back(btn_rt);
        };
        add_page("Page_Active", true);
        add_page("Page_Hidden", false);

        proscenia::PlayerFrameRenderer renderer(assets, bridge);
        std::vector<proscenia::UiHitEntry> hits;
        const auto stats = renderer.render_frame(backend, host, 1280.0f, 720.0f, 1280u, 720u, 1,
                                                 16, hits);
        // Only the active nested Canvas tab should draw its quad and register its button.
        PROSCENIA_EXPECT(stats.ui_quads == 1u);
        PROSCENIA_EXPECT(stats.ui_buttons == 1u);
        PROSCENIA_EXPECT(hits.size() == 1u);
        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.ping_pong_rt_blur_post_process", [] {
        // Recording RenderBackend verifying ordered ping-pong RT passes (rt0 -> rtA -> rtB ->
        // rtA -> rt0) and separable Gaussian blur Draw2DOptions plumbing from Naninovel.FX.Blur.
        struct RecordingBlurBackend final : public proscenia::RenderBackend {
            struct RecordedDraw {
                proscenia::TextureHandle target = proscenia::kNullTextureHandle;
                proscenia::TextureHandle src_tex = proscenia::kNullTextureHandle;
                float blur_radius_px = 0.0f;
                uint8_t blur_axis = 0u;
                bool premul = false;
            };
            proscenia::TextureHandle next_tex = 10u;
            proscenia::TextureHandle active_rt = proscenia::kNullTextureHandle;
            std::vector<proscenia::TextureHandle> pass_targets;
            std::vector<RecordedDraw> draws;

            [[nodiscard]] std::string_view name() const noexcept override { return "rec-blur"; }
            [[nodiscard]] proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t, uint32_t, std::span<const uint8_t>) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(next_tex++);
            }
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_render_target(
                uint32_t, uint32_t, bool) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(next_tex++);
            }
            void destroy_texture(proscenia::TextureHandle) override {}
            void begin_frame(const proscenia::FrameClearParams&) override {}
            [[nodiscard]] bool begin_render_target(proscenia::TextureHandle target, bool,
                                                   const proscenia::Color&) override {
                active_rt = target;
                pass_targets.push_back(target);
                return true;
            }
            void end_render_target() override { active_rt = proscenia::kNullTextureHandle; }
            void draw_quad(const proscenia::QuadDrawCmd&) override {}
            void draw_indexed_triangles_ex(proscenia::TextureHandle texture,
                                           std::span<const proscenia::Vertex2D>,
                                           std::span<const uint32_t>,
                                           const proscenia::Draw2DOptions& opts) override {
                draws.push_back(RecordedDraw{active_rt, texture, opts.blur_radius_px,
                                             opts.blur_axis, opts.premultiplied_texture});
            }
            void end_frame() override {}
            void shutdown() override {}
        };

        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_core = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0, cls_tr = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);

        proscenia::AssetDatabase assets{""};
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        proscenia_vm_object_t next_obj = 8000u;
        auto create_native = [&](const char* name, int32_t cid) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t args[2]{};
            args[0].kind = PROSCENIA_VAL_OBJECT;
            args[0].as.obj = next_obj++;
            args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            args[1].as.utf8 = {name, std::strlen(name)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, args,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    auto* tr = bridge.find_native_mut(bridge.objects()[i]->transform);
                    tr->class_id = cid;
                    tr->name_utf8 = name;
                    return tr;
                }
            }
            return nullptr;
        };

        auto* src_tex = create_native("Still_001_001", 28);
        src_tex->rt_width = 4;
        src_tex->rt_height = 4;
        src_tex->runtime_rgba.assign(4u * 4u * 4u, 255u);

        auto* rt0 = create_native("RT_Main", 84);
        rt0->rt_width = 1024;
        rt0->rt_height = 512;
        auto* rtA = create_native("RT_BlurA", 84);
        rtA->rt_width = 256;
        rtA->rt_height = 128;
        auto* rtB = create_native("RT_BlurB", 84);
        rtB->rt_width = 256;
        rtB->rt_height = 128;
        auto* blur_mat = create_native("BlurMat", 21);

        proscenia_value_t prop_arg{};
        prop_arg.kind = PROSCENIA_VAL_UTF8_VIEW;
        prop_arg.as.utf8 = {"_Intensity", 10u};
        proscenia_value_t prop_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Shader::PropertyToID", 1,
                                                    &prop_arg, &prop_res,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        const int32_t pid_inten = prop_res.as.i32;
        proscenia_value_t sf_args[3]{};
        sf_args[0].kind = PROSCENIA_VAL_PTR;
        sf_args[0].as.ptr = blur_mat;
        sf_args[1].kind = PROSCENIA_VAL_I32;
        sf_args[1].as.i32 = pid_inten;
        sf_args[2].kind = PROSCENIA_VAL_F32;
        sf_args[2].as.f32 = 0.8f;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::SetFloatImpl_Injected",
                                                    3, sf_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);

        // Verify Shader::SetGlobalFloatImpl / GetGlobalFloatImpl round-trip.
        proscenia_value_t sg_args[2]{sf_args[1], sf_args[2]};
        proscenia_value_t gg_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Shader::SetGlobalFloatImpl",
                                                    2, sg_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Shader::GetGlobalFloatImpl",
                                                    1, sg_args, &gg_res,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(gg_res.as.f32, 0.8f, 1e-5f);

        // Issue a 5-step ping-pong blur chain:
        // 1) src_tex -> rt0, 2) rt0 -> rtA (pass=0 downsample), 3) rtA -> rtB (pass=1 H-blur),
        // 4) rtB -> rtA (pass=2 V-blur), 5) rtA -> rt0 (upsample).
        auto blit_simple = [&](void* s, void* d) {
            proscenia_value_t ba[2]{};
            ba[0].kind = PROSCENIA_VAL_PTR;
            ba[0].as.ptr = s;
            ba[1].kind = PROSCENIA_VAL_PTR;
            ba[1].as.ptr = d;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Graphics::Blit2_Injected",
                                                        2, ba, nullptr,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
        };
        auto blit_mat = [&](void* s, void* d, void* m, int32_t pass) {
            proscenia_value_t ba[4]{};
            ba[0].kind = PROSCENIA_VAL_PTR;
            ba[0].as.ptr = s;
            ba[1].kind = PROSCENIA_VAL_PTR;
            ba[1].as.ptr = d;
            ba[2].kind = PROSCENIA_VAL_PTR;
            ba[2].as.ptr = m;
            ba[3].kind = PROSCENIA_VAL_I32;
            ba[3].as.i32 = pass;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Graphics::Internal_BlitMaterial6_Injected", 4,
                                 ba, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        };
        blit_simple(src_tex, rt0);
        blit_mat(rt0, rtA, blur_mat, 0);
        blit_mat(rtA, rtB, blur_mat, 1);
        blit_mat(rtB, rtA, blur_mat, 2);
        blit_simple(rtA, rt0);

        RecordingBlurBackend backend;
        proscenia::PlayerFrameRenderer renderer(assets, bridge);
        std::vector<proscenia::UiHitEntry> hits;
        (void)renderer.render_frame(backend, host, 1280.0f, 720.0f, 1280u, 720u, 1, 16, hits);

        // All 5 chronological passes must execute (none overwritten by same-RT ping-pong).
        PROSCENIA_EXPECT(backend.pass_targets.size() == 5u);
        PROSCENIA_EXPECT(backend.draws.size() == 5u);
        // Pass 0 (src->rt0): non-RT source, no blur.
        PROSCENIA_EXPECT(!backend.draws[0].premul && backend.draws[0].blur_radius_px == 0.0f);
        // Pass 1 (rt0->rtA pass=0 downsample): RT source (premul=true), no extra blur.
        PROSCENIA_EXPECT(backend.draws[1].premul && backend.draws[1].blur_radius_px == 0.0f);
        // Pass 2 (rtA->rtB pass=1): horizontal separable Gaussian blur.
        PROSCENIA_EXPECT(backend.draws[2].premul && backend.draws[2].blur_radius_px > 5.0f &&
                         backend.draws[2].blur_axis == 0u);
        // Pass 3 (rtB->rtA pass=2): vertical separable Gaussian blur targeting same rtA as pass 1.
        PROSCENIA_EXPECT(backend.draws[3].premul && backend.draws[3].blur_radius_px > 5.0f &&
                         backend.draws[3].blur_axis == 1u &&
                         backend.pass_targets[3] == backend.pass_targets[1]);
        // Pass 4 (rtA->rt0 upsample): targeting same rt0 as pass 0.
        PROSCENIA_EXPECT(backend.draws[4].premul && backend.draws[4].blur_radius_px == 0.0f &&
                         backend.pass_targets[4] == backend.pass_targets[0]);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.rich_text_size_tags_and_baseline_alignment", [] {
        const auto r = proscenia::parse_rich_text_alpha(
            "<color=#ff88aa><size=180%>桜</size></color>羽 エマ");
        PROSCENIA_EXPECT(r.clean == "桜羽 エマ");
        PROSCENIA_EXPECT(r.has_color && r.has_size);
        PROSCENIA_EXPECT(r.char_size.size() == 5u);
        PROSCENIA_EXPECT(r.char_size[0].mode == 1u);
        PROSCENIA_EXPECT_NEAR(r.char_size[0].value, 1.8f, 1e-4f);
        PROSCENIA_EXPECT(r.char_size[1].mode == 0u);

        const auto r2 = proscenia::parse_rich_text_alpha(
            "<size=64>A</size><size=+8>B</size><size=1.5em>C</size>");
        PROSCENIA_EXPECT(r2.clean == "ABC" && r2.has_size && r2.char_size.size() == 3u);
        PROSCENIA_EXPECT(r2.char_size[0].mode == 2u && r2.char_size[0].value == 64.0f);
        PROSCENIA_EXPECT(r2.char_size[1].mode == 3u && r2.char_size[1].value == 8.0f);
        PROSCENIA_EXPECT(r2.char_size[2].mode == 1u && r2.char_size[2].value == 1.5f);

        // TMPro Baseline (0x0800) maps to bottom (2); Capline (0x2000) maps to top (0).
        const auto al_base = proscenia::map_text_alignment_full(0x0801, true);
        PROSCENIA_EXPECT(al_base.horiz == 0 && al_base.vert == 2);
        const auto al_cap = proscenia::map_text_alignment_full(0x2002, true);
        PROSCENIA_EXPECT(al_cap.horiz == 1 && al_cap.vert == 0);

        proscenia::AssetDatabase assets{""};
        proscenia::UnityObjectBridge bridge;
        proscenia::NullRenderBackend backend;
        int styled_calls = 0;
        std::vector<float> last_sizes;
        proscenia::TextRasterizerOps ops{};
        ops.rasterize_styled = [&](std::string_view, const std::vector<uint8_t>*,
                                   const std::vector<uint8_t>*,
                                   const std::vector<float>* char_size_px, float, uint32_t,
                                   uint32_t, int32_t, std::string_view,
                                   std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                                   uint32_t& out_h) -> bool {
            ++styled_calls;
            last_sizes = char_size_px ? *char_size_px : std::vector<float>{};
            out_w = 16u;
            out_h = 16u;
            out_rgba.assign(16u * 16u * 4u, 255u);
            return true;
        };
        proscenia::PlayerFrameRenderer renderer(assets, bridge, {}, std::move(ops));
        const proscenia::Color white{1.0f, 1.0f, 1.0f, 1.0f};
        bool baked = false;
        const auto* t1 = renderer.get_or_create_text_tex(
            backend, "<color=#ff88aa><size=180%>桜</size></color>羽", 30.0f, 300u, 100u, 0,
            nullptr, &white, &baked, nullptr, 30.0f);
        PROSCENIA_EXPECT(t1 != nullptr && baked && styled_calls == 1 && last_sizes.size() == 2u);
        PROSCENIA_EXPECT_NEAR(last_sizes[0], 54.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(last_sizes[1], 30.0f, 1e-3f);
        renderer.destroy_gpu_resources(backend);
    });
}
