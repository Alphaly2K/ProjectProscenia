#ifndef PROSCENIA_WIRE_DLLHOST_C_ABI_H
#define PROSCENIA_WIRE_DLLHOST_C_ABI_H

#include <stddef.h>
#include <stdint.h>

#define PROSCENIA_WIRE_DLLHOST_ABI_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WireDllHost WireDllHost;

typedef struct proscenia_wire_dllhost_api {
    uint32_t (*abi_version)(void);
    WireDllHost *(*load)(const char *dll_path, uint64_t init_budget, char *err, size_t err_cap);
    void (*destroy)(WireDllHost *host);
    uint64_t (*find_export)(const WireDllHost *host, const char *name);
    uint64_t (*alloc)(WireDllHost *host, uint64_t size);
    int32_t (*free_mem)(WireDllHost *host, uint64_t addr);
    int32_t (*write_mem)(WireDllHost *host, uint64_t addr, const uint8_t *data, size_t len);
    int32_t (*read_mem)(const WireDllHost *host, uint64_t addr, uint8_t *out, size_t len);
    int32_t (*call_ex)(WireDllHost *host, uint64_t target, const uint64_t *args, size_t nargs,
                       const uint64_t *fp_args, uint8_t fp_mask, uint64_t budget, uint64_t *out_ret,
                       uint64_t *out_xmm0, char *err, size_t err_cap);
    uint64_t (*retired_instructions)(const WireDllHost *host);
} proscenia_wire_dllhost_api_t;

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_WIRE_DLLHOST_C_ABI_H */
