#pragma once

// CPU-side mirrors of the uniform blocks declared in the GPU (.gpu) shader
// sources. SDL3 GPU has no uniform locations: blocks are pushed whole via
// SDL_PushGPUVertexUniformData / SDL_PushGPUFragmentUniformData, so these
// structs MUST match the GLSL declarations field-for-field.
//
// Packing rule: members may only be glm::mat4, glm::vec4 or float. Metal MSL
// and HLSL cbuffers pack vec3/mat3 differently from GLSL std140, so vec3
// values are always padded to vec4 on both sides (see u_fogColor etc.).
// With only vec4/mat4/float members, field offsets are identical on every
// backend. static_asserts pin the sizes.

#include <glm/mat4x4.hpp>
#include <glm/vec4.hpp>

namespace sp {
namespace gpu {

//--- Vertex uniform blocks (set=1, binding=0, slot 0) ------------------------

// Shared 3D transform block (basic, basicColor, billboard, object, planet,
// shield, explosion).
struct VertexUniforms
{
    glm::mat4 model{1.0f};
    glm::mat4 view{1.0f};
    glm::mat4 projection{1.0f};
};
static_assert(sizeof(VertexUniforms) == 192, "VertexUniforms packing");

// 2D batch projection: (2/vw, -2/vh, -1, +1), see batch_*.shader.
struct BatchVertexUniforms
{
    glm::vec4 proj{0.0f};
};
static_assert(sizeof(BatchVertexUniforms) == 16, "BatchVertexUniforms packing");

// billboard vertex: base + u_color (alpha channel carries sprite size).
struct BillboardVertexUniforms
{
    VertexUniforms base;
    glm::vec4 color{1.0f};
    float rotation = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    float _pad2 = 0.0f;
};
static_assert(sizeof(BillboardVertexUniforms) == 224, "BillboardVertexUniforms packing");

// billboardBatch vertex: view/projection + fog/proximity (mirrors
// billboardBatch.shader; per-cloud values travel as vertex attributes).
struct BillboardBatchVertexUniforms
{
    glm::mat4 view{1.0f};
    glm::mat4 projection{1.0f};
    float fogDistance = 0.0f;
    float fogStrength = 1.0f;
    float _pad1 = 0.0f;
    float _pad2 = 0.0f;
    glm::vec4 proximityFade{0.0f}; // xy used
    glm::vec4 cameraRight{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec4 cameraUp{0.0f, 1.0f, 0.0f, 0.0f};
};
static_assert(sizeof(BillboardBatchVertexUniforms) == 192, "BillboardBatchVertexUniforms packing");

// shield vertex: base + shellOffset.
struct ShieldVertexUniforms
{
    VertexUniforms base;
    float shellOffset = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    float _pad2 = 0.0f;
};
static_assert(sizeof(ShieldVertexUniforms) == 208, "ShieldVertexUniforms packing");

// explosion vertex: base + u_time.
struct ExplosionVertexUniforms
{
    VertexUniforms base;
    float time = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    float _pad2 = 0.0f;
};
static_assert(sizeof(ExplosionVertexUniforms) == 208, "ExplosionVertexUniforms packing");

// starbox vertex: projection + view (translation stripped in shader) + scale.
struct StarboxVertexUniforms
{
    glm::mat4 projection{1.0f};
    glm::mat4 view{1.0f};
    float scale = 1.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    float _pad2 = 0.0f;
};
static_assert(sizeof(StarboxVertexUniforms) == 144, "StarboxVertexUniforms packing");

// particles vertex: projection + view only.
struct ParticlesVertexUniforms
{
    glm::mat4 projection{1.0f};
    glm::mat4 view{1.0f};
};
static_assert(sizeof(ParticlesVertexUniforms) == 128, "ParticlesVertexUniforms packing");

// spacedust vertex: camera-relative static field with screen-space streaks.
struct SpacedustVertexUniforms
{
    glm::mat4 projection{1.0f};
    glm::mat4 rotation{1.0f};
    glm::mat4 rotationPrevious{1.0f};
    glm::vec4 cameraPosition{0.0f};
    glm::vec4 boxSize{0.0f};
    glm::vec4 cameraDelta{0.0f};
    glm::vec4 pixelSizeAndStreaks{0.0f}; // xy pixel size, z min streak, w max streak
    glm::vec4 nearFade{0.0f};
    glm::vec4 farFade{0.0f};
};
static_assert(sizeof(SpacedustVertexUniforms) == 288, "SpacedustVertexUniforms packing");

//--- Fragment uniform blocks (set=3, binding=0, slot 0) ----------------------

struct BasicFragmentUniforms
{
    glm::vec4 color{1.0f};
};
static_assert(sizeof(BasicFragmentUniforms) == 16, "BasicFragmentUniforms packing");

struct BillboardFragmentUniforms
{
    glm::vec4 color{1.0f};
    glm::vec4 fogColor{0.0f};
    float fogDistance = 0.0f;
    float lightIntensity = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    glm::vec4 proximityFade{0.0f}; // xy used
};
static_assert(sizeof(BillboardFragmentUniforms) == 64, "BillboardFragmentUniforms packing");

struct ObjectFragmentUniforms
{
    glm::vec4 ambientLightDirection{0.0f};
    glm::vec4 specularLightDirection{0.0f};
    glm::vec4 fogColor{0.0f};
    float fogDistance = 0.0f;
    float time = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    glm::vec4 illuminationModulation{1.0f};
};
static_assert(sizeof(ObjectFragmentUniforms) == 80, "ObjectFragmentUniforms packing");

struct PlanetFragmentUniforms
{
    glm::vec4 specularLightDirection{0.0f};
    glm::vec4 color{1.0f};
    glm::vec4 atmosphereColor{0.0f};
    glm::vec4 fogColor{0.0f};
    float fogDistance = 0.0f;
    float time = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
};
static_assert(sizeof(PlanetFragmentUniforms) == 80, "PlanetFragmentUniforms packing");

struct PlanetRingFragmentUniforms
{
    glm::vec4 color{1.0f};
    glm::vec4 fogColor{0.0f};
    float fogDistance = 0.0f;
    float innerRadius = 0.8f;
    float bandFrequency = 0.4f;
    float bandContrast = 0.65f;
    float gaps = 0.5f;
    float opacity = 0.85f;
};
static_assert(sizeof(PlanetRingFragmentUniforms) == 56, "PlanetRingFragmentUniforms packing");

struct ShieldFragmentUniforms
{
    glm::vec4 color{1.0f};
    glm::vec4 cameraPosition{0.0f};
};
static_assert(sizeof(ShieldFragmentUniforms) == 32, "ShieldFragmentUniforms packing");

struct StarboxFragmentUniforms
{
    float lerp = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    float _pad2 = 0.0f;
};
static_assert(sizeof(StarboxFragmentUniforms) == 16, "StarboxFragmentUniforms packing");

struct SpacedustFragmentUniforms
{
    glm::vec4 fogColor{0.0f};
    float fogDistance = 0.0f;
    float time = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
};
static_assert(sizeof(SpacedustFragmentUniforms) == 32, "SpacedustFragmentUniforms packing");

// engine thruster fragment: base color + scroll time + effectiveness + opacity.
struct EngineThrusterFragmentUniforms
{
    glm::vec4 color{1.0f};
    float time = 0.0f;
    float power = 1.0f;
    float opacity = 1.0f;
    float _pad0 = 0.0f;
};
static_assert(sizeof(EngineThrusterFragmentUniforms) == 32, "EngineThrusterFragmentUniforms packing");

// decal fragment: world-space decal projection + lighting/fog.
struct DecalFragmentUniforms
{
    glm::mat4 decalTransform{1.0f};
    glm::vec4 ambientLightDirection{0.0f};
    glm::vec4 fogColor{0.0f};
    float fogDistance = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    float _pad2 = 0.0f;
};
static_assert(sizeof(DecalFragmentUniforms) == 112, "DecalFragmentUniforms packing");

struct WarpFragmentUniforms
{
    float amount = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
    float _pad2 = 0.0f;
};
static_assert(sizeof(WarpFragmentUniforms) == 16, "WarpFragmentUniforms packing");

struct GlitchFragmentUniforms
{
    float magtitude = 0.0f;
    float delta = 0.0f;
    float _pad0 = 0.0f;
    float _pad1 = 0.0f;
};
static_assert(sizeof(GlitchFragmentUniforms) == 16, "GlitchFragmentUniforms packing");

constexpr unsigned int max_singularities = 8;

// Singularity screen-space pass: camera basis, viewport/depth parameters and
// the visible black hole/wormhole list. Only vec4 members keep std140 packing
// identical on every SDL GPU backend.
struct SingularityFragmentUniforms
{
    glm::vec4 cameraPosition{0.0f}; // xyz camera world position, w time
    glm::vec4 cameraRight{1.0f, 0.0f, 0.0f, 1.0f}; // xyz right, w tan(half fov)
    glm::vec4 cameraUp{0.0f, 1.0f, 0.0f, 1.0f}; // xyz up, w aspect
    glm::vec4 cameraForward{0.0f, 0.0f, 1.0f, 1.0f}; // xyz forward, w near plane
    // x effective far plane, y reversed depth, z/w reserved (viewport pixels).
    glm::vec4 depthParams{0.0f};
    // x singularity count, y overlay present, z/w nested portal blur scale.
    glm::vec4 counts{0.0f};
    // x skybox blend, y has skybox, z oblique clip, w reserved.
    glm::vec4 backgroundParams{0.0f};
    glm::mat4 inverseClipProjection{1.0f};
    glm::vec4 positionRadius[max_singularities]{};
    glm::vec4 params[max_singularities]{}; // x type, y lensing strength, zw ring inner/outer
    glm::vec4 params2[max_singularities]{}; // x brightness, y glow, z spin speed, w portal slot
};
static_assert(sizeof(SingularityFragmentUniforms) == 560,
    "SingularityFragmentUniforms packing");

} // namespace gpu
} // namespace sp
