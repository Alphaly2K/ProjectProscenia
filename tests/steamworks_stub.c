/*
 * Synthetic clean-room Steamworks flat-C ABI stub shared library for unit tests.
 *
 * Compiled three ways (STEAM_STUB_ERA = 158, 159, 161) to exercise
 * SteamworksDylibProvider's version-differentiated behavior across SDK eras
 * without touching or bundling any Valve software:
 *   - 158 (SDK <= 1.58): SteamAPI_Init, ISteamClient_GetISteamAppList,
 *                        ISteamUserStats_RequestCurrentStats.
 *   - 159 (SDK 1.59-1.60): SteamAPI_InitFlat (no SteamAPI_Init),
 *                          ISteamClient021 vtable (no GetISteamAppList),
 *                          ISteamUserStats_RequestCurrentStats still present.
 *   - 161 (SDK 1.61+): SteamAPI_InitFlat, ISteamClient021 vtable,
 *                      ISteamUserStats_RequestCurrentStats removed (auto-sync),
 *                      ISteamUserStats_StoreStats exported.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#define STUB_EXPORT __declspec(dllexport)
#else
#define STUB_EXPORT __attribute__((visibility("default")))
#endif

static int32_t g_init_mode = 0; /* 0 = succeed, 1 = fail */
static uint8_t g_is_running = 1u;
static uint8_t g_req_stats_result = 1u;
static int32_t g_init_calls = 0;
static int32_t g_init_flat_calls = 0;
static int32_t g_applist_direct_calls = 0;
static int32_t g_generic_calls = 0;
static int32_t g_req_stats_calls = 0;
static char g_last_create_iface[128] = {0};
static char g_last_generic_ver[128] = {0};

static int g_client_v019_obj = 19;
static int g_client_v021_obj = 21;
static int g_user_obj = 100;
static int g_controller_obj = 101;
static int g_applist_obj = 102;
static int g_utils_obj = 103;
static int g_user_stats_obj = 104;

STUB_EXPORT void stub_reset(void) {
    g_init_mode = 0;
    g_is_running = 1u;
    g_req_stats_result = 1u;
    g_init_calls = 0;
    g_init_flat_calls = 0;
    g_applist_direct_calls = 0;
    g_generic_calls = 0;
    g_req_stats_calls = 0;
    g_last_create_iface[0] = '\0';
    g_last_generic_ver[0] = '\0';
}

STUB_EXPORT void stub_set_init_fail(int32_t fail) { g_init_mode = fail; }
STUB_EXPORT void stub_set_running(uint8_t running) { g_is_running = running; }
STUB_EXPORT void stub_set_req_stats_result(uint8_t res) { g_req_stats_result = res; }
STUB_EXPORT int32_t stub_get_init_calls(void) { return g_init_calls; }
STUB_EXPORT int32_t stub_get_init_flat_calls(void) { return g_init_flat_calls; }
STUB_EXPORT int32_t stub_get_applist_direct_calls(void) { return g_applist_direct_calls; }
STUB_EXPORT int32_t stub_get_generic_calls(void) { return g_generic_calls; }
STUB_EXPORT int32_t stub_get_req_stats_calls(void) { return g_req_stats_calls; }
STUB_EXPORT const char* stub_get_last_create_iface(void) { return g_last_create_iface; }
STUB_EXPORT const char* stub_get_last_generic_ver(void) { return g_last_generic_ver; }
STUB_EXPORT void* stub_get_expected_client(void) {
#if STEAM_STUB_ERA <= 158
    return &g_client_v019_obj;
#else
    return &g_client_v021_obj;
#endif
}
STUB_EXPORT void* stub_get_expected_applist(void) { return &g_applist_obj; }
STUB_EXPORT void* stub_get_expected_controller(void) { return &g_controller_obj; }
STUB_EXPORT void* stub_get_expected_user_stats(void) { return &g_user_stats_obj; }

#if STEAM_STUB_ERA <= 158
STUB_EXPORT uint8_t SteamAPI_Init(void) {
    ++g_init_calls;
    return g_init_mode == 0 ? 1u : 0u;
}
#else
STUB_EXPORT int32_t SteamAPI_InitFlat(char* err_msg) {
    ++g_init_flat_calls;
    if (g_init_mode != 0) {
        if (err_msg) {
            snprintf(err_msg, 1024u, "stub init failed");
        }
        return 2; /* k_ESteamAPIInitResult_NoSteamClient */
    }
    return 0; /* k_ESteamAPIInitResult_OK */
}
#endif

STUB_EXPORT uint8_t SteamAPI_IsSteamRunning(void) { return g_is_running; }

STUB_EXPORT uint8_t SteamAPI_RestartAppIfNecessary(uint32_t app_id) {
    return (app_id == 999999u) ? 1u : 0u;
}

STUB_EXPORT void SteamAPI_Shutdown(void) {}
STUB_EXPORT void SteamAPI_RunCallbacks(void) {}
STUB_EXPORT int32_t SteamAPI_GetHSteamPipe(void) { return 1; }
STUB_EXPORT int32_t SteamAPI_GetHSteamUser(void) { return 1; }

STUB_EXPORT void* SteamInternal_CreateInterface(const char* ver) {
    if (!ver) return NULL;
    snprintf(g_last_create_iface, sizeof(g_last_create_iface), "%s", ver);
    if (strcmp(ver, "SteamClient019") == 0) return &g_client_v019_obj;
    if (strcmp(ver, "SteamClient021") == 0) return &g_client_v021_obj;
    return NULL;
}

STUB_EXPORT void* SteamAPI_ISteamClient_GetISteamUser(void* client, int32_t h_user, int32_t h_pipe,
                                                      const char* ver) {
    (void)h_user;
    (void)h_pipe;
    (void)ver;
    return client ? &g_user_obj : NULL;
}

STUB_EXPORT void* SteamAPI_ISteamClient_GetISteamController(void* client, int32_t h_user,
                                                            int32_t h_pipe, const char* ver) {
    (void)h_user;
    (void)h_pipe;
    (void)ver;
    /* Simulate ISteamClient021 vtable mismatch: modern dylib fails if given legacy SteamClient019 */
#if STEAM_STUB_ERA >= 159
    if (client != &g_client_v021_obj) return NULL;
#else
    if (client != &g_client_v019_obj) return NULL;
#endif
    return &g_controller_obj;
}

STUB_EXPORT void* SteamAPI_ISteamClient_GetISteamGenericInterface(void* client, int32_t h_user,
                                                                  int32_t h_pipe, const char* ver) {
    (void)h_user;
    (void)h_pipe;
    ++g_generic_calls;
    if (ver) {
        snprintf(g_last_generic_ver, sizeof(g_last_generic_ver), "%s", ver);
    }
    if (!client || !ver) return NULL;
    if (strcmp(ver, "STEAMAPPLIST_INTERFACE_VERSION001") == 0) return &g_applist_obj;
    return NULL;
}

#if STEAM_STUB_ERA <= 158
STUB_EXPORT void* SteamAPI_ISteamClient_GetISteamAppList(void* client, int32_t h_user,
                                                         int32_t h_pipe, const char* ver) {
    (void)h_user;
    (void)h_pipe;
    (void)ver;
    ++g_applist_direct_calls;
    return (client == &g_client_v019_obj) ? &g_applist_obj : NULL;
}
#endif

STUB_EXPORT void* SteamAPI_ISteamClient_GetISteamUtils(void* client, int32_t h_pipe,
                                                       const char* ver) {
    (void)h_pipe;
    (void)ver;
    return client ? &g_utils_obj : NULL;
}

STUB_EXPORT uint8_t SteamAPI_ISteamUserStats_StoreStats(void* stats) {
    return stats ? 1u : 0u;
}

#if STEAM_STUB_ERA <= 160
STUB_EXPORT uint8_t SteamAPI_ISteamUserStats_RequestCurrentStats(void* stats) {
    ++g_req_stats_calls;
    return stats ? g_req_stats_result : 0u;
}
#endif
