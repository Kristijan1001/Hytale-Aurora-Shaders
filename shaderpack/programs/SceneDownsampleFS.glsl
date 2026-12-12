#version 410 core

// Aurora Shaders for Hytale - scene downsample + bloom input (pre-release).
// The pre-release client merged BloomSelectFS into this pass. Outputs and the 2x2 fetch follow
// the game's SceneDownsampleFS; the bloom selection is Aurora's BloomSelectFS: the whole
// (linear) scene blooms, stored as pow(linear / 128, 0.25), which BloomDownsampleBlurFS and
// PostEffectFS decode.

#include "SceneData_inc.glsl"
#include "AU_Settings.glsl"
#if SELECT_BLOOM && AU_BLOOM_FOG
#include "AU_Common.glsl"
#include "AU_Fog.glsl"
#ifndef AU_HOOK_DEPTH
#define AU_HOOK_DEPTH
uniform sampler2D uHookGBuffer1;    // G-buffer normals + sky light (.b), shared by the hook
uniform sampler2D uHookDepth;       // DeferredFS linear depth (0..1 of the far plane), shared by the hook
#endif
#endif

uniform sampler2D uSceneColorTexture;
#if SELECT_BLOOM && EMISSIVE
uniform sampler2D uEmissiveTexture;
uniform float uPower;
#endif

in vec2 fragTexCoords;

#if SELECT_BLOOM
layout(location = 0) out vec3 outBloom;
layout(location = 1) out vec3 outSceneColor;
#else
layout(location = 0) out vec3 outSceneColor;
#endif

#if SELECT_BLOOM
// Per texel: the metadata bits in alpha do not survive averaging.
vec3 auBloomTexel(vec4 scene)
{
    vec3 linearColor = pow(max(scene.rgb, vec3(0.0)), vec3(2.2));
    // DeferredFS leaves 1 SSAO / 2 emissive / 4 ore in the alpha (larger values: sky and other passes).
    uint meta = uint(round(scene.a * 255.0));
    if (meta < 32u) {
        if ((meta & 2u) != 0u) linearColor *= AU_EMISSIVE_BLOOM;
        else linearColor *= mix(1.0, AU_ORE_BLOOM, float((meta >> 2) & 7u) / 7.0);
    }
    return linearColor;
}
#endif

void main(void)
{
    vec2 halfTexel = 0.5 / vec2(textureSize(uSceneColorTexture, 0));
    vec4 color00 = texture(uSceneColorTexture, fragTexCoords + vec2(-halfTexel.x, -halfTexel.y));
    vec4 color10 = texture(uSceneColorTexture, fragTexCoords + vec2( halfTexel.x, -halfTexel.y));
    vec4 color01 = texture(uSceneColorTexture, fragTexCoords + vec2(-halfTexel.x,  halfTexel.y));
    vec4 color11 = texture(uSceneColorTexture, fragTexCoords + vec2( halfTexel.x,  halfTexel.y));

    outSceneColor = 0.25 * (color00.rgb + color10.rgb + color01.rgb + color11.rgb);

#if SELECT_BLOOM
    vec3 linearColor = 0.25 * (auBloomTexel(color00) + auBloomTexel(color10) + auBloomTexel(color01) + auBloomTexel(color11));
#if EMISSIVE
    vec4 emissive = texture(uEmissiveTexture, fragTexCoords.xy);
    // Glow from see-through and particle sources (flames, glowing glass) - as strong as the rest.
    linearColor += pow(max(emissive.rgb, vec3(0.0)), vec3(2.2)) * emissive.a * AU_EMISSIVE_BLOOM;
#endif
#if AU_BLOOM_FOG
    AU_InitCommon();
    float linDepth = texture(uHookDepth, fragTexCoords.xy).r;
    float openness = linDepth >= 1.0 ? 1.0 : AU_Openness(texture(uHookGBuffer1, fragTexCoords.xy).b);
    linearColor *= GetBloomFog(linDepth * FarClip, openness);
#endif
    outBloom = pow(linearColor / 128.0, vec3(0.25));
#endif
}
