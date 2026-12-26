#include "steamworks_dylib_provider.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace {

#if !defined(_WIN32)
template <typename Fn>
Fn load_stub_fn(void* lib, const char* name) {
    void* raw = dlsym(lib, name);
    Fn fn = nullptr;
    std::memcpy(&fn, &raw, sizeof(fn));
    return fn;
}

struct StubHandles {
    void* lib = nullptr;
    void (*reset)(void) = nullptr;
    void (*set_init_fail)(int32_t) = nullptr;
    void (*set_running)(uint8_t) = nullptr;
    void (*set_req_stats_result)(uint8_t) = nullptr;
    int32_t (*get_init_calls)(void) = nullptr;
    int32_t (*get_init_flat_calls)(void) = nullptr;
    int32_t (*get_applist_direct_calls)(void) = nullptr;
    int32_t (*get_generic_calls)(void) = nullptr;
    int32_t (*get_req_stats_calls)(void) = nullptr;
    const char* (*get_last_create_iface)(void) = nullptr;
    const char* (*get_last_generic_ver)(void) = nullptr;
    void* (*get_expected_client)(void) = nullptr;
    void* (*get_expected_applist)(void) = nullptr;
    void* (*get_expected_controller)(void) = nullptr;
    void* (*get_expected_user_stats)(void) = nullptr;

    bool open(const char* path) {
        lib = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
        if (!lib) lib = dlopen(path, RTLD_NOW);
        if (!lib) return false;
        reset = load_stub_fn<void (*)(void)>(lib, "stub_reset");
        set_init_fail = load_stub_fn<void (*)(int32_t)>(lib, "stub_set_init_fail");
        set_running = load_stub_fn<void (*)(uint8_t)>(lib, "stub_set_running");
        set_req_stats_result = load_stub_fn<void (*)(uint8_t)>(lib, "stub_set_req_stats_result");
        get_init_calls = load_stub_fn<int32_t (*)(void)>(lib, "stub_get_init_calls");
        get_init_flat_calls = load_stub_fn<int32_t (*)(void)>(lib, "stub_get_init_flat_calls");
        get_applist_direct_calls =
            load_stub_fn<int32_t (*)(void)>(lib, "stub_get_applist_direct_calls");
        get_generic_calls = load_stub_fn<int32_t (*)(void)>(lib, "stub_get_generic_calls");
        get_req_stats_calls = load_stub_fn<int32_t (*)(void)>(lib, "stub_get_req_stats_calls");
        get_last_create_iface =
            load_stub_fn<const char* (*)(void)>(lib, "stub_get_last_create_iface");
        get_last_generic_ver =
            load_stub_fn<const char* (*)(void)>(lib, "stub_get_last_generic_ver");
        get_expected_client = load_stub_fn<void* (*)(void)>(lib, "stub_get_expected_client");
        get_expected_applist = load_stub_fn<void* (*)(void)>(lib, "stub_get_expected_applist");
        get_expected_controller =
            load_stub_fn<void* (*)(void)>(lib, "stub_get_expected_controller");
        get_expected_user_stats =
            load_stub_fn<void* (*)(void)>(lib, "stub_get_expected_user_stats");
        return reset && set_init_fail && set_running && set_req_stats_result && get_init_calls &&
               get_init_flat_calls && get_applist_direct_calls && get_generic_calls &&
               get_req_stats_calls && get_last_create_iface && get_last_generic_ver &&
               get_expected_client && get_expected_applist && get_expected_controller &&
               get_expected_user_stats;
    }

    ~StubHandles() {
        if (lib) dlclose(lib);
    }
};
#endif

} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    (void)argc;
    (void)argv;
    return 0;
#else
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <stub_158> <stub_159> <stub_161>\n", argv[0]);
        return 2;
    }

    int failures = 0;
    auto check = [&](bool cond, const char* msg) {
        if (!cond) {
            std::fprintf(stderr, "FAIL: %s\n", msg);
            ++failures;
        }
    };

    // 1. Legacy SDK <= 1.58: direct SteamAPI_Init, direct SteamClient019, direct GetISteamAppList,
    //    direct RequestCurrentStats.
    {
        proscenia::SteamworksDylibProvider prov;
        check(prov.try_load(argv[1]), "158: try_load");
        const auto* p = prov.provider();
        check(p != nullptr, "158: provider non-null");
        StubHandles stub;
        check(stub.open(argv[1]), "158: open stub controls");
        if (p && stub.lib) {
            stub.reset();
            check(p->init(p->ctx) == 1, "158: init ok");
            check(stub.get_init_calls() == 1 && stub.get_init_flat_calls() == 0,
                  "158: called SteamAPI_Init directly");

            stub.set_init_fail(1);
            check(p->init(p->ctx) == 0, "158: failed init reported honestly");
            stub.set_init_fail(0);
            check(p->init(p->ctx) == 1, "158: re-init ok");

            void* client = p->create_interface(p->ctx, "SteamClient019");
            check(client == stub.get_expected_client(), "158: returned SteamClient019");
            check(std::strcmp(stub.get_last_create_iface(), "SteamClient019") == 0,
                  "158: SteamClient019 not rewritten");

            check(p->has_client_interface(p->ctx, "GetISteamAppList") == 1,
                  "158: has GetISteamAppList");
            void* applist = p->get_client_interface(p->ctx, "GetISteamAppList", client, 1, 1,
                                                    "STEAMAPPLIST_INTERFACE_VERSION001");
            check(applist == stub.get_expected_applist(), "158: GetISteamAppList returned obj");
            check(stub.get_applist_direct_calls() == 1 && stub.get_generic_calls() == 0,
                  "158: GetISteamAppList used direct export");

            void* ctrl = p->get_client_interface(p->ctx, "GetISteamController", client, 1, 1,
                                                 "SteamController007");
            check(ctrl == stub.get_expected_controller(), "158: GetISteamController ok");

            check(p->request_current_stats != nullptr, "158: request_current_stats present");
            check(p->request_current_stats(p->ctx, stub.get_expected_user_stats()) == 1,
                  "158: RequestCurrentStats -> 1");
            stub.set_req_stats_result(0u);
            check(p->request_current_stats(p->ctx, stub.get_expected_user_stats()) == 0,
                  "158: RequestCurrentStats -> 0 honored");
            check(stub.get_req_stats_calls() == 2, "158: called native RequestCurrentStats twice");
        }
    }

    // 2. Modern SDK 1.59-1.60: SteamAPI_InitFlat, SteamClient019 -> SteamClient021 vtable bridge,
    //    GetISteamAppList -> GetISteamGenericInterface fallback, direct RequestCurrentStats.
    {
        proscenia::SteamworksDylibProvider prov;
        check(prov.try_load(argv[2]), "159: try_load");
        const auto* p = prov.provider();
        check(p != nullptr, "159: provider non-null");
        StubHandles stub;
        check(stub.open(argv[2]), "159: open stub controls");
        if (p && stub.lib) {
            stub.reset();
            stub.set_init_fail(1);
            check(p->init(p->ctx) == 0, "159: InitFlat nonzero code -> 0");
            stub.set_init_fail(0);
            check(p->init(p->ctx) == 1, "159: InitFlat code 0 -> 1");
            check(stub.get_init_flat_calls() == 2 && stub.get_init_calls() == 0,
                  "159: called SteamAPI_InitFlat");

            void* client = p->create_interface(p->ctx, "SteamClient019");
            check(client == stub.get_expected_client(),
                  "159: SteamClient019 bridged to SteamClient021");
            check(std::strcmp(stub.get_last_create_iface(), "SteamClient021") == 0,
                  "159: requested SteamClient021 from dylib");

            void* ctrl = p->get_client_interface(p->ctx, "GetISteamController", client, 1, 1,
                                                 "SteamController007");
            check(ctrl == stub.get_expected_controller(),
                  "159: GetISteamController succeeds with bridged ISteamClient021 vtable");

            check(p->has_client_interface(p->ctx, "GetISteamAppList") == 1,
                  "159: has GetISteamAppList via GetISteamGenericInterface");
            void* applist = p->get_client_interface(p->ctx, "GetISteamAppList", client, 1, 1,
                                                    "STEAMAPPLIST_INTERFACE_VERSION001");
            check(applist == stub.get_expected_applist(),
                  "159: GetISteamAppList resolved via GetISteamGenericInterface");
            check(stub.get_generic_calls() == 1 &&
                      std::strcmp(stub.get_last_generic_ver(),
                                  "STEAMAPPLIST_INTERFACE_VERSION001") == 0,
                  "159: generic interface received exact AppList version");

            check(p->request_current_stats != nullptr, "159: request_current_stats present");
            check(p->request_current_stats(p->ctx, stub.get_expected_user_stats()) == 1,
                  "159: native RequestCurrentStats -> 1");
            check(stub.get_req_stats_calls() == 1, "159: native RequestCurrentStats invoked");
        }
    }

    // 3. Modern SDK 1.61+: same as 1.59-1.60 plus auto-synced RequestCurrentStats (no native
    //    symbol) that ONLY succeeds when real InitFlat succeeded AND Steam is running.
    {
        proscenia::SteamworksDylibProvider prov;
        check(prov.try_load(argv[3]), "161: try_load");
        const auto* p = prov.provider();
        check(p != nullptr, "161: provider non-null");
        StubHandles stub;
        check(stub.open(argv[3]), "161: open stub controls");
        if (p && stub.lib) {
            stub.reset();
            check(p->request_current_stats != nullptr,
                  "161: request_current_stats bridged for SDK 1.61+");
            // Before init -> must return 0 (never spoof!).
            check(p->request_current_stats(p->ctx, stub.get_expected_user_stats()) == 0,
                  "161: RequestCurrentStats -> 0 before init");

            // Failed init -> must return 0.
            stub.set_init_fail(1);
            check(p->init(p->ctx) == 0, "161: failed InitFlat -> 0");
            check(p->request_current_stats(p->ctx, stub.get_expected_user_stats()) == 0,
                  "161: RequestCurrentStats -> 0 after failed init");

            // Successful init + Steam running -> returns 1 for non-null user_stats_ptr.
            stub.set_init_fail(0);
            check(p->init(p->ctx) == 1, "161: InitFlat -> 1");
            check(p->request_current_stats(p->ctx, nullptr) == 0,
                  "161: RequestCurrentStats -> 0 for null user_stats_ptr");
            check(p->request_current_stats(p->ctx, stub.get_expected_user_stats()) == 1,
                  "161: RequestCurrentStats -> 1 after real InitFlat + Steam running");

            // Steam stops running -> returns 0.
            stub.set_running(0u);
            check(p->request_current_stats(p->ctx, stub.get_expected_user_stats()) == 0,
                  "161: RequestCurrentStats -> 0 when Steam not running");
            stub.set_running(1u);

            // Shutdown -> returns 0.
            p->shutdown(p->ctx);
            check(p->request_current_stats(p->ctx, stub.get_expected_user_stats()) == 0,
                  "161: RequestCurrentStats -> 0 after shutdown");

            // RestartAppIfNecessary still forwarded faithfully.
            check(p->restart_app_if_necessary(p->ctx, 1044620u) == 0, "161: restart 1044620 -> 0");
            check(p->restart_app_if_necessary(p->ctx, 999999u) == 1, "161: restart 999999 -> 1");
        }
    }

    if (failures != 0) {
        std::fprintf(stderr, "steamworks_provider test failed (%d errors)\n", failures);
        return 1;
    }
    std::printf("[OK] steamworks_provider version-differentiated tests passed\n");
    return 0;
#endif
}
