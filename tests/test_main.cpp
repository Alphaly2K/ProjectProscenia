#include "test_harness.hpp"

#include <cstdio>

int main() {
    register_asset_tests();
    register_engine_tests();
    register_script_abi_tests();
#ifdef PROSCENIA_HAS_METAL
    register_metal_tests();
#endif
#ifdef PROSCENIA_HAS_AVAUDIO
    register_audio_tests();
#endif
#ifdef PROSCENIA_HAS_TYRANOR_COMPAT
    register_tyranor_compat_tests();
#endif

    int passed = 0;
    for (const auto& tc : proscenia::test::registry()) {
        const int before = proscenia::test::failures();
        tc.fn();
        if (proscenia::test::failures() == before) {
            std::printf("[PASS] %s\n", tc.name.c_str());
            ++passed;
        } else {
            std::printf("[FAIL] %s\n", tc.name.c_str());
        }
    }

    const int total = static_cast<int>(proscenia::test::registry().size());
    std::printf("Summary: %d/%d passed, %d assertion failures\n", passed, total,
                proscenia::test::failures());
    return proscenia::test::failures() == 0 ? 0 : 1;
}
