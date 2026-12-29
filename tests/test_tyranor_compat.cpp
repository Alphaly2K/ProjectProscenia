#include "test_harness.hpp"

#include "proscenia/compat/tyranor_adapter.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

namespace ty = proscenia::tyranor;

std::string read_text_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

std::vector<uint8_t> make_minimal_pe(uint16_t machine) {
    std::vector<uint8_t> buf(128, 0);
    buf[0] = 'M';
    buf[1] = 'Z';
    buf[0x3C] = 0x40;
    buf[0x40] = 'P';
    buf[0x41] = 'E';
    buf[0x44] = static_cast<uint8_t>(machine & 0xFFu);
    buf[0x45] = static_cast<uint8_t>((machine >> 8) & 0xFFu);
    return buf;
}

fs::path make_temp_dir(const std::string& tag) {
    const fs::path dir = fs::temp_directory_path() / ("proscenia_tyranor_test_" + tag);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

} // namespace

void register_tyranor_compat_tests() {
    proscenia::test::register_test("tyranor.manifest_file_valid", [] {
        const std::string json = read_text_file(PROSCENIA_TYRANOR_MANIFEST_PATH);
        PROSCENIA_EXPECT(!json.empty());
        PROSCENIA_EXPECT(json.size() <= ty::kMaxManifestBytes);
        const auto res = ty::validate_manifest_json(json);
        PROSCENIA_EXPECT(res.has_value());
    });

    proscenia::test::register_test("tyranor.manifest_rejects_invalid_rules", [] {
        // Minimal empty manifest is allowed (all fields optional).
        PROSCENIA_EXPECT(ty::validate_manifest_json("{}").has_value());
        // Unsupported protocol version.
        PROSCENIA_EXPECT(!ty::validate_manifest_json(R"({"protocol":2})").has_value());
        // Pure wildcard marker rejected.
        PROSCENIA_EXPECT(
            !ty::validate_manifest_json(R"({"scan":{"markers":["*"]}})").has_value());
        // Recursive ** and parent traversal rejected.
        PROSCENIA_EXPECT(
            !ty::validate_manifest_json(R"({"scan":{"markers":["a/**/b"]}})").has_value());
        PROSCENIA_EXPECT(
            !ty::validate_manifest_json(R"({"scan":{"markers":["../escape"]}})").has_value());
        // Too many slashes.
        PROSCENIA_EXPECT(
            !ty::validate_manifest_json(R"({"scan":{"markers":["a/b/c"]}})").has_value());
        // Empty scan rejected.
        PROSCENIA_EXPECT(!ty::validate_manifest_json(R"({"scan":{"match":"all"}})").has_value());
        // Float default for integer setting rejected.
        PROSCENIA_EXPECT(!ty::validate_manifest_json(
            R"({"settings":{"version":1,"items":[{"key":"w","type":"integer","title":"W","default":10.0,"min":1,"max":20}]}})")
                              .has_value());
        // Duplicate setting key across top-level and card rejected.
        PROSCENIA_EXPECT(!ty::validate_manifest_json(
            R"({"settings":{"version":1,"items":[
                {"key":"w","type":"boolean","title":"W","default":true},
                {"key":"c","type":"card","title":"C","items":[
                    {"key":"w","type":"boolean","title":"W2","default":false}
                ]}
            ]}})")
                              .has_value());
        // Relative default for folder setting rejected.
        PROSCENIA_EXPECT(!ty::validate_manifest_json(
            R"({"settings":{"version":1,"items":[{"key":"d","type":"folder","title":"D","default":"rel/dir"}]}})")
                              .has_value());
        // Oversized manifest rejected.
        PROSCENIA_EXPECT(
            !ty::validate_manifest_json(std::string(ty::kMaxManifestBytes + 1u, ' ')).has_value());
    });

    proscenia::test::register_test("tyranor.identifiers_and_paths", [] {
        PROSCENIA_EXPECT(ty::is_valid_package_name("com.tyranor.runtime.proscenia"));
        PROSCENIA_EXPECT(ty::is_valid_package_name("com.tyranor.runtime.foo_bar.v2"));
        PROSCENIA_EXPECT(!ty::is_valid_package_name("com.tyranor.runtime"));
        PROSCENIA_EXPECT(!ty::is_valid_package_name("com.tyranor.runtime."));
        PROSCENIA_EXPECT(!ty::is_valid_package_name("com.example.runtime.proscenia"));
        PROSCENIA_EXPECT(!ty::is_valid_package_name("com.tyranor.runtime..bad"));

        PROSCENIA_EXPECT(ty::is_valid_playtime_id("session-1_abc"));
        PROSCENIA_EXPECT(!ty::is_valid_playtime_id(""));
        PROSCENIA_EXPECT(!ty::is_valid_playtime_id("bad id"));
        PROSCENIA_EXPECT(!ty::is_valid_playtime_id("bad/id"));
        PROSCENIA_EXPECT(!ty::is_valid_playtime_id(std::string(161u, 'a')));

        PROSCENIA_EXPECT(ty::is_valid_absolute_folder_setting(""));
        PROSCENIA_EXPECT(ty::is_valid_absolute_folder_setting("/"));
        PROSCENIA_EXPECT(ty::is_valid_absolute_folder_setting("/storage/emulated/0/BCL"));
        PROSCENIA_EXPECT(!ty::is_valid_absolute_folder_setting("relative/path"));
        PROSCENIA_EXPECT(!ty::is_valid_absolute_folder_setting("/storage/emulated/0/BCL/"));
        PROSCENIA_EXPECT(!ty::is_valid_absolute_folder_setting("/storage/../etc"));
        PROSCENIA_EXPECT(!ty::is_valid_absolute_folder_setting("/storage/./bcl"));
        PROSCENIA_EXPECT(!ty::is_valid_absolute_folder_setting("content://provider/dir"));
        PROSCENIA_EXPECT(!ty::is_valid_absolute_folder_setting("/bad\\path"));
    });

    proscenia::test::register_test("tyranor.settings_parsing_and_fallbacks", [] {
        std::vector<std::string> warnings;
        const auto valid = ty::parse_settings_json(
            R"({"version":1,"values":{"width":1920,"height":1080,"skip_splash":true,"silent":true,"debug_trace":true,"bcl_dir":"/storage/emulated/0/bcl","unknown_key":123}})",
            &warnings);
        PROSCENIA_EXPECT(valid.width == 1920);
        PROSCENIA_EXPECT(valid.height == 1080);
        PROSCENIA_EXPECT(valid.skip_splash);
        PROSCENIA_EXPECT(valid.silent);
        PROSCENIA_EXPECT(valid.debug_trace);
        PROSCENIA_EXPECT(valid.bcl_dir == "/storage/emulated/0/bcl");
        PROSCENIA_EXPECT(warnings.empty());

        // Invalid individual fields revert to defaults without dropping valid fields.
        warnings.clear();
        const auto partial = ty::parse_settings_json(
            R"({"version":1,"values":{"width":1920.5,"height":99999,"skip_splash":"yes","silent":true,"bcl_dir":"/bad/../dir"}})",
            &warnings);
        PROSCENIA_EXPECT(partial.width == 1280);
        PROSCENIA_EXPECT(partial.height == 720);
        PROSCENIA_EXPECT(!partial.skip_splash);
        PROSCENIA_EXPECT(partial.silent);
        PROSCENIA_EXPECT(partial.bcl_dir.empty());
        PROSCENIA_EXPECT(warnings.size() == 4u);

        // Unsupported version / float version / malformed JSON ignore entire payload.
        for (const char* bad : {
                 R"({"version":2,"values":{"width":800}})",
                 R"({"version":1.0,"values":{"width":800}})",
                 R"({"version":"1","values":{"width":800}})",
                 R"({broken)",
             }) {
            warnings.clear();
            const auto s = ty::parse_settings_json(bad, &warnings);
            PROSCENIA_EXPECT(s.width == 1280);
            PROSCENIA_EXPECT(!warnings.empty());
        }

        // Oversized payload rejected.
        warnings.clear();
        const auto huge = ty::parse_settings_json(std::string(ty::kMaxSettingsBytes + 1u, 'a'),
                                                  &warnings);
        PROSCENIA_EXPECT(huge.width == 1280);
        PROSCENIA_EXPECT(!warnings.empty());
    });

    proscenia::test::register_test("tyranor.prepare_launch_enforces_no_jit", [] {
        const fs::path root = make_temp_dir("launch");
        write_bytes(root / "UnityPlayer.dll", make_minimal_pe(0x8664u));
        write_bytes(root / "Sample_Data" / "Managed" / "mscorlib.dll", {0x4D, 0x5A});
        fs::create_directories(root / "MonoBleedingEdge");

        // Missing or relative folder fails cleanly.
        ty::TyranorLaunchIntent bad{};
        PROSCENIA_EXPECT(!ty::prepare_launch(bad).has_value());
        bad.folder_path = "relative/game";
        PROSCENIA_EXPECT(!ty::prepare_launch(bad).has_value());
        bad.folder_path = (root / "does_not_exist").string();
        PROSCENIA_EXPECT(!ty::prepare_launch(bad).has_value());

        // Valid Win64 Mono folder succeeds and respects target JIT capability + explicit opt-out.
        ty::TyranorLaunchIntent ok{};
        ok.folder_path = root.string();
        ok.game_title = "Sample Game";
        ok.protocol_version = 1;
        ok.settings_json =
            R"({"version":1,"values":{"width":1600,"height":900,"forbid_jit":true,"bcl_dir":"/opt/bcl"}})";
        auto plan_r = ty::prepare_launch(ok);
        PROSCENIA_EXPECT(plan_r.has_value());
        if (plan_r) {
            const auto& plan = plan_r.value();
            PROSCENIA_EXPECT(plan.probe.support == proscenia::PlayerSupportStatus::SupportedTarget);
            PROSCENIA_EXPECT(plan.runtime_config.width == 1600u);
            PROSCENIA_EXPECT(plan.runtime_config.height == 900u);
            PROSCENIA_EXPECT(plan.runtime_config.forbid_jit);
            PROSCENIA_EXPECT(plan.runtime_config.bcl_dir == "/opt/bcl");
            PROSCENIA_EXPECT(plan.runtime_config.managed_dir ==
                             (root / "Sample_Data" / "Managed").string());
            const std::string summary = ty::format_launch_summary(plan);
            PROSCENIA_EXPECT(summary.find("forbid_jit=true") != std::string::npos);
            PROSCENIA_EXPECT(summary.find("Sample Game") != std::string::npos);
        }

        // Omitting forbid_jit follows target_allows_jit().
        ty::TyranorLaunchIntent def_jit{};
        def_jit.folder_path = root.string();
        def_jit.protocol_version = 1;
        auto def_r = ty::prepare_launch(def_jit);
        PROSCENIA_EXPECT(def_r.has_value());
        if (def_r) {
            PROSCENIA_EXPECT(def_r.value().runtime_config.forbid_jit ==
                             !proscenia::target_allows_jit());
        }

        // IL2CPP folder still prepares plan with UnsupportedScriptingBackend reported honestly.
        const fs::path il2cpp_root = make_temp_dir("il2cpp");
        write_bytes(il2cpp_root / "UnityPlayer.dll", make_minimal_pe(0x8664u));
        write_bytes(il2cpp_root / "GameAssembly.dll", make_minimal_pe(0x8664u));
        fs::create_directories(il2cpp_root / "Game_Data");
        ty::TyranorLaunchIntent il2cpp_intent{};
        il2cpp_intent.folder_path = il2cpp_root.string();
        auto il2cpp_r = ty::prepare_launch(il2cpp_intent);
        PROSCENIA_EXPECT(il2cpp_r.has_value());
        if (il2cpp_r) {
            PROSCENIA_EXPECT(il2cpp_r.value().probe.support ==
                             proscenia::PlayerSupportStatus::UnsupportedScriptingBackend);
        }

        std::error_code ec;
        fs::remove_all(root, ec);
        fs::remove_all(il2cpp_root, ec);
    });

    proscenia::test::register_test("tyranor.playtime_tracker_atomic_and_monotonic", [] {
        PROSCENIA_EXPECT(ty::days_from_civil(1970, 1, 1) == 0LL);
        PROSCENIA_EXPECT(ty::days_from_civil(2026, 12, 4) == 20791LL);
        PROSCENIA_EXPECT(ty::days_from_civil(1, 1, 1) == ty::kMinEpochDay);
        PROSCENIA_EXPECT(ty::days_from_civil(9999, 12, 31) == ty::kMaxEpochDay);

        const fs::path game_dir = make_temp_dir("playtime");
        const std::string pkg(ty::kDefaultPackageName);

        ty::TyranorPlaytimeTracker t1;
        PROSCENIA_EXPECT(!t1.start_session(game_dir.string(), "bad.pkg", 1796399820000LL).has_value());
        PROSCENIA_EXPECT(
            t1.start_session(game_dir.string(), pkg, 1796399820000LL, "sess-1", "rec-1")
                .has_value());

        // Zero active duration does not emit a file.
        auto empty_pub = t1.publish();
        PROSCENIA_EXPECT(empty_pub.has_value());
        PROSCENIA_EXPECT(!empty_pub.value());
        PROSCENIA_EXPECT(!fs::exists(t1.playtime_file_path()));

        // Multi-day active accumulation + new segment within same session.
        t1.add_active_duration(60000LL, 20791LL, 1796399880000LL);
        t1.add_active_duration(30000LL, 20792LL, 1796400000000LL);
        PROSCENIA_EXPECT(t1.begin_new_segment("rec-2").has_value());
        // Simulate clock rollback on endedAtMillis (explicitly permitted by protocol).
        t1.add_active_duration(15000LL, 20792LL, 1796399000000LL);
        auto pub1 = t1.publish();
        PROSCENIA_EXPECT(pub1.has_value() && pub1.value());
        PROSCENIA_EXPECT(fs::exists(t1.playtime_file_path()));
        PROSCENIA_EXPECT(!fs::exists(t1.temp_file_path()));

        const std::string raw1 = read_text_file(t1.playtime_file_path());
        PROSCENIA_EXPECT(raw1.find("\"version\":1") != std::string::npos);
        PROSCENIA_EXPECT(raw1.find("\"recordId\":\"rec-1\"") != std::string::npos);
        PROSCENIA_EXPECT(raw1.find("\"durationMillis\":90000") != std::string::npos);
        PROSCENIA_EXPECT(raw1.find("\"recordId\":\"rec-2\"") != std::string::npos);
        PROSCENIA_EXPECT(raw1.find("\"durationMillis\":15000") != std::string::npos);

        // Next session starts with earlier wall clock; sessionOrderMillis must stay monotonic.
        ty::TyranorPlaytimeTracker t2;
        PROSCENIA_EXPECT(
            t2.start_session(game_dir.string(), pkg, 1796390000000LL, "sess-2", "rec-3")
                .has_value());
        PROSCENIA_EXPECT(t2.current_session_order_millis() == 1796399820001LL);
        t2.add_active_duration(5000LL, 20792LL, 1796390005000LL);
        auto pub2 = t2.publish();
        PROSCENIA_EXPECT(pub2.has_value() && pub2.value());
        PROSCENIA_EXPECT(!fs::exists(t2.temp_file_path()));

        const std::string raw2 = read_text_file(t2.playtime_file_path());
        PROSCENIA_EXPECT(raw2.find("\"recordId\":\"rec-1\"") != std::string::npos);
        PROSCENIA_EXPECT(raw2.find("\"recordId\":\"rec-2\"") != std::string::npos);
        PROSCENIA_EXPECT(raw2.find("\"recordId\":\"rec-3\"") != std::string::npos);
        PROSCENIA_EXPECT(raw2.find("\"sessionOrderMillis\":1796399820001") != std::string::npos);

        // Corrupt existing file is tolerated on start_session.
        {
            std::ofstream ofs(t2.playtime_file_path(), std::ios::binary | std::ios::trunc);
            ofs << "{corrupt";
        }
        ty::TyranorPlaytimeTracker t3;
        PROSCENIA_EXPECT(
            t3.start_session(game_dir.string(), pkg, 1796400000000LL, "sess-3", "rec-4")
                .has_value());
        PROSCENIA_EXPECT(t3.record_count() == 1u);

        std::error_code ec;
        fs::remove_all(game_dir, ec);
    });
}
