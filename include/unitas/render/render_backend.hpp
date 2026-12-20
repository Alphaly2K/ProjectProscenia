#pragma once

#include "unitas/core/math.hpp"
#include "unitas/core/result.hpp"

#include <cstdint>
#include <string_view>

namespace unitas {

struct FrameClearParams {
    Color color{0.08f, 0.08f, 0.12f, 1.0f};
    bool clear_color = true;
    bool clear_depth = true;
};

// Abstract rendering boundary (future implementations: MetalRenderBackend, VulkanRenderBackend).
class RenderBackend {
public:
    virtual ~RenderBackend() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual Result<void> initialize(uint32_t width, uint32_t height) = 0;
    virtual void resize(uint32_t width, uint32_t height) = 0;
    virtual void begin_frame(const FrameClearParams& clear) = 0;
    virtual void end_frame() = 0;
    virtual void shutdown() = 0;
};

class NullRenderBackend final : public RenderBackend {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "null"; }
    [[nodiscard]] Result<void> initialize(uint32_t width, uint32_t height) override {
        width_ = width;
        height_ = height;
        return Result<void>::ok();
    }
    void resize(uint32_t width, uint32_t height) override {
        width_ = width;
        height_ = height;
    }
    void begin_frame(const FrameClearParams&) override {}
    void end_frame() override { ++frames_presented_; }
    void shutdown() override {}

    [[nodiscard]] uint64_t frames_presented() const noexcept { return frames_presented_; }
    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t height() const noexcept { return height_; }

private:
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint64_t frames_presented_ = 0;
};

} // namespace unitas
