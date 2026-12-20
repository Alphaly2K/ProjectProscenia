#include "unitas/script_abi/unitas_script_host.h"

#include <stddef.h>

/* Verifies that unitas_script_host.h compiles strictly as pure C11. */
int main(void) {
    unitas_script_host_config_t cfg = {0};
    cfg.struct_size = (uint32_t)sizeof(cfg);
    cfg.abi_version = UNITAS_SCRIPT_ABI_VERSION;
    cfg.forbid_jit = 1u;

    unitas_value_t v = {0};
    v.kind = UNITAS_VAL_I32;
    v.as.i32 = 42;

    return (cfg.forbid_jit == 1u && v.as.i32 == 42) ? 0 : 1;
}
