#include "proscenia/platform/steamworks_provider.h"
#include "proscenia/script_abi/proscenia_script_host.h"

#include <stddef.h>

/* Verifies that pure C11 boundary headers compile strictly as C11. */
int main(void) {
    proscenia_script_host_config_t cfg = {0};
    cfg.struct_size = (uint32_t)sizeof(cfg);
    cfg.abi_version = PROSCENIA_SCRIPT_ABI_VERSION;
    cfg.forbid_jit = 1u;

    proscenia_steamworks_provider_t steam = {0};
    steam.struct_size = (uint32_t)sizeof(steam);
    steam.abi_version = PROSCENIA_STEAMWORKS_PROVIDER_ABI_VERSION;

    proscenia_value_t v = {0};
    v.kind = PROSCENIA_VAL_BYTES;
    v.as.bytes.size = 4u;
    v.kind = PROSCENIA_VAL_I32;
    v.as.i32 = 42;

    return (cfg.forbid_jit == 1u && steam.abi_version == 1u && v.as.i32 == 42) ? 0 : 1;
}
