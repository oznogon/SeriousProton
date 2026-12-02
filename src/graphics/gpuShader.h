#pragma once

// Runtime SPIRV -> native shader compilation (Phase 2 of the OpenGL -> SDL3
// GPU migration). SPIRV blobs are embedded at build time from the .shader
// sources (see cmake/GpuShaders.cmake); this module reflects them with
// SDL_shadercross and compiles SDL_GPUShaders for the active backend.

#include <cstddef>
#include <cstdint>

typedef struct SDL_GPUDevice SDL_GPUDevice;
typedef struct SDL_GPUShader SDL_GPUShader;

namespace sp {
namespace gpu {

// Must be called once (after SDL init, before compiling). Idempotent.
bool initShaderCompiler();
// Paired de-init at shutdown. Safe to call without init.
void quitShaderCompiler();

// Compiled vertex+fragment pair plus the resource counts SDL needs to create
// pipelines (sampler/uniform-buffer counts per stage).
struct ShaderStages
{
    SDL_GPUShader* vertex = nullptr;
    SDL_GPUShader* fragment = nullptr;
    unsigned int vertex_samplers = 0;
    unsigned int vertex_uniform_buffers = 0;
    unsigned int fragment_samplers = 0;
    unsigned int fragment_uniform_buffers = 0;
};

// Reflect + compile one vertex and one fragment SPIRV blob.
// vert_w/fragment_w are 32-bit word counts (see *_word_count in generated headers).
bool compileShaderStages(SDL_GPUDevice* device, const char* name,
    const uint32_t* vert_spv, size_t vert_words,
    const uint32_t* frag_spv, size_t frag_words,
    ShaderStages& out);

// WebGPU variant: SPIR-V is used only for reflection/resource counts, while the
// actual SDL_GPUShaders are created from WGSL text. Available when the pinned
// SDL3 has the experimental WebGPU backend.
bool compileShaderStagesWGSL(SDL_GPUDevice* device, const char* name,
    const char* vert_wgsl, const char* frag_wgsl,
    const uint32_t* vert_spv, size_t vert_words,
    const uint32_t* frag_spv, size_t frag_words,
    ShaderStages& out);
void releaseShaderStages(SDL_GPUDevice* device, ShaderStages& stages);

} // namespace gpu
} // namespace sp
