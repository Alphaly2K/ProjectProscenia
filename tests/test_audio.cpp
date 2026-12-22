#include "test_harness.hpp"

#include "proscenia/audio/av_audio_backend.hpp"

void register_audio_tests() {
    proscenia::test::register_test("audio.avaudioengine_lifecycle", [] {
        proscenia::AVAudioEngineBackend backend;
        PROSCENIA_EXPECT(backend.name() == "avaudioengine");
        PROSCENIA_EXPECT(backend.active_voice_count() == 0u);

        auto init_r = backend.initialize();
        PROSCENIA_EXPECT(init_r.has_value());

        // Invalid PCM arguments must fail cleanly without touching audio hardware.
        proscenia::PcmAudioBuffer empty{};
        PROSCENIA_EXPECT(!backend.play_pcm_s16(empty).has_value());

        backend.update(0.016f);
        backend.stop_all();
        backend.shutdown();
    });
}
