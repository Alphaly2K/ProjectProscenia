#include "steamworks_dylib_provider.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace proscenia {

namespace {

#if !defined(_WIN32)
template <typename Fn>
Fn load_sym(void* lib, const char* name) noexcept {
    void* raw = dlsym(lib, name);
    Fn fn = nullptr;
    std::memcpy(&fn, &raw, sizeof(fn));
    return fn;
}

constexpr const char* kClientGet4Names[] = {
    "GetISteamUser",          "GetISteamFriends",       "GetISteamMatchmaking",
    "GetISteamMatchmakingServers",
    "GetISteamGenericInterface",
    "GetISteamUserStats",     "GetISteamApps",          "GetISteamNetworking",
    "GetISteamRemoteStorage", "GetISteamScreenshots",   "GetISteamGameSearch",
    "GetISteamHTTP",          "GetISteamController",    "GetISteamUGC",
    "GetISteamAppList",       "GetISteamMusic",         "GetISteamMusicRemote",
    "GetISteamHTMLSurface",   "GetISteamInventory",     "GetISteamVideo",
    "GetISteamParentalSettings",
    "GetISteamInput",         "GetISteamParties",       "GetISteamRemotePlay",
    "GetISteamGameServer",    "GetISteamGameServerStats",
};
#endif

} // namespace

SteamworksDylibProvider::~SteamworksDylibProvider() {
    close();
}

bool SteamworksDylibProvider::try_load_from_env() {
    const char* path = std::getenv("PROSCENIA_STEAM_API_DYLIB");
    if (!path || path[0] == '\0') {
        return false;
    }
    const char* app_id = std::getenv("PROSCENIA_STEAM_APP_ID");
    return try_load(path, (app_id && app_id[0] != '\0') ? app_id : nullptr);
}

bool SteamworksDylibProvider::try_load(const char* dylib_path, const char* app_id) {
    close();
    if (!dylib_path || dylib_path[0] == '\0') {
        return false;
    }
#if !defined(_WIN32)
    if (app_id && app_id[0] != '\0') {
        setenv("SteamAppId", app_id, 1);
        setenv("SteamGameId", app_id, 1);
    }
    dylib_ = dlopen(dylib_path, RTLD_NOW);
    if (!dylib_) {
        std::fprintf(stderr, "[STEAM] dlopen failed for %s: %s\n", dylib_path, dlerror());
        return false;
    }
    dylib_path_ = dylib_path;

    fn_init_ = load_sym<InitFn>(dylib_, "SteamAPI_Init");
    fn_init_flat_ = load_sym<InitFlatFn>(dylib_, "SteamAPI_InitFlat");
    fn_init_safe_ = load_sym<InitFn>(dylib_, "SteamAPI_InitSafe");
    fn_is_running_ = load_sym<IsRunningFn>(dylib_, "SteamAPI_IsSteamRunning");
    fn_restart_ = load_sym<RestartFn>(dylib_, "SteamAPI_RestartAppIfNecessary");
    fn_shutdown_ = load_sym<ShutdownFn>(dylib_, "SteamAPI_Shutdown");
    fn_run_callbacks_ = load_sym<RunCallbacksFn>(dylib_, "SteamAPI_RunCallbacks");
    fn_get_pipe_ = load_sym<GetHandleFn>(dylib_, "SteamAPI_GetHSteamPipe");
    fn_get_user_ = load_sym<GetHandleFn>(dylib_, "SteamAPI_GetHSteamUser");
    fn_create_iface_ = load_sym<CreateInterfaceFn>(dylib_, "SteamInternal_CreateInterface");
    fn_client_utils_ = load_sym<ClientGet3Fn>(dylib_, "SteamAPI_ISteamClient_GetISteamUtils");
    fn_req_stats_ = load_sym<ReqStatsFn>(dylib_, "SteamAPI_ISteamUserStats_RequestCurrentStats");

    for (const char* getter : kClientGet4Names) {
        const std::string sym = std::string("SteamAPI_ISteamClient_") + getter;
        if (ClientGet4Fn fn = load_sym<ClientGet4Fn>(dylib_, sym.c_str())) {
            client_getters_.emplace(getter, fn);
        }
    }
    if (auto it = client_getters_.find("GetISteamGenericInterface"); it != client_getters_.end()) {
        fn_generic_iface_ = it->second;
    }

    // Differentiate Steamworks SDK eras from exported flat-C API surface:
    // - SDK <= 1.58: exports SteamAPI_Init, ISteamClient019/020 (with GetISteamAppList),
    //                and ISteamUserStats_RequestCurrentStats.
    // - SDK 1.59-1.60: replaced SteamAPI_Init with SteamAPI_InitFlat, moved to ISteamClient021
    //                  (removing DEPRECATED_GetISteamUnifiedMessages & GetISteamAppList slots).
    // - SDK 1.61+: additionally removed ISteamUserStats_RequestCurrentStats (auto-synced).
    sdk_modern_init_ = (!fn_init_ && fn_init_flat_ != nullptr);
    sdk_modern_client_vtable_ =
        (sdk_modern_init_ && !client_getters_.contains("GetISteamAppList"));
    const bool has_user_stats_api =
        (load_sym<void* (*)(void)>(dylib_, "SteamAPI_ISteamUserStats_StoreStats") != nullptr);
    sdk_stats_auto_synced_ = (sdk_modern_init_ && !fn_req_stats_ && has_user_stats_api);
    trace_calls_ = (std::getenv("PROSCENIA_TRACE_STEAM") != nullptr);

    provider_ = {};
    provider_.struct_size = static_cast<uint32_t>(sizeof(provider_));
    provider_.abi_version = PROSCENIA_STEAMWORKS_PROVIDER_ABI_VERSION;
    provider_.ctx = this;
    provider_.init = cb_init;
    provider_.is_steam_running = cb_is_running;
    provider_.restart_app_if_necessary = fn_restart_ ? cb_restart : nullptr;
    provider_.shutdown = cb_shutdown;
    provider_.run_callbacks = cb_run_callbacks;
    provider_.get_h_steam_pipe = cb_get_pipe;
    provider_.get_h_steam_user = cb_get_user;
    provider_.create_interface = cb_create_interface;
    provider_.get_client_interface = cb_get_client_interface;
    provider_.get_client_utils = fn_client_utils_ ? cb_get_client_utils : nullptr;
    provider_.request_current_stats =
        (fn_req_stats_ || sdk_stats_auto_synced_) ? cb_request_current_stats : nullptr;
    provider_.has_client_interface = cb_has_client_interface;

    std::fprintf(stderr,
                 "[STEAM] loaded native libsteam_api from %s (sdk=%s, client_v021+=%d, "
                 "stats_auto_sync=%d)\n",
                 dylib_path,
                 sdk_stats_auto_synced_ ? "1.61+" : (sdk_modern_init_ ? "1.59+" : "<=1.58"),
                 sdk_modern_client_vtable_ ? 1 : 0, sdk_stats_auto_synced_ ? 1 : 0);
    return true;
#else
    (void)app_id;
    std::fprintf(stderr, "[STEAM] runtime dylib loading unavailable on this platform\n");
    return false;
#endif
}

void SteamworksDylibProvider::close() {
#if !defined(_WIN32)
    if (dylib_) {
        dlclose(dylib_);
        dylib_ = nullptr;
    }
#else
    dylib_ = nullptr;
#endif
    dylib_path_.clear();
    fn_init_ = nullptr;
    fn_init_flat_ = nullptr;
    fn_init_safe_ = nullptr;
    fn_is_running_ = nullptr;
    fn_restart_ = nullptr;
    fn_shutdown_ = nullptr;
    fn_run_callbacks_ = nullptr;
    fn_get_pipe_ = nullptr;
    fn_get_user_ = nullptr;
    fn_create_iface_ = nullptr;
    fn_generic_iface_ = nullptr;
    fn_client_utils_ = nullptr;
    fn_req_stats_ = nullptr;
    sdk_modern_init_ = false;
    sdk_modern_client_vtable_ = false;
    sdk_stats_auto_synced_ = false;
    initialized_ = false;
    trace_calls_ = false;
    client_getters_.clear();
    provider_ = {};
}

int32_t SteamworksDylibProvider::cb_init(void* ctx) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (!self) return 0;
    if (self->fn_init_) {
        const int32_t ok = (self->fn_init_() != 0u) ? 1 : 0;
        self->initialized_ = (ok != 0);
        std::fprintf(stderr, "[STEAM] SteamAPI_Init() -> %d\n", ok);
        return ok;
    }
    if (self->fn_init_flat_) {
        char err_msg[1024] = {};
        const int32_t res = self->fn_init_flat_(err_msg);
        const int32_t ok = (res == 0) ? 1 : 0;
        self->initialized_ = (ok != 0);
        std::fprintf(stderr, "[STEAM] SteamAPI_InitFlat() -> %d (code=%d%s%s)\n", ok, res,
                     err_msg[0] ? ", msg=" : "", err_msg);
        return ok;
    }
    if (self->fn_init_safe_) {
        const int32_t ok = (self->fn_init_safe_() != 0u) ? 1 : 0;
        self->initialized_ = (ok != 0);
        std::fprintf(stderr, "[STEAM] SteamAPI_InitSafe() -> %d\n", ok);
        return ok;
    }
    std::fprintf(stderr, "[STEAM] SteamAPI_Init() -> 0 (no init symbol exported)\n");
    return 0;
}

int32_t SteamworksDylibProvider::cb_is_running(void* ctx) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    return (self && self->fn_is_running_ && self->fn_is_running_() != 0) ? 1 : 0;
}

int32_t SteamworksDylibProvider::cb_restart(void* ctx, uint32_t app_id) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    const int32_t need = (self && self->fn_restart_ && self->fn_restart_(app_id) != 0) ? 1 : 0;
    std::fprintf(stderr, "[STEAM] SteamAPI_RestartAppIfNecessary(%u) -> %d\n", app_id, need);
    return need;
}

void SteamworksDylibProvider::cb_shutdown(void* ctx) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (self) {
        self->initialized_ = false;
        if (self->fn_shutdown_) self->fn_shutdown_();
    }
}

void SteamworksDylibProvider::cb_run_callbacks(void* ctx) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (self && self->fn_run_callbacks_) self->fn_run_callbacks_();
}

int32_t SteamworksDylibProvider::cb_get_pipe(void* ctx) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    return (self && self->fn_get_pipe_) ? self->fn_get_pipe_() : 0;
}

int32_t SteamworksDylibProvider::cb_get_user(void* ctx) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    return (self && self->fn_get_user_) ? self->fn_get_user_() : 0;
}

void* SteamworksDylibProvider::cb_create_interface(void* ctx, const char* version_utf8) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (!self || !self->fn_create_iface_ || !version_utf8) return nullptr;
    // In Steamworks SDK 1.59+ (ISteamClient021), DEPRECATED_GetISteamUnifiedMessages and
    // GetISteamAppList were removed from the middle of ISteamClient's vtable. Flat-C wrappers
    // (SteamAPI_ISteamClient_*) compiled into a modern libsteam_api.dylib dispatch through the
    // ISteamClient021 vtable, whereas legacy SteamClient() stays pinned to SteamClient017 and a
    // legacy SteamClient019/020 pointer has shifted vtable slots after GetISteamHTTP.
    // Bridge legacy SteamClient0xx (< 021) requests to SteamClient021 so every
    // SteamAPI_ISteamClient_* flat wrapper in the modern dylib matches the returned vtable.
    if (self->sdk_modern_client_vtable_ && std::strncmp(version_utf8, "SteamClient", 11) == 0) {
        const int req_ver = std::atoi(version_utf8 + 11);
        if (req_ver > 0 && req_ver < 21) {
            if (void* modern_client = self->fn_create_iface_("SteamClient021")) {
                std::fprintf(stderr,
                             "[STEAM] SteamInternal_CreateInterface(\"%s\") -> %p (bridged to "
                             "SteamClient021 for SDK 1.59+ vtable)\n",
                             version_utf8, modern_client);
                return modern_client;
            }
        }
    }
    void* iface = self->fn_create_iface_(version_utf8);
    std::fprintf(stderr, "[STEAM] SteamInternal_CreateInterface(\"%s\") -> %p\n", version_utf8,
                 iface);
    return iface;
}

void* SteamworksDylibProvider::cb_get_client_interface(void* ctx, const char* getter_name_utf8,
                                                       void* client_ptr, int32_t h_user,
                                                       int32_t h_pipe, const char* version_utf8) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (!self || !getter_name_utf8 || !client_ptr || !version_utf8) return nullptr;
    void* result = nullptr;
    auto it = self->client_getters_.find(getter_name_utf8);
    if (it != self->client_getters_.end() && it->second) {
        result = it->second(client_ptr, h_user, h_pipe, version_utf8);
    } else if (self->fn_generic_iface_) {
        // Modern SDK (1.59+) removed dedicated flat getters such as GetISteamAppList; resolve the
        // requested versioned interface through GetISteamGenericInterface instead.
        result = self->fn_generic_iface_(client_ptr, h_user, h_pipe, version_utf8);
        if (self->trace_calls_ || !result) {
            std::fprintf(stderr,
                         "[STEAM] ISteamClient_%s(\"%s\") via GetISteamGenericInterface -> %p\n",
                         getter_name_utf8, version_utf8, result);
        }
        return result;
    }
    if (self->trace_calls_ || !result) {
        std::fprintf(stderr, "[STEAM] ISteamClient_%s(\"%s\") -> %p\n", getter_name_utf8,
                     version_utf8, result);
    }
    return result;
}

void* SteamworksDylibProvider::cb_get_client_utils(void* ctx, void* client_ptr, int32_t h_pipe,
                                                   const char* version_utf8) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (!self || !self->fn_client_utils_ || !client_ptr || !version_utf8) return nullptr;
    void* result = self->fn_client_utils_(client_ptr, h_pipe, version_utf8);
    if (self->trace_calls_ || !result) {
        std::fprintf(stderr, "[STEAM] ISteamClient_GetISteamUtils(\"%s\") -> %p\n", version_utf8,
                     result);
    }
    return result;
}

int32_t SteamworksDylibProvider::cb_request_current_stats(void* ctx, void* user_stats_ptr) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (!self || !user_stats_ptr) return 0;
    if (self->fn_req_stats_) {
        const int32_t ok = (self->fn_req_stats_(user_stats_ptr) != 0u) ? 1 : 0;
        if (self->trace_calls_) {
            std::fprintf(stderr, "[STEAM] ISteamUserStats_RequestCurrentStats() -> %d\n", ok);
        }
        return ok;
    }
    if (self->sdk_stats_auto_synced_) {
        // Per Steamworks SDK 1.61+ documentation, RequestCurrentStats was removed because user
        // stats and achievements are automatically synchronized by the Steam client on init.
        // Only succeed when the real Steam session is initialized and running.
        const int32_t ok =
            (self->initialized_ && self->fn_is_running_ && self->fn_is_running_() != 0u) ? 1 : 0;
        if (self->trace_calls_) {
            std::fprintf(stderr,
                         "[STEAM] ISteamUserStats_RequestCurrentStats() [SDK 1.61+ auto-sync] -> %d\n",
                         ok);
        }
        return ok;
    }
    return 0;
}

int32_t SteamworksDylibProvider::cb_has_client_interface(void* ctx, const char* getter_name_utf8) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (!self || !getter_name_utf8) return 0;
    if (self->client_getters_.contains(getter_name_utf8)) {
        return 1;
    }
    // Allow legacy getters removed in modern SDKs (e.g. GetISteamAppList) to fall back to
    // GetISteamGenericInterface when available.
    if (self->fn_generic_iface_ != nullptr &&
        std::strncmp(getter_name_utf8, "GetISteam", 9) == 0) {
        return 1;
    }
    return 0;
}

} // namespace proscenia
