#include "proscenia/core/memory.hpp"

#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace proscenia {

void release_allocator_memory() noexcept {
#if defined(__APPLE__)
    malloc_zone_pressure_relief(nullptr, 0);
#elif defined(__GLIBC__)
    (void)malloc_trim(0);
#endif
}

} // namespace proscenia
