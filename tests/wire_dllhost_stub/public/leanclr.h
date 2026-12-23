#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct LeanclrMethodInfo LeanclrMethodInfo;
typedef struct LeanclrException LeanclrException;
typedef struct LeanclrStackObject LeanclrStackObject;
typedef void* LeanclrMethodPointer;
typedef void (*LeanclrThunk)(LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject*, LeanclrStackObject*, LeanclrException**);

#ifdef __cplusplus
extern "C" {
#endif

void leanclr_get_argument(const LeanclrStackObject* args, size_t* off, void* dst, size_t n);
void leanclr_set_return_value(LeanclrStackObject* ret, const void* src, size_t n);
void leanclr_register_pinvoke_func(const char* key, void* unused, LeanclrThunk fn);

#ifdef __cplusplus
}
#endif
