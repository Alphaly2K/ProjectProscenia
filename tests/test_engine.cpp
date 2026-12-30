#include "test_harness.hpp"

#include "mock_script_backend.h"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/shader_probe.hpp"
#if defined(PROSCENIA_HAS_FREETYPE)
#include "proscenia/engine/freetype_text_rasterizer.hpp"
#endif
#include "proscenia/engine/image_codec.hpp"
#include "proscenia/engine/player_frame_renderer.hpp"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/scene_loader.hpp"
#include "proscenia/engine/tmp_sdf_font.hpp"
#include "proscenia/engine/ui_layout.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"
#include "proscenia/render/render_backend.hpp"
#include "proscenia/video/video_decoder.hpp"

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
        PROSCENIA_EXPECT(proscenia::normalize_font_key("\xE7\x8C\xAB\xE5\x95\x83\xE7\xBD\x91\xE9\xA3\x8E\xE9\x9B\x85\xE5\xAE\x8B SDF") ==
                         "\xE7\x8C\xAB\xE5\x95\x83\xE7\xBD\x91\xE9\xA3\x8E\xE9\x9B\x85\xE5\xAE\x8B");
        PROSCENIA_EXPECT(proscenia::normalize_font_key("MaoKenWangFengYaSong-Regular") ==
                         "maokenwangfengyasongregular");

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
        hits.push_back(proscenia::UiHitEntry{&fg_btn, false, false, false, 0, {10, 10, 80, 40},
                                             {10, 10, 80, 40}, "Button"});
        proscenia::NativeAssetObject sr_comp{};
        sr_comp.class_id = 114;
        sr_comp.is_scroll_rect = true;
        hits.push_back(proscenia::UiHitEntry{&sr_comp, false, false, true, 0, {0, 0, 200, 200},
                                             {0, 0, 200, 200}, "ScrollView"});
        proscenia::insert_ui_pointer_hit(hits, 0u, &bg_ptr, false, {0, 0, 200, 200}, "CatchAll");
        proscenia::insert_ui_pointer_hit(hits, 0u, &cv_ptr, true, {0, 0, 200, 200}, "CanvasRoot");
        PROSCENIA_EXPECT(hits.size() == 3u);
        PROSCENIA_EXPECT(hits[0].comp == &bg_ptr);
        PROSCENIA_EXPECT(hits[1].comp == &fg_btn);
        PROSCENIA_EXPECT(hits[2].comp == &sr_comp);

        proscenia::insert_ui_pointer_hit(hits, 0u, &fg_ptr, false, {10, 10, 80, 40}, "Button");
        PROSCENIA_EXPECT(hits.size() == 4u && hits[3].comp == &fg_ptr);

        // ScrollRect entries must never block clicks, while resolve_ui_scroll_target finds them.
        const auto btn_hit = proscenia::resolve_ui_click_target(hits, 20.0f, 20.0f);
        PROSCENIA_EXPECT(btn_hit.hit && !btn_hit.blocked && btn_hit.primary_comp == &fg_btn);
        PROSCENIA_EXPECT(btn_hit.pointer_comps.size() == 1u &&
                         btn_hit.pointer_comps[0] == &fg_ptr);
        PROSCENIA_EXPECT(proscenia::resolve_ui_scroll_target(hits, 20.0f, 20.0f) == &sr_comp);
        PROSCENIA_EXPECT(proscenia::resolve_ui_scroll_target(hits, 250.0f, 20.0f) == nullptr);

        const auto bg_hit = proscenia::resolve_ui_click_target(hits, 150.0f, 150.0f);
        PROSCENIA_EXPECT(bg_hit.hit && !bg_hit.blocked && bg_hit.primary_comp == nullptr);
        PROSCENIA_EXPECT(bg_hit.pointer_comps.size() == 1u &&
                         bg_hit.pointer_comps[0] == &bg_ptr);

        hits.push_back(proscenia::UiHitEntry{nullptr, false, false, false, 0, {0, 0, 50, 50},
                                             {0, 0, 50, 50}, "Wall"});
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

        // ScreenMatchMode.Expand (1 = min) and Shrink (2 = max) on non-16:9 viewport.
        c1_sc->canvas_screen_match_mode = 1;
        PROSCENIA_EXPECT_NEAR(proscenia::compute_canvas_scale_factor(c1_go, 3024.0f, 1964.0f),
                              3024.0f / 1920.0f, 1e-4f);
        c1_sc->canvas_screen_match_mode = 2;
        PROSCENIA_EXPECT_NEAR(proscenia::compute_canvas_scale_factor(c1_go, 3024.0f, 1964.0f),
                              1964.0f / 1080.0f, 1e-4f);
    });

    proscenia::test::register_test("engine.aspect_fit_presentation_locks_fullscreen_ratio", [] {
        // 16:9 game on 14" MacBook Pro 16:10.4 display (3024x1964): horizontal full, vertical letterbox.
        const auto mbp =
            proscenia::compute_aspect_fit_presentation(3024u, 1964u, 1920u, 1080u, 4096u);
        PROSCENIA_EXPECT(mbp.letterboxed);
        PROSCENIA_EXPECT(mbp.render_width == 3024u);
        PROSCENIA_EXPECT(mbp.render_height == 1701u);
        PROSCENIA_EXPECT_NEAR(static_cast<float>(mbp.render_width) /
                                  static_cast<float>(mbp.render_height),
                              16.0f / 9.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(mbp.present_rect.x, 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(mbp.present_rect.y, 131.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(mbp.present_rect.width, 3024.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(mbp.present_rect.height, 1701.0f, 1e-4f);

        // Pointer inside letterbox bars returns inside=false; inside canvas maps cleanly.
        float gx = 0.0f, gy = 0.0f;
        PROSCENIA_EXPECT(!proscenia::map_physical_to_canvas_point(mbp, 500.0f, 50.0f, gx, gy));
        PROSCENIA_EXPECT(!proscenia::map_physical_to_canvas_point(mbp, 500.0f, 1900.0f, gx, gy));
        PROSCENIA_EXPECT(proscenia::map_physical_to_canvas_point(mbp, 1512.0f, 131.0f + 850.5f,
                                                                 gx, gy));
        PROSCENIA_EXPECT_NEAR(gx, 1512.0f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(gy, 850.5f, 1e-2f);

        // 16:9 game on 21:9 ultrawide (3440x1440): vertical full, horizontal pillarbox.
        const auto uw =
            proscenia::compute_aspect_fit_presentation(3440u, 1440u, 1280u, 720u, 4096u);
        PROSCENIA_EXPECT(uw.letterboxed);
        PROSCENIA_EXPECT(uw.render_width == 2560u);
        PROSCENIA_EXPECT(uw.render_height == 1440u);
        PROSCENIA_EXPECT_NEAR(uw.present_rect.x, 440.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(uw.present_rect.y, 0.0f, 1e-4f);
        PROSCENIA_EXPECT(!proscenia::map_physical_to_canvas_point(uw, 100.0f, 720.0f, gx, gy));
        PROSCENIA_EXPECT(proscenia::map_physical_to_canvas_point(uw, 440.0f, 720.0f, gx, gy));
        PROSCENIA_EXPECT_NEAR(gx, 0.0f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(gy, 720.0f, 1e-2f);

        // Matched 16:9 Retina window (2560x1440): no letterboxing, 1:1 pixels.
        const auto win =
            proscenia::compute_aspect_fit_presentation(2560u, 1440u, 1280u, 720u, 4096u);
        PROSCENIA_EXPECT(!win.letterboxed);
        PROSCENIA_EXPECT(win.render_width == 2560u && win.render_height == 1440u);

        // 5K display exceeding max_rt_dim=4096 scales render target proportionally keeping 16:9.
        const auto fivek =
            proscenia::compute_aspect_fit_presentation(5120u, 2880u, 1920u, 1080u, 4096u);
        PROSCENIA_EXPECT(!fivek.letterboxed);
        PROSCENIA_EXPECT(fivek.render_width == 4096u && fivek.render_height == 2304u);

        // Windowed size fitting into smaller usable display bounds preserves aspect ratio.
        int32_t fw = 0, fh = 0;
        proscenia::compute_aspect_fit_window_size(1920, 1080, 1512, 944, fw, fh);
        PROSCENIA_EXPECT(fw == 1512 && fh == 851);
        proscenia::compute_aspect_fit_window_size(2560, 1440, 1470, 923, fw, fh);
        PROSCENIA_EXPECT(fw == 1470 && fh == 827);
        proscenia::compute_aspect_fit_window_size(1280, 720, 1512, 944, fw, fh);
        PROSCENIA_EXPECT(fw == 1280 && fh == 720);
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

        // Per public TMPro.VerticalAlignmentOptions docs, Baseline (0x0800) and Capline (0x2000)
        // align around the vertical center of the text container (vert = 1), whereas only Top
        // (0x0100) maps to 0 and Bottom (0x0400) maps to 2.
        const auto al_base = proscenia::map_text_alignment_full(0x0801, true);
        PROSCENIA_EXPECT(al_base.horiz == 0 && al_base.vert == 1);
        const auto al_cap = proscenia::map_text_alignment_full(0x2002, true);
        PROSCENIA_EXPECT(al_cap.horiz == 1 && al_cap.vert == 1);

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

    proscenia::test::register_test("engine.ui_image_filled_horizontal_and_vertical", [] {
        struct RecordingQuadBackend final : public proscenia::RenderBackend {
            std::vector<proscenia::QuadDrawCmd> quads;
            std::string_view name() const noexcept override { return "rec-quad"; }
            proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t, uint32_t, std::span<const uint8_t>) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(1u);
            }
            void destroy_texture(proscenia::TextureHandle) override {}
            void begin_frame(const proscenia::FrameClearParams&) override {}
            void draw_quad(const proscenia::QuadDrawCmd& cmd) override { quads.push_back(cmd); }
            void end_frame() override {}
            void shutdown() override {}
        };

        const auto* desc = proscenia_mock_backend_descriptor();
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(desc->create_host(&host, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize({}).has_value());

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
        bridge.set_screen_size(1920, 1080);
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        proscenia_vm_object_t next_obj = 7000;
        auto mk_go = [&](const char* nm) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t ga[2]{};
            ga[0].kind = PROSCENIA_VAL_OBJECT;
            ga[0].as.obj = next_obj++;
            ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            ga[1].as.utf8 = {nm, std::strlen(nm)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };
        auto* cv_go = mk_go("FillCanvas");
        PROSCENIA_EXPECT(cv_go != nullptr && cv_go->transform != nullptr);
        cv_go->transform->class_id = 224;
        auto* cv_holder = mk_go("FillCanvasHolder");
        auto* cv = cv_holder->transform;
        cv->class_id = 223;
        cv->owner_go = cv_go;
        cv->enabled = true;
        cv->canvas_render_mode = 0;
        cv_go->components.push_back(cv);

        auto add_fill_img = [&](const char* nm, const char* comp_nm, float amt, int32_t method,
                                int32_t origin) {
            auto* g = mk_go(nm);
            g->transform->class_id = 224;
            g->transform->parent = cv_go->transform;
            g->transform->anchor_min = {0.0f, 1.0f};
            g->transform->anchor_max = {0.0f, 1.0f};
            g->transform->pivot = {0.0f, 1.0f};
            g->transform->anchored_position = {100.0f, -100.0f};
            g->transform->size_delta = {200.0f, 100.0f};
            cv_go->transform->children.push_back(g->transform);
            auto* img_holder = mk_go(comp_nm);
            auto* img = img_holder->transform;
            img->class_id = 114;
            img->owner_go = g;
            img->enabled = true;
            img->ui_has_graphic = true;
            img->ui_image_type = 3;
            img->ui_fill_amount = amt;
            img->ui_fill_method = method;
            img->ui_fill_origin = origin;
            img->ui_color = {1.0f, 1.0f, 1.0f, 1.0f};
            g->components.push_back(img);
        };
        // 0: Horizontal Right-to-Left 50% -> x=200, w=100
        add_fill_img("HorizRight", "HorizRightImg", 0.5f, 0, 1);
        // 1: Vertical Bottom-to-Top 25% -> y=175, h=25
        add_fill_img("VertBottom", "VertBottomImg", 0.25f, 1, 0);
        // 2: Vertical Top-to-Bottom 50% -> y=100, h=50
        add_fill_img("VertTop", "VertTopImg", 0.5f, 1, 1);
        // 3: Zero fill -> skipped
        add_fill_img("ZeroFill", "ZeroFillImg", 0.0f, 0, 0);

        RecordingQuadBackend backend;
        proscenia::PlayerFrameRenderer renderer(assets, bridge);
        std::vector<proscenia::UiHitEntry> hits;
        (void)renderer.render_frame(backend, host, 1920.0f, 1080.0f, 1920u, 1080u, 1, 16, hits);

        PROSCENIA_EXPECT(backend.quads.size() == 3u);
        PROSCENIA_EXPECT_NEAR(backend.quads[0].rect.x, 200.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(backend.quads[0].rect.width, 100.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(backend.quads[1].rect.y, 175.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(backend.quads[1].rect.height, 25.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(backend.quads[2].rect.y, 100.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(backend.quads[2].rect.height, 50.0f, 1e-3f);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.player_frame_renderer_compressed_upload_and_lru", [] {
        struct RecordingCompressedBackend final : public proscenia::RenderBackend {
            struct CompressedCall {
                uint32_t w = 0;
                uint32_t h = 0;
                proscenia::CompressedTextureFormat fmt = proscenia::CompressedTextureFormat::BC1_RGBA;
                size_t bytes = 0;
                bool origin_bottom_left = false;
                proscenia::TextureHandle handle = proscenia::kNullTextureHandle;
            };
            proscenia::TextureHandle next_tex = 100u;
            std::vector<CompressedCall> compressed_calls;
            std::vector<std::pair<uint32_t, uint32_t>> rgba_calls;
            std::vector<proscenia::TextureHandle> destroyed;

            std::string_view name() const noexcept override { return "rec-bcn"; }
            proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t w, uint32_t h, std::span<const uint8_t>) override {
                rgba_calls.emplace_back(w, h);
                return proscenia::Result<proscenia::TextureHandle>::ok(next_tex++);
            }
            bool supports_compressed_texture(
                proscenia::CompressedTextureFormat) const noexcept override {
                return true;
            }
            proscenia::Result<proscenia::TextureHandle> create_texture_compressed(
                uint32_t w, uint32_t h, proscenia::CompressedTextureFormat fmt,
                std::span<const uint8_t> blocks, bool origin_bottom_left) override {
                const proscenia::TextureHandle hndl = next_tex++;
                compressed_calls.push_back(
                    CompressedCall{w, h, fmt, blocks.size(), origin_bottom_left, hndl});
                return proscenia::Result<proscenia::TextureHandle>::ok(hndl);
            }
            void destroy_texture(proscenia::TextureHandle h) override { destroyed.push_back(h); }
            void begin_frame(const proscenia::FrameClearParams&) override {}
            void draw_quad(const proscenia::QuadDrawCmd&) override {}
            void end_frame() override {}
            void shutdown() override {}
        };

        auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            b.push_back(static_cast<uint8_t>(v & 0xFFu));
            b.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
            b.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
            b.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
        };
        auto push_i32 = [&](std::vector<uint8_t>& b, int32_t v) {
            push_u32(b, static_cast<uint32_t>(v));
        };
        auto push_u64 = [&](std::vector<uint8_t>& b, uint64_t v) {
            push_u32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
            push_u32(b, static_cast<uint32_t>(v >> 32u));
        };
        auto push_str = [&](std::vector<uint8_t>& b, const char* s) {
            const uint32_t len = static_cast<uint32_t>(std::strlen(s));
            push_u32(b, len);
            b.insert(b.end(), reinterpret_cast<const uint8_t*>(s),
                     reinterpret_cast<const uint8_t*>(s) + len);
            while ((b.size() & 3u) != 0u) b.push_back(0u);
        };
        auto make_tex2d_v6 = [&](const char* nm, int32_t w, int32_t h, int32_t fmt,
                                 const std::vector<uint8_t>& inline_data) {
            std::vector<uint8_t> buf;
            push_str(buf, nm);
            buf.push_back(0u); // m_IsAlphaChannelOptional (Unity 6000.x)
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_i32(buf, w);
            push_i32(buf, h);
            push_u32(buf, static_cast<uint32_t>(inline_data.size()));
            push_i32(buf, 0); // m_MipsStripped
            push_i32(buf, fmt);
            push_i32(buf, 1); // m_MipCount
            buf.push_back(0u); // m_IsReadable
            buf.push_back(0u); // m_IsPreProcessed
            buf.push_back(0u); // m_IgnoreMipmapLimit
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_str(buf, ""); // m_MipmapLimitGroupName
            push_u32(buf, 0u); // m_StreamingMipmaps + pad
            push_i32(buf, 0);  // m_StreamingMipmapsPriority
            push_i32(buf, 1);  // m_ImageCount
            push_i32(buf, 2);  // m_TextureDimension
            // GLTextureSettings (7 i32s: filter, aniso, mipBias, wrapU, wrapV, wrapW, lightmapFormat -> 6 i32s + lightmap + colorSpace)
            for (int k = 0; k < 6; ++k) push_i32(buf, 0);
            push_i32(buf, 0); // lightmapFormat
            push_i32(buf, 1); // colorSpace
            push_u32(buf, 0u); // platformBlob len
            push_u32(buf, static_cast<uint32_t>(inline_data.size()));
            buf.insert(buf.end(), inline_data.begin(), inline_data.end());
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_u64(buf, 0u); // stream offset
            push_u32(buf, 0u); // stream size
            push_str(buf, ""); // stream path
            return buf;
        };

        std::vector<uint8_t> raw_sf;
        proscenia::SerializedFile sf{};
        sf.header.data_offset = 0u;
        sf.header.big_endian = false;
        sf.unity_version = proscenia::UnityVersion::parse("6000.0.1f1").value();

        auto add_obj = [&](int64_t pid, const std::vector<uint8_t>& payload) {
            proscenia::SerializedObjectInfo oi{};
            oi.path_id = pid;
            oi.class_id = 28;
            oi.byte_start = raw_sf.size();
            oi.byte_size = static_cast<uint32_t>(payload.size());
            raw_sf.insert(raw_sf.end(), payload.begin(), payload.end());
            sf.objects.push_back(oi);
        };
        add_obj(101, make_tex2d_v6("CharBC7_4x4", 4, 4, 25, std::vector<uint8_t>(16u, 0xAAu)));
        add_obj(102, make_tex2d_v6("BgDXT1_4x4", 4, 4, 10, std::vector<uint8_t>(8u, 0xBBu)));
        // Non-4x4-aligned 6x6 DXT1 -> must fall back cleanly to RGBA8 decode (6*6*4 = 144 B).
        add_obj(103, make_tex2d_v6("OddDXT1_6x6", 6, 6, 10, std::vector<uint8_t>(32u, 0x00u)));
        add_obj(104, make_tex2d_v6("CharBC7_8x8", 8, 8, 25, std::vector<uint8_t>(64u, 0xCCu)));

        proscenia::AssetDatabase assets{""};
        proscenia::AssetBundleDirectory ab_dir{};
        proscenia::AssetBundleNodeInfo ab_node{};
        ab_node.path = "cab-bcn-test";
        ab_dir.nodes.push_back(ab_node);
        PROSCENIA_EXPECT(assets.register_bundle_file("cab-bcn-test", "/virtual/bcn.bundle",
                                                     std::move(ab_dir), std::move(raw_sf),
                                                     std::move(sf))
                             .has_value());

        proscenia::UnityObjectBridge bridge;
        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        cfg.gpu_texture_budget_bytes = 80u;
        cfg.text_texture_budget_bytes = 2048u; // 8 x (8x8x4 = 256B)
        cfg.max_text_textures = 16u;
        cfg.max_alpha_text_textures = 2u;

        proscenia::TextRasterizerOps text_ops{};
        text_ops.rasterize = [](std::string_view, float, uint32_t, uint32_t, int32_t,
                                std::string_view, std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                                uint32_t& out_h) -> bool {
            out_w = 8u;
            out_h = 8u;
            out_rgba.assign(8u * 8u * 4u, 255u);
            return true;
        };
        text_ops.rasterize_alpha = [](std::string_view, const std::vector<uint8_t>&, float,
                                      uint32_t, uint32_t, int32_t, std::string_view,
                                      std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                                      uint32_t& out_h) -> bool {
            out_w = 8u;
            out_h = 8u;
            out_rgba.assign(8u * 8u * 4u, 255u);
            return true;
        };

        RecordingCompressedBackend backend;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg, std::move(text_ops));

        // 1. upload_queued_textures() must NOT eagerly decode/upload offscreen textures.
        renderer.enqueue_texture(
            proscenia::BoundTextureRequest{"cab-bcn-test", 101, -1, nullptr, 4, 4, "CharBC7_4x4"});
        renderer.upload_queued_textures(backend, 1);
        PROSCENIA_EXPECT(renderer.tex_uploaded_count() == 0u);
        PROSCENIA_EXPECT(renderer.cached_texture_count() == 0u);

        // 2. Compressed BC7/BC1 upload with origin_bottom_left=true, non-4x4 falls back to RGBA8.
        const auto* e101 = renderer.ensure_gpu_texture(backend, "cab-bcn-test", 101, -1, 1);
        const auto* e102 = renderer.ensure_gpu_texture(backend, "cab-bcn-test", 102, -1, 1);
        const auto* e103 = renderer.ensure_gpu_texture(backend, "cab-bcn-test", 103, -1, 1);
        const auto* e104 = renderer.ensure_gpu_texture(backend, "cab-bcn-test", 104, -1, 10);
        PROSCENIA_EXPECT(e101 != nullptr && e102 != nullptr && e103 != nullptr && e104 != nullptr);
        PROSCENIA_EXPECT(backend.compressed_calls.size() == 3u);
        PROSCENIA_EXPECT(backend.compressed_calls[0].fmt ==
                             proscenia::CompressedTextureFormat::BC7_RGBA &&
                         backend.compressed_calls[0].bytes == 16u &&
                         backend.compressed_calls[0].origin_bottom_left);
        PROSCENIA_EXPECT(backend.compressed_calls[1].fmt ==
                             proscenia::CompressedTextureFormat::BC1_RGBA &&
                         backend.compressed_calls[1].bytes == 8u &&
                         backend.compressed_calls[1].origin_bottom_left);
        PROSCENIA_EXPECT(backend.compressed_calls[2].fmt ==
                             proscenia::CompressedTextureFormat::BC7_RGBA &&
                         backend.compressed_calls[2].bytes == 64u &&
                         backend.compressed_calls[2].origin_bottom_left);
        PROSCENIA_EXPECT(backend.rgba_calls.size() == 1u && backend.rgba_calls[0].first == 6u &&
                         backend.rgba_calls[0].second == 6u);
        PROSCENIA_EXPECT(renderer.gpu_texture_bytes() == 16u + 8u + 144u + 64u);

        // 3. Byte-budgeted LRU (budget=80B) evicts largest oldest idle entries first (144B then
        // 16B) at frame 10, bringing total from 232B -> 72B (<= 80B) while keeping 104 (64B) & 102 (8B).
        std::vector<proscenia::UiHitEntry> hits;
        (void)renderer.render_frame(backend, nullptr, 1280.0f, 720.0f, 1280u, 720u, 10, 160, hits);
        PROSCENIA_EXPECT(renderer.gpu_texture_bytes() == 72u);
        PROSCENIA_EXPECT(renderer.cached_texture_count() == 2u);
        PROSCENIA_EXPECT(backend.destroyed.size() == 2u);

        // 4. Explicit evict_textures_for_file() releases remaining textures for that bundle key.
        PROSCENIA_EXPECT(renderer.evict_textures_for_file(backend, "cab-bcn-test") == 2u);
        PROSCENIA_EXPECT(renderer.cached_texture_count() == 0u);
        PROSCENIA_EXPECT(renderer.gpu_texture_bytes() == 0u);

        // 5. Explicit evict_texture() frees runtime RGBA8 textures immediately.
        proscenia::NativeAssetObject rt_tex{};
        rt_tex.instance_id = 9999;
        rt_tex.class_id = 28;
        rt_tex.rt_width = 4;
        rt_tex.rt_height = 4;
        rt_tex.runtime_rgba.assign(64u, 255u);
        PROSCENIA_EXPECT(renderer.ensure_gpu_texture_obj(backend, &rt_tex, -1, 10) != nullptr);
        PROSCENIA_EXPECT(renderer.gpu_texture_bytes() == 64u);
        renderer.evict_texture(backend, &rt_tex);
        PROSCENIA_EXPECT(renderer.gpu_texture_bytes() == 0u);

        // 6. Typewriter <alpha=#XX> text_textures_ LRU caps alpha variants at max_alpha_text_textures
        // while keeping static labels resident and enforcing byte budget.
        (void)renderer.get_or_create_text_tex(backend, "StaticTitle", 24.0f, 128u, 32u, 0);
        for (int step = 0; step < 5; ++step) {
            (void)renderer.render_frame(backend, nullptr, 1280.0f, 720.0f, 1280u, 720u,
                                        20 + step, (20 + step) * 16, hits);
            const std::string line =
                "Hello<alpha=#" + std::string(step < 10 ? "0" : "") + std::to_string(step) + ">World";
            (void)renderer.get_or_create_text_tex(backend, line, 24.0f, 128u, 32u, 0);
        }
        // StaticTitle (1) + at most 2 alpha variants = <= 3 text textures total.
        PROSCENIA_EXPECT(renderer.cached_text_texture_count() <= 3u);
        PROSCENIA_EXPECT(renderer.text_texture_bytes() <= cfg.text_texture_budget_bytes);

        renderer.destroy_gpu_resources(backend);
    });

    proscenia::test::register_test("engine.solid_builtin_sprite_renderer_draws_sized_quad", [] {
        struct RecordingQuadBackend final : public proscenia::RenderBackend {
            std::vector<proscenia::QuadDrawCmd> quads;
            std::string_view name() const noexcept override { return "rec-quad-sr"; }
            proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t, uint32_t, std::span<const uint8_t>) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(1u);
            }
            void destroy_texture(proscenia::TextureHandle) override {}
            void begin_frame(const proscenia::FrameClearParams&) override {}
            void draw_quad(const proscenia::QuadDrawCmd& cmd) override { quads.push_back(cmd); }
            void end_frame() override {}
            void shutdown() override {}
        };

        const auto* desc = proscenia_mock_backend_descriptor();
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(desc->create_host(&host, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize({}).has_value());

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

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        proscenia_value_t ga[2]{};
        ga[0].kind = PROSCENIA_VAL_OBJECT;
        ga[0].as.obj = 8801;
        const char* nm = "MaskRect";
        ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        ga[1].as.utf8 = {nm, std::strlen(nm)};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::NativeAssetObject* go = nullptr;
        for (const auto& up : bridge.objects()) {
            if (up && up->class_id == 1) go = bridge.find_native_mut(up.get());
        }
        PROSCENIA_EXPECT(go != nullptr && go->transform != nullptr);

        // Reuse a second created GameObject's transform slot as a SpriteRenderer component on `go`.
        ga[0].as.obj = 8802;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::NativeAssetObject* sr = nullptr;
        for (const auto& up : bridge.objects()) {
            if (up && up->class_id == 4 && up.get() != go->transform) {
                sr = bridge.find_native_mut(up.get());
            }
        }
        PROSCENIA_EXPECT(sr != nullptr);
        sr->class_id = 212;
        sr->owner_go = go;
        sr->renderer_enabled = true;
        sr->sr_builtin_white_sprite = true;
        sr->sr_has_size = true;
        sr->sr_size = proscenia::Vec2{4.0f, 2.0f};
        sr->sr_color = proscenia::Color{0.0f, 0.0f, 0.0f, 1.0f};
        go->components.push_back(sr);

        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg);
        RecordingQuadBackend backend;
        std::vector<proscenia::UiHitEntry> hits;
        const auto stats =
            renderer.render_frame(backend, host, 1280.0f, 720.0f, 1280u, 720u, 1, 16, hits);
        PROSCENIA_EXPECT(stats.sprite_draws == 1u);
        PROSCENIA_EXPECT(backend.quads.size() == 1u);
        PROSCENIA_EXPECT(backend.quads[0].texture == proscenia::kNullTextureHandle);
        // Default orthoSize=5 -> px_per_unit = 720 / 10 = 72 -> 4x2 units = 288x144 px centered.
        PROSCENIA_EXPECT_NEAR(backend.quads[0].rect.width, 288.0f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(backend.quads[0].rect.height, 144.0f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(backend.quads[0].tint.a, 1.0f, 1e-4f);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.rotated_nine_slice_and_sprite_mask_r8_depth_skip", [] {
        // 1. Rotated 9-slice emits 9 rigidly rotated tiles around dest_rect center.
        {
            std::vector<proscenia::UiQuadItem> out;
            const proscenia::Rect dest{100.0f, 50.0f, 200.0f, 100.0f};
            const proscenia::Rect sp_rect{0.0f, 0.0f, 64.0f, 64.0f};
            const proscenia::Vec4 border{10.0f, 10.0f, 10.0f, 10.0f};
            const float rot = 0.2f;
            proscenia::append_nine_slice_quads(out, 7u, dest, sp_rect, border, 64u, 64u, 1.0f,
                                               proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f}, 1.0f, rot);
            PROSCENIA_EXPECT(out.size() == 9u);
            if (out.size() == 9u) {
                const float dcx = dest.x + dest.width * 0.5f;
                const float dcy = dest.y + dest.height * 0.5f;
                // Center tile (index 4) stays centered at (dcx, dcy) with rotation == rot.
                PROSCENIA_EXPECT_NEAR(out[4].screen_rect.x + out[4].screen_rect.width * 0.5f, dcx,
                                      1e-3f);
                PROSCENIA_EXPECT_NEAR(out[4].screen_rect.y + out[4].screen_rect.height * 0.5f, dcy,
                                      1e-3f);
                PROSCENIA_EXPECT_NEAR(out[4].rotation_rad, rot, 1e-5f);
                // Top-left corner (index 0) rotates around (dcx, dcy).
                const float dx0 = (dest.x + 5.0f) - dcx;
                const float dy0 = (dest.y + 5.0f) - dcy;
                const float exp_x = dcx + dx0 * std::cos(rot) - dy0 * std::sin(rot);
                const float exp_y = dcy + dx0 * std::sin(rot) + dy0 * std::cos(rot);
                PROSCENIA_EXPECT_NEAR(out[0].screen_rect.x + out[0].screen_rect.width * 0.5f,
                                      exp_x, 1e-3f);
                PROSCENIA_EXPECT_NEAR(out[0].screen_rect.y + out[0].screen_rect.height * 0.5f,
                                      exp_y, 1e-3f);
            }
        }

        // 2. DepthMask (_DepthAlphaCutoff without _Opacity) is skipped, while _StencilComp==3
        //    renders with an R8 SpriteMask render target attached.
        struct MaskRecordingBackend final : proscenia::RenderBackend {
            struct TriCall {
                proscenia::TextureHandle target = proscenia::kNullTextureHandle;
                proscenia::TextureHandle tex = proscenia::kNullTextureHandle;
                proscenia::TextureHandle mask = proscenia::kNullTextureHandle;
                bool invert_mask = false;
            };
            proscenia::TextureHandle next_tex = 100u;
            proscenia::TextureHandle active_rt = proscenia::kNullTextureHandle;
            proscenia::TextureHandle created_mask_rt = proscenia::kNullTextureHandle;
            std::vector<TriCall> calls;
            std::vector<proscenia::QuadDrawCmd> quads;

            [[nodiscard]] std::string_view name() const noexcept override { return "mask-rec"; }
            [[nodiscard]] proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t, uint32_t, std::span<const uint8_t>) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(next_tex++);
            }
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_render_target(
                uint32_t, uint32_t, bool is_mask) override {
                const auto h = next_tex++;
                if (is_mask) created_mask_rt = h;
                return proscenia::Result<proscenia::TextureHandle>::ok(h);
            }
            void destroy_texture(proscenia::TextureHandle) override {}
            void begin_frame(const proscenia::FrameClearParams&) override {}
            [[nodiscard]] bool begin_render_target(proscenia::TextureHandle target, bool,
                                                   const proscenia::Color&) override {
                active_rt = target;
                return true;
            }
            void end_render_target() override { active_rt = proscenia::kNullTextureHandle; }
            void draw_quad(const proscenia::QuadDrawCmd& cmd) override { quads.push_back(cmd); }
            void draw_indexed_triangles_ex(proscenia::TextureHandle texture,
                                           std::span<const proscenia::Vertex2D>,
                                           std::span<const uint32_t>,
                                           const proscenia::Draw2DOptions& opts) override {
                calls.push_back(TriCall{active_rt, texture, opts.mask_texture, opts.invert_mask});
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

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        proscenia_vm_object_t next_obj = 9100u;
        auto spawn_go = [&](const char* nm) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t ga[2]{};
            ga[0].kind = PROSCENIA_VAL_OBJECT;
            ga[0].as.obj = next_obj++;
            ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            ga[1].as.utf8 = {nm, std::strlen(nm)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };
        auto alloc_native = [&](const char* nm, int32_t cid) -> proscenia::NativeAssetObject* {
            auto* g = spawn_go(nm);
            auto* n = bridge.find_native_mut(g->transform);
            n->class_id = cid;
            n->name_utf8 = nm;
            g->active_self = false;
            return n;
        };

        auto* cam_go = spawn_go("MainCamera");
        auto* cam = alloc_native("MainCamera", 20);
        cam->owner_go = cam_go;
        cam->enabled = true;
        cam->cam_ortho = true;
        cam->cam_ortho_size = 7.2f;
        cam->cam_culling_mask = -1;
        cam_go->components.push_back(cam);

        auto* mask_go = spawn_go("SpriteMaskObj");
        auto* sm = alloc_native("SpriteMaskObj", 331);
        sm->owner_go = mask_go;
        sm->enabled = true;
        sm->renderer_enabled = true;
        sm->sr_builtin_white_sprite = true;
        mask_go->components.push_back(sm);

        auto* tex = alloc_native("ActorRT", 84);
        tex->rt_width = 4;
        tex->rt_height = 4;
        tex->runtime_rgba.assign(4u * 4u * 4u, 255u);

        auto* mesh = alloc_native("QuadMesh", 43);
        const float verts[12]{-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, 1, 0};
        const uint32_t tris[6]{0, 1, 2, 0, 2, 3};
        {
            struct {
                int32_t attribute, format, dimension, stream;
            } pos_attr{0, 0, 3, 0};
            struct {
                const void* begin;
                int32_t length;
            } attr_span{&pos_attr, 1};
            proscenia_value_t vp[3]{};
            vp[0].kind = PROSCENIA_VAL_PTR; vp[0].as.ptr = mesh;
            vp[1].kind = PROSCENIA_VAL_I32; vp[1].as.i32 = 4;
            vp[2].kind = PROSCENIA_VAL_PTR; vp[2].as.ptr = &attr_span;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected",
                                 3, vp, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

            proscenia_value_t vd[7]{};
            vd[0].kind = PROSCENIA_VAL_PTR; vd[0].as.ptr = mesh;
            vd[1].kind = PROSCENIA_VAL_I32; vd[1].as.i32 = 0;
            vd[2].kind = PROSCENIA_VAL_PTR; vd[2].as.ptr = const_cast<float*>(verts);
            vd[3].kind = PROSCENIA_VAL_I32; vd[3].as.i32 = 0;
            vd[4].kind = PROSCENIA_VAL_I32; vd[4].as.i32 = 0;
            vd[5].kind = PROSCENIA_VAL_I32; vd[5].as.i32 = 4;
            vd[6].kind = PROSCENIA_VAL_I32; vd[6].as.i32 = 12;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Mesh::InternalSetVertexBufferData_Injected", 7,
                                 vd, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

            proscenia_value_t ip[3]{};
            ip[0].kind = PROSCENIA_VAL_PTR; ip[0].as.ptr = mesh;
            ip[1].kind = PROSCENIA_VAL_I32; ip[1].as.i32 = 6;
            ip[2].kind = PROSCENIA_VAL_I32; ip[2].as.i32 = 1; // UInt32
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Mesh::SetIndexBufferParams_Injected", 3, ip,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

            proscenia_value_t id[6]{};
            id[0].kind = PROSCENIA_VAL_PTR; id[0].as.ptr = mesh;
            id[1].kind = PROSCENIA_VAL_PTR; id[1].as.ptr = const_cast<uint32_t*>(tris);
            id[2].kind = PROSCENIA_VAL_I32; id[2].as.i32 = 0;
            id[3].kind = PROSCENIA_VAL_I32; id[3].as.i32 = 0;
            id[4].kind = PROSCENIA_VAL_I32; id[4].as.i32 = 6;
            id[5].kind = PROSCENIA_VAL_I32; id[5].as.i32 = 4;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Mesh::InternalSetIndexBufferData_Injected", 6,
                                 id, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        }

        auto prop_id = [&](const char* pname) -> int32_t {
            proscenia_value_t a{};
            a.kind = PROSCENIA_VAL_UTF8_VIEW;
            a.as.utf8 = {pname, std::strlen(pname)};
            proscenia_value_t r{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Shader::PropertyToID",
                                                        1, &a, &r,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
            return r.as.i32;
        };
        const int32_t pid_tex = prop_id("_MainTex");
        const int32_t pid_op = prop_id("_Opacity");
        const int32_t pid_cut = prop_id("_DepthAlphaCutoff");
        const int32_t pid_sc = prop_id("_StencilComp");

        auto set_mat_f = [&](void* m, int32_t pid, float fv) {
            proscenia_value_t a[3]{};
            a[0].kind = PROSCENIA_VAL_PTR; a[0].as.ptr = m;
            a[1].kind = PROSCENIA_VAL_I32; a[1].as.i32 = pid;
            a[2].kind = PROSCENIA_VAL_F32; a[2].as.f32 = fv;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Material::SetFloatImpl_Injected", 3, a,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        };
        auto set_mat_t = [&](void* m, int32_t pid, void* t) {
            proscenia_value_t a[3]{};
            a[0].kind = PROSCENIA_VAL_PTR; a[0].as.ptr = m;
            a[1].kind = PROSCENIA_VAL_I32; a[1].as.i32 = pid;
            a[2].kind = PROSCENIA_VAL_PTR; a[2].as.ptr = t;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Material::SetTextureImpl_Injected", 3, a,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        };

        auto* color_mat = alloc_native("MaskableTransparent", 21);
        set_mat_t(color_mat, pid_tex, tex);
        set_mat_f(color_mat, pid_op, 1.0f);
        set_mat_f(color_mat, pid_sc, 3.0f); // CompareFunction.Equal (VisibleInsideMask)

        auto* depth_mat = alloc_native("Material", 21);
        set_mat_t(depth_mat, pid_tex, tex);
        set_mat_f(depth_mat, pid_cut, 0.5f); // DepthMask pass (no _Opacity -> must be skipped)

        float ident[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        auto submit_draw = [&](void* m) {
            proscenia_value_t da[5]{};
            da[0].kind = PROSCENIA_VAL_PTR; da[0].as.ptr = mesh;
            da[1].kind = PROSCENIA_VAL_I32; da[1].as.i32 = 0;
            da[2].kind = PROSCENIA_VAL_PTR; da[2].as.ptr = ident;
            da[3].kind = PROSCENIA_VAL_PTR; da[3].as.ptr = m;
            da[4].kind = PROSCENIA_VAL_I32; da[4].as.i32 = 0;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Graphics::Internal_DrawMesh_Injected", 5, da,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        };
        submit_draw(color_mat);
        submit_draw(depth_mat);

        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg);
        MaskRecordingBackend backend;
        std::vector<proscenia::UiHitEntry> hits;
        const auto stats =
            renderer.render_frame(backend, host, 1280.0f, 720.0f, 1280u, 720u, 1, 16, hits);
        PROSCENIA_EXPECT(stats.world_meshes == 1u); // depth_mat skipped
        PROSCENIA_EXPECT(backend.created_mask_rt != proscenia::kNullTextureHandle);
        // 1 draw into R8 mask RT + 1 masked draw to screen.
        PROSCENIA_EXPECT(backend.calls.size() == 2u);
        if (backend.calls.size() == 2u) {
            PROSCENIA_EXPECT(backend.calls[0].target == backend.created_mask_rt);
            PROSCENIA_EXPECT(backend.calls[1].target == proscenia::kNullTextureHandle);
            PROSCENIA_EXPECT(backend.calls[1].mask == backend.created_mask_rt);
            PROSCENIA_EXPECT(!backend.calls[1].invert_mask);
        }

        // 3. Asymmetric-pivot UI RectTransform rotation: pivot=(0, 0.5) rotated +45 deg Z in
        //    Unity rotates its screen-space center around the left-edge anchor endpoint.
        {
            auto* cv_go = alloc_native("PivotCanvas", 1);
            cv_go->active_self = true;
            auto* cv_rt = alloc_native("PivotCanvas", 224);
            cv_rt->owner_go = cv_go;
            cv_rt->anchor_min = {0.0f, 0.0f};
            cv_rt->anchor_max = {1.0f, 1.0f};
            cv_rt->pivot = {0.5f, 0.5f};
            cv_go->transform = cv_rt;
            cv_go->components.push_back(cv_rt);
            auto* cv_comp = alloc_native("PivotCanvas", 223);
            cv_comp->owner_go = cv_go;
            cv_comp->enabled = true;
            cv_comp->canvas_render_mode = 0;
            cv_go->components.push_back(cv_comp);

            auto* ln_go = alloc_native("PathLineTest", 1);
            ln_go->active_self = true;
            auto* ln_rt = alloc_native("PathLineTest", 224);
            ln_rt->owner_go = ln_go;
            ln_rt->parent = cv_rt;
            cv_rt->children.push_back(ln_rt);
            ln_rt->anchor_min = {0.5f, 0.5f};
            ln_rt->anchor_max = {0.5f, 0.5f};
            ln_rt->pivot = {0.0f, 0.5f};
            ln_rt->anchored_position = {0.0f, 0.0f};
            ln_rt->size_delta = {200.0f, 10.0f};
            constexpr float kSinCos45 = 0.70710678f;
            ln_rt->local_rotation = {0.0f, 0.0f, 0.38268343f, 0.92387953f}; // +45 deg Z
            ln_go->transform = ln_rt;
            ln_go->components.push_back(ln_rt);
            auto* ln_img = alloc_native("PathLineTest", 114);
            ln_img->owner_go = ln_go;
            ln_img->enabled = true;
            ln_img->ui_has_graphic = true;
            ln_img->ui_color = {1.0f, 1.0f, 1.0f, 1.0f};
            ln_go->components.push_back(ln_img);

            backend.quads.clear();
            (void)renderer.render_frame(backend, host, 1280.0f, 720.0f, 1280u, 720u, 2, 16, hits);
            PROSCENIA_EXPECT(!backend.quads.empty());
            if (!backend.quads.empty()) {
                const auto& q = backend.quads.back();
                const float qcx = q.rect.x + q.rect.width * 0.5f;
                const float qcy = q.rect.y + q.rect.height * 0.5f;
                // Left-edge pivot is at screen center (640, 360); half-length = 100 * (720/1080).
                // +45 deg Z (Y-up) -> (-45 deg Y-down) => (640 + 47.14, 360 - 47.14).
                constexpr float kUiScale = 720.0f / 1080.0f;
                PROSCENIA_EXPECT_NEAR(qcx, 640.0f + 100.0f * kUiScale * kSinCos45, 1.0f);
                PROSCENIA_EXPECT_NEAR(qcy, 360.0f - 100.0f * kUiScale * kSinCos45, 1.0f);
            }
        }

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.ui_canvas_group_alpha_zero_hit_testing", [] {
        // Basis: public Unity CanvasGroup documentation — alpha == 0 hides visuals while
        // elements retain interactability and raycast participation when blocksRaycasts == true;
        // Canvas.enabled == false disables both visuals and GraphicRaycaster hit-testing.
        class QuadCountingBackend final : public proscenia::RenderBackend {
          public:
            proscenia::TextureHandle next_tex = 1u;
            std::vector<proscenia::QuadDrawCmd> quads;
            [[nodiscard]] std::string_view name() const noexcept override { return "QuadCount"; }
            [[nodiscard]] proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t, uint32_t, std::span<const uint8_t>) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(next_tex++);
            }
            void destroy_texture(proscenia::TextureHandle) override {}
            void begin_frame(const proscenia::FrameClearParams&) override {}
            void draw_quad(const proscenia::QuadDrawCmd& cmd) override { quads.push_back(cmd); }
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

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        proscenia_vm_object_t next_obj = 9500u;
        auto spawn_go = [&](const char* nm) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t ga[2]{};
            ga[0].kind = PROSCENIA_VAL_OBJECT;
            ga[0].as.obj = next_obj++;
            ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            ga[1].as.utf8 = {nm, std::strlen(nm)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };
        auto alloc_comp = [&](const char* nm, int32_t cid) -> proscenia::NativeAssetObject* {
            auto* g = spawn_go(nm);
            auto* n = bridge.find_native_mut(g->transform);
            n->class_id = cid;
            n->name_utf8 = nm;
            g->active_self = false;
            return n;
        };
        auto mk_rt_go = [&](const char* name, proscenia::NativeAssetObject* parent_tr,
                            proscenia::Vec2 amin, proscenia::Vec2 amax, proscenia::Vec2 pos,
                            proscenia::Vec2 sd, proscenia::Vec2 piv = {0.5f, 0.5f},
                            proscenia::Vec3 ls = {1.0f, 1.0f, 1.0f}) {
            auto* go = spawn_go(name);
            auto* tr = bridge.find_native_mut(go->transform);
            tr->class_id = 224;
            tr->owner_go = go;
            tr->anchor_min = amin;
            tr->anchor_max = amax;
            tr->anchored_position = pos;
            tr->size_delta = sd;
            tr->pivot = piv;
            tr->local_scale = ls;
            if (parent_tr) {
                tr->parent = parent_tr;
                parent_tr->children.push_back(tr);
            }
            return std::pair{go, tr};
        };

        auto [root_go, root_tr] =
            mk_rt_go("RootCanvas", nullptr, {0, 0}, {1, 1}, {0, 0}, {0, 0});
        auto* root_cv = alloc_comp("RootCanvas", 223);
        root_cv->enabled = true;
        root_cv->owner_go = root_go;
        root_go->components.push_back(root_cv);

        // 1. Alpha=0 CanvasGroup with blocksRaycasts=true & interactable=true:
        //    invisible visually (0 quads), but clickable in ui_hits.
        auto [btn_go, btn_tr] =
            mk_rt_go("FocusBtn", root_tr, {0, 1}, {0, 1}, {100, -100}, {200, 100}, {0, 1});
        (void)btn_tr;
        auto* cg_hit = alloc_comp("FocusCG", 225);
        cg_hit->enabled = true;
        cg_hit->owner_go = btn_go;
        cg_hit->canvas_alpha = 0.0f;
        cg_hit->canvas_alpha_touched = true;
        cg_hit->canvas_interactable = true;
        cg_hit->canvas_blocks_raycasts = true;
        auto* gfx_hit = alloc_comp("FocusImg", 114);
        gfx_hit->enabled = true;
        gfx_hit->owner_go = btn_go;
        gfx_hit->ui_has_graphic = true;
        gfx_hit->ui_raycast_target = true;
        auto* btn_comp = alloc_comp("FocusButton", 114);
        btn_comp->enabled = true;
        btn_comp->owner_go = btn_go;
        btn_comp->is_button = true;
        btn_go->components.push_back(cg_hit);
        btn_go->components.push_back(gfx_hit);
        btn_go->components.push_back(btn_comp);

        // 2. Alpha=0 CanvasGroup with blocksRaycasts=false: neither drawn nor clickable.
        auto [noblock_go, noblock_tr] =
            mk_rt_go("HiddenPanelBtn", root_tr, {0, 1}, {0, 1}, {400, -100}, {200, 100}, {0, 1});
        (void)noblock_tr;
        auto* cg_nb = alloc_comp("HiddenCG", 225);
        cg_nb->enabled = true;
        cg_nb->owner_go = noblock_go;
        cg_nb->canvas_alpha = 0.0f;
        cg_nb->canvas_alpha_touched = true;
        cg_nb->canvas_interactable = true;
        cg_nb->canvas_blocks_raycasts = false;
        auto* btn_nb = alloc_comp("HiddenButton", 114);
        btn_nb->enabled = true;
        btn_nb->owner_go = noblock_go;
        btn_nb->is_button = true;
        noblock_go->components.push_back(cg_nb);
        noblock_go->components.push_back(btn_nb);

        // 3. Disabled nested Canvas: neither drawn nor clickable.
        auto [dis_go, dis_tr] =
            mk_rt_go("DisabledFloor", root_tr, {0, 1}, {0, 1}, {700, -100}, {200, 100}, {0, 1});
        (void)dis_tr;
        auto* dis_cv = alloc_comp("DisabledCanvas", 223);
        dis_cv->enabled = false;
        dis_cv->owner_go = dis_go;
        auto* btn_dis = alloc_comp("DisabledButton", 114);
        btn_dis->enabled = true;
        btn_dis->owner_go = dis_go;
        btn_dis->is_button = true;
        dis_go->components.push_back(dis_cv);
        dis_go->components.push_back(btn_dis);

        // 4. Visible graphic with negative local_scale.x = -1: mirrors rect & flips UV.width < 0.
        auto [mir_go, mir_tr] = mk_rt_go("MirroredImg", root_tr, {0, 1}, {0, 1}, {300, -300},
                                         {150, 90}, {0, 1}, {-1.0f, 1.0f, 1.0f});
        (void)mir_tr;
        auto* mir_gfx = alloc_comp("MirroredGraphic", 114);
        mir_gfx->enabled = true;
        mir_gfx->owner_go = mir_go;
        mir_gfx->ui_has_graphic = true;
        mir_gfx->ui_raycast_target = false;
        mir_go->components.push_back(mir_gfx);

        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg);
        QuadCountingBackend backend;
        std::vector<proscenia::UiHitEntry> hits;
        const auto stats =
            renderer.render_frame(backend, host, 1280.0f, 720.0f, 1280u, 720u, 1, 16, hits);

        // Only MirroredImg draws (FocusBtn is alpha=0, HiddenPanelBtn & DisabledFloor culled).
        PROSCENIA_EXPECT(stats.ui_quads == 1u);
        PROSCENIA_EXPECT(backend.quads.size() == 1u);
        if (backend.quads.size() == 1u) {
            PROSCENIA_EXPECT(backend.quads[0].uv.width < 0.0f);
            // At 1280x720 (ui_scale = 720/1080 = 2/3): pivot x = 300*2/3 = 200, w = 150*2/3 = 100
            // -> mirrored across x=200 to [100..200].
            PROSCENIA_EXPECT(std::fabs(backend.quads[0].rect.x - 100.0f) < 1.0f);
            PROSCENIA_EXPECT(std::fabs(backend.quads[0].rect.width - 100.0f) < 1.0f);
        }
        PROSCENIA_EXPECT(stats.ui_buttons == 1u);

        const auto hit_focus = proscenia::resolve_ui_click_target(hits, 100.0f, 100.0f);
        PROSCENIA_EXPECT(hit_focus.hit && !hit_focus.blocked &&
                         hit_focus.primary_comp == btn_comp);
        const auto hit_hidden = proscenia::resolve_ui_click_target(hits, 300.0f, 100.0f);
        PROSCENIA_EXPECT(!hit_hidden.hit);
        const auto hit_dis = proscenia::resolve_ui_click_target(hits, 500.0f, 100.0f);
        PROSCENIA_EXPECT(!hit_dis.hit);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.ui_negative_local_scale_mirroring", [] {
        // Basis: public Unity RectTransform pivot + negative Transform.localScale mirroring.
        const proscenia::Rect parent{0.0f, 0.0f, 400.0f, 200.0f};
        // Asymmetric pivot (0, 1) = top-left: rect [100..140, 20..50], ls=(-1, 1) flips X across x=100 -> [60..100].
        const auto fx = proscenia::apply_ui_rect_local_scale(
            {100.0f, 20.0f, 40.0f, 30.0f}, parent, {0.0f, 1.0f}, {-1.0f, 1.0f, 1.0f}, false, false);
        PROSCENIA_EXPECT(fx.flip_x && !fx.flip_y);
        PROSCENIA_EXPECT(std::fabs(fx.rect.x - 60.0f) < 1e-3f);
        PROSCENIA_EXPECT(std::fabs(fx.rect.y - 20.0f) < 1e-3f);
        PROSCENIA_EXPECT(std::fabs(fx.rect.width - 40.0f) < 1e-3f);
        PROSCENIA_EXPECT(std::fabs(fx.rect.height - 30.0f) < 1e-3f);

        // Negative Y scale (-2) around Unity bottom pivot (pivot.y=0 -> bottom edge y=50):
        // height doubles to 60 and flips below y=50 -> [50..110].
        const auto fy = proscenia::apply_ui_rect_local_scale(
            {100.0f, 20.0f, 40.0f, 30.0f}, parent, {0.5f, 0.0f}, {1.0f, -2.0f, 1.0f}, false, false);
        PROSCENIA_EXPECT(!fy.flip_x && fy.flip_y);
        PROSCENIA_EXPECT(std::fabs(fy.rect.x - 100.0f) < 1e-3f);
        PROSCENIA_EXPECT(std::fabs(fy.rect.y - 50.0f) < 1e-3f);
        PROSCENIA_EXPECT(std::fabs(fy.rect.height - 60.0f) < 1e-3f);

        // Parent horizontally mirrored (parent=[-100..0], child unflipped at [-100..-80]):
        // positive child reflects to [-20..0] with flip_x=true; negative child cancels flip_x.
        const proscenia::Rect mparent{-100.0f, 0.0f, 100.0f, 100.0f};
        const auto ch_pos = proscenia::apply_ui_rect_local_scale(
            {-100.0f, 10.0f, 20.0f, 20.0f}, mparent, {0.0f, 1.0f}, {1.0f, 1.0f, 1.0f}, true, false);
        PROSCENIA_EXPECT(ch_pos.flip_x && !ch_pos.flip_y);
        PROSCENIA_EXPECT(std::fabs(ch_pos.rect.x - (-20.0f)) < 1e-3f);
        const auto ch_neg = proscenia::apply_ui_rect_local_scale(
            {-100.0f, 10.0f, 20.0f, 20.0f}, mparent, {0.0f, 1.0f}, {-1.0f, 1.0f, 1.0f}, true,
            false);
        PROSCENIA_EXPECT(!ch_neg.flip_x && !ch_neg.flip_y);
        PROSCENIA_EXPECT(std::fabs(ch_neg.rect.x - 0.0f) < 1e-3f);

        // UV flip helper + 9-slice mirrored borders.
        const auto uv_f = proscenia::apply_ui_uv_flip({0.25f, 0.1f, 0.5f, 0.4f}, true, true);
        PROSCENIA_EXPECT(std::fabs(uv_f.x - 0.75f) < 1e-4f);
        PROSCENIA_EXPECT(std::fabs(uv_f.width - (-0.5f)) < 1e-4f);
        PROSCENIA_EXPECT(std::fabs(uv_f.y - 0.5f) < 1e-4f);
        PROSCENIA_EXPECT(std::fabs(uv_f.height - (-0.4f)) < 1e-4f);

        std::vector<proscenia::UiQuadItem> ns;
        proscenia::append_nine_slice_quads(ns, 1u, {0.0f, 0.0f, 100.0f, 50.0f},
                                           {0.0f, 0.0f, 64.0f, 64.0f}, {10.0f, 0.0f, 20.0f, 0.0f},
                                           64u, 64u, 1.0f, {1, 1, 1, 1}, 1.0f, 0.0f, true, false);
        PROSCENIA_EXPECT(ns.size() == 3u);
        if (ns.size() == 3u) {
            // Original left border (width 10) mirrors to right edge [90..100] with negative UV width.
            PROSCENIA_EXPECT(std::fabs(ns[0].screen_rect.x - 90.0f) < 1e-3f);
            PROSCENIA_EXPECT(std::fabs(ns[0].screen_rect.width - 10.0f) < 1e-3f);
            PROSCENIA_EXPECT(ns[0].uv.width < 0.0f);
            // Original right border (width 20) mirrors to left edge [0..20].
            PROSCENIA_EXPECT(std::fabs(ns[2].screen_rect.x - 0.0f) < 1e-3f);
            PROSCENIA_EXPECT(std::fabs(ns[2].screen_rect.width - 20.0f) < 1e-3f);
        }
    });

    proscenia::test::register_test("engine.tmp_sprite_tag_rich_text_and_masked_ui_quads", [] {
        // TMP <sprite name="X"> short printable glyph fallback (e.g. countdown timers).
        const std::string raw =
            "<sprite name=\"1\"><sprite name=\"1\"><sprite name=\":\">"
            "<sprite=\"Numbers\" name=\"5\"><sprite name=\"9\"><sprite name=\"long_icon\">";
        PROSCENIA_EXPECT(proscenia::strip_rich_text_tags(raw) == "11:59");
        const auto rta = proscenia::parse_rich_text_alpha(raw);
        PROSCENIA_EXPECT(rta.clean == "11:59");
        PROSCENIA_EXPECT(rta.char_alpha.size() == 5u);
        PROSCENIA_EXPECT(rta.char_color.size() == 5u);
        PROSCENIA_EXPECT(rta.char_size.size() == 5u);

        // Masked UiQuadItem routes through draw_indexed_triangles_ex preserving mask_texture.
        class MaskCaptureBackend final : public proscenia::RenderBackend {
        public:
            int quad_calls = 0;
            int ex_calls = 0;
            proscenia::TextureHandle last_mask = proscenia::kNullTextureHandle;
            proscenia::TextureHandle last_tex = proscenia::kNullTextureHandle;

            std::string_view name() const noexcept override { return "MaskCapture"; }
            proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t, uint32_t, std::span<const uint8_t>) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(1u);
            }
            void destroy_texture(proscenia::TextureHandle) override {}
            void begin_frame(const proscenia::FrameClearParams&) override {}
            void draw_quad(const proscenia::QuadDrawCmd&) override { ++quad_calls; }
            void draw_indexed_triangles_ex(proscenia::TextureHandle tex,
                                           std::span<const proscenia::Vertex2D> verts,
                                           std::span<const uint32_t> indices,
                                           const proscenia::Draw2DOptions& opts) override {
                if (verts.size() == 4u && indices.size() == 6u) {
                    ++ex_calls;
                    last_tex = tex;
                    last_mask = opts.mask_texture;
                }
            }
            void end_frame() override {}
            void shutdown() override {}
        };
        MaskCaptureBackend mb;
        std::vector<proscenia::UiQuadItem> items;
        items.push_back(proscenia::UiQuadItem{10u, {0.0f, 0.0f, 100.0f, 50.0f},
                                              {0.0f, 0.0f, 1.0f, 1.0f}, {1, 1, 1, 1}, 1.0f, 0.0f,
                                              proscenia::kNullTextureHandle});
        items.push_back(proscenia::UiQuadItem{20u, {0.0f, 0.0f, 200.0f, 100.0f},
                                              {0.0f, 0.0f, 1.0f, 1.0f}, {1, 1, 1, 1}, 1.0f, 0.0f,
                                              77u});
        proscenia::submit_ui_quads(mb, items);
        PROSCENIA_EXPECT(mb.quad_calls == 1);
        PROSCENIA_EXPECT(mb.ex_calls == 1);
        PROSCENIA_EXPECT(mb.last_tex == 20u);
        PROSCENIA_EXPECT(mb.last_mask == 77u);
    });

    proscenia::test::register_test("engine.court_polish_tone_lighting_subdiv_and_rt_supersample", [] {
        // 1. Tone LUT curve summarization & _ToneIntensity blending.
        std::vector<uint8_t> id_lut(64u * 4u, 255u);
        std::vector<uint8_t> dim_lut(64u * 4u, 255u);
        for (uint32_t x = 0; x < 64u; ++x) {
            const float u = static_cast<float>(x) / 63.0f;
            const uint8_t iv = static_cast<uint8_t>(std::round(u * 255.0f));
            id_lut[x * 4u + 0u] = iv;
            id_lut[x * 4u + 1u] = iv;
            id_lut[x * 4u + 2u] = iv;
            dim_lut[x * 4u + 0u] = static_cast<uint8_t>(std::round(u * 0.55f * 255.0f));
            dim_lut[x * 4u + 1u] = static_cast<uint8_t>(std::round(u * 0.50f * 255.0f));
            dim_lut[x * 4u + 2u] = static_cast<uint8_t>(std::round(u * 0.65f * 255.0f));
        }
        const auto id_rgb = proscenia::compute_tone_lut_tint_from_rgba(id_lut, 64u, 1u);
        PROSCENIA_EXPECT(std::fabs(id_rgb.r - 1.0f) < 0.03f);
        PROSCENIA_EXPECT(std::fabs(id_rgb.g - 1.0f) < 0.03f);
        PROSCENIA_EXPECT(std::fabs(id_rgb.b - 1.0f) < 0.03f);
        const auto dim_rgb = proscenia::compute_tone_lut_tint_from_rgba(dim_lut, 64u, 1u);
        PROSCENIA_EXPECT(std::fabs(dim_rgb.r - 0.55f) < 0.04f);
        PROSCENIA_EXPECT(std::fabs(dim_rgb.g - 0.50f) < 0.04f);
        PROSCENIA_EXPECT(std::fabs(dim_rgb.b - 0.65f) < 0.04f);

        const auto toned_0 =
            proscenia::apply_tone_intensity({1.0f, 1.0f, 1.0f, 0.8f}, 0.0f, dim_rgb);
        PROSCENIA_EXPECT(std::fabs(toned_0.r - 1.0f) < 1e-4f);
        PROSCENIA_EXPECT(std::fabs(toned_0.a - 0.8f) < 1e-4f);
        const auto toned_half =
            proscenia::apply_tone_intensity({1.0f, 1.0f, 1.0f, 0.8f}, 0.5f, {0.5f, 0.4f, 0.6f, 1.0f});
        PROSCENIA_EXPECT(std::fabs(toned_half.r - 0.75f) < 1e-4f);
        PROSCENIA_EXPECT(std::fabs(toned_half.g - 0.70f) < 1e-4f);
        PROSCENIA_EXPECT(std::fabs(toned_half.b - 0.80f) < 1e-4f);
        PROSCENIA_EXPECT(std::fabs(toned_half.a - 0.8f) < 1e-4f);

        // 2. 3D perspective URP Lit shading driven by active Light components.
        std::vector<proscenia::SceneLightInfo> lights;
        const auto unlit_default =
            proscenia::evaluate_persp_lit_shading({0, 0, 0}, {0, 1, 0}, 1u, lights);
        PROSCENIA_EXPECT(std::fabs(unlit_default.r - 1.0f) < 1e-4f &&
                         std::fabs(unlit_default.g - 1.0f) < 1e-4f &&
                         std::fabs(unlit_default.b - 1.0f) < 1e-4f);

        proscenia::SceneLightInfo spot{};
        spot.type = 0; // Spot
        spot.position = {0.0f, 30.0f, 0.0f};
        spot.direction = {0.0f, -1.0f, 0.0f};
        spot.color = {1.0f, 0.92f, 0.85f, 1.0f};
        spot.intensity = 1.2f;
        spot.range = 40.0f;
        spot.spot_angle_deg = 60.0f;
        spot.inner_spot_angle_deg = 30.0f;
        spot.culling_mask = 1;
        lights.push_back(spot);

        // Non-matching layer stays unmodified (1,1,1,1).
        const auto other_layer =
            proscenia::evaluate_persp_lit_shading({0, 0, 0}, {0, 1, 0}, 2u, lights);
        PROSCENIA_EXPECT(std::fabs(other_layer.r - 1.0f) < 1e-4f);

        // Surface directly beneath spotlight is brighter than a far off-axis wall vertex.
        const auto center_lit =
            proscenia::evaluate_persp_lit_shading({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, 1u, lights);
        const auto far_lit =
            proscenia::evaluate_persp_lit_shading({40.0f, -5.0f, 0.0f}, {-1.0f, 0.0f, 0.0f}, 1u, lights);
        PROSCENIA_EXPECT(center_lit.r > far_lit.r + 0.05f);
        PROSCENIA_EXPECT(center_lit.r <= 1.0f && far_lit.r >= 0.4f);

        // 3. Large perspective triangle subdivision steps.
        PROSCENIA_EXPECT(proscenia::compute_persp_subdiv_steps(2.0) == 1u);
        PROSCENIA_EXPECT(proscenia::compute_persp_subdiv_steps(3.5) == 1u);
        PROSCENIA_EXPECT(proscenia::compute_persp_subdiv_steps(15.0) == 5u);
        PROSCENIA_EXPECT(proscenia::compute_persp_subdiv_steps(86.3) == 24u);

        // 4. Live Camera.targetTexture Retina supersampling.
        uint32_t rw = 0u, rh = 0u;
        proscenia::compute_supersampled_rt_size(1280, 720, 2560u, 1440u, 4096u, rw, rh);
        PROSCENIA_EXPECT(rw == 2560u && rh == 1440u);
        // Non-matching portrait aspect (layered character RT) is never altered.
        proscenia::compute_supersampled_rt_size(1500, 3000, 2560u, 1440u, 4096u, rw, rh);
        PROSCENIA_EXPECT(rw == 1500u && rh == 3000u);
        // Small thumbnail RT is never blown up.
        proscenia::compute_supersampled_rt_size(320, 180, 2560u, 1440u, 4096u, rw, rh);
        PROSCENIA_EXPECT(rw == 320u && rh == 180u);
        // Respects max_rt_dim cap.
        proscenia::compute_supersampled_rt_size(1280, 720, 2560u, 1440u, 1920u, rw, rh);
        PROSCENIA_EXPECT(rw == 1920u && rh == 1440u);
    });

    proscenia::test::register_test("engine.camera_to_rt_thumbnail_perspective_and_rt_canvas", [] {
        // Verifies Camera.Render() -> RenderTexture compositing for 3D perspective stage cameras
        // displayed via ScreenSpaceCamera RawImage + custom polygon Mask (Witch Trial thumbnail
        // path), while excluding ScreenSpaceOverlay and disabled canvases.
        // Basis: public Unity Camera.Render(), Canvas.renderMode, Canvas.worldCamera, Mask docs.
        class SoftwareOffscreenBackend final : public proscenia::RenderBackend {
        public:
            struct Surface {
                uint32_t w = 0u;
                uint32_t h = 0u;
                bool single_channel = false;
                std::vector<uint8_t> rgba;
            };
            std::unordered_map<proscenia::TextureHandle, Surface> surfaces;
            proscenia::TextureHandle next_handle = 1u;
            bool in_offscreen = false;
            proscenia::TextureHandle active_target = proscenia::kNullTextureHandle;
            Surface scratch_offscreen{};
            int nested_rt_inside_offscreen = 0;
            int non_null_scissor_inside_offscreen = 0;

            std::string_view name() const noexcept override { return "SoftwareOffscreen"; }
            proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t w, uint32_t h, std::span<const uint8_t> pixels) override {
                const proscenia::TextureHandle hnd = next_handle++;
                surfaces[hnd] =
                    Surface{w, h, false, std::vector<uint8_t>(pixels.begin(), pixels.end())};
                return proscenia::Result<proscenia::TextureHandle>::ok(hnd);
            }
            proscenia::Result<proscenia::TextureHandle> create_render_target(
                uint32_t w, uint32_t h, bool single_channel) override {
                const proscenia::TextureHandle hnd = next_handle++;
                surfaces[hnd] = Surface{w, h, single_channel,
                                        std::vector<uint8_t>(static_cast<size_t>(w) * h * 4u, 0u)};
                return proscenia::Result<proscenia::TextureHandle>::ok(hnd);
            }
            void destroy_texture(proscenia::TextureHandle hnd) override { surfaces.erase(hnd); }
            void begin_frame(const proscenia::FrameClearParams&) override {}
            void end_frame() override {}
            void shutdown() override {}

            bool begin_render_target(proscenia::TextureHandle, bool,
                                     const proscenia::Color&) override {
                if (in_offscreen) ++nested_rt_inside_offscreen;
                return false;
            }
            void set_scissor_rect(const proscenia::Rect* r) override {
                if (in_offscreen && r != nullptr) ++non_null_scissor_inside_offscreen;
            }
            bool begin_offscreen_frame(uint32_t w, uint32_t h,
                                       const proscenia::Color& clear) override {
                in_offscreen = true;
                active_target = proscenia::kNullTextureHandle;
                scratch_offscreen = Surface{w, h, false, {}};
                fill_surface(scratch_offscreen, clear);
                return true;
            }
            bool end_offscreen_frame_readback(std::vector<uint8_t>& out_rgba) override {
                if (!in_offscreen) return false;
                out_rgba = scratch_offscreen.rgba;
                in_offscreen = false;
                return true;
            }
            bool begin_offscreen_render_target(proscenia::TextureHandle target,
                                               const proscenia::Color& clear) override {
                auto it = surfaces.find(target);
                if (it == surfaces.end()) return false;
                in_offscreen = true;
                active_target = target;
                fill_surface(it->second, clear);
                return true;
            }
            bool end_offscreen_render_target() override {
                if (!in_offscreen || active_target == proscenia::kNullTextureHandle) return false;
                in_offscreen = false;
                active_target = proscenia::kNullTextureHandle;
                return true;
            }

            void draw_quad(const proscenia::QuadDrawCmd& cmd) override {
                const float x0 = cmd.rect.x, y0 = cmd.rect.y;
                const float x1 = x0 + cmd.rect.width, y1 = y0 + cmd.rect.height;
                const float u0 = cmd.uv.x, v0 = cmd.uv.y;
                const float u1 = u0 + cmd.uv.width, v1 = v0 + cmd.uv.height;
                const std::array<proscenia::Vertex2D, 4> verts{{
                    {x0, y0, u0, v0, cmd.tint},
                    {x1, y0, u1, v0, cmd.tint},
                    {x1, y1, u1, v1, cmd.tint},
                    {x0, y1, u0, v1, cmd.tint},
                }};
                static constexpr std::array<uint32_t, 6> idx{0u, 1u, 2u, 0u, 2u, 3u};
                proscenia::Draw2DOptions opts{};
                draw_indexed_triangles_ex(cmd.texture, verts, idx, opts);
            }

            void draw_indexed_triangles_ex(proscenia::TextureHandle tex,
                                           std::span<const proscenia::Vertex2D> verts,
                                           std::span<const uint32_t> indices,
                                           const proscenia::Draw2DOptions& opts) override {
                if (!in_offscreen) return;
                Surface* dst = (active_target != proscenia::kNullTextureHandle)
                                   ? &surfaces[active_target]
                                   : &scratch_offscreen;
                const Surface* src =
                    (tex != proscenia::kNullTextureHandle && surfaces.contains(tex))
                        ? &surfaces[tex]
                        : nullptr;
                const Surface* mask = (opts.mask_texture != proscenia::kNullTextureHandle &&
                                       surfaces.contains(opts.mask_texture))
                                          ? &surfaces[opts.mask_texture]
                                          : nullptr;
                auto edge = [](float ax, float ay, float bx, float by, float px, float py) {
                    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
                };
                for (size_t i = 0; i + 2u < indices.size(); i += 3u) {
                    const auto& a = verts[indices[i]];
                    const auto& b = verts[indices[i + 1u]];
                    const auto& c = verts[indices[i + 2u]];
                    const float area = edge(a.x, a.y, b.x, b.y, c.x, c.y);
                    if (std::fabs(area) < 1e-4f) continue;
                    const int min_x = std::clamp(
                        static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))), 0,
                        static_cast<int>(dst->w) - 1);
                    const int max_x = std::clamp(
                        static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))), 0,
                        static_cast<int>(dst->w) - 1);
                    const int min_y = std::clamp(
                        static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))), 0,
                        static_cast<int>(dst->h) - 1);
                    const int max_y = std::clamp(
                        static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))), 0,
                        static_cast<int>(dst->h) - 1);
                    for (int py = min_y; py <= max_y; ++py) {
                        for (int px = min_x; px <= max_x; ++px) {
                            const float fx = static_cast<float>(px) + 0.5f;
                            const float fy = static_cast<float>(py) + 0.5f;
                            const float w0 = edge(b.x, b.y, c.x, c.y, fx, fy) / area;
                            const float w1 = edge(c.x, c.y, a.x, a.y, fx, fy) / area;
                            const float w2 = edge(a.x, a.y, b.x, b.y, fx, fy) / area;
                            if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;
                            float r = a.color.r * w0 + b.color.r * w1 + c.color.r * w2;
                            float g = a.color.g * w0 + b.color.g * w1 + c.color.g * w2;
                            float bl = a.color.b * w0 + b.color.b * w1 + c.color.b * w2;
                            float al = a.color.a * w0 + b.color.a * w1 + c.color.a * w2;
                            if (src && src->w > 0u && src->h > 0u) {
                                const float u = std::clamp(a.u * w0 + b.u * w1 + c.u * w2, 0.0f, 1.0f);
                                const float v = std::clamp(a.v * w0 + b.v * w1 + c.v * w2, 0.0f, 1.0f);
                                const uint32_t sx = std::min(
                                    src->w - 1u, static_cast<uint32_t>(u * static_cast<float>(src->w)));
                                const uint32_t sy = std::min(
                                    src->h - 1u, static_cast<uint32_t>(v * static_cast<float>(src->h)));
                                const size_t so = (static_cast<size_t>(sy) * src->w + sx) * 4u;
                                r *= static_cast<float>(src->rgba[so + 0u]) / 255.0f;
                                g *= static_cast<float>(src->rgba[so + 1u]) / 255.0f;
                                bl *= static_cast<float>(src->rgba[so + 2u]) / 255.0f;
                                al *= static_cast<float>(src->rgba[so + 3u]) / 255.0f;
                            }
                            if (mask && mask->w > 0u && mask->h > 0u) {
                                const uint32_t mx = std::min(
                                    mask->w - 1u,
                                    static_cast<uint32_t>(fx / static_cast<float>(dst->w) *
                                                          static_cast<float>(mask->w)));
                                const uint32_t my = std::min(
                                    mask->h - 1u,
                                    static_cast<uint32_t>(fy / static_cast<float>(dst->h) *
                                                          static_cast<float>(mask->h)));
                                const size_t mo = (static_cast<size_t>(my) * mask->w + mx) * 4u;
                                const float mv = static_cast<float>(mask->rgba[mo]) / 255.0f;
                                al *= opts.invert_mask ? (1.0f - mv) : mv;
                            }
                            const size_t doff =
                                (static_cast<size_t>(py) * dst->w + static_cast<size_t>(px)) * 4u;
                            if (dst->single_channel) {
                                const uint8_t v8 = static_cast<uint8_t>(
                                    std::clamp(al * 255.0f, 0.0f, 255.0f));
                                dst->rgba[doff + 0u] = v8;
                                dst->rgba[doff + 1u] = v8;
                                dst->rgba[doff + 2u] = v8;
                                dst->rgba[doff + 3u] = v8;
                            } else {
                                const float dr = static_cast<float>(dst->rgba[doff + 0u]) / 255.0f;
                                const float dg = static_cast<float>(dst->rgba[doff + 1u]) / 255.0f;
                                const float db = static_cast<float>(dst->rgba[doff + 2u]) / 255.0f;
                                const float oa = std::clamp(al, 0.0f, 1.0f);
                                const float or_ = r * oa + dr * (1.0f - oa);
                                const float og = g * oa + dg * (1.0f - oa);
                                const float ob = bl * oa + db * (1.0f - oa);
                                dst->rgba[doff + 0u] = static_cast<uint8_t>(std::clamp(or_ * 255.0f, 0.0f, 255.0f));
                                dst->rgba[doff + 1u] = static_cast<uint8_t>(std::clamp(og * 255.0f, 0.0f, 255.0f));
                                dst->rgba[doff + 2u] = static_cast<uint8_t>(std::clamp(ob * 255.0f, 0.0f, 255.0f));
                                dst->rgba[doff + 3u] = 255u;
                            }
                        }
                    }
                }
            }

        private:
            static void fill_surface(Surface& s, const proscenia::Color& c) {
                s.rgba.resize(static_cast<size_t>(s.w) * s.h * 4u);
                const uint8_t r = static_cast<uint8_t>(std::clamp(c.r * 255.0f, 0.0f, 255.0f));
                const uint8_t g = static_cast<uint8_t>(std::clamp(c.g * 255.0f, 0.0f, 255.0f));
                const uint8_t b = static_cast<uint8_t>(std::clamp(c.b * 255.0f, 0.0f, 255.0f));
                const uint8_t a = static_cast<uint8_t>(std::clamp(c.a * 255.0f, 0.0f, 255.0f));
                for (size_t i = 0; i < s.rgba.size(); i += 4u) {
                    s.rgba[i + 0u] = r;
                    s.rgba[i + 1u] = g;
                    s.rgba[i + 2u] = b;
                    s.rgba[i + 3u] = a;
                }
            }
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

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        proscenia_vm_object_t next_obj = 9700u;
        auto spawn_go = [&](const char* nm) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t ga[2]{};
            ga[0].kind = PROSCENIA_VAL_OBJECT;
            ga[0].as.obj = next_obj++;
            ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            ga[1].as.utf8 = {nm, std::strlen(nm)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };
        auto alloc_obj = [&](const char* nm, int32_t cid) -> proscenia::NativeAssetObject* {
            auto* g = spawn_go(nm);
            auto* n = bridge.find_native_mut(g->transform);
            n->class_id = cid;
            n->name_utf8 = nm;
            n->owner_go = nullptr;
            g->active_self = false;
            return n;
        };
        auto mk_ui_go = [&](const char* name, proscenia::NativeAssetObject* parent_tr,
                            uint32_t layer) {
            auto* go = spawn_go(name);
            go->active_self = true;
            go->layer = layer;
            auto* rt = bridge.find_native_mut(go->transform);
            rt->class_id = 224;
            rt->owner_go = go;
            rt->anchor_min = {0.0f, 0.0f};
            rt->anchor_max = {1.0f, 1.0f};
            rt->pivot = {0.5f, 0.5f};
            rt->anchored_position = {0.0f, 0.0f};
            rt->size_delta = {0.0f, 0.0f};
            rt->local_scale = {1.0f, 1.0f, 1.0f};
            rt->parent = parent_tr;
            if (parent_tr) parent_tr->children.push_back(rt);
            return std::pair{go, rt};
        };

        // RenderTextures: stage_rt (3D courtroom target) + thumb_rt (save slot thumbnail).
        auto* stage_rt = alloc_obj("RenderTexture_1", 84);
        stage_rt->rt_width = 64;
        stage_rt->rt_height = 36;
        auto* thumb_rt = alloc_obj("SaveThumbRT", 84);
        thumb_rt->rt_width = 64;
        thumb_rt->rt_height = 36;

        // 3D perspective stage camera at z = -5 looking down +Z into stage_rt.
        auto* stage_cam_go = spawn_go("StageCamera");
        stage_cam_go->active_self = true;
        stage_cam_go->layer = 0;
        auto* stage_cam_tr = bridge.find_native_mut(stage_cam_go->transform);
        stage_cam_tr->local_position = {0.0f, 0.0f, -5.0f};
        auto* stage_cam = alloc_obj("StageCameraComp", 20);
        stage_cam->owner_go = stage_cam_go;
        stage_cam->enabled = true;
        stage_cam->cam_ortho = false;
        stage_cam->cam_fov = 60.0f;
        stage_cam->cam_near = 0.1f;
        stage_cam->cam_far = 100.0f;
        stage_cam->cam_culling_mask = 1;
        stage_cam->cam_clear_flags = 2;
        stage_cam->cam_bg_color = {0.0f, 0.0f, 0.0f, 1.0f};
        stage_cam->cam_target_texture = stage_rt;
        stage_cam_go->components.push_back(stage_cam);

        // 3D coral wall quad at z = 0 seen only by the perspective stage camera.
        auto* court_go = spawn_go("CourtWall");
        court_go->active_self = true;
        court_go->layer = 0;
        auto* court_tr = bridge.find_native_mut(court_go->transform);
        court_tr->local_position = {0.0f, 0.0f, 0.0f};
        auto* court_sr = alloc_obj("CourtSR", 212);
        court_sr->owner_go = court_go;
        court_sr->enabled = true;
        court_sr->renderer_enabled = true;
        court_sr->sr_builtin_white_sprite = true;
        court_sr->sr_has_size = true;
        court_sr->sr_size = {12.0f, 8.0f};
        court_sr->sr_color = {0.9f, 0.25f, 0.4f, 1.0f};
        court_go->components.push_back(court_sr);

        // Main orthographic camera (Default + UI layers = 0x21) placed away from the 3D court.
        auto* main_cam_go = spawn_go("MainCamera");
        main_cam_go->active_self = true;
        auto* main_cam_tr = bridge.find_native_mut(main_cam_go->transform);
        main_cam_tr->local_position = {100.0f, 100.0f, -10.0f};
        auto* main_cam = alloc_obj("MainCameraComp", 20);
        main_cam->owner_go = main_cam_go;
        main_cam->enabled = true;
        main_cam->cam_ortho = true;
        main_cam->cam_ortho_size = 5.0f;
        main_cam->cam_culling_mask = 0x21; // Default (bit 0) + UI (bit 5)
        main_cam->cam_clear_flags = 2;
        main_cam->cam_bg_color = {0.0f, 0.0f, 0.0f, 1.0f};
        main_cam_go->components.push_back(main_cam);

        // ScreenCanvas (ScreenSpaceCamera bound to MainCamera) with left-half polygon Mask + RawImage(stage_rt).
        auto [screen_cv_go, screen_cv_tr] = mk_ui_go("ScreenCanvas", nullptr, 5u);
        auto* screen_cv = alloc_obj("ScreenCanvasComp", 223);
        screen_cv->owner_go = screen_cv_go;
        screen_cv->enabled = true;
        screen_cv->canvas_render_mode = 1; // ScreenSpaceCamera
        screen_cv->canvas_world_camera = main_cam;
        screen_cv->canvas_sorting_order = -1;
        auto* screen_scaler = alloc_obj("ScreenCanvasScaler", 114);
        screen_scaler->owner_go = screen_cv_go;
        screen_scaler->enabled = true;
        screen_scaler->canvas_scale_mode = 1; // ScaleWithScreenSize
        screen_scaler->canvas_ref_resolution = {64.0f, 36.0f};
        screen_cv_go->components.push_back(screen_cv);
        screen_cv_go->components.push_back(screen_scaler);

        auto [mask_go, mask_tr] = mk_ui_go("Mask", screen_cv_tr, 5u);
        auto* mask_cr = alloc_obj("MaskCR", 222);
        mask_cr->owner_go = mask_go;
        // Left-half custom polygon in pivot-centered canvas coords ([-32..0] x [-18..18]).
        mask_cr->cr_mesh_positions = {
            {-32.0f, -18.0f, 0.0f}, {0.0f, -18.0f, 0.0f}, {0.0f, 18.0f, 0.0f}, {-32.0f, 18.0f, 0.0f}};
        mask_cr->cr_mesh_indices = {0u, 1u, 2u, 0u, 2u, 3u};
        auto* mask_comp = alloc_obj("MaskComp", 114);
        mask_comp->owner_go = mask_go;
        mask_comp->enabled = true;
        mask_comp->ui_has_mask = true;
        mask_comp->ui_show_mask_graphic = false;
        mask_go->components.push_back(mask_cr);
        mask_go->components.push_back(mask_comp);

        auto [raw_go, raw_tr] = mk_ui_go("RenderTexture", mask_tr, 5u);
        (void)raw_tr;
        auto* raw_img = alloc_obj("RawImgComp", 114);
        raw_img->owner_go = raw_go;
        raw_img->enabled = true;
        raw_img->ui_has_graphic = true;
        raw_img->ui_is_raw_image = true;
        raw_img->ui_texture = stage_rt;
        raw_img->ui_color = {1.0f, 1.0f, 1.0f, 1.0f};
        raw_go->components.push_back(raw_img);

        // ScreenSpaceOverlay canvas (bright green): MUST NOT leak into Camera.Render().
        auto [ov_go, ov_tr] = mk_ui_go("OverlayCanvas", nullptr, 5u);
        (void)ov_tr;
        auto* ov_cv = alloc_obj("OverlayCanvasComp", 223);
        ov_cv->owner_go = ov_go;
        ov_cv->enabled = true;
        ov_cv->canvas_render_mode = 0; // ScreenSpaceOverlay
        ov_cv->canvas_sorting_order = 50;
        auto* ov_img = alloc_obj("OverlayImg", 114);
        ov_img->owner_go = ov_go;
        ov_img->enabled = true;
        ov_img->ui_has_graphic = true;
        ov_img->ui_color = {0.0f, 1.0f, 0.0f, 1.0f};
        ov_go->components.push_back(ov_cv);
        ov_go->components.push_back(ov_img);

        // Disabled ScreenSpaceCamera canvas (bright yellow): MUST NOT leak into Camera.Render().
        auto [dis_go, dis_tr] = mk_ui_go("HiddenSaveUI", nullptr, 5u);
        (void)dis_tr;
        auto* dis_cv = alloc_obj("HiddenSaveUIComp", 223);
        dis_cv->owner_go = dis_go;
        dis_cv->enabled = false;
        dis_cv->canvas_render_mode = 1;
        dis_cv->canvas_world_camera = main_cam;
        dis_cv->canvas_sorting_order = 60;
        auto* dis_img = alloc_obj("HiddenSaveImg", 114);
        dis_img->owner_go = dis_go;
        dis_img->enabled = true;
        dis_img->ui_has_graphic = true;
        dis_img->ui_color = {1.0f, 1.0f, 0.0f, 1.0f};
        dis_go->components.push_back(dis_cv);
        dis_go->components.push_back(dis_img);

        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg);
        SoftwareOffscreenBackend backend;

        PROSCENIA_EXPECT(renderer.render_camera_to_rt(backend, nullptr, *main_cam, *thumb_rt, 1));
        PROSCENIA_EXPECT(thumb_rt->runtime_rgba.size() == 64u * 36u * 4u);
        PROSCENIA_EXPECT(backend.nested_rt_inside_offscreen == 0);
        PROSCENIA_EXPECT(backend.non_null_scissor_inside_offscreen == 0);

        auto px_at = [&](uint32_t x, uint32_t y) -> std::array<uint8_t, 4> {
            const size_t o = (static_cast<size_t>(y) * 64u + x) * 4u;
            return {thumb_rt->runtime_rgba[o + 0u], thumb_rt->runtime_rgba[o + 1u],
                    thumb_rt->runtime_rgba[o + 2u], thumb_rt->runtime_rgba[o + 3u]};
        };
        // Left-half pixel (inside polygon mask): shows coral 3D perspective stage RT.
        const auto left_px = px_at(16u, 18u);
        PROSCENIA_EXPECT(left_px[0] > 180u && left_px[1] < 100u && left_px[2] > 70u);
        // Right-half pixel (outside polygon mask): stays cleared black (no overlay/disabled leak).
        const auto right_px = px_at(48u, 18u);
        PROSCENIA_EXPECT(right_px[0] < 10u && right_px[1] < 10u && right_px[2] < 10u);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.sprite_renderer_additive_glow_and_sprite_mask", [] {
        // 1. Verify probe_shader_metadata extracts Shader Graphs name and rtBlend0 blend mode.
        {
            std::vector<uint8_t> sh;
            auto push_str = [&](std::string_view s) {
                e_u32_le(sh, static_cast<uint32_t>(s.size()));
                for (char c : s) sh.push_back(static_cast<uint8_t>(c));
                while ((sh.size() & 3u) != 0u) sh.push_back(0u);
            };
            auto push_f32 = [&](float f) {
                uint32_t u = 0u;
                std::memcpy(&u, &f, 4u);
                e_u32_le(sh, u);
            };
            auto push_rt_blend = [&](float src, float dst, float srcA, float dstA, float op,
                                     float opA, float mask) {
                const float vals[7]{src, dst, srcA, dstA, op, opA, mask};
                for (float v : vals) {
                    push_f32(v);
                    push_str("<noninit>"); // Unity 6 SerializedShaderFloatValue.name
                }
            };
            push_str(""); // Unity 2019+/6000 empty top-level m_Name
            push_str("Universal Forward");
            // rtBlend[0]: Blend DstColor Zero (Multiply)
            push_rt_blend(2.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 15.0f);
            // rtBlend[1]: default Unity state (1, 0, 1, 0, 0, 0, 15)
            push_rt_blend(1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 15.0f);
            push_str("Shader Graphs/Shadow_Fix5");

            const auto sm = proscenia::probe_shader_metadata(sh, false);
            PROSCENIA_EXPECT(sm.name == "Shader Graphs/Shadow_Fix5");
            PROSCENIA_EXPECT(sm.has_explicit_blend);
            PROSCENIA_EXPECT(sm.blend == proscenia::ShaderBlendKind::Multiply);
        }

        // 2. Verify RGB24 luminescence glow SpriteRenderer renders with BlendMode::Additive (so
        //    opaque black (0,0,0) surroundings do not overwrite the background) and that
        //    SpriteRenderer.maskInteraction + Multiply shader clips against SpriteMask R8 RT.
        struct SoftwareSpriteBackend final : public proscenia::RenderBackend {
            struct Tex {
                uint32_t w = 0u;
                uint32_t h = 0u;
                bool is_r8 = false;
                std::vector<uint8_t> rgba;
            };
            struct ExCall {
                proscenia::TextureHandle tex = proscenia::kNullTextureHandle;
                proscenia::BlendMode blend = proscenia::BlendMode::Alpha;
                proscenia::TextureHandle mask = proscenia::kNullTextureHandle;
                bool invert_mask = false;
                proscenia::Color tint{1.0f, 1.0f, 1.0f, 1.0f};
            };
            const uint32_t kW = 64u;
            const uint32_t kH = 64u;
            proscenia::TextureHandle next_tex = 10u;
            proscenia::TextureHandle active_rt = proscenia::kNullTextureHandle;
            std::unordered_map<proscenia::TextureHandle, Tex> texs;
            std::vector<uint8_t> fb = std::vector<uint8_t>(kW * kH * 4u, 0u);
            std::vector<ExCall> ex_calls;
            size_t quad_calls = 0u;

            [[nodiscard]] std::string_view name() const noexcept override { return "sw-sprite"; }
            [[nodiscard]] proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t w, uint32_t h, std::span<const uint8_t> px) override {
                const auto id = next_tex++;
                texs[id] = Tex{w, h, false, std::vector<uint8_t>(px.begin(), px.end())};
                return proscenia::Result<proscenia::TextureHandle>::ok(id);
            }
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_render_target(
                uint32_t w, uint32_t h, bool single_channel) override {
                const auto id = next_tex++;
                texs[id] = Tex{w, h, single_channel, std::vector<uint8_t>(w * h * 4u, 0u)};
                return proscenia::Result<proscenia::TextureHandle>::ok(id);
            }
            void destroy_texture(proscenia::TextureHandle h) override { texs.erase(h); }
            void begin_frame(const proscenia::FrameClearParams&) override {}
            [[nodiscard]] bool begin_render_target(proscenia::TextureHandle target, bool clear,
                                                   const proscenia::Color&) override {
                active_rt = target;
                if (clear) {
                    if (auto it = texs.find(target); it != texs.end()) {
                        std::fill(it->second.rgba.begin(), it->second.rgba.end(), uint8_t{0});
                    }
                }
                return true;
            }
            void end_render_target() override { active_rt = proscenia::kNullTextureHandle; }

            void sample_tex(proscenia::TextureHandle h, float u, float v, float out[4]) const {
                out[0] = out[1] = out[2] = out[3] = 1.0f;
                auto it = texs.find(h);
                if (it == texs.end() || it->second.w == 0u || it->second.h == 0u) return;
                const auto& t = it->second;
                const uint32_t x = static_cast<uint32_t>(
                    std::clamp(u, 0.0f, 0.9999f) * static_cast<float>(t.w));
                const uint32_t y = static_cast<uint32_t>(
                    std::clamp(v, 0.0f, 0.9999f) * static_cast<float>(t.h));
                const size_t o = (static_cast<size_t>(y) * t.w + x) * 4u;
                for (size_t c = 0u; c < 4u; ++c) {
                    out[c] = static_cast<float>(t.rgba[o + c]) / 255.0f;
                }
            }

            void raster_rect(proscenia::TextureHandle tex, float x0, float y0, float x1, float y1,
                             float u0, float v0, float u1, float v1, const proscenia::Color& tint,
                             const proscenia::Draw2DOptions& opts) {
                uint8_t* dst = fb.data();
                uint32_t dw = kW, dh = kH;
                bool is_r8 = false;
                if (active_rt != proscenia::kNullTextureHandle) {
                    auto it = texs.find(active_rt);
                    if (it == texs.end()) return;
                    dst = it->second.rgba.data();
                    dw = it->second.w;
                    dh = it->second.h;
                    is_r8 = it->second.is_r8;
                }
                const int ix0 = std::max(0, static_cast<int>(std::floor(std::min(x0, x1))));
                const int ix1 = std::min(static_cast<int>(dw),
                                         static_cast<int>(std::ceil(std::max(x0, x1))));
                const int iy0 = std::max(0, static_cast<int>(std::floor(std::min(y0, y1))));
                const int iy1 = std::min(static_cast<int>(dh),
                                         static_cast<int>(std::ceil(std::max(y0, y1))));
                const float rw = std::max(1e-4f, x1 - x0);
                const float rh = std::max(1e-4f, y1 - y0);
                for (int y = iy0; y < iy1; ++y) {
                    const float fy = (static_cast<float>(y) + 0.5f - y0) / rh;
                    const float v = v0 + (v1 - v0) * fy;
                    for (int x = ix0; x < ix1; ++x) {
                        const float fx = (static_cast<float>(x) + 0.5f - x0) / rw;
                        const float u = u0 + (u1 - u0) * fx;
                        float s[4]{1.0f, 1.0f, 1.0f, 1.0f};
                        sample_tex(tex, u, v, s);
                        float sr = s[0] * tint.r;
                        float sg = s[1] * tint.g;
                        float sb = s[2] * tint.b;
                        float sa = s[3] * tint.a;
                        if (opts.mask_texture != proscenia::kNullTextureHandle) {
                            float m[4]{1.0f, 1.0f, 1.0f, 1.0f};
                            sample_tex(opts.mask_texture,
                                       (static_cast<float>(x) + 0.5f) / static_cast<float>(dw),
                                       (static_cast<float>(y) + 0.5f) / static_cast<float>(dh), m);
                            float mv = opts.invert_mask ? (1.0f - m[0]) : m[0];
                            sa *= mv;
                        }
                        const size_t o = (static_cast<size_t>(y) * dw + static_cast<size_t>(x)) * 4u;
                        if (is_r8) {
                            const uint8_t v8 = static_cast<uint8_t>(
                                std::clamp(sa, 0.0f, 1.0f) * 255.0f + 0.5f);
                            dst[o] = std::max(dst[o], v8);
                            dst[o + 1u] = dst[o + 2u] = dst[o + 3u] = dst[o];
                            continue;
                        }
                        const float dr = static_cast<float>(dst[o + 0u]) / 255.0f;
                        const float dg = static_cast<float>(dst[o + 1u]) / 255.0f;
                        const float db = static_cast<float>(dst[o + 2u]) / 255.0f;
                        float or_ = dr, og = dg, ob = db;
                        if (opts.blend == proscenia::BlendMode::Additive) {
                            or_ = dr + sr * sa;
                            og = dg + sg * sa;
                            ob = db + sb * sa;
                        } else if (opts.blend == proscenia::BlendMode::Multiply) {
                            or_ = dr * (sr * sa) + dr * (1.0f - sa);
                            og = dg * (sg * sa) + dg * (1.0f - sa);
                            ob = db * (sb * sa) + db * (1.0f - sa);
                        } else {
                            or_ = sr * sa + dr * (1.0f - sa);
                            og = sg * sa + dg * (1.0f - sa);
                            ob = sb * sa + db * (1.0f - sa);
                        }
                        dst[o + 0u] = static_cast<uint8_t>(std::clamp(or_, 0.0f, 1.0f) * 255.0f + 0.5f);
                        dst[o + 1u] = static_cast<uint8_t>(std::clamp(og, 0.0f, 1.0f) * 255.0f + 0.5f);
                        dst[o + 2u] = static_cast<uint8_t>(std::clamp(ob, 0.0f, 1.0f) * 255.0f + 0.5f);
                        dst[o + 3u] = 255u;
                    }
                }
            }

            void draw_quad(const proscenia::QuadDrawCmd& cmd) override {
                ++quad_calls;
                raster_rect(cmd.texture, cmd.rect.x, cmd.rect.y, cmd.rect.x + cmd.rect.width,
                            cmd.rect.y + cmd.rect.height, cmd.uv.x, cmd.uv.y,
                            cmd.uv.x + cmd.uv.width, cmd.uv.y + cmd.uv.height, cmd.tint,
                            proscenia::Draw2DOptions{});
            }
            void draw_indexed_triangles_ex(proscenia::TextureHandle texture,
                                           std::span<const proscenia::Vertex2D> verts,
                                           std::span<const uint32_t>,
                                           const proscenia::Draw2DOptions& opts) override {
                if (active_rt == proscenia::kNullTextureHandle) {
                    ex_calls.push_back(ExCall{texture, opts.blend, opts.mask_texture,
                                              opts.invert_mask,
                                              verts.empty() ? proscenia::Color{} : verts[0].color});
                }
                if (verts.size() < 4u) return;
                float x0 = verts[0].x, x1 = verts[0].x;
                float y0 = verts[0].y, y1 = verts[0].y;
                float u0 = verts[0].u, u1 = verts[0].u;
                float v0 = verts[0].v, v1 = verts[0].v;
                for (size_t i = 1u; i < verts.size(); ++i) {
                    x0 = std::min(x0, verts[i].x);
                    x1 = std::max(x1, verts[i].x);
                    y0 = std::min(y0, verts[i].y);
                    y1 = std::max(y1, verts[i].y);
                    u0 = std::min(u0, verts[i].u);
                    u1 = std::max(u1, verts[i].u);
                    v0 = std::min(v0, verts[i].v);
                    v1 = std::max(v1, verts[i].v);
                }
                raster_rect(texture, x0, y0, x1, y1, u0, v0, u1, v1, verts[0].color, opts);
            }
            void end_frame() override {}
            void shutdown() override {}
        };

        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());
        proscenia_vm_assembly_t asm_core = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t cls_go = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t cls_tr = PROSCENIA_VM_HANDLE_NULL;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        proscenia_vm_object_t next_obj = 9900u;
        auto spawn_go = [&](const char* nm) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t ga[2]{};
            ga[0].kind = PROSCENIA_VAL_OBJECT;
            ga[0].as.obj = next_obj++;
            ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            ga[1].as.utf8 = {nm, std::strlen(nm)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };
        auto alloc_obj = [&](const char* nm, int32_t cid) -> proscenia::NativeAssetObject* {
            auto* g = spawn_go(nm);
            auto* n = bridge.find_native_mut(g->transform);
            n->class_id = cid;
            n->name_utf8 = nm;
            n->owner_go = nullptr;
            g->active_self = false;
            return n;
        };
        auto mk_go = [&](const char* name, float px, float py, float sx, float sy)
            -> proscenia::NativeAssetObject* {
            auto* go = spawn_go(name);
            go->active_self = true;
            auto* tr = bridge.find_native_mut(go->transform);
            tr->owner_go = go;
            tr->local_position = {px, py, 0.0f};
            tr->local_scale = {sx, sy, 1.0f};
            return go;
        };

        // Ortho camera covering [-5..5] x [-5..5] -> 64x64 viewport.
        auto* cam_go = mk_go("MainCamera", 0.0f, 0.0f, 1.0f, 1.0f);
        auto* cam = alloc_obj("MainCameraComp", 20);
        cam->owner_go = cam_go;
        cam->enabled = true;
        cam->cam_ortho = true;
        cam->cam_ortho_size = 5.0f;
        cam->cam_culling_mask = -1;
        cam_go->components.push_back(cam);

        // Background sprite (sort=0): solid blue-teal (40, 120, 220) filling full viewport.
        auto* bg_go = mk_go("CourtroomBG", 0.0f, 0.0f, 10.0f, 10.0f);
        auto* bg_sr = alloc_obj("CourtroomBG_SR", 212);
        bg_sr->owner_go = bg_go;
        bg_sr->renderer_enabled = true;
        bg_sr->sorting_order = 0;
        bg_sr->sr_builtin_white_sprite = true;
        bg_sr->sr_color = {40.0f / 255.0f, 120.0f / 255.0f, 220.0f / 255.0f, 1.0f};
        bg_go->components.push_back(bg_sr);

        // RGB24 glow texture (fmt=3): black (0,0,0,255) outside, white (255,255,255,255) center band.
        auto* glow_tex = alloc_obj("RefuteCutIn_StainedGlass_luminescence001", 28);
        glow_tex->rt_width = 16;
        glow_tex->rt_height = 16;
        glow_tex->tex_unity_format = 3; // TextureFormat.RGB24 (no alpha channel!)
        glow_tex->runtime_rgba.resize(16u * 16u * 4u, 0u);
        for (uint32_t y = 0u; y < 16u; ++y) {
            for (uint32_t x = 0u; x < 16u; ++x) {
                const bool in_band = (y >= 6u && y < 10u);
                const size_t o = (static_cast<size_t>(y) * 16u + x) * 4u;
                glow_tex->runtime_rgba[o + 0u] = in_band ? 255u : 0u;
                glow_tex->runtime_rgba[o + 1u] = in_band ? 255u : 0u;
                glow_tex->runtime_rgba[o + 2u] = in_band ? 255u : 0u;
                glow_tex->runtime_rgba[o + 3u] = 255u; // RGB24 always decodes with A=255
            }
        }
        auto* glow_sp = alloc_obj("RefuteCutIn_StainedGlass_luminescence001", 213);
        glow_sp->sprite_texture = glow_tex;
        glow_sp->sprite_rect = {0.0f, 0.0f, 16.0f, 16.0f};
        glow_sp->sprite_pixels_to_units = 1.6f; // 10x10 world units (full viewport)
        glow_sp->sprite_pivot = {0.5f, 0.5f};

        auto* glow_mat = alloc_obj("Iuminescence_dezolve_Ema", 21);
        glow_mat->mat_shader_name = "Shader Graphs/Iuminescence_dezolve_0Fix";
        glow_mat->mat_blend_mode = 0; // ShaderLab SrcAlpha OneMinusSrcAlpha

        auto* glow_go = mk_go("RefuteCutIn_StainedGlass_luminescence", 0.0f, 0.0f, 1.0f, 1.0f);
        auto* glow_sr = alloc_obj("GlowSR", 212);
        glow_sr->owner_go = glow_go;
        glow_sr->renderer_enabled = true;
        glow_sr->sorting_order = 200;
        glow_sr->sr_sprite = glow_sp;
        glow_sr->sr_color = {1.0f, 0.87f, 1.0f, 1.0f};
        glow_sr->renderer_materials.push_back(glow_mat);
        glow_go->components.push_back(glow_sr);

        // SpriteMask covering the left half (x in [-5..0], full height).
        auto* mask_go = mk_go("StainedGlassMask", -2.5f, 0.0f, 5.0f, 10.0f);
        auto* smask = alloc_obj("SpriteMaskComp", 331);
        smask->owner_go = mask_go;
        smask->renderer_enabled = true;
        smask->sr_builtin_white_sprite = true;
        mask_go->components.push_back(smask);

        // Masked Multiply shadow sprite (sort=290, sr_mask_interaction=1 VisibleInsideMask)
        // covering top half (y in [0..5]): should darken ONLY top-left (inside SpriteMask).
        auto* sh_mat = alloc_obj("Shadow_Fix", 21);
        sh_mat->mat_shader_name = "Shader Graphs/Shadow_Fix5";
        sh_mat->mat_blend_mode = 2; // BlendMode::Multiply
        sh_mat->mat_has_explicit_blend = true;

        auto* sh_go = mk_go("EmaShadow", 0.0f, 2.5f, 10.0f, 5.0f);
        auto* sh_sr = alloc_obj("EmaShadowSR", 212);
        sh_sr->owner_go = sh_go;
        sh_sr->renderer_enabled = true;
        sh_sr->sorting_order = 290;
        sh_sr->sr_builtin_white_sprite = true;
        sh_sr->sr_color = {0.5f, 0.5f, 0.5f, 1.0f};
        sh_sr->sr_mask_interaction = 1; // VisibleInsideMask
        sh_sr->renderer_materials.push_back(sh_mat);
        sh_go->components.push_back(sh_sr);

        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg);
        SoftwareSpriteBackend backend;
        std::vector<proscenia::UiHitEntry> hits;

        const auto stats =
            renderer.render_frame(backend, host, 64.0f, 64.0f, 64u, 64u, 1, 16, hits);
        PROSCENIA_EXPECT(stats.sprite_draws == 3u);
        PROSCENIA_EXPECT(backend.quad_calls == 1u); // Only normal alpha background uses draw_quad
        PROSCENIA_EXPECT(backend.ex_calls.size() == 2u);
        // 1st ex draw: RGB24 luminescence glow -> Additive blend, no mask.
        PROSCENIA_EXPECT(backend.ex_calls[0].blend == proscenia::BlendMode::Additive);
        PROSCENIA_EXPECT(backend.ex_calls[0].mask == proscenia::kNullTextureHandle);
        // 2nd ex draw: Shadow_Fix -> Multiply blend clipped to SpriteMask RT (VisibleInsideMask).
        PROSCENIA_EXPECT(backend.ex_calls[1].blend == proscenia::BlendMode::Multiply);
        PROSCENIA_EXPECT(backend.ex_calls[1].mask != proscenia::kNullTextureHandle);
        PROSCENIA_EXPECT(!backend.ex_calls[1].invert_mask);

        auto px = [&](uint32_t x, uint32_t y) -> std::array<uint8_t, 4> {
            const size_t o = (static_cast<size_t>(y) * 64u + x) * 4u;
            return {backend.fb[o + 0u], backend.fb[o + 1u], backend.fb[o + 2u], backend.fb[o + 3u]};
        };
        // Bottom-right (outside glow band & outside shadow): background (40,120,220) preserved!
        const auto br = px(48u, 56u);
        PROSCENIA_EXPECT(br[0] >= 36u && br[0] <= 44u);
        PROSCENIA_EXPECT(br[1] >= 116u && br[1] <= 124u);
        PROSCENIA_EXPECT(br[2] >= 216u && br[2] <= 224u);
        // Center band (x=48, y=32): bright additive pink-white glow over background!
        const auto mid = px(48u, 32u);
        PROSCENIA_EXPECT(mid[0] >= 250u && mid[1] >= 250u && mid[2] >= 250u);
        // Top-left (x=16, y=8): inside SpriteMask + Multiply shadow -> darkened ~0.5x!
        const auto tl = px(16u, 8u);
        PROSCENIA_EXPECT(tl[0] <= 25u && tl[1] >= 55u && tl[1] <= 66u && tl[2] >= 105u &&
                         tl[2] <= 116u);
        // Top-right (x=48, y=8): outside SpriteMask -> shadow clipped, background untouched!
        const auto tr = px(48u, 8u);
        PROSCENIA_EXPECT(tr[0] >= 36u && tr[0] <= 44u && tr[1] >= 116u && tr[1] <= 124u &&
                         tr[2] >= 216u && tr[2] <= 224u);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.capped_temp_rt_size_and_overbudget_eviction", [] {
        uint32_t w = 0u, h = 0u;
        // Portrait 1500x3000 capped to 1440px tall -> 720x1440 preserving aspect ratio.
        proscenia::compute_capped_temp_rt_size(1500, 3000, 2560u, 1440u, 4096u, w, h);
        PROSCENIA_EXPECT(w == 720u && h == 1440u);
        // Portrait 2894x4096 -> 1017x1440.
        proscenia::compute_capped_temp_rt_size(2894, 4096, 2560u, 1440u, 4096u, w, h);
        PROSCENIA_EXPECT(w == 1017u && h == 1440u);
        // Nearly square 3328x3541 -> 1353x1440.
        proscenia::compute_capped_temp_rt_size(3328, 3541, 2560u, 1440u, 4096u, w, h);
        PROSCENIA_EXPECT(w == 1353u && h == 1440u);
        // Landscape 2560x1440 and smaller RTs are preserved verbatim.
        proscenia::compute_capped_temp_rt_size(2560, 1440, 2560u, 1440u, 4096u, w, h);
        PROSCENIA_EXPECT(w == 2560u && h == 1440u);
        proscenia::compute_capped_temp_rt_size(800, 600, 2560u, 1440u, 4096u, w, h);
        PROSCENIA_EXPECT(w == 800u && h == 600u);

        // Fast over-budget cam_rt eviction (>2x budget evicts idle RTs after >2 frames while
        // preserving logical rt_width/rt_height on the NativeAssetObject).
        struct FakeRtBackend final : public proscenia::RenderBackend {
            uint64_t next_id = 1u;
            std::vector<proscenia::TextureHandle> destroyed;
            [[nodiscard]] std::string_view name() const noexcept override { return "fake_rt"; }
            [[nodiscard]] proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            void begin_frame(const proscenia::FrameClearParams&) override {}
            void draw_quad(const proscenia::QuadDrawCmd&) override {}
            void end_frame() override {}
            void shutdown() override {}
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t, uint32_t, std::span<const uint8_t>) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(
                    proscenia::TextureHandle{next_id++});
            }
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_render_target(
                uint32_t, uint32_t, bool) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(
                    proscenia::TextureHandle{next_id++});
            }
            [[nodiscard]] bool begin_render_target(proscenia::TextureHandle, bool,
                                                   const proscenia::Color&) override {
                return true;
            }
            void end_render_target() override {}
            void destroy_texture(proscenia::TextureHandle h) override { destroyed.push_back(h); }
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

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
        proscenia_vm_object_t next_obj = 12000u;
        auto spawn_go = [&](const char* nm) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t ga[2]{};
            ga[0].kind = PROSCENIA_VAL_OBJECT;
            ga[0].as.obj = next_obj++;
            ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            ga[1].as.utf8 = {nm, std::strlen(nm)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };
        auto alloc_obj = [&](const char* nm, int32_t cid) -> proscenia::NativeAssetObject* {
            auto* g = spawn_go(nm);
            auto* n = bridge.find_native_mut(g->transform);
            n->class_id = cid;
            n->name_utf8 = nm;
            n->owner_go = nullptr;
            g->active_self = false;
            return n;
        };

        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        // 3 RTs of 16x16 RGBA8 = 1024B each (3072B > 2 * 1024B budget).
        cfg.cam_rt_budget_bytes = 1024u;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg);
        FakeRtBackend backend;

        auto make_rt = [&](int32_t id, int32_t rw, int32_t rh) -> proscenia::NativeAssetObject* {
            auto* rt = alloc_obj("TemporaryRenderTexture", 84);
            PROSCENIA_EXPECT(rt != nullptr);
            rt->instance_id = id;
            rt->rt_width = rw;
            rt->rt_height = rh;
            // Mark RT as referenced by an active RawImage so layer-RT culling does not skip it.
            auto* holder = spawn_go("RtRawImage");
            holder->active_self = true;
            auto* ri = alloc_obj("RawImage", 114);
            ri->owner_go = holder;
            ri->ui_has_graphic = true;
            ri->ui_is_raw_image = true;
            ri->ui_texture = rt;
            holder->components.push_back(ri);
            return rt;
        };
        auto* rt_old1 = make_rt(1001, 16, 16);
        auto* rt_old2 = make_rt(1002, 16, 16);
        auto* rt_cur = make_rt(1003, 16, 16);

        // Render each RT via an active ortho camera (layer mask excludes Default bit 0).
        auto make_cam = [&](int32_t id, proscenia::NativeAssetObject* target) {
            auto* go = spawn_go("LayerCam");
            auto* cam = alloc_obj("Camera", 20);
            go->active_self = true;
            cam->owner_go = go;
            cam->enabled = true;
            cam->cam_ortho = true;
            cam->cam_ortho_size = 5.0f;
            cam->cam_culling_mask = 1 << 5;
            cam->cam_target_texture = target;
            cam->instance_id = id;
            go->components.push_back(cam);
            return cam;
        };
        auto* cam1 = make_cam(2001, rt_old1);
        auto* cam2 = make_cam(2002, rt_old2);
        auto* cam3 = make_cam(2003, rt_cur);

        std::vector<proscenia::UiHitEntry> hits;
        (void)renderer.render_frame(backend, host, 128.0f, 128.0f, 128u, 128u, 1, 16, hits);
        PROSCENIA_EXPECT(renderer.cached_cam_rt_count() == 3u);
        PROSCENIA_EXPECT(renderer.cam_rt_bytes() == 3072u);
        // Logical dimensions must remain intact.
        PROSCENIA_EXPECT(rt_old1->rt_width == 16 && rt_old1->rt_height == 16);

        // Disable cam1 & cam2 so rt_old1 & rt_old2 become idle; at frame 4 (idle=3 > 2) and
        // >2x budget (3072B > 2048B), both idle RTs are evicted immediately down to 1024B.
        cam1->enabled = false;
        cam2->enabled = false;
        cam3->enabled = true;
        (void)renderer.render_frame(backend, host, 128.0f, 128.0f, 128u, 128u, 4, 64, hits);
        PROSCENIA_EXPECT(renderer.cached_cam_rt_count() == 1u);
        PROSCENIA_EXPECT(renderer.cam_rt_bytes() == 1024u);
        PROSCENIA_EXPECT(backend.destroyed.size() == 2u);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("engine.layer_rt_culling_skips_unreferenced_camera_render", [] {
        struct CountingOffscreenBackend final : public proscenia::RenderBackend {
            uint64_t next_id = 1u;
            uint32_t rt_created = 0u;
            uint32_t offscreen_begins = 0u;
            [[nodiscard]] std::string_view name() const noexcept override { return "counting"; }
            [[nodiscard]] proscenia::Result<void> initialize(uint32_t, uint32_t) override {
                return proscenia::Result<void>::ok();
            }
            void resize(uint32_t, uint32_t) override {}
            void begin_frame(const proscenia::FrameClearParams&) override {}
            void draw_quad(const proscenia::QuadDrawCmd&) override {}
            void end_frame() override {}
            void shutdown() override {}
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_texture_rgba8(
                uint32_t, uint32_t, std::span<const uint8_t>) override {
                return proscenia::Result<proscenia::TextureHandle>::ok(
                    proscenia::TextureHandle{next_id++});
            }
            [[nodiscard]] proscenia::Result<proscenia::TextureHandle> create_render_target(
                uint32_t, uint32_t, bool) override {
                ++rt_created;
                return proscenia::Result<proscenia::TextureHandle>::ok(
                    proscenia::TextureHandle{next_id++});
            }
            [[nodiscard]] bool begin_offscreen_render_target(proscenia::TextureHandle,
                                                             const proscenia::Color&) override {
                ++offscreen_begins;
                return true;
            }
            [[nodiscard]] bool end_offscreen_render_target() override { return true; }
            void destroy_texture(proscenia::TextureHandle) override {}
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

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
        proscenia_vm_object_t next_obj = 14000u;
        auto spawn_go = [&](const char* nm) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t ga[2]{};
            ga[0].kind = PROSCENIA_VAL_OBJECT;
            ga[0].as.obj = next_obj++;
            ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            ga[1].as.utf8 = {nm, std::strlen(nm)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };
        auto alloc_obj = [&](const char* nm, int32_t cid) -> proscenia::NativeAssetObject* {
            auto* g = spawn_go(nm);
            auto* n = bridge.find_native_mut(g->transform);
            n->class_id = cid;
            n->name_utf8 = nm;
            n->owner_go = nullptr;
            g->active_self = false;
            return n;
        };

        auto* main_go = spawn_go("MainCam");
        main_go->active_self = true;
        auto* main_cam = alloc_obj("MainCamera", 20);
        main_cam->owner_go = main_go;
        main_cam->enabled = true;
        main_cam->cam_ortho = false;
        main_cam->cam_culling_mask = 1;
        main_go->components.push_back(main_cam);

        auto* layer_rt = alloc_obj("TemporaryRenderTexture", 84);
        layer_rt->rt_width = 32;
        layer_rt->rt_height = 64;
        auto* layer_go = spawn_go("CharCam");
        layer_go->active_self = true;
        auto* layer_cam = alloc_obj("LayerCamera", 20);
        layer_cam->owner_go = layer_go;
        layer_cam->enabled = false;
        layer_cam->cam_ortho = true;
        layer_cam->cam_culling_mask = 1 << 12;
        layer_cam->cam_target_texture = layer_rt;
        layer_go->components.push_back(layer_cam);

        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg);
        CountingOffscreenBackend backend;

        // 1. Unreferenced Layer-12 camera render is skipped cleanly without allocating an RT.
        PROSCENIA_EXPECT(renderer.render_camera_to_rt(backend, host, *layer_cam, *layer_rt, 1));
        PROSCENIA_EXPECT(backend.rt_created == 0u);
        PROSCENIA_EXPECT(backend.offscreen_begins == 0u);
        PROSCENIA_EXPECT(renderer.cached_cam_rt_count() == 0u);

        // 2. Once an active RawImage references `layer_rt`, render_camera_to_rt executes normally.
        auto* raw_go = spawn_go("RawImageHolder");
        raw_go->active_self = true;
        auto* raw_img = alloc_obj("RawImage", 114);
        raw_img->owner_go = raw_go;
        raw_img->ui_has_graphic = true;
        raw_img->ui_is_raw_image = true;
        raw_img->ui_texture = layer_rt;
        raw_go->components.push_back(raw_img);
        PROSCENIA_EXPECT(renderer.render_camera_to_rt(backend, host, *layer_cam, *layer_rt, 2));
        PROSCENIA_EXPECT(backend.rt_created == 1u);
        PROSCENIA_EXPECT(backend.offscreen_begins == 1u);
        PROSCENIA_EXPECT(renderer.cached_cam_rt_count() == 1u);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test(
        "engine.texture2d_apply_non_readable_releases_cpu_rgba_after_upload", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());
        proscenia_vm_assembly_t asm_core = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_tex = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Texture2D",
                                                       &cls_tex) == PROSCENIA_SCRIPT_OK);

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        auto create_runtime_tex = [&](proscenia_vm_object_t obj_id, int32_t w,
                                      int32_t h) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t args[6]{};
            args[0].kind = PROSCENIA_VAL_OBJECT;
            args[0].as.obj = obj_id;
            args[1].kind = PROSCENIA_VAL_I32;
            args[1].as.i32 = w;
            args[2].kind = PROSCENIA_VAL_I32;
            args[2].as.i32 = h;
            args[3].kind = PROSCENIA_VAL_I32;
            args[3].as.i32 = 4; // RGBA32 / R8G8B8A8_UNorm
            args[4].kind = PROSCENIA_VAL_I32;
            args[4].as.i32 = 0;
            args[5].kind = PROSCENIA_VAL_PTR;
            args[5].as.ptr = nullptr;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Texture2D::Internal_CreateImpl",
                                                        6, args, nullptr,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 28) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };

        auto* nr_tex = create_runtime_tex(15001u, 16, 16);
        auto* r_tex = create_runtime_tex(15002u, 16, 16);
        PROSCENIA_EXPECT(nr_tex != nullptr && r_tex != nullptr);

        // Allocate writable RGBA buffers via GetWritableImageData.
        auto alloc_writable = [&](proscenia::NativeAssetObject* t) {
            proscenia_value_t a{};
            a.kind = PROSCENIA_VAL_PTR;
            a.as.ptr = t;
            proscenia_value_t res{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Texture2D::GetWritableImageData", 1, &a, &res,
                                 nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(res.kind == PROSCENIA_VAL_PTR && res.as.ptr != nullptr);
        };
        alloc_writable(nr_tex);
        alloc_writable(r_tex);
        PROSCENIA_EXPECT(nr_tex->runtime_rgba.size() == 16u * 16u * 4u);
        PROSCENIA_EXPECT(r_tex->runtime_rgba.size() == 16u * 16u * 4u);

        // Apply(updateMipmaps=false, makeNoLongerReadable=true) vs false.
        auto apply_tex = [&](proscenia::NativeAssetObject* t, bool no_longer_readable) {
            proscenia_value_t args[3]{};
            args[0].kind = PROSCENIA_VAL_PTR;
            args[0].as.ptr = t;
            args[1].kind = PROSCENIA_VAL_BOOL;
            args[1].as.b = 0;
            args[2].kind = PROSCENIA_VAL_BOOL;
            args[2].as.b = no_longer_readable ? 1 : 0;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Texture2D::ApplyImpl", 3,
                                                        args, nullptr,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
        };
        apply_tex(nr_tex, true);
        apply_tex(r_tex, false);

        proscenia::PlayerRendererConfig cfg{};
        cfg.log_texture_uploads = false;
        cfg.log_texture_failures = false;
        proscenia::PlayerFrameRenderer renderer(assets, bridge, cfg);
        proscenia::NullRenderBackend backend;

        // First upload: nr_tex frees CPU runtime_rgba and is non-evictable; r_tex keeps both.
        const auto* e_nr1 = renderer.ensure_gpu_texture_obj(backend, nr_tex, 0, 1);
        const auto* e_r1 = renderer.ensure_gpu_texture_obj(backend, r_tex, 0, 1);
        PROSCENIA_EXPECT(e_nr1 != nullptr && e_nr1->handle != proscenia::kNullTextureHandle);
        PROSCENIA_EXPECT(!e_nr1->evictable);
        PROSCENIA_EXPECT(nr_tex->runtime_rgba.empty());
        PROSCENIA_EXPECT(nr_tex->runtime_rgba.capacity() == 0u);

        PROSCENIA_EXPECT(e_r1 != nullptr && e_r1->handle != proscenia::kNullTextureHandle);
        PROSCENIA_EXPECT(e_r1->evictable);
        PROSCENIA_EXPECT(r_tex->runtime_rgba.size() == 16u * 16u * 4u);

        // Subsequent lookup must still return the live GPU handle even with runtime_rgba empty.
        const auto* e_nr2 = renderer.ensure_gpu_texture_obj(backend, nr_tex, 0, 2);
        PROSCENIA_EXPECT(e_nr2 != nullptr && e_nr2->handle == e_nr1->handle);

        // ReinitializeImpl must release vector capacity, not just clear().
        proscenia_value_t rargs[3]{};
        rargs[0].kind = PROSCENIA_VAL_PTR;
        rargs[0].as.ptr = r_tex;
        rargs[1].kind = PROSCENIA_VAL_I32;
        rargs[1].as.i32 = 4;
        rargs[2].kind = PROSCENIA_VAL_I32;
        rargs[2].as.i32 = 4;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Texture2D::ReinitializeImpl",
                                                    3, rargs, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(r_tex->runtime_rgba.empty());
        PROSCENIA_EXPECT(r_tex->runtime_rgba.capacity() == 0u);

        renderer.destroy_gpu_resources(backend);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

#if defined(PROSCENIA_HAS_WEBP)
    proscenia::test::register_test("engine.webp_strided_probe_and_decode", [] {
        // Synthetic 2x2 lossless VP8L WebP image:
        // (255,0,0,255), (0,255,0,255), (0,0,255,255), (255,255,0,128).
        static constexpr uint8_t kWebp2x2[] = {
            0x52, 0x49, 0x46, 0x46, 0x30, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50, 0x56, 0x50,
            0x38, 0x4c, 0x23, 0x00, 0x00, 0x00, 0x2f, 0x01, 0x40, 0x00, 0x10, 0x1f, 0x20, 0x10,
            0x48, 0xde, 0x1f, 0x3a, 0x8d, 0xf9, 0x17, 0x10, 0x14, 0xf9, 0x3f, 0x9a, 0x80, 0xa0,
            0xe8, 0xba, 0xe5, 0x22, 0x4f, 0x0e, 0xc2, 0x0d, 0x18, 0x22, 0xfa, 0x1f, 0x02, 0x00,
        };
        int32_t w = 0;
        int32_t h = 0;
        PROSCENIA_EXPECT(proscenia::decode_image_rgba8_strided(kWebp2x2, sizeof(kWebp2x2), nullptr,
                                                               0, 0, &w, &h) == 1);
        PROSCENIA_EXPECT(w == 2 && h == 2);

        // Positive stride with 8-byte padding per row (stride = 16).
        std::vector<uint8_t> pos_buf(32u, 0xAAu);
        w = 0;
        h = 0;
        PROSCENIA_EXPECT(proscenia::decode_image_rgba8_strided(
                             kWebp2x2, sizeof(kWebp2x2), pos_buf.data(),
                             static_cast<int32_t>(pos_buf.size()), 16, &w, &h) == 1);
        PROSCENIA_EXPECT(w == 2 && h == 2);
        PROSCENIA_EXPECT(pos_buf[0] == 255u && pos_buf[1] == 0u && pos_buf[2] == 0u &&
                         pos_buf[3] == 255u);
        PROSCENIA_EXPECT(pos_buf[4] == 0u && pos_buf[5] == 255u && pos_buf[6] == 0u &&
                         pos_buf[7] == 255u);
        PROSCENIA_EXPECT(pos_buf[8] == 0xAAu);
        PROSCENIA_EXPECT(pos_buf[16] == 0u && pos_buf[17] == 0u && pos_buf[18] == 255u &&
                         pos_buf[19] == 255u);
        PROSCENIA_EXPECT(pos_buf[20] == 255u && pos_buf[21] == 255u && pos_buf[22] == 0u &&
                         pos_buf[23] == 128u);
        PROSCENIA_EXPECT(pos_buf[24] == 0xAAu);

        // Negative stride (bottom-up destination where out_buf points to row 0 at high address).
        std::vector<uint8_t> neg_buf(32u, 0xBBu);
        PROSCENIA_EXPECT(proscenia::decode_image_rgba8_strided(
                             kWebp2x2, sizeof(kWebp2x2), neg_buf.data() + 16,
                             static_cast<int32_t>(neg_buf.size()), -16, &w, &h) == 1);
        PROSCENIA_EXPECT(neg_buf[16] == 255u && neg_buf[17] == 0u && neg_buf[18] == 0u &&
                         neg_buf[19] == 255u);
        PROSCENIA_EXPECT(neg_buf[20] == 0u && neg_buf[21] == 255u && neg_buf[22] == 0u &&
                         neg_buf[23] == 255u);
        PROSCENIA_EXPECT(neg_buf[24] == 0xBBu);
        PROSCENIA_EXPECT(neg_buf[0] == 0u && neg_buf[1] == 0u && neg_buf[2] == 255u &&
                         neg_buf[3] == 255u);
        PROSCENIA_EXPECT(neg_buf[4] == 255u && neg_buf[5] == 255u && neg_buf[6] == 0u &&
                         neg_buf[7] == 128u);
        PROSCENIA_EXPECT(neg_buf[8] == 0xBBu);

        // Reject undersized destination buffer cleanly.
        std::vector<uint8_t> tiny(8u, 0u);
        PROSCENIA_EXPECT(proscenia::decode_image_rgba8_strided(
                             kWebp2x2, sizeof(kWebp2x2), tiny.data(),
                             static_cast<int32_t>(tiny.size()), 8, &w, &h) == 0);
    });
#endif

#if defined(PROSCENIA_HAS_FREETYPE)
    proscenia::test::register_test("engine.freetype_cjk_latin_measure_and_rasterize", [] {
        proscenia::FreeTypeTextRasterizer ft;
        PROSCENIA_EXPECT(ft.fallback_font_count() > 0u);
        const auto ops = ft.make_text_ops();
        PROSCENIA_EXPECT(static_cast<bool>(ops.measure));
        PROSCENIA_EXPECT(static_cast<bool>(ops.rasterize));
        PROSCENIA_EXPECT(static_cast<bool>(ops.rasterize_alpha));
        PROSCENIA_EXPECT(static_cast<bool>(ops.rasterize_rgba));
        PROSCENIA_EXPECT(static_cast<bool>(ops.rasterize_styled));

        const std::string mixed = "こんにちは世界！你好 Hello, Proscenia 123.";
        proscenia::Vec2 sz{};
        PROSCENIA_EXPECT(ops.measure(mixed, 28.0f, 360.0f, "", sz));
        PROSCENIA_EXPECT(sz.x > 40.0f && sz.y > 20.0f);

        std::vector<uint8_t> rgba;
        uint32_t w = 0u;
        uint32_t h = 0u;
        PROSCENIA_EXPECT(ops.rasterize(mixed, 28.0f, 360u, 200u, 0, "", rgba, w, h));
        PROSCENIA_EXPECT(w >= 12u && w <= 360u);
        PROSCENIA_EXPECT(h >= 16u && h <= 200u);
        PROSCENIA_EXPECT(rgba.size() == static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

        size_t nonzero_a = 0u;
        bool rgb_all_white = true;
        for (size_t i = 0; i < rgba.size(); i += 4u) {
            if (rgba[i + 0u] != 255u || rgba[i + 1u] != 255u || rgba[i + 2u] != 255u) {
                rgb_all_white = false;
            }
            if (rgba[i + 3u] > 0u) ++nonzero_a;
        }
        PROSCENIA_EXPECT(rgb_all_white);
        PROSCENIA_EXPECT(nonzero_a > 100u);
    });

    proscenia::test::register_test("engine.freetype_alignment_autofit_and_styled", [] {
        proscenia::FreeTypeTextRasterizer ft;
        const auto ops = ft.make_text_ops();

        auto x_centroid = [](const std::vector<uint8_t>& px, uint32_t w, uint32_t h) -> double {
            double sum_w = 0.0;
            double sum_x = 0.0;
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const double a = static_cast<double>(
                        px[(static_cast<size_t>(y) * w + x) * 4u + 3u]);
                    sum_w += a;
                    sum_x += a * static_cast<double>(x);
                }
            }
            return sum_w > 0.0 ? (sum_x / sum_w) : -1.0;
        };

        std::vector<uint8_t> one_line;
        uint32_t ow = 0u, oh = 0u;
        PROSCENIA_EXPECT(ops.rasterize("Test", 28.0f, 400u, 200u, 0, "", one_line, ow, oh));
        std::vector<uint8_t> two_lines;
        uint32_t tw = 0u, th = 0u;
        PROSCENIA_EXPECT(ops.rasterize("Test\nLine2", 28.0f, 400u, 200u, 0, "", two_lines, tw, th));
        PROSCENIA_EXPECT(th > oh);

        // Styled per-codepoint RGBA (red then blue) and alpha masking.
        const std::string ab = "AB";
        const std::vector<uint8_t> char_rgba = {255u, 0u, 0u, 255u, 0u, 0u, 255u, 255u};
        const std::vector<float> char_sz = {32.0f, 18.0f};
        std::vector<uint8_t> styled;
        uint32_t sw = 0u, sh = 0u;
        PROSCENIA_EXPECT(ops.rasterize_styled(ab, nullptr, &char_rgba, &char_sz, 32.0f, 200u, 100u,
                                              0, "", styled, sw, sh));
        bool saw_red = false;
        bool saw_blue = false;
        for (size_t i = 0; i < styled.size(); i += 4u) {
            if (styled[i + 3u] > 128u) {
                if (styled[i + 0u] > 200u && styled[i + 2u] < 40u) saw_red = true;
                if (styled[i + 2u] > 200u && styled[i + 0u] < 40u) saw_blue = true;
            }
        }
        PROSCENIA_EXPECT(saw_red && saw_blue);

        // Zero-alpha on first character shifts centroid to the right vs full opacity.
        std::vector<uint8_t> full_ab, mask_ab;
        uint32_t fw = 0u, fh = 0u, mw = 0u, mh = 0u;
        const std::vector<uint8_t> alpha_full = {255u, 255u};
        const std::vector<uint8_t> alpha_hide_first = {0u, 255u};
        PROSCENIA_EXPECT(
            ops.rasterize_alpha(ab, alpha_full, 36.0f, 200u, 100u, 0, "", full_ab, fw, fh));
        PROSCENIA_EXPECT(ops.rasterize_alpha(ab, alpha_hide_first, 36.0f, 200u, 100u, 0, "",
                                             mask_ab, mw, mh));
        PROSCENIA_EXPECT(x_centroid(mask_ab, mw, mh) > x_centroid(full_ab, fw, fh) + 2.0);

        // Serif fallback + auto-fit shrink into tight box.
        std::vector<uint8_t> serif_px;
        uint32_t rw = 0u, rh = 0u;
        PROSCENIA_EXPECT(ops.rasterize("明朝体テスト Auto-fit shrink check 1234567890", 48.0f,
                                       180u, 80u, 1, "TsukushiMincho", serif_px, rw, rh));
        PROSCENIA_EXPECT(rw <= 180u && rh <= 80u);
    });
#endif

    proscenia::test::register_test(
        "ui.resolve_click_bubbles_past_hover_only_child_to_slider_and_toggle", [] {
            // Hierarchy: Underlay (blocker), Slider -> Fill (hover-only 0x11),
            // Toggle -> Highlighted (hover-only 0x11)
            proscenia::NativeAssetObject underlay_go{};
            underlay_go.class_id = 1;
            underlay_go.active_self = true;
            underlay_go.name_utf8 = "Underlay";

            proscenia::NativeAssetObject slider_go{}, slider_tr{}, slider_comp{};
            slider_go.class_id = 1;
            slider_go.active_self = true;
            slider_go.name_utf8 = "Slider";
            slider_tr.class_id = 224;
            slider_tr.owner_go = &slider_go;
            slider_go.transform = &slider_tr;
            slider_comp.class_id = 114;
            slider_comp.enabled = true;
            slider_comp.is_slider = true;
            slider_comp.owner_go = &slider_go;
            slider_go.components.push_back(&slider_comp);

            proscenia::NativeAssetObject fill_go{}, fill_tr{}, fill_hover{};
            fill_go.class_id = 1;
            fill_go.active_self = true;
            fill_go.name_utf8 = "Fill";
            fill_tr.class_id = 224;
            fill_tr.owner_go = &fill_go;
            fill_tr.parent = &slider_tr;
            fill_go.transform = &fill_tr;
            fill_hover.class_id = 114;
            fill_hover.enabled = true;
            fill_hover.is_pointer_handler = true;
            fill_hover.pointer_handler_mask = 0x11u; // Enter/Exit only
            fill_hover.owner_go = &fill_go;
            fill_go.components.push_back(&fill_hover);

            proscenia::NativeAssetObject toggle_go{}, toggle_tr{}, toggle_comp{};
            toggle_go.class_id = 1;
            toggle_go.active_self = true;
            toggle_go.name_utf8 = "OptionItemToggle_1";
            toggle_tr.class_id = 224;
            toggle_tr.owner_go = &toggle_go;
            toggle_go.transform = &toggle_tr;
            toggle_comp.class_id = 114;
            toggle_comp.enabled = true;
            toggle_comp.is_toggle = true;
            toggle_comp.owner_go = &toggle_go;
            toggle_go.components.push_back(&toggle_comp);

            proscenia::NativeAssetObject hl_go{}, hl_tr{}, hl_hover{};
            hl_go.class_id = 1;
            hl_go.active_self = true;
            hl_go.name_utf8 = "Highlighted";
            hl_tr.class_id = 224;
            hl_tr.owner_go = &hl_go;
            hl_tr.parent = &toggle_tr;
            hl_go.transform = &hl_tr;
            hl_hover.class_id = 114;
            hl_hover.enabled = true;
            hl_hover.is_pointer_handler = true;
            hl_hover.pointer_handler_mask = 0x11u; // Enter/Exit only
            hl_hover.owner_go = &hl_go;
            hl_go.components.push_back(&hl_hover);

            const proscenia::Rect full{0.0f, 0.0f, 1000.0f, 1000.0f};
            const proscenia::Rect s_rect{100.0f, 100.0f, 400.0f, 30.0f};
            const proscenia::Rect t_rect{100.0f, 200.0f, 200.0f, 50.0f};
            std::vector<proscenia::UiHitEntry> hits;
            hits.push_back({nullptr, false, false, false, 0, full, full, "Underlay", &underlay_go,
                            0u});
            hits.push_back(
                {&slider_comp, false, true, false, 0, s_rect, s_rect, "Slider", &slider_go, 0u});
            hits.push_back(
                {&fill_hover, true, false, false, 0, s_rect, s_rect, "Fill", &fill_go, 0x11u});
            hits.push_back(
                {&toggle_comp, false, false, false, 0, t_rect, t_rect, "OptionItemToggle_1",
                 &toggle_go, 0u});
            hits.push_back(
                {&hl_hover, true, false, false, 0, t_rect, t_rect, "Highlighted", &hl_go, 0x11u});

            // Click on Slider Fill bubbles up past hover-only handler to Slider.
            const auto sh = proscenia::resolve_ui_click_target(hits, 250.0f, 115.0f);
            PROSCENIA_EXPECT(sh.hit && !sh.blocked);
            PROSCENIA_EXPECT(sh.primary_comp == &slider_comp);
            PROSCENIA_EXPECT(sh.primary_slider);
            PROSCENIA_EXPECT(sh.pointer_comps.empty());

            // Click on Toggle Highlighted bubbles up past hover-only handler to Toggle.
            const auto th = proscenia::resolve_ui_click_target(hits, 150.0f, 225.0f);
            PROSCENIA_EXPECT(th.hit && !th.blocked);
            PROSCENIA_EXPECT(th.primary_comp == &toggle_comp);
            PROSCENIA_EXPECT(!th.primary_slider);

            // Hover chain on Slider Fill includes both child hover handler and parent Slider.
            const auto hv = proscenia::collect_ui_hover_comps(hits, 250.0f, 115.0f);
            PROSCENIA_EXPECT(hv.size() == 2u);
            PROSCENIA_EXPECT(hv[0] == &fill_hover);
            PROSCENIA_EXPECT(hv[1] == &slider_comp);

            // Click on empty Underlay blocks cleanly without falling through.
            const auto uh = proscenia::resolve_ui_click_target(hits, 800.0f, 800.0f);
            PROSCENIA_EXPECT(uh.hit && uh.blocked);
            PROSCENIA_EXPECT(uh.blocked_name == "Underlay");
        });

    proscenia::test::register_test(
        "ui.root_canvases_ignore_nested_canvas_under_disabled_parent_canvas", [] {
            std::vector<std::unique_ptr<proscenia::NativeAssetObject>> objs;
            auto make = [&]() {
                objs.push_back(std::make_unique<proscenia::NativeAssetObject>());
                return objs.back().get();
            };

            auto* root_go = make();
            root_go->class_id = 1;
            root_go->active_self = true;
            root_go->name_utf8 = "OptionsUI";
            auto* root_tr = make();
            root_tr->class_id = 224;
            root_tr->owner_go = root_go;
            root_go->transform = root_tr;
            auto* root_cv = make();
            root_cv->class_id = 223;
            root_cv->enabled = true;
            root_cv->owner_go = root_go;
            root_go->components.push_back(root_cv);

            auto* page_go = make();
            page_go->class_id = 1;
            page_go->active_self = true;
            page_go->name_utf8 = "Page_Graphics";
            auto* page_tr = make();
            page_tr->class_id = 224;
            page_tr->owner_go = page_go;
            page_tr->parent = root_tr;
            page_go->transform = page_tr;
            auto* page_cv = make();
            page_cv->class_id = 223;
            page_cv->enabled = false; // Disabled parent Canvas hiding inactive tab page!
            page_cv->owner_go = page_go;
            page_go->components.push_back(page_cv);

            auto* child_go = make();
            child_go->class_id = 1;
            child_go->active_self = true;
            child_go->name_utf8 = "ScreenModeToggle";
            auto* child_tr = make();
            child_tr->class_id = 224;
            child_tr->owner_go = child_go;
            child_tr->parent = page_tr;
            child_go->transform = child_tr;
            auto* child_cv = make();
            child_cv->class_id = 223;
            child_cv->enabled = true; // Nested Canvas still enabled under disabled parent!
            child_cv->owner_go = child_go;
            child_go->components.push_back(child_cv);

            const auto roots = proscenia::collect_sorted_root_canvases(objs);
            PROSCENIA_EXPECT(roots.size() == 1u);
            PROSCENIA_EXPECT(roots[0].go == root_go);
        });

#if defined(PROSCENIA_HAS_FFMPEG)
    proscenia::test::register_test("engine.video_decoder_stream_and_audio", [] {
        auto write_u16 = [](std::vector<uint8_t>& b, uint16_t v) {
            b.push_back(static_cast<uint8_t>(v & 0xFFu));
            b.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
        };
        auto write_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto write_tag = [](std::vector<uint8_t>& b, const char tag[4]) {
            b.insert(b.end(), tag, tag + 4);
        };
        auto begin_chunk = [&](std::vector<uint8_t>& b, const char tag[4]) -> size_t {
            write_tag(b, tag);
            const size_t sz_pos = b.size();
            write_u32(b, 0u);
            return sz_pos;
        };
        auto end_chunk = [](std::vector<uint8_t>& b, size_t sz_pos) {
            const uint32_t sz = static_cast<uint32_t>(b.size() - (sz_pos + 4u));
            for (int i = 0; i < 4; ++i) {
                b[sz_pos + static_cast<size_t>(i)] = static_cast<uint8_t>((sz >> (i * 8)) & 0xFFu);
            }
            if ((sz & 1u) != 0u) b.push_back(0u);
        };

        // Synthetic RIFF AVI: 4 uncompressed 32x32 BGR24 frames (R, G, B, W) at 10 fps + PCM audio.
        constexpr uint32_t kW = 32u, kH = 32u, kFps = 10u, kFrames = 4u;
        constexpr uint32_t kSr = 44100u, kAudioSamples = kSr * kFrames / kFps;
        const uint32_t frame_bytes = kW * kH * 3u;

        std::vector<uint8_t> avi;
        const size_t riff_sz = begin_chunk(avi, "RIFF");
        write_tag(avi, "AVI ");
        {
            const size_t hdrl_sz = begin_chunk(avi, "LIST");
            write_tag(avi, "hdrl");
            {
                const size_t avih_sz = begin_chunk(avi, "avih");
                write_u32(avi, 1000000u / kFps);
                write_u32(avi, frame_bytes * kFps + kSr * 2u);
                write_u32(avi, 0u);
                write_u32(avi, 0u);
                write_u32(avi, kFrames);
                write_u32(avi, 0u);
                write_u32(avi, 2u); // 2 streams (video + audio)
                write_u32(avi, frame_bytes);
                write_u32(avi, kW);
                write_u32(avi, kH);
                for (int i = 0; i < 4; ++i) write_u32(avi, 0u);
                end_chunk(avi, avih_sz);
            }
            {
                const size_t strl_sz = begin_chunk(avi, "LIST");
                write_tag(avi, "strl");
                {
                    const size_t strh_sz = begin_chunk(avi, "strh");
                    write_tag(avi, "vids");
                    write_tag(avi, "DIB ");
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    write_u32(avi, 1u);
                    write_u32(avi, kFps);
                    write_u32(avi, 0u);
                    write_u32(avi, kFrames);
                    write_u32(avi, frame_bytes);
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    write_u16(avi, 0u);
                    write_u16(avi, 0u);
                    write_u16(avi, static_cast<uint16_t>(kW));
                    write_u16(avi, static_cast<uint16_t>(kH));
                    end_chunk(avi, strh_sz);
                }
                {
                    const size_t strf_sz = begin_chunk(avi, "strf");
                    write_u32(avi, 40u); // BITMAPINFOHEADER
                    write_u32(avi, kW);
                    write_u32(avi, kH);
                    write_u16(avi, 1u);
                    write_u16(avi, 24u);
                    write_u32(avi, 0u); // BI_RGB
                    write_u32(avi, frame_bytes);
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    end_chunk(avi, strf_sz);
                }
                end_chunk(avi, strl_sz);
            }
            {
                const size_t strl_sz = begin_chunk(avi, "LIST");
                write_tag(avi, "strl");
                {
                    const size_t strh_sz = begin_chunk(avi, "strh");
                    write_tag(avi, "auds");
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    write_u32(avi, 0u);
                    write_u32(avi, 1u);
                    write_u32(avi, kSr);
                    write_u32(avi, 0u);
                    write_u32(avi, kAudioSamples);
                    write_u32(avi, kAudioSamples * 2u);
                    write_u32(avi, 0u);
                    write_u32(avi, 2u);
                    write_u16(avi, 0u);
                    write_u16(avi, 0u);
                    write_u16(avi, 0u);
                    write_u16(avi, 0u);
                    end_chunk(avi, strh_sz);
                }
                {
                    const size_t strf_sz = begin_chunk(avi, "strf");
                    write_u16(avi, 1u);     // WAVE_FORMAT_PCM
                    write_u16(avi, 1u);     // mono
                    write_u32(avi, kSr);    // sample rate
                    write_u32(avi, kSr * 2u);
                    write_u16(avi, 2u);     // block align
                    write_u16(avi, 16u);    // bits per sample
                    write_u16(avi, 0u);     // cbSize
                    end_chunk(avi, strf_sz);
                }
                end_chunk(avi, strl_sz);
            }
            end_chunk(avi, hdrl_sz);
        }
        {
            const size_t movi_sz = begin_chunk(avi, "LIST");
            write_tag(avi, "movi");
            const uint8_t bgr_colors[4][3] = {
                {0u, 0u, 255u},   // Red
                {0u, 255u, 0u},   // Green
                {255u, 0u, 0u},   // Blue
                {255u, 255u, 255u}, // White
            };
            const uint32_t spf = kAudioSamples / kFrames;
            for (uint32_t fi = 0; fi < kFrames; ++fi) {
                const size_t v_sz = begin_chunk(avi, "00db");
                for (uint32_t px = 0; px < kW * kH; ++px) {
                    avi.push_back(bgr_colors[fi][0]);
                    avi.push_back(bgr_colors[fi][1]);
                    avi.push_back(bgr_colors[fi][2]);
                }
                end_chunk(avi, v_sz);

                const size_t a_sz = begin_chunk(avi, "01wb");
                for (uint32_t si = 0; si < spf; ++si) {
                    const double t =
                        static_cast<double>(fi * spf + si) / static_cast<double>(kSr);
                    const int16_t s =
                        static_cast<int16_t>(16000.0 * std::sin(2.0 * 3.14159265358979 * 440.0 * t));
                    write_u16(avi, static_cast<uint16_t>(s));
                }
                end_chunk(avi, a_sz);
            }
            end_chunk(avi, movi_sz);
        }
        end_chunk(avi, riff_sz);

        size_t read_calls = 0;
        proscenia::VideoByteSource src{};
        src.total_size = avi.size();
        src.read_at = [&](uint64_t off, uint8_t* dst, size_t len) -> size_t {
            ++read_calls;
            if (off >= avi.size()) return 0u;
            const size_t n = std::min(len, avi.size() - static_cast<size_t>(off));
            std::memcpy(dst, avi.data() + static_cast<size_t>(off), n);
            return n;
        };

        PROSCENIA_EXPECT(proscenia::VideoDecoder::is_available());
        auto dec = proscenia::VideoDecoder::create();
        PROSCENIA_EXPECT(dec != nullptr);
        auto open_r = dec->open_stream(std::move(src), "synthetic.avi");
        PROSCENIA_EXPECT(open_r.has_value());
        PROSCENIA_EXPECT(read_calls > 0u);
        if (open_r) {
            const auto& info = open_r.value();
            PROSCENIA_EXPECT(info.width == kW && info.height == kH);
            PROSCENIA_EXPECT(info.has_audio);
            PROSCENIA_EXPECT(info.audio_sample_rate == kSr);
        }

        std::vector<uint8_t> rgba;
        uint32_t fw = 0, fh = 0;
        int64_t fidx = -1;
        PROSCENIA_EXPECT(dec->decode_first_frame(rgba, fw, fh, fidx));
        PROSCENIA_EXPECT(fw == kW && fh == kH && fidx == 0);
        // Frame 0: Red
        PROSCENIA_EXPECT(rgba[0] > 230u && rgba[1] < 25u && rgba[2] < 25u);

        bool eof = false;
        PROSCENIA_EXPECT(dec->step_to_time(0.11, rgba, fw, fh, fidx, eof));
        PROSCENIA_EXPECT(!eof);
        // Frame 1: Green
        PROSCENIA_EXPECT(rgba[0] < 25u && rgba[1] > 230u && rgba[2] < 25u);

        PROSCENIA_EXPECT(dec->step_to_time(0.21, rgba, fw, fh, fidx, eof));
        // Frame 2: Blue
        PROSCENIA_EXPECT(rgba[0] < 25u && rgba[1] < 25u && rgba[2] > 230u);

        PROSCENIA_EXPECT(dec->step_to_time(0.31, rgba, fw, fh, fidx, eof));
        // Frame 3: White
        PROSCENIA_EXPECT(rgba[0] > 230u && rgba[1] > 230u && rgba[2] > 230u);

        std::vector<float> pcm;
        const size_t popped = dec->pop_audio_f32(pcm, 4096u);
        PROSCENIA_EXPECT(popped > 0u && !pcm.empty());
        float peak = 0.0f;
        for (float s : pcm) peak = std::max(peak, std::fabs(s));
        PROSCENIA_EXPECT(peak > 0.2f);

        // Seek back to start and verify frame 0 is red again.
        PROSCENIA_EXPECT(dec->seek(0.0).has_value());
        PROSCENIA_EXPECT(dec->decode_first_frame(rgba, fw, fh, fidx));
        PROSCENIA_EXPECT(rgba[0] > 230u && rgba[1] < 25u && rgba[2] < 25u);
    });
#endif
}
