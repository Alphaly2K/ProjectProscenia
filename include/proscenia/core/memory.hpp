#pragma once

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace proscenia {

// Releases unused allocator pages back to the OS on platforms that expose a trim API.
void release_allocator_memory() noexcept;

// Returns true when the current target platform permits runtime code generation (JIT).
// Strictly false on iOS / Apple mobile platforms and WebAssembly (App Store / sandbox policy).
[[nodiscard]] constexpr bool target_allows_jit() noexcept {
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(__EMSCRIPTEN__)
    return false;
#else
    return true;
#endif
}

} // namespace proscenia
