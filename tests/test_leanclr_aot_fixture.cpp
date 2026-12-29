#include "metadata/rt_metadata.h"
#include "public/leanclr.h"

#include <cstdint>

namespace {

constexpr uint32_t kExecutionProtocolV2 = 2u << 8;

const leanclr::metadata::RtAotModuleData kFixtureModule = {
    "ProsceniaAotFixture",
    nullptr,
    nullptr,
    nullptr,
    0u,
    nullptr,
    0u,
    kExecutionProtocolV2,
};

const leanclr::metadata::RtAotModuleData* kFixtureModules[] = {
    &kFixtureModule,
};

const leanclr::metadata::RtAotModulesData kModulesData = {
    kFixtureModules,
    1u,
    nullptr,
    0u,
    nullptr,
    0u,
};

} // namespace

extern "C" const leanclr::metadata::RtAotModulesData* proscenia_leanaot_get_modules_data(void) {
    // Touch a LeanCLR runtime symbol exported by the host executable to prove
    // dynamic back-binding works on W^X-capable platforms.
    (void)leanclr_get_assembly_count();
    return &kModulesData;
}
