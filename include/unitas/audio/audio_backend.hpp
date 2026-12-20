#pragma once

#include "unitas/core/result.hpp"

#include <string_view>

namespace unitas {

// Abstract audio boundary (future implementations: AVAudioEngineBackend, MiniaudioBackend).
class AudioBackend {
public:
    virtual ~AudioBackend() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual Result<void> initialize() = 0;
    virtual void update(float dt_seconds) = 0;
    virtual void shutdown() = 0;
};

class NullAudioBackend final : public AudioBackend {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "null"; }
    [[nodiscard]] Result<void> initialize() override { return Result<void>::ok(); }
    void update(float) override {}
    void shutdown() override {}
};

} // namespace unitas
