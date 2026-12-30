#include "proscenia/render/gles_render_backend.hpp"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/native_window.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace proscenia {

namespace {

constexpr const char* kVertShaderSrc = R"(#version 300 es
precision highp float;
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_col;

uniform vec2 u_viewport;

out vec2 v_uv;
out vec4 v_col;

void main() {
    vec2 ndc;
    ndc.x = (a_pos.x / u_viewport.x) * 2.0 - 1.0;
    ndc.y = 1.0 - (a_pos.y / u_viewport.y) * 2.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    v_uv = a_uv;
    v_col = a_col;
}
)";

constexpr const char* kFragQuadSrc = R"(#version 300 es
precision highp float;

in vec2 v_uv;
in vec4 v_col;

uniform sampler2D u_tex;

out vec4 frag_color;

void main() {
    frag_color = texture(u_tex, v_uv) * v_col;
}
)";

constexpr const char* kFragQuadExSrc = R"(#version 300 es
precision highp float;

in vec2 v_uv;
in vec4 v_col;

uniform sampler2D u_tex;
uniform sampler2D u_mask_tex;
uniform vec4 u_multiply_color;
uniform vec4 u_screen_color;
uniform vec2 u_viewport;
uniform int u_flags; // bit0=has_mask, bit1=invert_mask, bit2=premultiplied_tex

out vec4 frag_color;

void main() {
    vec4 c = texture(u_tex, v_uv);
    float tex_a = clamp(c.a, 0.0, 1.0);
    vec3 rgb = c.rgb;
    float a = tex_a * v_col.a;
    bool is_premul = (u_flags & 4) != 0;
    if (is_premul) {
        rgb = rgb * u_multiply_color.rgb;
        rgb = rgb + u_screen_color.rgb * tex_a - rgb * u_screen_color.rgb;
        rgb *= v_col.rgb * v_col.a;
    } else {
        rgb = rgb * u_multiply_color.rgb;
        rgb = (rgb + u_screen_color.rgb) - (rgb * u_screen_color.rgb);
        rgb *= v_col.rgb;
    }
    if ((u_flags & 1) != 0) {
        vec2 suv = gl_FragCoord.xy / max(u_viewport, vec2(1.0));
        float m = clamp(texture(u_mask_tex, suv).r, 0.0, 1.0);
        if ((u_flags & 2) != 0) m = 1.0 - m;
        a *= m;
        if (is_premul) rgb *= m;
    }
    frag_color = is_premul ? vec4(rgb, a) : vec4(rgb * a, a);
}
)";

constexpr const char* kFragMaskWriteSrc = R"(#version 300 es
precision highp float;

in vec2 v_uv;
in vec4 v_col;

uniform sampler2D u_tex;
uniform sampler2D u_mask_tex;
uniform vec2 u_viewport;
uniform int u_flags; // bit0=has_mask, bit1=invert_mask

out vec4 frag_color;

void main() {
    float a = clamp(texture(u_tex, v_uv).a * v_col.a, 0.0, 1.0);
    if ((u_flags & 1) != 0) {
        vec2 suv = gl_FragCoord.xy / max(u_viewport, vec2(1.0));
        float m = clamp(texture(u_mask_tex, suv).r, 0.0, 1.0);
        if ((u_flags & 2) != 0) m = 1.0 - m;
        a *= m;
    }
    frag_color = vec4(a, a, a, a);
}
)";

struct QuadVertex {
    float x = 0.0f;
    float y = 0.0f;
    float u = 0.0f;
    float v = 0.0f;
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;
};

struct TextureEntry {
    GLuint id = 0;
    GLuint fbo = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool is_render_target = false;
    bool single_channel = false;
};

Result<GLuint> compile_shader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    if (sh == 0) {
        return Result<GLuint>::fail(ErrorCode::InternalError, "glCreateShader failed");
    }
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint compiled = GL_FALSE;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        GLint log_len = 0;
        glGetShaderiv(sh, GL_INFO_LOG_LENGTH, &log_len);
        std::string msg(static_cast<size_t>(std::max(1, log_len)), '\0');
        glGetShaderInfoLog(sh, static_cast<GLsizei>(msg.size()), nullptr, msg.data());
        glDeleteShader(sh);
        return Result<GLuint>::fail(ErrorCode::InternalError,
                                    "GLES shader compile failed: " + msg);
    }
    return Result<GLuint>::ok(sh);
}

Result<GLuint> link_program(GLuint vs, GLuint fs) {
    GLuint prog = glCreateProgram();
    if (prog == 0) {
        return Result<GLuint>::fail(ErrorCode::InternalError, "glCreateProgram failed");
    }
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    GLint linked = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        GLint log_len = 0;
        glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &log_len);
        std::string msg(static_cast<size_t>(std::max(1, log_len)), '\0');
        glGetProgramInfoLog(prog, static_cast<GLsizei>(msg.size()), nullptr, msg.data());
        glDeleteProgram(prog);
        return Result<GLuint>::fail(ErrorCode::InternalError,
                                    "GLES program link failed: " + msg);
    }
    return Result<GLuint>::ok(prog);
}

void apply_blend_mode(BlendMode mode, bool premultiplied) noexcept {
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    if (premultiplied) {
        switch (mode) {
        case BlendMode::Alpha:
            glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            return;
        case BlendMode::Additive:
            glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
            return;
        case BlendMode::Multiply:
            glBlendFuncSeparate(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            return;
        case BlendMode::Screen:
            glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_COLOR, GL_ZERO, GL_ONE);
            return;
        }
    } else {
        switch (mode) {
        case BlendMode::Alpha:
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                                GL_ONE_MINUS_SRC_ALPHA);
            return;
        case BlendMode::Additive:
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_ZERO, GL_ONE);
            return;
        case BlendMode::Multiply:
            glBlendFuncSeparate(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            return;
        case BlendMode::Screen:
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_COLOR, GL_ZERO, GL_ONE);
            return;
        }
    }
}

} // namespace

struct EglGlesRenderBackend::Impl {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface pbuffer_surface = EGL_NO_SURFACE;
    EGLSurface window_surface = EGL_NO_SURFACE;
    EGLSurface active_surface = EGL_NO_SURFACE;
    ANativeWindow* native_window = nullptr;

    GLuint prog_quad = 0;
    GLint u_quad_viewport = -1;
    GLint u_quad_tex = -1;

    GLuint prog_ex = 0;
    GLint u_ex_viewport = -1;
    GLint u_ex_tex = -1;
    GLint u_ex_mask_tex = -1;
    GLint u_ex_multiply = -1;
    GLint u_ex_screen = -1;
    GLint u_ex_flags = -1;

    GLuint prog_mask = 0;
    GLint u_mask_viewport = -1;
    GLint u_mask_tex = -1;
    GLint u_mask_mask_tex = -1;
    GLint u_mask_flags = -1;

    GLuint vao = 0;
    GLuint vbo = 0;
    GLuint ibo = 0;
    GLuint white_tex = 0;
    GLuint offscreen_fbo = 0;
    GLuint offscreen_tex = 0;
    uint32_t offscreen_w = 0;
    uint32_t offscreen_h = 0;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t target_width = 0;
    uint32_t target_height = 0;
    bool in_frame = false;
    bool in_offscreen_frame = false;
    bool in_render_target = false;
    bool target_is_r8 = false;
    bool has_custom_scissor = false;
    bool scissor_empty = false;
    Rect custom_scissor{};
    uint64_t presented_frames = 0;
    TextureHandle next_tex = 1;
    std::unordered_map<TextureHandle, TextureEntry> textures;

    bool make_current(EGLSurface surf) {
        if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE) {
            return false;
        }
        return eglMakeCurrent(display, surf, surf, context) == EGL_TRUE;
    }

    Result<void> recreate_pbuffer(uint32_t w, uint32_t h) {
        const uint32_t safe_w = std::max<uint32_t>(1u, w);
        const uint32_t safe_h = std::max<uint32_t>(1u, h);
        const EGLint attrs[] = {
            EGL_WIDTH, static_cast<EGLint>(safe_w),
            EGL_HEIGHT, static_cast<EGLint>(safe_h),
            EGL_NONE,
        };
        EGLSurface new_pb = eglCreatePbufferSurface(display, config, attrs);
        if (new_pb == EGL_NO_SURFACE) {
            return Result<void>::fail(ErrorCode::InternalError,
                                      "eglCreatePbufferSurface failed");
        }
        if (active_surface == pbuffer_surface) {
            if (!make_current(new_pb)) {
                eglDestroySurface(display, new_pb);
                return Result<void>::fail(ErrorCode::InternalError, "eglMakeCurrent failed");
            }
            active_surface = new_pb;
        }
        if (pbuffer_surface != EGL_NO_SURFACE) {
            eglDestroySurface(display, pbuffer_surface);
        }
        pbuffer_surface = new_pb;
        return Result<void>::ok();
    }

    bool ensure_offscreen_target(uint32_t w, uint32_t h) {
        if (w == 0u || h == 0u) return false;
        if (offscreen_fbo != 0 && offscreen_tex != 0 && offscreen_w == w && offscreen_h == h) {
            return true;
        }
        if (offscreen_fbo != 0) {
            glDeleteFramebuffers(1, &offscreen_fbo);
            offscreen_fbo = 0;
        }
        if (offscreen_tex != 0) {
            glDeleteTextures(1, &offscreen_tex);
            offscreen_tex = 0;
        }
        glGenTextures(1, &offscreen_tex);
        glBindTexture(GL_TEXTURE_2D, offscreen_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                     0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);

        glGenFramebuffers(1, &offscreen_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, offscreen_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, offscreen_tex,
                               0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            glDeleteFramebuffers(1, &offscreen_fbo);
            glDeleteTextures(1, &offscreen_tex);
            offscreen_fbo = 0;
            offscreen_tex = 0;
            offscreen_w = 0;
            offscreen_h = 0;
            return false;
        }
        offscreen_w = w;
        offscreen_h = h;
        return true;
    }

    void apply_scissor(const Rect* rect) {
        const uint32_t tw = target_width;
        const uint32_t th = target_height;
        if (tw == 0u || th == 0u) {
            scissor_empty = true;
            return;
        }
        if (!rect) {
            scissor_empty = false;
            glDisable(GL_SCISSOR_TEST);
            glScissor(0, 0, static_cast<GLsizei>(tw), static_cast<GLsizei>(th));
            return;
        }
        const double sx =
            (!in_render_target && !in_offscreen_frame && width > 0u)
                ? (static_cast<double>(tw) / static_cast<double>(width))
                : 1.0;
        const double sy =
            (!in_render_target && !in_offscreen_frame && height > 0u)
                ? (static_cast<double>(th) / static_cast<double>(height))
                : 1.0;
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
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, 0, 0);
            return;
        }
        scissor_empty = false;
        const GLint gx = static_cast<GLint>(x0);
        const GLint gy = static_cast<GLint>(fh - y1);
        const GLsizei gw = static_cast<GLsizei>(x1 - x0);
        const GLsizei gh = static_cast<GLsizei>(y1 - y0);
        glEnable(GL_SCISSOR_TEST);
        glScissor(gx, gy, gw, gh);
    }

    GLuint resolve_texture_id(TextureHandle handle) const noexcept {
        if (handle == kNullTextureHandle) {
            return white_tex;
        }
        const auto it = textures.find(handle);
        if (it == textures.end() || it->second.id == 0) {
            return white_tex;
        }
        return it->second.id;
    }

    void upload_and_draw(const std::vector<QuadVertex>& verts,
                         std::span<const uint32_t> indices) {
        if (verts.empty() || indices.empty()) return;
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(verts.size() * sizeof(QuadVertex)), verts.data(),
                     GL_STREAM_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(indices.size() * sizeof(uint32_t)), indices.data(),
                     GL_STREAM_DRAW);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(indices.size()), GL_UNSIGNED_INT,
                       nullptr);
    }
};

EglGlesRenderBackend::EglGlesRenderBackend() : impl_(std::make_unique<Impl>()) {}
EglGlesRenderBackend::~EglGlesRenderBackend() { shutdown(); }

Result<void> EglGlesRenderBackend::initialize(uint32_t width, uint32_t height) {
    if (impl_->context != EGL_NO_CONTEXT) {
        resize(width, height);
        return Result<void>::ok();
    }
    if (width == 0u || height == 0u) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "GLES render target size must be non-zero");
    }

    impl_->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (impl_->display == EGL_NO_DISPLAY) {
        return Result<void>::fail(ErrorCode::Unsupported, "eglGetDisplay failed");
    }
    EGLint major = 0;
    EGLint minor = 0;
    if (eglInitialize(impl_->display, &major, &minor) != EGL_TRUE) {
        impl_->display = EGL_NO_DISPLAY;
        return Result<void>::fail(ErrorCode::Unsupported, "eglInitialize failed");
    }

    const EGLint config_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLint num_configs = 0;
    if (eglChooseConfig(impl_->display, config_attrs, &impl_->config, 1, &num_configs) !=
            EGL_TRUE ||
        num_configs < 1) {
        shutdown();
        return Result<void>::fail(ErrorCode::Unsupported, "No RGBA8 GLES3 EGLConfig available");
    }

    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    impl_->context = eglCreateContext(impl_->display, impl_->config, EGL_NO_CONTEXT, ctx_attrs);
    if (impl_->context == EGL_NO_CONTEXT) {
        shutdown();
        return Result<void>::fail(ErrorCode::Unsupported, "eglCreateContext (GLES3) failed");
    }

    impl_->width = width;
    impl_->height = height;
    impl_->target_width = width;
    impl_->target_height = height;

    if (auto pb = impl_->recreate_pbuffer(width, height); !pb) {
        shutdown();
        return pb;
    }
    impl_->active_surface = impl_->pbuffer_surface;
    if (!impl_->make_current(impl_->active_surface)) {
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, "eglMakeCurrent failed");
    }

    auto vs_r = compile_shader(GL_VERTEX_SHADER, kVertShaderSrc);
    if (!vs_r) {
        shutdown();
        return Result<void>::fail(vs_r.error().code, vs_r.error().message);
    }
    auto fs_quad_r = compile_shader(GL_FRAGMENT_SHADER, kFragQuadSrc);
    auto fs_ex_r = compile_shader(GL_FRAGMENT_SHADER, kFragQuadExSrc);
    auto fs_mask_r = compile_shader(GL_FRAGMENT_SHADER, kFragMaskWriteSrc);
    if (!fs_quad_r || !fs_ex_r || !fs_mask_r) {
        std::string err_msg = !fs_quad_r ? fs_quad_r.error().message
                              : (!fs_ex_r ? fs_ex_r.error().message : fs_mask_r.error().message);
        glDeleteShader(vs_r.value());
        if (fs_quad_r) glDeleteShader(fs_quad_r.value());
        if (fs_ex_r) glDeleteShader(fs_ex_r.value());
        if (fs_mask_r) glDeleteShader(fs_mask_r.value());
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, err_msg);
    }

    auto pq_r = link_program(vs_r.value(), fs_quad_r.value());
    auto pe_r = link_program(vs_r.value(), fs_ex_r.value());
    auto pm_r = link_program(vs_r.value(), fs_mask_r.value());
    glDeleteShader(vs_r.value());
    glDeleteShader(fs_quad_r.value());
    glDeleteShader(fs_ex_r.value());
    glDeleteShader(fs_mask_r.value());
    if (!pq_r || !pe_r || !pm_r) {
        std::string err_msg = !pq_r ? ("quad: " + pq_r.error().message)
                              : (!pe_r ? ("ex: " + pe_r.error().message)
                                       : ("mask: " + pm_r.error().message));
        if (pq_r) glDeleteProgram(pq_r.value());
        if (pe_r) glDeleteProgram(pe_r.value());
        if (pm_r) glDeleteProgram(pm_r.value());
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, err_msg);
    }

    impl_->prog_quad = pq_r.value();
    impl_->u_quad_viewport = glGetUniformLocation(impl_->prog_quad, "u_viewport");
    impl_->u_quad_tex = glGetUniformLocation(impl_->prog_quad, "u_tex");

    impl_->prog_ex = pe_r.value();
    impl_->u_ex_viewport = glGetUniformLocation(impl_->prog_ex, "u_viewport");
    impl_->u_ex_tex = glGetUniformLocation(impl_->prog_ex, "u_tex");
    impl_->u_ex_mask_tex = glGetUniformLocation(impl_->prog_ex, "u_mask_tex");
    impl_->u_ex_multiply = glGetUniformLocation(impl_->prog_ex, "u_multiply_color");
    impl_->u_ex_screen = glGetUniformLocation(impl_->prog_ex, "u_screen_color");
    impl_->u_ex_flags = glGetUniformLocation(impl_->prog_ex, "u_flags");

    impl_->prog_mask = pm_r.value();
    impl_->u_mask_viewport = glGetUniformLocation(impl_->prog_mask, "u_viewport");
    impl_->u_mask_tex = glGetUniformLocation(impl_->prog_mask, "u_tex");
    impl_->u_mask_mask_tex = glGetUniformLocation(impl_->prog_mask, "u_mask_tex");
    impl_->u_mask_flags = glGetUniformLocation(impl_->prog_mask, "u_flags");

    glGenVertexArrays(1, &impl_->vao);
    glGenBuffers(1, &impl_->vbo);
    glGenBuffers(1, &impl_->ibo);
    glBindVertexArray(impl_->vao);
    glBindBuffer(GL_ARRAY_BUFFER, impl_->vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(sizeof(QuadVertex)),
                          reinterpret_cast<const void*>(offsetof(QuadVertex, x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(sizeof(QuadVertex)),
                          reinterpret_cast<const void*>(offsetof(QuadVertex, u)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(sizeof(QuadVertex)),
                          reinterpret_cast<const void*>(offsetof(QuadVertex, r)));
    glBindVertexArray(0);

    const uint8_t white[4]{255u, 255u, 255u, 255u};
    glGenTextures(1, &impl_->white_tex);
    glBindTexture(GL_TEXTURE_2D, impl_->white_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glBindTexture(GL_TEXTURE_2D, 0);

    return Result<void>::ok();
}

void EglGlesRenderBackend::resize(uint32_t width, uint32_t height) {
    if (impl_->context == EGL_NO_CONTEXT || width == 0u || height == 0u) {
        return;
    }
    impl_->width = width;
    impl_->height = height;
    if (impl_->window_surface == EGL_NO_SURFACE) {
        (void)impl_->recreate_pbuffer(width, height);
    }
    if (!impl_->in_render_target) {
        impl_->target_width = width;
        impl_->target_height = height;
    }
}

Result<TextureHandle> EglGlesRenderBackend::create_texture_rgba8(
    uint32_t width, uint32_t height, std::span<const uint8_t> rgba_pixels) {
    if (impl_->context == EGL_NO_CONTEXT) {
        return Result<TextureHandle>::fail(ErrorCode::InternalError,
                                           "GLES backend not initialized");
    }
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (width == 0u || height == 0u || rgba_pixels.size() < expected) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "Invalid RGBA8 texture dimensions or buffer size");
    }
    if (!impl_->make_current(impl_->active_surface)) {
        return Result<TextureHandle>::fail(ErrorCode::InternalError, "eglMakeCurrent failed");
    }

    GLuint id = 0;
    glGenTextures(1, &id);
    if (id == 0) {
        return Result<TextureHandle>::fail(ErrorCode::InternalError, "glGenTextures failed");
    }
    glBindTexture(GL_TEXTURE_2D, id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width),
                 static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba_pixels.data());
    glBindTexture(GL_TEXTURE_2D, 0);

    const TextureHandle handle = impl_->next_tex++;
    impl_->textures.emplace(handle, TextureEntry{id, 0, width, height, false, false});
    return Result<TextureHandle>::ok(handle);
}

bool EglGlesRenderBackend::update_texture_rgba8(TextureHandle handle, uint32_t width,
                                                uint32_t height,
                                                std::span<const uint8_t> rgba_pixels) {
    if (!impl_ || impl_->context == EGL_NO_CONTEXT || handle == kNullTextureHandle) return false;
    auto it = impl_->textures.find(handle);
    if (it == impl_->textures.end()) return false;
    auto& entry = it->second;
    if (entry.id == 0 || entry.is_render_target || entry.width != width || entry.height != height) {
        return false;
    }
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (width == 0u || height == 0u || rgba_pixels.size() < expected) return false;
    if (!impl_->make_current(impl_->active_surface)) return false;
    glBindTexture(GL_TEXTURE_2D, entry.id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(width),
                    static_cast<GLsizei>(height), GL_RGBA, GL_UNSIGNED_BYTE, rgba_pixels.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

Result<TextureHandle> EglGlesRenderBackend::create_render_target(uint32_t width, uint32_t height,
                                                                 bool single_channel) {
    if (impl_->context == EGL_NO_CONTEXT) {
        return Result<TextureHandle>::fail(ErrorCode::InternalError,
                                           "GLES backend not initialized");
    }
    if (width == 0u || height == 0u) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "Render target dimensions must be non-zero");
    }
    if (!impl_->make_current(impl_->active_surface)) {
        return Result<TextureHandle>::fail(ErrorCode::InternalError, "eglMakeCurrent failed");
    }

    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const GLint internal_fmt = single_channel ? GL_R8 : GL_RGBA8;
    const GLenum fmt = single_channel ? GL_RED : GL_RGBA;
    glTexImage2D(GL_TEXTURE_2D, 0, internal_fmt, static_cast<GLsizei>(width),
                 static_cast<GLsizei>(height), 0, fmt, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);

    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, id, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &id);
        return Result<TextureHandle>::fail(ErrorCode::InternalError,
                                           "GLES render target framebuffer incomplete");
    }

    const TextureHandle handle = impl_->next_tex++;
    impl_->textures.emplace(handle, TextureEntry{id, fbo, width, height, true, single_channel});
    return Result<TextureHandle>::ok(handle);
}

void EglGlesRenderBackend::destroy_texture(TextureHandle handle) {
    const auto it = impl_->textures.find(handle);
    if (it == impl_->textures.end()) return;
    if (impl_->context != EGL_NO_CONTEXT && impl_->make_current(impl_->active_surface)) {
        if (it->second.fbo != 0) glDeleteFramebuffers(1, &it->second.fbo);
        if (it->second.id != 0) glDeleteTextures(1, &it->second.id);
    }
    impl_->textures.erase(it);
}

void EglGlesRenderBackend::begin_frame(const FrameClearParams& clear) {
    if (impl_->context == EGL_NO_CONTEXT) return;
    if (!impl_->make_current(impl_->active_surface)) return;

    impl_->in_frame = true;
    impl_->in_offscreen_frame = false;
    impl_->in_render_target = false;
    impl_->target_is_r8 = false;
    impl_->has_custom_scissor = false;
    impl_->scissor_empty = false;

    if (impl_->window_surface != EGL_NO_SURFACE && impl_->native_window != nullptr) {
        EGLint sw = 0;
        EGLint sh = 0;
        if (eglQuerySurface(impl_->display, impl_->window_surface, EGL_WIDTH, &sw) == EGL_TRUE &&
            eglQuerySurface(impl_->display, impl_->window_surface, EGL_HEIGHT, &sh) == EGL_TRUE &&
            sw > 0 && sh > 0) {
            impl_->target_width = static_cast<uint32_t>(sw);
            impl_->target_height = static_cast<uint32_t>(sh);
        } else {
            impl_->target_width = impl_->width;
            impl_->target_height = impl_->height;
        }
    } else {
        impl_->target_width = impl_->width;
        impl_->target_height = impl_->height;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, static_cast<GLsizei>(impl_->target_width),
               static_cast<GLsizei>(impl_->target_height));
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);

    if (clear.clear_color) {
        glClearColor(clear.color.r, clear.color.g, clear.color.b, clear.color.a);
        glClear(GL_COLOR_BUFFER_BIT);
    }
}

bool EglGlesRenderBackend::begin_offscreen_frame(uint32_t width, uint32_t height,
                                                 const Color& clear) {
    if (impl_->context == EGL_NO_CONTEXT || impl_->in_frame || width == 0u || height == 0u) {
        return false;
    }
    if (!impl_->make_current(impl_->active_surface)) return false;
    if (!impl_->ensure_offscreen_target(width, height)) return false;

    impl_->in_frame = true;
    impl_->in_offscreen_frame = true;
    impl_->in_render_target = false;
    impl_->target_is_r8 = false;
    impl_->target_width = width;
    impl_->target_height = height;
    impl_->has_custom_scissor = false;
    impl_->scissor_empty = false;

    glBindFramebuffer(GL_FRAMEBUFFER, impl_->offscreen_fbo);
    glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glClearColor(clear.r, clear.g, clear.b, clear.a);
    glClear(GL_COLOR_BUFFER_BIT);
    return true;
}

bool EglGlesRenderBackend::end_offscreen_frame_readback(std::vector<uint8_t>& out_rgba) {
    out_rgba.clear();
    if (impl_->context == EGL_NO_CONTEXT || !impl_->in_frame || !impl_->in_offscreen_frame ||
        impl_->offscreen_fbo == 0 || impl_->offscreen_w == 0u || impl_->offscreen_h == 0u) {
        return false;
    }
    if (impl_->in_render_target) {
        end_render_target();
    }
    glBindFramebuffer(GL_FRAMEBUFFER, impl_->offscreen_fbo);
    glDisable(GL_SCISSOR_TEST);

    const uint32_t rw = impl_->offscreen_w;
    const uint32_t rh = impl_->offscreen_h;
    const size_t row_bytes = static_cast<size_t>(rw) * 4u;
    std::vector<uint8_t> raw(row_bytes * static_cast<size_t>(rh));
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, static_cast<GLsizei>(rw), static_cast<GLsizei>(rh), GL_RGBA,
                 GL_UNSIGNED_BYTE, raw.data());

    // Flip bottom-left GL rows into top-down RGBA8 matching SdlGpuRenderBackend.
    out_rgba.resize(raw.size());
    for (uint32_t y = 0; y < rh; ++y) {
        const size_t src_off = static_cast<size_t>(rh - 1u - y) * row_bytes;
        const size_t dst_off = static_cast<size_t>(y) * row_bytes;
        std::memcpy(out_rgba.data() + dst_off, raw.data() + src_off, row_bytes);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    impl_->in_offscreen_frame = false;
    impl_->in_frame = false;
    impl_->has_custom_scissor = false;
    impl_->scissor_empty = false;
    return true;
}

bool EglGlesRenderBackend::begin_render_target(TextureHandle target, bool clear_color,
                                               const Color& clear) {
    if (!impl_->in_frame || impl_->context == EGL_NO_CONTEXT) return false;
    const auto it = impl_->textures.find(target);
    if (it == impl_->textures.end() || !it->second.is_render_target || it->second.fbo == 0) {
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, it->second.fbo);
    impl_->in_render_target = true;
    impl_->target_is_r8 = it->second.single_channel;
    impl_->target_width = it->second.width;
    impl_->target_height = it->second.height;
    impl_->has_custom_scissor = false;
    impl_->scissor_empty = false;
    glViewport(0, 0, static_cast<GLsizei>(impl_->target_width),
               static_cast<GLsizei>(impl_->target_height));
    glDisable(GL_SCISSOR_TEST);
    if (clear_color) {
        glClearColor(clear.r, clear.g, clear.b, clear.a);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    return true;
}

void EglGlesRenderBackend::end_render_target() {
    if (!impl_->in_render_target || impl_->context == EGL_NO_CONTEXT) return;
    impl_->in_render_target = false;
    impl_->target_is_r8 = false;
    impl_->has_custom_scissor = false;
    impl_->scissor_empty = false;
    if (impl_->in_offscreen_frame && impl_->offscreen_fbo != 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, impl_->offscreen_fbo);
        impl_->target_width = impl_->offscreen_w;
        impl_->target_height = impl_->offscreen_h;
    } else {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (impl_->window_surface != EGL_NO_SURFACE) {
            EGLint sw = 0;
            EGLint sh = 0;
            if (eglQuerySurface(impl_->display, impl_->window_surface, EGL_WIDTH, &sw) ==
                    EGL_TRUE &&
                eglQuerySurface(impl_->display, impl_->window_surface, EGL_HEIGHT, &sh) ==
                    EGL_TRUE &&
                sw > 0 && sh > 0) {
                impl_->target_width = static_cast<uint32_t>(sw);
                impl_->target_height = static_cast<uint32_t>(sh);
            } else {
                impl_->target_width = impl_->width;
                impl_->target_height = impl_->height;
            }
        } else {
            impl_->target_width = impl_->width;
            impl_->target_height = impl_->height;
        }
    }
    glViewport(0, 0, static_cast<GLsizei>(impl_->target_width),
               static_cast<GLsizei>(impl_->target_height));
    glDisable(GL_SCISSOR_TEST);
}

void EglGlesRenderBackend::draw_quad(const QuadDrawCmd& cmd) {
    if (!impl_->in_frame || impl_->scissor_empty) return;
    const float x0 = cmd.rect.x;
    const float y0 = cmd.rect.y;
    const float x1 = cmd.rect.x + cmd.rect.width;
    const float y1 = cmd.rect.y + cmd.rect.height;
    const float cx = 0.5f * (x0 + x1);
    const float cy = 0.5f * (y0 + y1);
    const float c = std::cos(cmd.rotation_rad);
    const float s = std::sin(cmd.rotation_rad);
    auto rot = [cx, cy, c, s](float px, float py) -> std::pair<float, float> {
        const float dx = px - cx;
        const float dy = py - cy;
        return {cx + dx * c - dy * s, cy + dx * s + dy * c};
    };
    const auto p0 = rot(x0, y0);
    const auto p1 = rot(x1, y0);
    const auto p2 = rot(x1, y1);
    const auto p3 = rot(x0, y1);

    const float u0 = cmd.uv.x;
    const float v0 = cmd.uv.y;
    const float u1 = cmd.uv.x + cmd.uv.width;
    const float v1 = cmd.uv.y + cmd.uv.height;

    const std::vector<QuadVertex> verts{
        {p0.first, p0.second, u0, v0, cmd.tint.r, cmd.tint.g, cmd.tint.b, cmd.tint.a},
        {p1.first, p1.second, u1, v0, cmd.tint.r, cmd.tint.g, cmd.tint.b, cmd.tint.a},
        {p2.first, p2.second, u1, v1, cmd.tint.r, cmd.tint.g, cmd.tint.b, cmd.tint.a},
        {p3.first, p3.second, u0, v1, cmd.tint.r, cmd.tint.g, cmd.tint.b, cmd.tint.a},
    };
    const uint32_t idx[6]{0u, 1u, 2u, 0u, 2u, 3u};

    const bool use_target_vp = impl_->in_render_target || impl_->in_offscreen_frame;
    const float vp_w = static_cast<float>(
        std::max<uint32_t>(1u, use_target_vp ? impl_->target_width : impl_->width));
    const float vp_h = static_cast<float>(
        std::max<uint32_t>(1u, use_target_vp ? impl_->target_height : impl_->height));
    const GLuint prog = impl_->target_is_r8 ? impl_->prog_mask : impl_->prog_quad;
    glUseProgram(prog);
    glUniform2f(impl_->target_is_r8 ? impl_->u_mask_viewport : impl_->u_quad_viewport, vp_w, vp_h);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, impl_->resolve_texture_id(cmd.texture));
    glUniform1i(impl_->target_is_r8 ? impl_->u_mask_tex : impl_->u_quad_tex, 0);
    if (impl_->target_is_r8) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, impl_->white_tex);
        glUniform1i(impl_->u_mask_mask_tex, 1);
        glUniform1i(impl_->u_mask_flags, 0);
        glActiveTexture(GL_TEXTURE0);
    }
    apply_blend_mode(BlendMode::Alpha, impl_->target_is_r8);
    impl_->upload_and_draw(verts, idx);
}

void EglGlesRenderBackend::draw_indexed_triangles(TextureHandle texture,
                                                  std::span<const Vertex2D> vertices,
                                                  std::span<const uint32_t> indices,
                                                  BlendMode blend) {
    if (!impl_->in_frame || impl_->scissor_empty || vertices.empty() || indices.empty()) return;
    std::vector<QuadVertex> verts;
    verts.reserve(vertices.size());
    for (const auto& v : vertices) {
        verts.push_back(QuadVertex{v.x, v.y, v.u, v.v, v.color.r, v.color.g, v.color.b, v.color.a});
    }
    const bool use_target_vp = impl_->in_render_target || impl_->in_offscreen_frame;
    const float vp_w = static_cast<float>(
        std::max<uint32_t>(1u, use_target_vp ? impl_->target_width : impl_->width));
    const float vp_h = static_cast<float>(
        std::max<uint32_t>(1u, use_target_vp ? impl_->target_height : impl_->height));
    const GLuint prog = impl_->target_is_r8 ? impl_->prog_mask : impl_->prog_quad;
    glUseProgram(prog);
    glUniform2f(impl_->target_is_r8 ? impl_->u_mask_viewport : impl_->u_quad_viewport, vp_w, vp_h);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, impl_->resolve_texture_id(texture));
    glUniform1i(impl_->target_is_r8 ? impl_->u_mask_tex : impl_->u_quad_tex, 0);
    if (impl_->target_is_r8) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, impl_->white_tex);
        glUniform1i(impl_->u_mask_mask_tex, 1);
        glUniform1i(impl_->u_mask_flags, 0);
        glActiveTexture(GL_TEXTURE0);
    }
    apply_blend_mode(impl_->target_is_r8 ? BlendMode::Alpha : blend, impl_->target_is_r8);
    impl_->upload_and_draw(verts, indices);
}

void EglGlesRenderBackend::draw_indexed_triangles_ex(TextureHandle texture,
                                                     std::span<const Vertex2D> vertices,
                                                     std::span<const uint32_t> indices,
                                                     const Draw2DOptions& opts) {
    if (!impl_->in_frame || impl_->scissor_empty || vertices.empty() || indices.empty()) return;
    if (impl_->target_is_r8) {
        std::vector<QuadVertex> verts;
        verts.reserve(vertices.size());
        for (const auto& v : vertices) {
            verts.push_back(
                QuadVertex{v.x, v.y, v.u, v.v, v.color.r, v.color.g, v.color.b, v.color.a});
        }
        int32_t mflags = 0;
        if (opts.mask_texture != kNullTextureHandle) mflags |= 1;
        if (opts.invert_mask) mflags |= 2;
        const float tw = static_cast<float>(std::max<uint32_t>(1u, impl_->target_width));
        const float th = static_cast<float>(std::max<uint32_t>(1u, impl_->target_height));
        glUseProgram(impl_->prog_mask);
        glUniform2f(impl_->u_mask_viewport, tw, th);
        glUniform1i(impl_->u_mask_flags, mflags);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, impl_->resolve_texture_id(texture));
        glUniform1i(impl_->u_mask_tex, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, impl_->resolve_texture_id(opts.mask_texture));
        glUniform1i(impl_->u_mask_mask_tex, 1);
        glActiveTexture(GL_TEXTURE0);
        apply_blend_mode(BlendMode::Alpha, true);
        impl_->upload_and_draw(verts, indices);
        return;
    }
    std::vector<QuadVertex> verts;
    verts.reserve(vertices.size());
    for (const auto& v : vertices) {
        verts.push_back(QuadVertex{v.x, v.y, v.u, v.v, v.color.r, v.color.g, v.color.b, v.color.a});
    }
    int32_t flags = 0;
    if (opts.mask_texture != kNullTextureHandle) flags |= 1;
    if (opts.invert_mask) flags |= 2;
    if (opts.premultiplied_texture) flags |= 4;

    const float vp_w = static_cast<float>(std::max<uint32_t>(1u, impl_->width));
    const float vp_h = static_cast<float>(std::max<uint32_t>(1u, impl_->height));
    const float tw = static_cast<float>(std::max<uint32_t>(1u, impl_->target_width));
    const float th = static_cast<float>(std::max<uint32_t>(1u, impl_->target_height));

    const bool use_target_vp = impl_->in_render_target || impl_->in_offscreen_frame;
    glUseProgram(impl_->prog_ex);
    glUniform2f(impl_->u_ex_viewport, use_target_vp ? tw : vp_w, use_target_vp ? th : vp_h);
    glUniform4f(impl_->u_ex_multiply, opts.multiply_color.r, opts.multiply_color.g,
                opts.multiply_color.b, opts.multiply_color.a);
    glUniform4f(impl_->u_ex_screen, opts.screen_color.r, opts.screen_color.g, opts.screen_color.b,
                opts.screen_color.a);
    glUniform1i(impl_->u_ex_flags, flags);
    glActiveTexture(GL_TEXTURE0);
    const GLuint main_tex_id = impl_->resolve_texture_id(texture);
    glBindTexture(GL_TEXTURE_2D, main_tex_id);
    if (opts.repeat_texture) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    }
    glUniform1i(impl_->u_ex_tex, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, impl_->resolve_texture_id(opts.mask_texture));
    glUniform1i(impl_->u_ex_mask_tex, 1);
    glActiveTexture(GL_TEXTURE0);

    // fs_quad_ex always outputs premultiplied alpha.
    apply_blend_mode(opts.blend, true);
    impl_->upload_and_draw(verts, indices);
    if (opts.repeat_texture) {
        glBindTexture(GL_TEXTURE_2D, main_tex_id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
}

void EglGlesRenderBackend::set_scissor_rect(const Rect* rect) {
    if (!impl_->in_frame || impl_->context == EGL_NO_CONTEXT) return;
    if (rect) {
        impl_->has_custom_scissor = true;
        impl_->custom_scissor = *rect;
    } else {
        impl_->has_custom_scissor = false;
    }
    impl_->apply_scissor(rect);
}

void EglGlesRenderBackend::end_frame() {
    if (!impl_->in_frame || impl_->context == EGL_NO_CONTEXT) return;
    if (impl_->in_render_target) {
        end_render_target();
    }
    glDisable(GL_SCISSOR_TEST);
    if (impl_->window_surface != EGL_NO_SURFACE &&
        impl_->active_surface == impl_->window_surface) {
        if (eglSwapBuffers(impl_->display, impl_->window_surface) == EGL_TRUE) {
            ++impl_->presented_frames;
        }
    } else {
        glFinish();
    }
    impl_->in_frame = false;
}

Result<std::vector<uint8_t>> EglGlesRenderBackend::readback_rgba8() {
    if (impl_->context == EGL_NO_CONTEXT) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::InternalError,
                                                  "GLES backend not initialized");
    }
    if (!impl_->make_current(impl_->active_surface)) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::InternalError,
                                                  "eglMakeCurrent failed");
    }
    const uint32_t rw = impl_->target_width > 0u ? impl_->target_width : impl_->width;
    const uint32_t rh = impl_->target_height > 0u ? impl_->target_height : impl_->height;
    if (rw == 0u || rh == 0u) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::InvalidArgument,
                                                  "GLES framebuffer size is zero");
    }
    const size_t row_bytes = static_cast<size_t>(rw) * 4u;
    std::vector<uint8_t> raw(row_bytes * static_cast<size_t>(rh));
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, static_cast<GLsizei>(rw), static_cast<GLsizei>(rh), GL_RGBA,
                 GL_UNSIGNED_BYTE, raw.data());

    // Flip bottom-left GL rows into top-down RGBA8 matching MetalRenderBackend::readback_rgba8().
    std::vector<uint8_t> out(raw.size());
    for (uint32_t y = 0; y < rh; ++y) {
        const size_t src_off = static_cast<size_t>(rh - 1u - y) * row_bytes;
        const size_t dst_off = static_cast<size_t>(y) * row_bytes;
        std::memcpy(out.data() + dst_off, raw.data() + src_off, row_bytes);
    }
    return Result<std::vector<uint8_t>>::ok(std::move(out));
}

Result<void> EglGlesRenderBackend::attach_native_window(void* a_native_window) {
    if (impl_->display == EGL_NO_DISPLAY || impl_->context == EGL_NO_CONTEXT) {
        return Result<void>::fail(ErrorCode::InternalError, "GLES backend not initialized");
    }
    auto* win = static_cast<ANativeWindow*>(a_native_window);
    if (win == impl_->native_window &&
        ((win == nullptr && impl_->window_surface == EGL_NO_SURFACE) ||
         (win != nullptr && impl_->window_surface != EGL_NO_SURFACE))) {
        return Result<void>::ok();
    }

    if (impl_->window_surface != EGL_NO_SURFACE) {
        (void)impl_->make_current(impl_->pbuffer_surface);
        impl_->active_surface = impl_->pbuffer_surface;
        eglDestroySurface(impl_->display, impl_->window_surface);
        impl_->window_surface = EGL_NO_SURFACE;
    }
    impl_->native_window = win;

    if (!win) {
        impl_->target_width = impl_->width;
        impl_->target_height = impl_->height;
        return Result<void>::ok();
    }

    EGLint visual_id = 0;
    eglGetConfigAttrib(impl_->display, impl_->config, EGL_NATIVE_VISUAL_ID, &visual_id);
    ANativeWindow_setBuffersGeometry(win, 0, 0, visual_id);

    EGLSurface surf = eglCreateWindowSurface(impl_->display, impl_->config, win, nullptr);
    if (surf == EGL_NO_SURFACE) {
        impl_->native_window = nullptr;
        return Result<void>::fail(ErrorCode::InternalError, "eglCreateWindowSurface failed");
    }
    if (!impl_->make_current(surf)) {
        eglDestroySurface(impl_->display, surf);
        impl_->native_window = nullptr;
        return Result<void>::fail(ErrorCode::InternalError,
                                  "eglMakeCurrent on window surface failed");
    }
    impl_->window_surface = surf;
    impl_->active_surface = surf;
    return Result<void>::ok();
}

uint64_t EglGlesRenderBackend::presented_frames() const noexcept {
    return impl_->presented_frames;
}

void EglGlesRenderBackend::shutdown() {
    if (!impl_) return;
    if (impl_->display != EGL_NO_DISPLAY) {
        if (impl_->context != EGL_NO_CONTEXT && impl_->active_surface != EGL_NO_SURFACE) {
            (void)impl_->make_current(impl_->active_surface);
            for (const auto& [_, entry] : impl_->textures) {
                if (entry.fbo != 0) glDeleteFramebuffers(1, &entry.fbo);
                if (entry.id != 0) glDeleteTextures(1, &entry.id);
            }
            impl_->textures.clear();
            if (impl_->offscreen_fbo != 0) glDeleteFramebuffers(1, &impl_->offscreen_fbo);
            if (impl_->offscreen_tex != 0) glDeleteTextures(1, &impl_->offscreen_tex);
            if (impl_->white_tex != 0) glDeleteTextures(1, &impl_->white_tex);
            if (impl_->ibo != 0) glDeleteBuffers(1, &impl_->ibo);
            if (impl_->vbo != 0) glDeleteBuffers(1, &impl_->vbo);
            if (impl_->vao != 0) glDeleteVertexArrays(1, &impl_->vao);
            if (impl_->prog_quad != 0) glDeleteProgram(impl_->prog_quad);
            if (impl_->prog_ex != 0) glDeleteProgram(impl_->prog_ex);
            if (impl_->prog_mask != 0) glDeleteProgram(impl_->prog_mask);
        }
        eglMakeCurrent(impl_->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (impl_->window_surface != EGL_NO_SURFACE) {
            eglDestroySurface(impl_->display, impl_->window_surface);
        }
        if (impl_->pbuffer_surface != EGL_NO_SURFACE) {
            eglDestroySurface(impl_->display, impl_->pbuffer_surface);
        }
        if (impl_->context != EGL_NO_CONTEXT) {
            eglDestroyContext(impl_->display, impl_->context);
        }
        eglTerminate(impl_->display);
    }
    impl_->display = EGL_NO_DISPLAY;
    impl_->config = nullptr;
    impl_->context = EGL_NO_CONTEXT;
    impl_->pbuffer_surface = EGL_NO_SURFACE;
    impl_->window_surface = EGL_NO_SURFACE;
    impl_->active_surface = EGL_NO_SURFACE;
    impl_->native_window = nullptr;
    impl_->prog_quad = 0;
    impl_->prog_ex = 0;
    impl_->prog_mask = 0;
    impl_->vao = 0;
    impl_->vbo = 0;
    impl_->ibo = 0;
    impl_->white_tex = 0;
    impl_->offscreen_fbo = 0;
    impl_->offscreen_tex = 0;
    impl_->offscreen_w = 0;
    impl_->offscreen_h = 0;
    impl_->in_frame = false;
    impl_->in_offscreen_frame = false;
    impl_->in_render_target = false;
    impl_->textures.clear();
}

} // namespace proscenia
