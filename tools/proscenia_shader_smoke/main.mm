#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/serialized_file.hpp"
#include "proscenia/assets/shader_probe.hpp"

#include "hlslcc.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

class SilentReflection final : public HLSLccReflection {
public:
    std::vector<std::string> errors;
    void OnDiagnostics(const std::string& error, int line, bool isError) override {
        if (isError && errors.size() < 4u) {
            errors.push_back("L" + std::to_string(line) + ": " + error);
        }
    }
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "Usage: proscenia_shader_smoke <serialized_assets_file> [--limit N] [--skip N] [--dump-sample]\n");
        return 2;
    }

    size_t limit = 0;
    size_t skip_idx = 0;
    bool dump_sample = false;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--limit" && i + 1 < argc) {
            limit = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (a == "--skip" && i + 1 < argc) {
            skip_idx = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (a == "--dump-sample") {
            dump_sample = true;
        }
    }

    auto raw_r = proscenia::read_file_bytes(argv[1], 1024ull * 1024ull * 1024ull);
    if (!raw_r) {
        std::fprintf(stderr, "read failed: %s\n", raw_r.error().message.c_str());
        return 1;
    }
    auto sf_r = proscenia::SerializedFile::parse(raw_r.value());
    if (!sf_r) {
        std::fprintf(stderr, "SerializedFile parse failed: %s\n", sf_r.error().message.c_str());
        return 1;
    }

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        std::fprintf(stderr, "No Metal device available\n");
        return 1;
    }

    size_t shaders = 0;
    size_t dxbc_total = 0;
    size_t rdef_synth = 0;
    size_t hlslcc_ok = 0;
    size_t hlslcc_fail = 0;
    size_t msl_ok = 0;
    size_t msl_fail = 0;
    size_t printed_hlslcc_err = 0;
    size_t printed_msl_err = 0;
    bool dumped = false;

    const unsigned int flags =
        HLSLCC_FLAG_UNIFORM_BUFFER_OBJECT | HLSLCC_FLAG_INOUT_SEMANTIC_NAMES |
        HLSLCC_FLAG_TRANSLATE_MATRICES | HLSLCC_FLAG_KEEP_VARYING_LOCATIONS;

    for (const auto& obj : sf_r.value().objects) {
        if (obj.class_id != 48) continue;
        ++shaders;
        auto payload_r = sf_r.value().object_payload(raw_r.value(), obj);
        if (!payload_r) continue;
        auto blobs_r = proscenia::extract_shader_dxbc_blobs(payload_r.value(), 4u);
        if (!blobs_r) continue;

        for (const auto& blob : blobs_r.value()) {
            if (limit > 0 && dxbc_total >= limit) break;
            ++dxbc_total;
            if (skip_idx > 0 && dxbc_total == skip_idx) continue;

            std::vector<uint8_t> patched = proscenia::synthesize_dxbc_rdef(blob.bytes);
            if (!blob.info.has_rdef) ++rdef_synth;

            HLSLccSamplerPrecisionInfo prec;
            GlExtensions ext{};
            SilentReflection refl;
            GLSLShader result{};
            const int ok = TranslateHLSLFromMem(
                reinterpret_cast<const char*>(patched.data()), flags, LANG_METAL, &ext,
                nullptr, prec, refl, &result);
            if (!ok || result.sourceCode.empty()) {
                ++hlslcc_fail;
                if (printed_hlslcc_err < 3u) {
                    ++printed_hlslcc_err;
                    std::fprintf(stderr, "  [hlslcc-fail] stage=%s sm%u.%u sz=%u %s\n",
                                 proscenia::dxbc_stage_name(blob.info.stage),
                                 blob.info.major_version, blob.info.minor_version,
                                 blob.info.total_size,
                                 refl.errors.empty() ? "" : refl.errors[0].c_str());
                }
                continue;
            }
            ++hlslcc_ok;

            if (dump_sample && !dumped && blob.info.stage == proscenia::DxbcStage::Pixel) {
                dumped = true;
                std::printf("=== SAMPLE MSL (%s sm%u.%u) ===\n%s\n=== END SAMPLE ===\n",
                            proscenia::dxbc_stage_name(blob.info.stage), blob.info.major_version,
                            blob.info.minor_version, result.sourceCode.c_str());
            }

            @autoreleasepool {
                NSString* src = [[NSString alloc] initWithBytes:result.sourceCode.data()
                                                         length:result.sourceCode.size()
                                                       encoding:NSUTF8StringEncoding];
                NSError* err = nil;
                MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
                id<MTLLibrary> lib = [device newLibraryWithSource:src options:opts error:&err];
                if (lib) {
                    ++msl_ok;
                } else {
                    ++msl_fail;
                    if (printed_msl_err < 5u) {
                        ++printed_msl_err;
                        const char* em = err ? err.localizedDescription.UTF8String : "unknown";
                        std::fprintf(stderr, "  [msl-fail] stage=%s sm%u.%u: %s\n",
                                     proscenia::dxbc_stage_name(blob.info.stage),
                                     blob.info.major_version, blob.info.minor_version, em);
                    }
                }
            }
        }
        if (limit > 0 && dxbc_total >= limit) break;
    }

    std::printf(
        "shader_smoke: shaders=%zu dxbc=%zu rdef_synth=%zu hlslcc_ok=%zu hlslcc_fail=%zu msl_ok=%zu msl_fail=%zu\n",
        shaders, dxbc_total, rdef_synth, hlslcc_ok, hlslcc_fail, msl_ok, msl_fail);
    return 0;
}
