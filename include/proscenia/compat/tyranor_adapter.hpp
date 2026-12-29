#pragma once

#include "proscenia/assets/player_probe.hpp"
#include "proscenia/core/memory.hpp"
#include "proscenia/core/result.hpp"
#include "proscenia/engine/runtime.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace proscenia::tyranor {

// Protocol v1 constants defined by Tyranor-Next's third-party APK runtime module guide
// (docs/第三方APK运行时模块接入指南.md).
inline constexpr std::string_view kPackagePrefix = "com.tyranor.runtime.";
inline constexpr std::string_view kDefaultPackageName = "com.tyranor.runtime.proscenia";
inline constexpr std::string_view kLaunchAction = "com.tyranor.runtime.action.LAUNCH";
inline constexpr std::string_view kManifestMetaKey = "com.tyranor.runtime.MANIFEST";

inline constexpr std::string_view kExtraFolderPath = "com.tyranor.runtime.extra.FOLDER_PATH";
inline constexpr std::string_view kExtraGameTitle = "com.tyranor.runtime.extra.GAME_TITLE";
inline constexpr std::string_view kExtraProtocolVersion =
    "com.tyranor.runtime.extra.PROTOCOL_VERSION";
inline constexpr std::string_view kExtraSettings = "com.tyranor.runtime.extra.SETTINGS";

inline constexpr int32_t kProtocolVersion = 1;
inline constexpr size_t kMaxManifestBytes = 64u * 1024u;
inline constexpr size_t kMaxSettingsBytes = 48u * 1024u;
inline constexpr size_t kMaxPlaytimeBytes = 4u * 1024u * 1024u;
inline constexpr size_t kMaxPlaytimeRecords = 16384u;
inline constexpr size_t kMaxPlaytimeDayEntries = 32768u;
inline constexpr int64_t kMaxSegmentDurationMillis = 366LL * 86400000LL;
inline constexpr int64_t kMinEpochDay = -719162LL;  // 0001-01-01
inline constexpr int64_t kMaxEpochDay = 2932896LL;  // 9999-12-31
inline constexpr int64_t kMinWallMillis = kMinEpochDay * 86400000LL;
inline constexpr int64_t kMaxWallMillis = kMaxEpochDay * 86400000LL + 86399999LL;

struct TyranorSettings {
    int32_t width = 1280;
    int32_t height = 720;
    bool skip_splash = false;
    bool silent = false;
    bool debug_trace = false;
    bool forbid_jit = !target_allows_jit();
    std::string bcl_dir;
};

struct TyranorLaunchIntent {
    std::string folder_path;
    std::string game_title;
    int32_t protocol_version = kProtocolVersion;
    std::string settings_json;
};

struct TyranorLaunchPlan {
    std::string folder_path;
    std::string game_title;
    int32_t protocol_version = kProtocolVersion;
    TyranorSettings settings;
    PlayerProbeReport probe;
    RuntimeConfig runtime_config;
    std::vector<std::string> warnings;
};

struct PlaytimeDayEntry {
    int64_t epoch_day = 0;
    int64_t millis = 0;
};

struct PlaytimeRecord {
    std::string record_id;
    std::string session_id;
    int64_t duration_millis = 0;
    int64_t session_order_millis = 0;
    int64_t wall_started_at_millis = 0;
    int64_t ended_at_millis = 0;
    std::vector<PlaytimeDayEntry> days;
};

// Computes proleptic Gregorian epoch day relative to 1970-01-01 (matches LocalDate.toEpochDay()).
[[nodiscard]] int64_t days_from_civil(int64_t year, uint32_t month, uint32_t day) noexcept;

// Returns current local calendar epoch day and Unix wall clock milliseconds.
[[nodiscard]] int64_t current_local_epoch_day() noexcept;
[[nodiscard]] int64_t current_wall_time_millis() noexcept;

[[nodiscard]] bool is_valid_package_name(std::string_view package_name) noexcept;
[[nodiscard]] bool is_valid_playtime_id(std::string_view id) noexcept;
[[nodiscard]] bool is_valid_absolute_folder_setting(std::string_view path,
                                                    size_t max_utf16_units = 4096u) noexcept;

// Parses an optional com.tyranor.runtime.extra.SETTINGS JSON payload.
// Malformed JSON, oversized payloads, or unsupported version integers ignore the whole payload
// and return defaults with warnings recorded. Unknown keys are ignored; invalid known fields
// revert to their declared default with warnings recorded.
[[nodiscard]] TyranorSettings parse_settings_json(std::string_view json,
                                                  std::vector<std::string>* warnings = nullptr);

// Validates a static res/raw/tyranor_runtime.json manifest against Tyranor-Next v1 rules
// (size bounds, scan match/extension/marker constraints, and settings schema constraints).
[[nodiscard]] Result<void> validate_manifest_json(std::string_view json);

// Maps validated Tyranor settings and a directory probe into a Proscenia RuntimeConfig.
// Enforces forbid_jit = true on non-JIT targets (e.g. iOS/WASM) and respects explicit opt-out.
[[nodiscard]] RuntimeConfig build_runtime_config(const TyranorSettings& settings,
                                                 const PlayerProbeReport& probe);

// Validates a launch intent, parses optional settings, and probes FOLDER_PATH without
// executing guest code. Does not fail solely because the target game layout is unsupported
// (check plan.probe.support); returns error only when FOLDER_PATH itself is invalid or missing.
[[nodiscard]] Result<TyranorLaunchPlan> prepare_launch(const TyranorLaunchIntent& intent);

// Formats a human-readable diagnostic summary of a launch plan (safe for Android UI / logs).
[[nodiscard]] std::string format_launch_summary(const TyranorLaunchPlan& plan);

// Thread-safe atomic publisher for <FOLDER_PATH>/<packageName>.tynplaytime (protocol v1).
class TyranorPlaytimeTracker {
public:
    TyranorPlaytimeTracker() = default;

    // Initializes a new session, loading any valid prior snapshot to preserve history and
    // guarantee strictly increasing sessionOrderMillis across launches.
    [[nodiscard]] Result<void> start_session(const std::string& folder_path,
                                             const std::string& package_name,
                                             int64_t wall_started_at_millis,
                                             const std::string& session_id = {},
                                             const std::string& record_id = {});

    // Adds active foreground duration to the current record under the specified local epoch day.
    // Ignores non-positive delta_millis. Clamps individual segment duration at 366 days.
    void add_active_duration(int64_t delta_millis, int64_t local_epoch_day,
                             int64_t wall_ended_at_millis);

    // Rotates to a fresh recordId within the same session (sharing sessionId, sessionOrderMillis,
    // and wallStartedAtMillis) when starting a new foreground segment.
    [[nodiscard]] Result<void> begin_new_segment(const std::string& record_id = {});

    // Serializes and atomically publishes <package>.tynplaytime.tmp -> <package>.tynplaytime.
    // Refuses to overwrite the prior file if size/record/day limits would be exceeded.
    // Returns false (Ok(false)) when no positive active duration exists for the current segment
    // and nothing needed to be written.
    [[nodiscard]] Result<bool> publish();

    [[nodiscard]] std::string playtime_file_path() const;
    [[nodiscard]] std::string temp_file_path() const;
    [[nodiscard]] int64_t current_session_order_millis() const noexcept;
    [[nodiscard]] int64_t current_segment_duration_millis() const noexcept;
    [[nodiscard]] size_t record_count() const noexcept;

private:
    mutable std::mutex mutex_;
    bool active_ = false;
    std::string folder_path_;
    std::string package_name_;
    std::string session_id_;
    int64_t session_order_millis_ = 0;
    int64_t wall_started_at_millis_ = 0;
    uint64_t next_segment_seq_ = 1;
    std::vector<PlaytimeRecord> records_;
    std::unordered_map<std::string, size_t> record_index_;
    size_t current_record_index_ = 0;
    bool has_current_record_ = false;
};

} // namespace proscenia::tyranor
