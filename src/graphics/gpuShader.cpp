#include "graphics/gpuShader.h"
#include "logging.h"

#include <SDL3/SDL.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3_shadercross/SDL_shadercross.h>

namespace sp {
namespace gpu {

bool initShaderCompiler()
{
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
}

void quitShaderCompiler()
{
    SDL_ShaderCross_Quit();
}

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

bool compileShaderStages(SDL_GPUDevice* device, const char* name,
    const uint32_t* vert_spv, size_t vert_words,
    const uint32_t* frag_spv, size_t frag_words,
    ShaderStages& out)
{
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
}

#ifdef SDL_GPU_SHADERFORMAT_WGSL
namespace {
bool compileStageWGSL(SDL_GPUDevice* device, const char* name, bool is_vertex,
    const char* wgsl,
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

    SDL_GPUShaderCreateInfo info{};
    info.code = reinterpret_cast<const Uint8*>(wgsl);
    info.code_size = SDL_strlen(wgsl);
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_WGSL;
    info.stage = is_vertex ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
    info.num_samplers = meta->resource_info.num_samplers;
    info.num_uniform_buffers = meta->resource_info.num_uniform_buffers;

    out_shader = SDL_CreateGPUShader(device, &info);
    if (!out_shader)
    {
        LOG(Error, "[sp-gpu] WGSL compile failed for ", name, is_vertex ? " (vertex): " : " (fragment): ", SDL_GetError());
        SDL_free(meta);
        return false;
    }

    out_samplers = meta->resource_info.num_samplers;
    out_uniform_buffers = meta->resource_info.num_uniform_buffers;
    SDL_free(meta);
    LOG(Debug, "[sp-gpu] Compiled WGSL ", name, is_vertex ? " vertex" : " fragment",
        " (samplers=", out_samplers, ", ubos=", out_uniform_buffers, ")");
    return true;
}
} // namespace
#endif

bool compileShaderStagesWGSL(SDL_GPUDevice* device, const char* name,
    const char* vert_wgsl, const char* frag_wgsl,
    const uint32_t* vert_spv, size_t vert_words,
    const uint32_t* frag_spv, size_t frag_words,
    ShaderStages& out)
{
#ifdef SDL_GPU_SHADERFORMAT_WGSL
    if (!device || !vert_wgsl || !frag_wgsl || !vert_spv || !frag_spv)
        return false;
    releaseShaderStages(device, out);
    if (!compileStageWGSL(device, name, true, vert_wgsl, vert_spv, vert_words,
            out.vertex, out.vertex_samplers, out.vertex_uniform_buffers))
        return false;
    if (!compileStageWGSL(device, name, false, frag_wgsl, frag_spv, frag_words,
            out.fragment, out.fragment_samplers, out.fragment_uniform_buffers))
    {
        releaseShaderStages(device, out);
        return false;
    }
    return true;
#else
    (void)device; (void)name; (void)vert_wgsl; (void)frag_wgsl;
    (void)vert_spv; (void)vert_words; (void)frag_spv; (void)frag_words; (void)out;
    return false;
#endif
}

void releaseShaderStages(SDL_GPUDevice* device, ShaderStages& stages)
{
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
    stages.vertex_samplers = 0;
    stages.vertex_uniform_buffers = 0;
    stages.fragment_samplers = 0;
    stages.fragment_uniform_buffers = 0;
}

} // namespace gpu
} // namespace sp
