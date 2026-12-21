#pragma once

#include <malloc/malloc.h>

static inline size_t malloc_usable_size(const void* ptr) {
    return malloc_size(const_cast<void*>(ptr));
}
