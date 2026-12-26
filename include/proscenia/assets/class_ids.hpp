#pragma once

#include <cstdint>
#include <string_view>

namespace proscenia {

// Common public Unity ClassID names for diagnostics and decoder dispatch.
[[nodiscard]] inline std::string_view unity_class_id_name(int32_t class_id) noexcept {
    switch (class_id) {
        case 1: return "GameObject";
        case 4: return "Transform";
        case 5: return "TimeManager";
        case 11: return "AudioManager";
        case 13: return "InputManager";
        case 19: return "Physics2DSettings";
        case 20: return "Camera";
        case 21: return "Material";
        case 23: return "MeshRenderer";
        case 28: return "Texture2D";
        case 30: return "GraphicsSettings";
        case 33: return "MeshFilter";
        case 43: return "Mesh";
        case 47: return "QualitySettings";
        case 48: return "Shader";
        case 49: return "TextAsset";
        case 55: return "PhysicsManager";
        case 72: return "ComputeShader";
        case 78: return "TagManager";
        case 81: return "AudioListener";
        case 82: return "AudioSource";
        case 83: return "AudioClip";
        case 94: return "ScriptMapper";
        case 98: return "DelayedCallManager";
        case 104: return "RenderSettings";
        case 108: return "Light";
        case 114: return "MonoBehaviour";
        case 115: return "MonoScript";
        case 116: return "MonoManager";
        case 126: return "NavMeshProjectSettings";
        case 128: return "Font";
        case 129: return "PlayerSettings";
        case 141: return "BuildSettings";
        case 147: return "ResourceManager";
        case 150: return "PreloadData";
        case 157: return "LightmapSettings";
        case 196: return "NavMeshSettings";
        case 198: return "ParticleSystem";
        case 199: return "ParticleSystemRenderer";
        case 212: return "SpriteRenderer";
        case 213: return "Sprite";
        case 222: return "CanvasRenderer";
        case 223: return "Canvas";
        case 224: return "RectTransform";
        case 225: return "CanvasGroup";
        case 241: return "AudioMixerController";
        case 243: return "AudioMixerGroupController";
        case 245: return "AudioMixerSnapshotController";
        case 320: return "PlayableDirector";
        case 328: return "VideoPlayer";
        case 329: return "VideoClip";
        case 331: return "SpriteMask";
        default: return "Unknown";
    }
}

} // namespace proscenia
