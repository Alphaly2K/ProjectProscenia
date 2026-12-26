#import "proscenia/render/metal_render_backend.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace proscenia {

namespace {

static const char* kQuadShaderMsl = R"(
#include <metal_stdlib>
using namespace metal;

struct VertexIn {
    float2 pos [[attribute(0)]];
    float2 uv  [[attribute(1)]];
    float4 col [[attribute(2)]];
};

struct VertexOut {
    float4 position [[position]];
    float2 uv;
    float4 col;
};

vertex VertexOut vs_quad(VertexIn in [[stage_in]],
                         constant float2& viewport [[buffer(1)]]) {
    VertexOut out;
    float2 ndc;
    ndc.x = (in.pos.x / viewport.x) * 2.0 - 1.0;
    ndc.y = 1.0 - (in.pos.y / viewport.y) * 2.0;
    out.position = float4(ndc, 0.0, 1.0);
    out.uv = in.uv;
    out.col = in.col;
    return out;
}

fragment float4 fs_quad(VertexOut in [[stage_in]],
                        texture2d<float> tex [[texture(0)]],
                        sampler samp [[sampler(0)]]) {
    return tex.sample(samp, in.uv) * in.col;
}

struct DrawUniforms {
    float4 multiply_color;
    float4 screen_color;
    float2 viewport;
    int flags; // bit0=has_mask, bit1=invert_mask, bit2=premultiplied_tex
    int pad;
};

fragment float4 fs_quad_ex(VertexOut in [[stage_in]],
                           texture2d<float> tex [[texture(0)]],
                           texture2d<float> mask_tex [[texture(1)]],
                           sampler samp [[sampler(0)]],
                           constant DrawUniforms& u [[buffer(0)]]) {
    float4 c = tex.sample(samp, in.uv);
    float tex_a = clamp(c.a, 0.0, 1.0);
    float3 rgb = c.rgb;
    float a = tex_a * in.col.a;
    bool is_premul = (u.flags & 4) != 0;
    if (is_premul) {
        rgb = rgb * u.multiply_color.rgb;
        rgb = rgb + u.screen_color.rgb * tex_a - rgb * u.screen_color.rgb;
        rgb *= in.col.rgb * in.col.a;
    } else {
        rgb = rgb * u.multiply_color.rgb;
        rgb = (rgb + u.screen_color.rgb) - (rgb * u.screen_color.rgb);
        rgb *= in.col.rgb;
    }
    if ((u.flags & 1) != 0) {
        float2 suv = in.position.xy / max(u.viewport, float2(1.0));
        float m = clamp(mask_tex.sample(samp, suv).r, 0.0, 1.0);
        if ((u.flags & 2) != 0) m = 1.0 - m;
        a *= m;
        if (is_premul) rgb *= m;
    }
    return is_premul ? float4(rgb, a) : float4(rgb * a, a);
}

fragment float4 fs_mask_write(VertexOut in [[stage_in]],
                              texture2d<float> tex [[texture(0)]],
                              texture2d<float> mask_tex [[texture(1)]],
                              sampler samp [[sampler(0)]],
                              constant DrawUniforms& u [[buffer(0)]]) {
    float a = clamp(tex.sample(samp, in.uv).a * in.col.a, 0.0, 1.0);
    if ((u.flags & 1) != 0) {
        float2 suv = in.position.xy / max(u.viewport, float2(1.0));
        float m = clamp(mask_tex.sample(samp, suv).r, 0.0, 1.0);
        if ((u.flags & 2) != 0) m = 1.0 - m;
        a *= m;
    }
    return float4(a, a, a, a);
}

fragment float4 fs_copy(VertexOut in [[stage_in]],
                        texture2d<float> tex [[texture(0)]],
                        sampler samp [[sampler(0)]]) {
    return tex.sample(samp, in.uv);
}
)";

struct DrawUniformsCpu {
    float mc[4]{1.0f, 1.0f, 1.0f, 1.0f};
    float sc[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float vp[2]{1.0f, 1.0f};
    int32_t flags = 0;
    int32_t pad = 0;
};

struct QuadVertex {
    float x, y;
    float u, v;
    float r, g, b, a;
};

} // namespace

struct MetalRenderBackend::Impl {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLRenderPipelineState> pipeline_rgba[4]{nil, nil, nil, nil};
    id<MTLRenderPipelineState> pipeline_bgra[4]{nil, nil, nil, nil};
    id<MTLRenderPipelineState> pipeline_ex_rgba[4]{nil, nil, nil, nil};
    id<MTLRenderPipelineState> pipeline_ex_bgra[4]{nil, nil, nil, nil};
    id<MTLRenderPipelineState> pipeline_mask_r8 = nil;
    id<MTLRenderPipelineState> copy_bgra = nil;
    id<MTLRenderPipelineState> active_pso = nil;
    id<MTLTexture> main_target = nil;
    bool main_is_bgra = false;
    bool target_is_bgra = false;
    bool target_is_r8 = false;
    bool in_render_target = false;
    bool capture_requested = false;
    bool capturing_frame = false;
    bool has_custom_scissor = false;
    Rect custom_scissor{};
    id<MTLSamplerState> sampler = nil;
    id<MTLSamplerState> sampler_repeat = nil;
    id<MTLTexture> color_target = nil;
    CAMetalLayer* metal_layer = nil;
    id<CAMetalDrawable> active_drawable = nil;
    id<MTLCommandBuffer> active_cmd = nil;
    id<MTLRenderCommandEncoder> active_enc = nil;
    uint64_t presented_drawables = 0;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t target_width = 0;
    uint32_t target_height = 0;
    bool scissor_empty = false;
    TextureHandle next_tex = 1;
    std::unordered_map<TextureHandle, id<MTLTexture>> textures;
    id<MTLTexture> white_fallback = nil;

    void apply_scissor(const Rect* rect) {
        if (!active_enc) return;
        const NSUInteger tw = static_cast<NSUInteger>(target_width);
        const NSUInteger th = static_cast<NSUInteger>(target_height);
        if (tw == 0 || th == 0) {
            scissor_empty = true;
            return;
        }
        if (!rect) {
            scissor_empty = false;
            [active_enc setScissorRect:MTLScissorRect{0, 0, tw, th}];
            return;
        }
        const double sx =
            (width > 0u && !in_render_target) ? (static_cast<double>(tw) / static_cast<double>(width)) : 1.0;
        const double sy =
            (height > 0u && !in_render_target) ? (static_cast<double>(th) / static_cast<double>(height)) : 1.0;
        const double fw = static_cast<double>(tw);
        const double fh = static_cast<double>(th);
        const double x0 = std::clamp(std::floor(static_cast<double>(rect->x) * sx), 0.0, fw);
        const double y0 = std::clamp(std::floor(static_cast<double>(rect->y) * sy), 0.0, fh);
        const double x1 =
            std::clamp(std::ceil(static_cast<double>(rect->x + rect->width) * sx), 0.0, fw);
        const double y1 =
            std::clamp(std::ceil(static_cast<double>(rect->y + rect->height) * sy), 0.0, fh);
        if (x1 <= x0 || y1 <= y0) {
            scissor_empty = true;
            return;
        }
        scissor_empty = false;
        MTLScissorRect sr{};
        sr.x = static_cast<NSUInteger>(x0);
        sr.y = static_cast<NSUInteger>(y0);
        sr.width = static_cast<NSUInteger>(x1 - x0);
        sr.height = static_cast<NSUInteger>(y1 - y0);
        [active_enc setScissorRect:sr];
    }

    Result<void> recreate_target(uint32_t w, uint32_t h) {
        if (w == 0 || h == 0) {
            return Result<void>::fail(ErrorCode::InvalidArgument,
                                      "Metal render target size must be non-zero");
        }
        MTLTextureDescriptor* desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                         width:w
                                        height:h
                                     mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
        if (!tex) {
            return Result<void>::fail(ErrorCode::InternalError,
                                      "Failed to allocate Metal offscreen render target");
        }
        color_target = tex;
        width = w;
        height = h;
        return Result<void>::ok();
    }
};

MetalRenderBackend::MetalRenderBackend() : impl_(std::make_unique<Impl>()) {}
MetalRenderBackend::~MetalRenderBackend() { shutdown(); }

Result<void> MetalRenderBackend::initialize(uint32_t width, uint32_t height) {
    @autoreleasepool {
        impl_->device = MTLCreateSystemDefaultDevice();
        if (!impl_->device) {
            return Result<void>::fail(ErrorCode::Unsupported, "No Metal GPU device available");
        }
        impl_->queue = [impl_->device newCommandQueue];
        if (!impl_->queue) {
            return Result<void>::fail(ErrorCode::InternalError,
                                      "Failed to create Metal command queue");
        }

        NSError* err = nil;
        NSString* src = [NSString stringWithUTF8String:kQuadShaderMsl];
        id<MTLLibrary> lib = [impl_->device newLibraryWithSource:src options:nil error:&err];
        if (!lib) {
            const char* msg = err ? [[err localizedDescription] UTF8String] : "unknown MSL error";
            return Result<void>::fail(ErrorCode::InternalError,
                                      std::string("MSL compile failed: ") + msg);
        }

        MTLVertexDescriptor* vd = [[MTLVertexDescriptor alloc] init];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].offset = offsetof(QuadVertex, x);
        vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2;
        vd.attributes[1].offset = offsetof(QuadVertex, u);
        vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatFloat4;
        vd.attributes[2].offset = offsetof(QuadVertex, r);
        vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(QuadVertex);

        id<MTLFunction> vs_quad_fn = [lib newFunctionWithName:@"vs_quad"];
        id<MTLFunction> fs_quad_fn = [lib newFunctionWithName:@"fs_quad"];
        id<MTLFunction> fs_quad_ex_fn = [lib newFunctionWithName:@"fs_quad_ex"];
        id<MTLFunction> fs_mask_fn = [lib newFunctionWithName:@"fs_mask_write"];

        MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.vertexFunction = vs_quad_fn;
        pd.fragmentFunction = fs_quad_fn;
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        const BlendMode modes[4]{BlendMode::Alpha, BlendMode::Additive, BlendMode::Multiply,
                                 BlendMode::Screen};
        auto configure_straight_blend = [](MTLRenderPipelineColorAttachmentDescriptor* att,
                                           BlendMode mode) {
            if (mode == BlendMode::Alpha) {
                att.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                att.sourceAlphaBlendFactor = MTLBlendFactorOne;
                att.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                att.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            } else if (mode == BlendMode::Additive) {
                att.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                att.sourceAlphaBlendFactor = MTLBlendFactorZero;
                att.destinationRGBBlendFactor = MTLBlendFactorOne;
                att.destinationAlphaBlendFactor = MTLBlendFactorOne;
            } else if (mode == BlendMode::Multiply) {
                att.sourceRGBBlendFactor = MTLBlendFactorDestinationColor;
                att.sourceAlphaBlendFactor = MTLBlendFactorZero;
                att.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                att.destinationAlphaBlendFactor = MTLBlendFactorOne;
            } else {
                att.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                att.sourceAlphaBlendFactor = MTLBlendFactorZero;
                att.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceColor;
                att.destinationAlphaBlendFactor = MTLBlendFactorOne;
            }
        };
        auto configure_premul_blend = [](MTLRenderPipelineColorAttachmentDescriptor* att,
                                         BlendMode mode) {
            if (mode == BlendMode::Alpha) {
                att.sourceRGBBlendFactor = MTLBlendFactorOne;
                att.sourceAlphaBlendFactor = MTLBlendFactorOne;
                att.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                att.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            } else if (mode == BlendMode::Additive) {
                att.sourceRGBBlendFactor = MTLBlendFactorOne;
                att.sourceAlphaBlendFactor = MTLBlendFactorZero;
                att.destinationRGBBlendFactor = MTLBlendFactorOne;
                att.destinationAlphaBlendFactor = MTLBlendFactorOne;
            } else if (mode == BlendMode::Multiply) {
                att.sourceRGBBlendFactor = MTLBlendFactorDestinationColor;
                att.sourceAlphaBlendFactor = MTLBlendFactorZero;
                att.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                att.destinationAlphaBlendFactor = MTLBlendFactorOne;
            } else {
                att.sourceRGBBlendFactor = MTLBlendFactorOne;
                att.sourceAlphaBlendFactor = MTLBlendFactorZero;
                att.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceColor;
                att.destinationAlphaBlendFactor = MTLBlendFactorOne;
            }
        };
        for (int mi = 0; mi < 4; ++mi) {
            pd.fragmentFunction = fs_quad_fn;
            configure_straight_blend(pd.colorAttachments[0], modes[mi]);
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            impl_->pipeline_rgba[mi] =
                [impl_->device newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!impl_->pipeline_rgba[mi]) {
                const char* msg =
                    err ? [[err localizedDescription] UTF8String] : "unknown PSO error";
                return Result<void>::fail(ErrorCode::InternalError,
                                          std::string("Metal RGBA PSO creation failed: ") + msg);
            }
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            impl_->pipeline_bgra[mi] =
                [impl_->device newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!impl_->pipeline_bgra[mi]) {
                const char* msg =
                    err ? [[err localizedDescription] UTF8String] : "unknown PSO error";
                return Result<void>::fail(ErrorCode::InternalError,
                                          std::string("Metal BGRA PSO creation failed: ") + msg);
            }

            pd.fragmentFunction = fs_quad_ex_fn;
            configure_premul_blend(pd.colorAttachments[0], modes[mi]);
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            impl_->pipeline_ex_rgba[mi] =
                [impl_->device newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!impl_->pipeline_ex_rgba[mi]) {
                const char* msg =
                    err ? [[err localizedDescription] UTF8String] : "unknown PSO error";
                return Result<void>::fail(ErrorCode::InternalError,
                                          std::string("Metal EX RGBA PSO creation failed: ") + msg);
            }
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            impl_->pipeline_ex_bgra[mi] =
                [impl_->device newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!impl_->pipeline_ex_bgra[mi]) {
                const char* msg =
                    err ? [[err localizedDescription] UTF8String] : "unknown PSO error";
                return Result<void>::fail(ErrorCode::InternalError,
                                          std::string("Metal EX BGRA PSO creation failed: ") + msg);
            }
        }

        MTLRenderPipelineDescriptor* mpd = [[MTLRenderPipelineDescriptor alloc] init];
        mpd.vertexFunction = vs_quad_fn;
        mpd.fragmentFunction = fs_mask_fn;
        mpd.vertexDescriptor = vd;
        mpd.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
        mpd.colorAttachments[0].blendingEnabled = YES;
        mpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        mpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        mpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        mpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        mpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        mpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        impl_->pipeline_mask_r8 =
            [impl_->device newRenderPipelineStateWithDescriptor:mpd error:&err];
        if (!impl_->pipeline_mask_r8) {
            const char* msg = err ? [[err localizedDescription] UTF8String] : "unknown PSO error";
            return Result<void>::fail(ErrorCode::InternalError,
                                      std::string("Metal R8 mask PSO creation failed: ") + msg);
        }

        MTLRenderPipelineDescriptor* cpd = [[MTLRenderPipelineDescriptor alloc] init];
        cpd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
        cpd.fragmentFunction = [lib newFunctionWithName:@"fs_copy"];
        cpd.vertexDescriptor = vd;
        cpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        cpd.colorAttachments[0].blendingEnabled = NO;
        impl_->copy_bgra = [impl_->device newRenderPipelineStateWithDescriptor:cpd error:&err];
        if (!impl_->copy_bgra) {
            const char* msg = err ? [[err localizedDescription] UTF8String] : "unknown PSO error";
            return Result<void>::fail(ErrorCode::InternalError,
                                      std::string("Metal copy PSO creation failed: ") + msg);
        }

        MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        impl_->sampler = [impl_->device newSamplerStateWithDescriptor:sd];
        sd.sAddressMode = MTLSamplerAddressModeRepeat;
        sd.tAddressMode = MTLSamplerAddressModeRepeat;
        impl_->sampler_repeat = [impl_->device newSamplerStateWithDescriptor:sd];

        // 1x1 white fallback texture.
        const uint8_t white[4]{255, 255, 255, 255};
        MTLTextureDescriptor* wdesc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                         width:1
                                        height:1
                                     mipmapped:NO];
        wdesc.storageMode = MTLStorageModeShared;
        impl_->white_fallback = [impl_->device newTextureWithDescriptor:wdesc];
        [impl_->white_fallback replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                                 mipmapLevel:0
                                   withBytes:white
                                 bytesPerRow:4];

        return impl_->recreate_target(width, height);
    }
}

void MetalRenderBackend::resize(uint32_t width, uint32_t height) {
    if (!impl_->device || width == 0 || height == 0) {
        return;
    }
    if (impl_->metal_layer) {
        impl_->width = width;
        impl_->height = height;
        impl_->metal_layer.drawableSize =
            CGSizeMake(static_cast<CGFloat>(width), static_cast<CGFloat>(height));
        return;
    }
    if (width == impl_->width && height == impl_->height) {
        return;
    }
    @autoreleasepool {
        (void)impl_->recreate_target(width, height);
    }
}

Result<void> MetalRenderBackend::attach_native_layer(void* ca_metal_layer) {
    if (!impl_->device) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "MetalRenderBackend must be initialized before attaching a layer");
    }
    if (!ca_metal_layer) {
        impl_->metal_layer = nil;
        impl_->active_drawable = nil;
        return Result<void>::ok();
    }
    CAMetalLayer* layer = (__bridge CAMetalLayer*)ca_metal_layer;
    layer.device = impl_->device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = YES;
    layer.drawableSize =
        CGSizeMake(static_cast<CGFloat>(impl_->width), static_cast<CGFloat>(impl_->height));
    impl_->metal_layer = layer;
    return Result<void>::ok();
}

uint64_t MetalRenderBackend::presented_drawables() const noexcept {
    return impl_ ? impl_->presented_drawables : 0u;
}

Result<TextureHandle> MetalRenderBackend::create_texture_rgba8(
    uint32_t width, uint32_t height, std::span<const uint8_t> rgba_pixels) {
    if (!impl_->device) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "MetalRenderBackend not initialized");
    }
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (width == 0 || height == 0 || rgba_pixels.size() < expected) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "Invalid RGBA8 texture buffer");
    }
    @autoreleasepool {
        MTLTextureDescriptor* desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                         width:width
                                        height:height
                                     mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [impl_->device newTextureWithDescriptor:desc];
        if (!tex) {
            return Result<TextureHandle>::fail(ErrorCode::InternalError,
                                               "Failed to allocate Metal texture");
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, width, height)
               mipmapLevel:0
                 withBytes:rgba_pixels.data()
               bytesPerRow:static_cast<NSUInteger>(width) * 4u];
        const TextureHandle handle = impl_->next_tex++;
        impl_->textures.emplace(handle, tex);
        return Result<TextureHandle>::ok(handle);
    }
}

Result<TextureHandle> MetalRenderBackend::create_render_target(uint32_t width, uint32_t height,
                                                                bool single_channel) {
    if (!impl_->device) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "MetalRenderBackend not initialized");
    }
    if (width == 0u || height == 0u) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "Metal render target size must be non-zero");
    }
    @autoreleasepool {
        MTLTextureDescriptor* desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:single_channel ? MTLPixelFormatR8Unorm
                                                              : MTLPixelFormatRGBA8Unorm
                                         width:width
                                        height:height
                                     mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [impl_->device newTextureWithDescriptor:desc];
        if (!tex) {
            return Result<TextureHandle>::fail(ErrorCode::InternalError,
                                               "Failed to allocate Metal render target");
        }
        const TextureHandle handle = impl_->next_tex++;
        impl_->textures.emplace(handle, tex);
        return Result<TextureHandle>::ok(handle);
    }
}

void MetalRenderBackend::destroy_texture(TextureHandle handle) {
    impl_->textures.erase(handle);
}

void MetalRenderBackend::request_frame_capture() {
    if (impl_) {
        impl_->capture_requested = true;
    }
}

void MetalRenderBackend::begin_frame(const FrameClearParams& clear) {
    if (!impl_->queue) {
        return;
    }
    @autoreleasepool {
        id<MTLTexture> target = nil;
        bool is_bgra = false;
        impl_->active_drawable = nil;
        impl_->capturing_frame = false;
        if (impl_->metal_layer) {
            id<CAMetalDrawable> drawable = [impl_->metal_layer nextDrawable];
            if (!drawable) {
                return;
            }
            impl_->active_drawable = drawable;
            target = drawable.texture;
            is_bgra = true;
        } else {
            target = impl_->color_target;
        }
        if (impl_->capture_requested && target) {
            impl_->capture_requested = false;
            const uint32_t tw = static_cast<uint32_t>(target.width);
            const uint32_t th = static_cast<uint32_t>(target.height);
            if (!impl_->color_target || impl_->width != tw || impl_->height != th ||
                static_cast<uint32_t>(impl_->color_target.width) != tw ||
                static_cast<uint32_t>(impl_->color_target.height) != th) {
                (void)impl_->recreate_target(tw, th);
            }
            if (impl_->color_target) {
                target = impl_->color_target;
                is_bgra = false;
                impl_->capturing_frame = true;
            }
        }
        id<MTLRenderPipelineState> pso =
            is_bgra ? impl_->pipeline_bgra[0] : impl_->pipeline_rgba[0];
        if (!target || !pso) {
            impl_->active_drawable = nil;
            return;
        }
        impl_->main_target = target;
        impl_->main_is_bgra = is_bgra;
        impl_->target_is_bgra = is_bgra;
        impl_->target_is_r8 = false;
        impl_->in_render_target = false;
        impl_->has_custom_scissor = false;
        impl_->active_pso = pso;
        impl_->active_cmd = [impl_->queue commandBuffer];
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction =
            clear.clear_color ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor =
            MTLClearColorMake(clear.color.r, clear.color.g, clear.color.b, clear.color.a);

        impl_->active_enc = [impl_->active_cmd renderCommandEncoderWithDescriptor:pass];
        impl_->target_width = static_cast<uint32_t>(target.width);
        impl_->target_height = static_cast<uint32_t>(target.height);
        impl_->scissor_empty = false;
        [impl_->active_enc setRenderPipelineState:pso];
        [impl_->active_enc setFragmentSamplerState:impl_->sampler atIndex:0];
        const float vp[2]{static_cast<float>(impl_->width), static_cast<float>(impl_->height)};
        [impl_->active_enc setVertexBytes:vp length:sizeof(vp) atIndex:1];
    }
}

bool MetalRenderBackend::begin_render_target(TextureHandle target, bool clear_color,
                                             const Color& clear) {
    if (!impl_->active_enc || !impl_->active_cmd || impl_->in_render_target) {
        return false;
    }
    auto it = impl_->textures.find(target);
    if (it == impl_->textures.end()) return false;
    id<MTLTexture> tex = it->second;
    if (!tex || (tex.usage & MTLTextureUsageRenderTarget) == 0) return false;
    @autoreleasepool {
        [impl_->active_enc endEncoding];
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = tex;
        pass.colorAttachments[0].loadAction = clear_color ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor =
            MTLClearColorMake(clear.r, clear.g, clear.b, clear.a);
        impl_->active_enc = [impl_->active_cmd renderCommandEncoderWithDescriptor:pass];
        if (!impl_->active_enc) return false;
        impl_->in_render_target = true;
        impl_->target_is_r8 = (tex.pixelFormat == MTLPixelFormatR8Unorm);
        impl_->target_is_bgra = (tex.pixelFormat == MTLPixelFormatBGRA8Unorm);
        impl_->target_width = static_cast<uint32_t>(tex.width);
        impl_->target_height = static_cast<uint32_t>(tex.height);
        impl_->scissor_empty = false;
        impl_->active_pso = nil;
        [impl_->active_enc setFragmentSamplerState:impl_->sampler atIndex:0];
        const float vp[2]{static_cast<float>(tex.width), static_cast<float>(tex.height)};
        [impl_->active_enc setVertexBytes:vp length:sizeof(vp) atIndex:1];
        if (impl_->target_is_r8 && impl_->pipeline_mask_r8) {
            impl_->active_pso = impl_->pipeline_mask_r8;
            [impl_->active_enc setRenderPipelineState:impl_->pipeline_mask_r8];
        }
        return true;
    }
}

void MetalRenderBackend::end_render_target() {
    if (!impl_->in_render_target || !impl_->active_cmd || !impl_->main_target) {
        return;
    }
    @autoreleasepool {
        if (impl_->active_enc) {
            [impl_->active_enc endEncoding];
        }
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = impl_->main_target;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        impl_->active_enc = [impl_->active_cmd renderCommandEncoderWithDescriptor:pass];
        impl_->in_render_target = false;
        impl_->target_is_r8 = false;
        impl_->target_is_bgra = impl_->main_is_bgra;
        impl_->target_width = static_cast<uint32_t>(impl_->main_target.width);
        impl_->target_height = static_cast<uint32_t>(impl_->main_target.height);
        impl_->active_pso = nil;
        if (impl_->active_enc) {
            [impl_->active_enc setFragmentSamplerState:impl_->sampler atIndex:0];
            const float vp[2]{static_cast<float>(impl_->width), static_cast<float>(impl_->height)};
            [impl_->active_enc setVertexBytes:vp length:sizeof(vp) atIndex:1];
            impl_->apply_scissor(impl_->has_custom_scissor ? &impl_->custom_scissor : nullptr);
        }
    }
}

void MetalRenderBackend::set_scissor_rect(const Rect* rect) {
    if (!impl_->active_enc) {
        return;
    }
    if (!impl_->in_render_target) {
        if (rect) {
            impl_->has_custom_scissor = true;
            impl_->custom_scissor = *rect;
        } else {
            impl_->has_custom_scissor = false;
        }
    }
    impl_->apply_scissor(rect);
}

void MetalRenderBackend::draw_quad(const QuadDrawCmd& cmd) {
    if (!impl_->active_enc || impl_->scissor_empty) {
        return;
    }
    id<MTLTexture> tex = impl_->white_fallback;
    if (cmd.texture != kNullTextureHandle) {
        if (auto it = impl_->textures.find(cmd.texture); it != impl_->textures.end()) {
            tex = it->second;
        }
    }

    const float x0 = cmd.rect.x;
    const float y0 = cmd.rect.y;
    const float x1 = cmd.rect.x + cmd.rect.width;
    const float y1 = cmd.rect.y + cmd.rect.height;
    const float u0 = cmd.uv.x;
    const float v0 = cmd.uv.y;
    const float u1 = cmd.uv.x + cmd.uv.width;
    const float v1 = cmd.uv.y + cmd.uv.height;
    const float r = cmd.tint.r, g = cmd.tint.g, b = cmd.tint.b, a = cmd.tint.a;

    float px[4]{x0, x1, x1, x0};
    float py[4]{y0, y0, y1, y1};
    if (std::fabs(cmd.rotation_rad) > 1e-6f) {
        const float cx = (x0 + x1) * 0.5f;
        const float cy = (y0 + y1) * 0.5f;
        const float cs = std::cos(cmd.rotation_rad);
        const float sn = std::sin(cmd.rotation_rad);
        for (int i = 0; i < 4; ++i) {
            const float dx = px[i] - cx;
            const float dy = py[i] - cy;
            px[i] = cx + dx * cs - dy * sn;
            py[i] = cy + dx * sn + dy * cs;
        }
    }

    const QuadVertex verts[6]{
        {px[0], py[0], u0, v0, r, g, b, a},
        {px[1], py[1], u1, v0, r, g, b, a},
        {px[2], py[2], u1, v1, r, g, b, a},
        {px[0], py[0], u0, v0, r, g, b, a},
        {px[2], py[2], u1, v1, r, g, b, a},
        {px[3], py[3], u0, v1, r, g, b, a},
    };
    id<MTLRenderPipelineState> want_pso =
        impl_->target_is_r8
            ? impl_->pipeline_mask_r8
            : (impl_->target_is_bgra ? impl_->pipeline_bgra[0] : impl_->pipeline_rgba[0]);
    if (want_pso && impl_->active_pso != want_pso) {
        impl_->active_pso = want_pso;
        [impl_->active_enc setRenderPipelineState:want_pso];
    }
    [impl_->active_enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
    [impl_->active_enc setFragmentTexture:tex atIndex:0];
    if (impl_->target_is_r8) {
        DrawUniformsCpu u{};
        u.vp[0] = static_cast<float>(impl_->target_width);
        u.vp[1] = static_cast<float>(impl_->target_height);
        [impl_->active_enc setFragmentTexture:impl_->white_fallback atIndex:1];
        [impl_->active_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
    }
    [impl_->active_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
}

void MetalRenderBackend::draw_indexed_triangles(TextureHandle texture,
                                                std::span<const Vertex2D> vertices,
                                                std::span<const uint32_t> indices,
                                                BlendMode blend) {
    Draw2DOptions opts{};
    opts.blend = blend;
    draw_indexed_triangles_ex(texture, vertices, indices, opts);
}

void MetalRenderBackend::draw_indexed_triangles_ex(TextureHandle texture,
                                                   std::span<const Vertex2D> vertices,
                                                   std::span<const uint32_t> indices,
                                                   const Draw2DOptions& opts) {
    if (!impl_->active_enc || impl_->scissor_empty || vertices.empty() || indices.size() < 3u) {
        return;
    }
    const size_t tri_indices = (indices.size() / 3u) * 3u;
    if (tri_indices == 0u) return;
    id<MTLTexture> tex = impl_->white_fallback;
    if (texture != kNullTextureHandle) {
        if (auto it = impl_->textures.find(texture); it != impl_->textures.end()) {
            tex = it->second;
        }
    }
    id<MTLTexture> mask_tex = impl_->white_fallback;
    bool has_mask = false;
    if (opts.mask_texture != kNullTextureHandle) {
        if (auto mit = impl_->textures.find(opts.mask_texture); mit != impl_->textures.end()) {
            mask_tex = mit->second;
            has_mask = true;
        }
    }
    const int bi = std::clamp(static_cast<int>(opts.blend), 0, 3);
    id<MTLRenderPipelineState> pso =
        impl_->target_is_r8
            ? impl_->pipeline_mask_r8
            : (impl_->target_is_bgra ? impl_->pipeline_ex_bgra[bi] : impl_->pipeline_ex_rgba[bi]);
    if (pso && impl_->active_pso != pso) {
        impl_->active_pso = pso;
        [impl_->active_enc setRenderPipelineState:pso];
    }
    const size_t vcount = vertices.size();
    for (size_t i = 0; i < tri_indices; ++i) {
        if (indices[i] >= vcount) return;
    }
    static_assert(sizeof(Vertex2D) == sizeof(QuadVertex), "Vertex2D layout must match QuadVertex");
    const size_t vbytes = vcount * sizeof(Vertex2D);
    const size_t ibytes = tri_indices * sizeof(uint32_t);
    @autoreleasepool {
        if (vbytes <= 4096u) {
            [impl_->active_enc setVertexBytes:vertices.data() length:vbytes atIndex:0];
        } else {
            id<MTLBuffer> vbuf = [impl_->device newBufferWithBytes:vertices.data()
                                                            length:vbytes
                                                           options:MTLResourceStorageModeShared];
            if (!vbuf) return;
            [impl_->active_enc setVertexBuffer:vbuf offset:0 atIndex:0];
        }
        id<MTLBuffer> ibuf = [impl_->device newBufferWithBytes:indices.data()
                                                        length:ibytes
                                                       options:MTLResourceStorageModeShared];
        if (!ibuf) return;
        if (opts.repeat_texture && impl_->sampler_repeat) {
            [impl_->active_enc setFragmentSamplerState:impl_->sampler_repeat atIndex:0];
        }
        [impl_->active_enc setFragmentTexture:tex atIndex:0];
        DrawUniformsCpu u{};
        u.mc[0] = opts.multiply_color.r;
        u.mc[1] = opts.multiply_color.g;
        u.mc[2] = opts.multiply_color.b;
        u.mc[3] = opts.multiply_color.a;
        u.sc[0] = opts.screen_color.r;
        u.sc[1] = opts.screen_color.g;
        u.sc[2] = opts.screen_color.b;
        u.sc[3] = opts.screen_color.a;
        u.vp[0] = static_cast<float>(impl_->target_width);
        u.vp[1] = static_cast<float>(impl_->target_height);
        u.flags = (has_mask ? 1 : 0) | (opts.invert_mask ? 2 : 0) |
                  (opts.premultiplied_texture ? 4 : 0);
        [impl_->active_enc setFragmentTexture:mask_tex atIndex:1];
        [impl_->active_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [impl_->active_enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                      indexCount:tri_indices
                                       indexType:MTLIndexTypeUInt32
                                     indexBuffer:ibuf
                               indexBufferOffset:0];
        if (opts.repeat_texture && impl_->sampler_repeat) {
            [impl_->active_enc setFragmentSamplerState:impl_->sampler atIndex:0];
        }
    }
}

void MetalRenderBackend::end_frame() {
    if (!impl_->active_enc || !impl_->active_cmd) {
        return;
    }
    @autoreleasepool {
        [impl_->active_enc endEncoding];
        if (impl_->capturing_frame && impl_->active_drawable && impl_->color_target &&
            impl_->copy_bgra) {
            MTLRenderPassDescriptor* cpass = [MTLRenderPassDescriptor renderPassDescriptor];
            cpass.colorAttachments[0].texture = impl_->active_drawable.texture;
            cpass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            cpass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> cenc =
                [impl_->active_cmd renderCommandEncoderWithDescriptor:cpass];
            if (cenc) {
                const float fw = static_cast<float>(impl_->target_width);
                const float fh = static_cast<float>(impl_->target_height);
                const float vp[2]{fw, fh};
                const QuadVertex verts[6]{
                    {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
                    {fw, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
                    {fw, fh, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
                    {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
                    {fw, fh, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
                    {0.0f, fh, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
                };
                [cenc setRenderPipelineState:impl_->copy_bgra];
                [cenc setVertexBytes:vp length:sizeof(vp) atIndex:1];
                [cenc setVertexBytes:verts length:sizeof(verts) atIndex:0];
                [cenc setFragmentSamplerState:impl_->sampler atIndex:0];
                [cenc setFragmentTexture:impl_->color_target atIndex:0];
                [cenc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [cenc endEncoding];
            }
        }
        impl_->capturing_frame = false;
        if (impl_->active_drawable) {
            [impl_->active_cmd presentDrawable:impl_->active_drawable];
            ++impl_->presented_drawables;
        }
        [impl_->active_cmd commit];
        [impl_->active_cmd waitUntilCompleted];
        impl_->active_enc = nil;
        impl_->active_cmd = nil;
        impl_->active_drawable = nil;
    }
}

Result<std::vector<uint8_t>> MetalRenderBackend::readback_rgba8() {
    if (!impl_->color_target || impl_->width == 0 || impl_->height == 0) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::InvalidArgument,
                                                  "No Metal render target available");
    }
    const size_t bpr = static_cast<size_t>(impl_->width) * 4u;
    std::vector<uint8_t> out(bpr * static_cast<size_t>(impl_->height));
    [impl_->color_target getBytes:out.data()
                      bytesPerRow:bpr
                       fromRegion:MTLRegionMake2D(0, 0, impl_->width, impl_->height)
                      mipmapLevel:0];
    return Result<std::vector<uint8_t>>::ok(std::move(out));
}

void MetalRenderBackend::shutdown() {
    if (!impl_) return;
    impl_->active_enc = nil;
    impl_->active_cmd = nil;
    impl_->active_drawable = nil;
    impl_->main_target = nil;
    impl_->active_pso = nil;
    impl_->in_render_target = false;
    impl_->metal_layer = nil;
    impl_->textures.clear();
    impl_->white_fallback = nil;
    impl_->color_target = nil;
    impl_->sampler = nil;
    impl_->sampler_repeat = nil;
    impl_->copy_bgra = nil;
    impl_->pipeline_mask_r8 = nil;
    for (int i = 0; i < 4; ++i) {
        impl_->pipeline_bgra[i] = nil;
        impl_->pipeline_rgba[i] = nil;
        impl_->pipeline_ex_bgra[i] = nil;
        impl_->pipeline_ex_rgba[i] = nil;
    }
    impl_->queue = nil;
    impl_->device = nil;
}

} // namespace proscenia
