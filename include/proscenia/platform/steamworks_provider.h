#ifndef PROSCENIA_PLATFORM_STEAMWORKS_PROVIDER_H
#define PROSCENIA_PLATFORM_STEAMWORKS_PROVIDER_H

/*
 * Pure C11 optional Steamworks provider boundary.
 *
 * Allows any scripting backend (LeanCLR, Mono, CoreCLR, Blink) to forward
 * Steamworks.NET / C API calls to an external host-supplied implementation
 * (e.g. macOS runtime dlopen of a user's installed libsteam_api.dylib, or a
 * future authenticated provider) without coupling engine or VM code to Steam
 * libraries, dynamic loaders, or environment variables.
 *
 * Never vendored, copied, or used to bypass/spoof DRM: when no provider is
 * attached (or a call fails), backends must report failure / NULL honestly.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PROSCENIA_STEAMWORKS_PROVIDER_ABI_VERSION 1u

typedef struct proscenia_steamworks_provider {
    uint32_t struct_size;
    uint32_t abi_version;
    void *ctx;

    /* Core lifecycle / session queries (all callbacks may be NULL). */
    int32_t (*init)(void *ctx);
    int32_t (*is_steam_running)(void *ctx);
    int32_t (*restart_app_if_necessary)(void *ctx, uint32_t app_id);
    void (*shutdown)(void *ctx);
    void (*run_callbacks)(void *ctx);
    int32_t (*get_h_steam_pipe)(void *ctx);
    int32_t (*get_h_steam_user)(void *ctx);

    /* Interface lookup and Steamworks.NET flat-API bridges (may be NULL). */
    void *(*create_interface)(void *ctx, const char *version_utf8);
    void *(*get_client_interface)(void *ctx, const char *getter_name_utf8, void *client_ptr,
                                  int32_t h_user, int32_t h_pipe, const char *version_utf8);
    void *(*get_client_utils)(void *ctx, void *client_ptr, int32_t h_pipe,
                              const char *version_utf8);
    int32_t (*request_current_stats)(void *ctx, void *user_stats_ptr);
    int32_t (*has_client_interface)(void *ctx, const char *getter_name_utf8);
} proscenia_steamworks_provider_t;

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PROSCENIA_PLATFORM_STEAMWORKS_PROVIDER_H */
