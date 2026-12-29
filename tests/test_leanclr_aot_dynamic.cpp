#include "leanclr_backend.h"

#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <fixture_module> <forbid|allow>\n", argv[0]);
        return 2;
    }
    const char* fixture_path = argv[1];
    const bool allow = (std::strcmp(argv[2], "allow") == 0);
    const char* bcl_dir = "/Users/alphaly/.gemini/antigravity/brain/"
                          "6a5b5e4a-56dd-4590-8d66-a6171c994b64/scratch/leanclr_src/"
                          "src/libraries/mono-4.5";

    const auto* desc = proscenia_leanclr_backend_descriptor();
    if (!desc) {
        std::fprintf(stderr, "FAIL: null leanclr backend descriptor\n");
        return 1;
    }
    proscenia_leanclr_set_aot_module_path(fixture_path);

    char err_buf[512] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    proscenia_script_host_t* host = nullptr;
    if (desc->create_host(&host, &err) != PROSCENIA_SCRIPT_OK) {
        std::fprintf(stderr, "FAIL: create_host: %s\n", err_buf);
        return 1;
    }

    proscenia_script_host_config_t cfg{};
    cfg.abi_version = PROSCENIA_SCRIPT_ABI_VERSION;
    cfg.struct_size = sizeof(cfg);
    cfg.forbid_jit = allow ? 0u : 1u;
    cfg.bcl_dir_utf8 = bcl_dir;

    const auto rc = host->vtable->init(host, &cfg, &err);
    const int loaded = proscenia_leanclr_is_aot_loaded();
    host->vtable->destroy(host);

    if (rc != PROSCENIA_SCRIPT_OK) {
        std::fprintf(stderr, "FAIL: init returned %d: %s\n", static_cast<int>(rc), err_buf);
        return 1;
    }
    if (allow && loaded != 1) {
        std::fprintf(stderr, "FAIL: expected LeanAOT loaded when forbid_jit=0\n");
        return 1;
    }
    if (!allow && loaded != 0) {
        std::fprintf(stderr, "FAIL: expected LeanAOT skipped when forbid_jit=1\n");
        return 1;
    }
    std::printf("PASS: leanclr_aot_dynamic (%s) loaded=%d\n", argv[2], loaded);
    return 0;
}
