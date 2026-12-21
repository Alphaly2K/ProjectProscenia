#import "unitas/render/metal_render_backend.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace unitas {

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
)";

struct QuadVertex {
    float x, y;
    float u, v;
    float r, g, b, a;
};

} // namespace

struct MetalRenderBackend::Impl {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLRenderPipelineState> pipeline_rgba = nil;
    id<MTLRenderPipelineState> pipeline_bgra = nil;
    id<MTLSamplerState> sampler = nil;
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

        MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_quad"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

        impl_->pipeline_rgba = [impl_->device newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!impl_->pipeline_rgba) {
            const char* msg = err ? [[err localizedDescription] UTF8String] : "unknown PSO error";
            return Result<void>::fail(ErrorCode::InternalError,
                                      std::string("Metal RGBA PSO creation failed: ") + msg);
        }

        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        impl_->pipeline_bgra = [impl_->device newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!impl_->pipeline_bgra) {
            const char* msg = err ? [[err localizedDescription] UTF8String] : "unknown PSO error";
            return Result<void>::fail(ErrorCode::InternalError,
                                      std::string("Metal BGRA PSO creation failed: ") + msg);
        }

        MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        impl_->sampler = [impl_->device newSamplerStateWithDescriptor:sd];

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

void MetalRenderBackend::destroy_texture(TextureHandle handle) {
    impl_->textures.erase(handle);
}

void MetalRenderBackend::begin_frame(const FrameClearParams& clear) {
    if (!impl_->queue) {
        return;
    }
    @autoreleasepool {
        id<MTLTexture> target = nil;
        id<MTLRenderPipelineState> pso = impl_->pipeline_rgba;
        impl_->active_drawable = nil;
        if (impl_->metal_layer) {
            id<CAMetalDrawable> drawable = [impl_->metal_layer nextDrawable];
            if (!drawable) {
                return;
            }
            impl_->active_drawable = drawable;
            target = drawable.texture;
            pso = impl_->pipeline_bgra;
        } else {
            target = impl_->color_target;
        }
        if (!target || !pso) {
            impl_->active_drawable = nil;
            return;
        }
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

void MetalRenderBackend::set_scissor_rect(const Rect* rect) {
    if (!impl_->active_enc) {
        return;
    }
    const NSUInteger tw = static_cast<NSUInteger>(impl_->target_width);
    const NSUInteger th = static_cast<NSUInteger>(impl_->target_height);
    if (tw == 0 || th == 0) {
        impl_->scissor_empty = true;
        return;
    }
    if (!rect) {
        impl_->scissor_empty = false;
        [impl_->active_enc setScissorRect:MTLScissorRect{0, 0, tw, th}];
        return;
    }
    const double fw = static_cast<double>(tw);
    const double fh = static_cast<double>(th);
    const double x0 = std::clamp(std::floor(static_cast<double>(rect->x)), 0.0, fw);
    const double y0 = std::clamp(std::floor(static_cast<double>(rect->y)), 0.0, fh);
    const double x1 =
        std::clamp(std::ceil(static_cast<double>(rect->x + rect->width)), 0.0, fw);
    const double y1 =
        std::clamp(std::ceil(static_cast<double>(rect->y + rect->height)), 0.0, fh);
    if (x1 <= x0 || y1 <= y0) {
        impl_->scissor_empty = true;
        return;
    }
    impl_->scissor_empty = false;
    MTLScissorRect sr{};
    sr.x = static_cast<NSUInteger>(x0);
    sr.y = static_cast<NSUInteger>(y0);
    sr.width = static_cast<NSUInteger>(x1 - x0);
    sr.height = static_cast<NSUInteger>(y1 - y0);
    [impl_->active_enc setScissorRect:sr];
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
    [impl_->active_enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
    [impl_->active_enc setFragmentTexture:tex atIndex:0];
    [impl_->active_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
}

void MetalRenderBackend::end_frame() {
    if (!impl_->active_enc || !impl_->active_cmd) {
        return;
    }
    @autoreleasepool {
        [impl_->active_enc endEncoding];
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
    impl_->metal_layer = nil;
    impl_->textures.clear();
    impl_->white_fallback = nil;
    impl_->color_target = nil;
    impl_->sampler = nil;
    impl_->pipeline_bgra = nil;
    impl_->pipeline_rgba = nil;
    impl_->queue = nil;
    impl_->device = nil;
}

} // namespace unitas
