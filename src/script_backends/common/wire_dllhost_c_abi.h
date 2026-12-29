#ifndef PROSCENIA_COMMON_WIRE_DLLHOST_C_ABI_H
#define PROSCENIA_COMMON_WIRE_DLLHOST_C_ABI_H

/*
 * Pure C11 ABI contract for dynamically loaded libwire_dllhost.{dylib,so}.
 * Shared between proscenia_backend_leanclr (P/Invoke PE32+ host) and
 * proscenia_backend_il2cpp_wire (No-JIT interpreted Win64 IL2CPP backend).
 *
 * All v1 symbols remain unchanged; guest-to-host callback trampolines are
 * additive optional symbols discovered via dlsym().
 */

#include <stddef.h>
#include <stdint.h>

#define PROSCENIA_WIRE_DLLHOST_ABI_VERSION 1u

#define WIRE_DLLHOST_RET_FLAG_XMM0 (1u << 0)

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WireDllHost WireDllHost;

/*
 * Snapshot of Win64 x64 calling-convention state at entry to a host callback stub.
 *
 * On entry:
 *   rcx, rdx, r8, r9     : GP argument registers (slots 0..3)
 *   xmm0..xmm3           : low 64 bits of XMM0..XMM3 (FP slots 0..3)
 *   rsp                  : guest RSP at function entry before prologue:
 *                            [rsp + 0x00] = return address
 *                            [rsp + 0x08..0x27] = 32-byte shadow space
 *                            [rsp + 0x28 + (k - 4) * 8] = argument slot k (k >= 4)
 *
 * On return from callback:
 *   ret_rax              : value written to guest RAX
 *   ret_xmm0             : value written to low 64 bits of guest XMM0
 *   ret_flags            : bit 0 (WIRE_DLLHOST_RET_FLAG_XMM0) indicates XMM0 return
 */
typedef struct wire_dllhost_call_frame {
    uint64_t rcx;
    uint64_t rdx;
    uint64_t r8;
    uint64_t r9;
    uint64_t xmm0;
    uint64_t xmm1;
    uint64_t xmm2;
    uint64_t xmm3;
    uint64_t rsp;
    uint64_t ret_rax;
    uint64_t ret_xmm0;
    uint32_t ret_flags;
    uint32_t reserved;
} wire_dllhost_call_frame_t;

typedef int32_t (*wire_dllhost_callback_fn)(
    WireDllHost *host,
    void *user_data,
    wire_dllhost_call_frame_t *frame
);

typedef struct proscenia_wire_dllhost_api {
    /* Required v1 exports */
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

    /* Optional additive exports for guest-to-host No-JIT callback trampolines (may be NULL) */
    uint64_t (*register_callback)(WireDllHost *host, wire_dllhost_callback_fn cb, void *user_data);
    int32_t (*unregister_callback)(WireDllHost *host, uint64_t guest_addr);

    /* Optional additive export to enable/disable Wire's native JIT on JIT-capable targets */
    int32_t (*set_jit_enabled)(WireDllHost *host, int32_t enabled);
} proscenia_wire_dllhost_api_t;

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_COMMON_WIRE_DLLHOST_C_ABI_H */
