#include "graphics/gpuShader.h"
#include "logging.h"

#include <SDL3/SDL.h>

#ifdef SP_WITH_SDL_GPU
#include <SDL3/SDL_gpu.h>
#include <SDL3_shadercross/SDL_shadercross.h>
#endif

namespace sp {
namespace gpu {

bool initShaderCompiler()
{
#ifdef SP_WITH_SDL_GPU
    static bool initialized = false;
    if (initialized)
        return true;
    if (!SDL_ShaderCross_Init())
    {
        LOG(Error, "[sp-gpu] SDL_ShaderCross_Init failed: ", SDL_GetError());
        return false;
    }
    initialized = true;
    return true;
#else
    return false;
#endif
}

void quitShaderCompiler()
{
#ifdef SP_WITH_SDL_GPU
    SDL_ShaderCross_Quit();
#endif
}

#ifdef SP_WITH_SDL_GPU
namespace {
bool compileStage(SDL_GPUDevice* device, const char* name, bool is_vertex,
    const uint32_t* spirv, size_t word_count,
    SDL_GPUShader*& out_shader,
    unsigned int& out_samplers, unsigned int& out_uniform_buffers)
{
    SDL_ShaderCross_GraphicsShaderMetadata* meta = SDL_ShaderCross_ReflectGraphicsSPIRV(
        reinterpret_cast<const Uint8*>(spirv), word_count * sizeof(uint32_t), 0);
    if (!meta)
    {
        LOG(Error, "[sp-gpu] Reflect failed for ", name, is_vertex ? " (vertex): " : " (fragment): ", SDL_GetError());
        return false;
    }

    SDL_ShaderCross_SPIRV_Info info{};
    info.bytecode = reinterpret_cast<const Uint8*>(spirv);
    info.bytecode_size = word_count * sizeof(uint32_t);
    info.entrypoint = "main";
    info.shader_stage = is_vertex ? SDL_SHADERCROSS_SHADERSTAGE_VERTEX : SDL_SHADERCROSS_SHADERSTAGE_FRAGMENT;
    info.props = 0;

    SDL_GPUShader* shader = SDL_ShaderCross_CompileGraphicsShaderFromSPIRV(
        device, &info, &meta->resource_info, 0);
    if (!shader)
    {
        LOG(Error, "[sp-gpu] Compile failed for ", name, is_vertex ? " (vertex): " : " (fragment): ", SDL_GetError());
        SDL_free(meta);
        return false;
    }

    out_samplers = meta->resource_info.num_samplers;
    out_uniform_buffers = meta->resource_info.num_uniform_buffers;
    out_shader = shader;
    LOG(Debug, "[sp-gpu] Compiled ", name, is_vertex ? " vertex" : " fragment",
        " (samplers=", out_samplers, ", ubos=", out_uniform_buffers, ")");
    SDL_free(meta);
    return true;
}
} // namespace
#endif

bool compileShaderStages(SDL_GPUDevice* device, const char* name,
    const uint32_t* vert_spv, size_t vert_words,
    const uint32_t* frag_spv, size_t frag_words,
    ShaderStages& out)
{
#ifdef SP_WITH_SDL_GPU
    if (!device || !vert_spv || !frag_spv)
        return false;
    releaseShaderStages(device, out);
    if (!compileStage(device, name, true, vert_spv, vert_words,
            out.vertex, out.vertex_samplers, out.vertex_uniform_buffers))
        return false;
    if (!compileStage(device, name, false, frag_spv, frag_words,
            out.fragment, out.fragment_samplers, out.fragment_uniform_buffers))
    {
        releaseShaderStages(device, out);
        return false;
    }
    return true;
#else
    (void)device; (void)name;
    (void)vert_spv; (void)vert_words; (void)frag_spv; (void)frag_words;
    (void)out;
    return false;
#endif
}

void releaseShaderStages(SDL_GPUDevice* device, ShaderStages& stages)
{
#ifdef SP_WITH_SDL_GPU
    if (stages.vertex)
    {
        SDL_ReleaseGPUShader(device, stages.vertex);
        stages.vertex = nullptr;
    }
    if (stages.fragment)
    {
        SDL_ReleaseGPUShader(device, stages.fragment);
        stages.fragment = nullptr;
    }
#else
    (void)device;
    (void)stages;
#endif
    stages.vertex_samplers = 0;
    stages.vertex_uniform_buffers = 0;
    stages.fragment_samplers = 0;
    stages.fragment_uniform_buffers = 0;
}

} // namespace gpu
} // namespace sp
