#include "test_harness.hpp"

#include "unitas/audio/av_audio_backend.hpp"

void register_audio_tests() {
    unitas::test::register_test("audio.avaudioengine_lifecycle", [] {
        unitas::AVAudioEngineBackend backend;
        UNITAS_EXPECT(backend.name() == "avaudioengine");
        UNITAS_EXPECT(backend.active_voice_count() == 0u);

        auto init_r = backend.initialize();
        UNITAS_EXPECT(init_r.has_value());

        // Invalid PCM arguments must fail cleanly without touching audio hardware.
        unitas::PcmAudioBuffer empty{};
        UNITAS_EXPECT(!backend.play_pcm_s16(empty).has_value());

        backend.update(0.016f);
        backend.stop_all();
        backend.shutdown();
    });
}
