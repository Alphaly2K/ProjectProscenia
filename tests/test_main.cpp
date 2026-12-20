#include "test_harness.hpp"

#include <cstdio>

int main() {
    register_asset_tests();
    register_engine_tests();
    register_script_abi_tests();
#ifdef UNITAS_HAS_METAL
    register_metal_tests();
#endif
#ifdef UNITAS_HAS_AVAUDIO
    register_audio_tests();
#endif

    int passed = 0;
    for (const auto& tc : unitas::test::registry()) {
        const int before = unitas::test::failures();
        tc.fn();
        if (unitas::test::failures() == before) {
            std::printf("[PASS] %s\n", tc.name.c_str());
            ++passed;
        } else {
            std::printf("[FAIL] %s\n", tc.name.c_str());
        }
    }

    const int total = static_cast<int>(unitas::test::registry().size());
    std::printf("Summary: %d/%d passed, %d assertion failures\n", passed, total,
                unitas::test::failures());
    return unitas::test::failures() == 0 ? 0 : 1;
}
