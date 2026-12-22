#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/player_probe.hpp"
#include "proscenia/render/metal_render_backend.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: proscenia_render_smoke <unity-game-dir> [asset-file]\n");
        return 2;
    }
    const std::string game_dir = argv[1];
    const std::string asset_file = argc >= 3 ? argv[2] : "resources.assets";

    auto probe_r = proscenia::probe_player_directory(game_dir);
    if (!probe_r) {
        std::fprintf(stderr, "error: %s\n", probe_r.error().message.c_str());
        return 1;
    }
    proscenia::AssetDatabase db(probe_r.value().data_dir_path);
    auto sf_r = db.load_file(asset_file);
    if (!sf_r) {
        std::fprintf(stderr, "error: %s\n", sf_r.error().message.c_str());
        return 1;
    }
    const auto& sf = *sf_r.value();

    // Pick the first real compressed DXT5 Texture2D (or any decodable Texture2D).
    proscenia::DecodedImageRgba8 img;
    std::string chosen_name;
    int32_t chosen_fmt = 0;
    for (const auto& obj : sf.file.objects) {
        if (obj.class_id != 28) continue;
        auto payload_r = sf.file.object_payload(sf.raw_bytes, obj);
        if (!payload_r) continue;
        auto meta_r = proscenia::decode_texture2d_meta(payload_r.value(), sf.file.unity_version,
                                                    sf.file.header.big_endian);
        if (!meta_r || meta_r.value().width < 64 || meta_r.value().height < 64) continue;
        if (chosen_fmt != 0 && meta_r.value().texture_format != 12) continue;
        auto dec_r = db.decode_texture_rgba8(sf, meta_r.value(), payload_r.value());
        if (!dec_r) continue;
        img = std::move(dec_r.value());
        chosen_name = meta_r.value().name;
        chosen_fmt = meta_r.value().texture_format;
        if (chosen_fmt == 12) break; // Prefer DXT5 for real BC3 -> Metal smoke verification.
    }
    if (img.pixels.empty()) {
        std::fprintf(stderr, "error: no suitable Texture2D found\n");
        return 1;
    }

    proscenia::MetalRenderBackend metal;
    if (auto r = metal.initialize(256u, 256u); !r) {
        std::fprintf(stderr, "error: Metal init: %s\n", r.error().message.c_str());
        return 1;
    }
    auto tex_r = metal.create_texture_rgba8(img.width, img.height, img.pixels);
    if (!tex_r) {
        std::fprintf(stderr, "error: Metal upload: %s\n", tex_r.error().message.c_str());
        return 1;
    }
    metal.begin_frame(proscenia::FrameClearParams{{0.0f, 0.0f, 0.0f, 1.0f}, true, true});
    metal.draw_quad(proscenia::QuadDrawCmd{
        tex_r.value(),
        proscenia::Rect{0.0f, 0.0f, 256.0f, 256.0f},
        proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
        proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f},
    });
    metal.end_frame();

    auto fb_r = metal.readback_rgba8();
    if (!fb_r) {
        std::fprintf(stderr, "error: Metal readback: %s\n", fb_r.error().message.c_str());
        return 1;
    }
    uint64_t nonzero = 0;
    uint64_t fnv = 14695981039346656037ULL;
    for (uint8_t byte : fb_r.value()) {
        if (byte != 0) ++nonzero;
        fnv ^= byte;
        fnv *= 1099511628211ULL;
    }
    std::printf("rendered=\"%s\" fmt=%s (%d) src=%ux%u fb=256x256 nonzero_bytes=%llu hash=0x%016llx\n",
                chosen_name.c_str(), proscenia::texture_format_name(chosen_fmt), chosen_fmt,
                img.width, img.height, static_cast<unsigned long long>(nonzero),
                static_cast<unsigned long long>(fnv));
    metal.destroy_texture(tex_r.value());
    metal.shutdown();
    return nonzero > 0 ? 0 : 1;
}
