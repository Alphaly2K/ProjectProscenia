#pragma once

#include "proscenia/platform/steamworks_provider.h"

#include <string>
#include <unordered_map>

namespace proscenia {

// Optional host-side Steamworks provider that dynamically loads a user-supplied
// native libsteam_api.dylib at runtime (via PROSCENIA_STEAM_API_DYLIB + optional
// PROSCENIA_STEAM_APP_ID). Never bundles, copies, or bypasses Valve software/DRM.
class SteamworksDylibProvider {
public:
    SteamworksDylibProvider() = default;
    ~SteamworksDylibProvider();

    SteamworksDylibProvider(const SteamworksDylibProvider&) = delete;
    SteamworksDylibProvider& operator=(const SteamworksDylibProvider&) = delete;

    // Attempts to load from PROSCENIA_STEAM_API_DYLIB; returns true if loaded.
    bool try_load_from_env();
    bool try_load(const char* dylib_path, const char* app_id = nullptr);
    void close();

    [[nodiscard]] bool is_loaded() const noexcept { return dylib_ != nullptr; }
    [[nodiscard]] const std::string& dylib_path() const noexcept { return dylib_path_; }
    [[nodiscard]] const proscenia_steamworks_provider_t* provider() const noexcept {
        return dylib_ ? &provider_ : nullptr;
    }

private:
    using InitFn = uint8_t (*)(void);
    using InitFlatFn = int32_t (*)(char*);
    using IsRunningFn = uint8_t (*)(void);
    using RestartFn = uint8_t (*)(uint32_t);
    using ShutdownFn = void (*)(void);
    using RunCallbacksFn = void (*)(void);
    using GetHandleFn = int32_t (*)(void);
    using CreateInterfaceFn = void* (*)(const char*);
    using ClientGet4Fn = void* (*)(void*, int32_t, int32_t, const char*);
    using ClientGet3Fn = void* (*)(void*, int32_t, const char*);
    using ReqStatsFn = uint8_t (*)(void*);

    static int32_t cb_init(void* ctx);
    static int32_t cb_is_running(void* ctx);
    static int32_t cb_restart(void* ctx, uint32_t app_id);
    static void cb_shutdown(void* ctx);
    static void cb_run_callbacks(void* ctx);
    static int32_t cb_get_pipe(void* ctx);
    static int32_t cb_get_user(void* ctx);
    static void* cb_create_interface(void* ctx, const char* version_utf8);
    static void* cb_get_client_interface(void* ctx, const char* getter_name_utf8, void* client_ptr,
                                         int32_t h_user, int32_t h_pipe, const char* version_utf8);
    static void* cb_get_client_utils(void* ctx, void* client_ptr, int32_t h_pipe,
                                     const char* version_utf8);
    static int32_t cb_request_current_stats(void* ctx, void* user_stats_ptr);
    static int32_t cb_has_client_interface(void* ctx, const char* getter_name_utf8);

    void* dylib_ = nullptr;
    std::string dylib_path_;
    InitFn fn_init_ = nullptr;
    InitFlatFn fn_init_flat_ = nullptr;
    InitFn fn_init_safe_ = nullptr;
    IsRunningFn fn_is_running_ = nullptr;
    RestartFn fn_restart_ = nullptr;
    ShutdownFn fn_shutdown_ = nullptr;
    RunCallbacksFn fn_run_callbacks_ = nullptr;
    GetHandleFn fn_get_pipe_ = nullptr;
    GetHandleFn fn_get_user_ = nullptr;
    CreateInterfaceFn fn_create_iface_ = nullptr;
    ClientGet4Fn fn_generic_iface_ = nullptr;
    ClientGet3Fn fn_client_utils_ = nullptr;
    ReqStatsFn fn_req_stats_ = nullptr;
    bool sdk_modern_init_ = false;
    bool sdk_modern_client_vtable_ = false;
    bool sdk_stats_auto_synced_ = false;
    bool initialized_ = false;
    bool trace_calls_ = false;
    std::unordered_map<std::string, ClientGet4Fn> client_getters_;
    proscenia_steamworks_provider_t provider_{};
};

} // namespace proscenia
