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

    fn_init_ = load_sym<InitFn>(dylib_, "SteamAPI_Init");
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
    provider_.request_current_stats = fn_req_stats_ ? cb_request_current_stats : nullptr;
    provider_.has_client_interface = cb_has_client_interface;

    std::fprintf(stderr, "[STEAM] loaded native libsteam_api from %s\n", dylib_path);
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
    fn_init_ = nullptr;
    fn_is_running_ = nullptr;
    fn_restart_ = nullptr;
    fn_shutdown_ = nullptr;
    fn_run_callbacks_ = nullptr;
    fn_get_pipe_ = nullptr;
    fn_get_user_ = nullptr;
    fn_create_iface_ = nullptr;
    fn_client_utils_ = nullptr;
    fn_req_stats_ = nullptr;
    client_getters_.clear();
    provider_ = {};
}

int32_t SteamworksDylibProvider::cb_init(void* ctx) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    const int32_t ok = (self && self->fn_init_ && self->fn_init_() != 0) ? 1 : 0;
    std::fprintf(stderr, "[STEAM] SteamAPI_Init() -> %d\n", ok);
    return ok;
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
    if (self && self->fn_shutdown_) self->fn_shutdown_();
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
    auto it = self->client_getters_.find(getter_name_utf8);
    if (it == self->client_getters_.end() || !it->second) return nullptr;
    return it->second(client_ptr, h_user, h_pipe, version_utf8);
}

void* SteamworksDylibProvider::cb_get_client_utils(void* ctx, void* client_ptr, int32_t h_pipe,
                                                   const char* version_utf8) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (!self || !self->fn_client_utils_ || !client_ptr || !version_utf8) return nullptr;
    return self->fn_client_utils_(client_ptr, h_pipe, version_utf8);
}

int32_t SteamworksDylibProvider::cb_request_current_stats(void* ctx, void* user_stats_ptr) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    return (self && self->fn_req_stats_ && user_stats_ptr && self->fn_req_stats_(user_stats_ptr))
               ? 1
               : 0;
}

int32_t SteamworksDylibProvider::cb_has_client_interface(void* ctx, const char* getter_name_utf8) {
    auto* self = static_cast<SteamworksDylibProvider*>(ctx);
    if (!self || !getter_name_utf8) return 0;
    return self->client_getters_.contains(getter_name_utf8) ? 1 : 0;
}

} // namespace proscenia
