#include "logging.h"
#include "postProcessManager.h"
#ifdef SP_WITH_WEBGPU
#include "gpu_wgsl_all.h"
#endif
#include "graphics/gpuContext.h"
#include "graphics/gpuShader.h"
#include "graphics/gpuTexture.h"
#include "graphics/renderTarget.h"
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_timer.h>
#include "gpu_spv_post_warp.h"
#include "gpu_spv_post_glitch.h"
#include <stddef.h>
#include <cstring>
#include <utility>

namespace
{
struct PostGpuState
{
    sp::gpu::ShaderStages warp_stages;
    sp::gpu::ShaderStages glitch_stages;
    SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    unsigned int sample_count = 1;
    SDL_GPUGraphicsPipeline* warp_pipeline = nullptr;
    SDL_GPUGraphicsPipeline* glitch_pipeline = nullptr;
    std::unordered_map<string, SDL_GPUGraphicsPipeline*> cosmetic_pipelines;
    SDL_GPUBuffer* vertex_buffer = nullptr;
    SDL_GPUBuffer* index_buffer = nullptr;
    bool vertex_uploaded = false;
};
PostGpuState post_gpu;

bool ensurePostGpu(SDL_GPUDevice* device, SDL_GPUTextureFormat format)
{
    unsigned int sample_count = sp::RenderTarget::getGpuSampleCount();
    SDL_GPUTextureFormat depth_format = static_cast<SDL_GPUTextureFormat>(
        sp::RenderTarget::getGpuDepthFormat());
    if (post_gpu.format != format || post_gpu.depth_format != depth_format
        || post_gpu.sample_count != sample_count)
    {
        if (post_gpu.warp_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, post_gpu.warp_pipeline);
        if (post_gpu.glitch_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, post_gpu.glitch_pipeline);
        for (auto& entry : post_gpu.cosmetic_pipelines)
            SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
        post_gpu.cosmetic_pipelines.clear();
        post_gpu.warp_pipeline = post_gpu.glitch_pipeline = nullptr;
        post_gpu.vertex_uploaded = false;
        post_gpu.format = format;
        post_gpu.depth_format = depth_format;
        post_gpu.sample_count = sample_count;
    }
#ifdef SP_WITH_WEBGPU
    const char* warp_wgsl_vert = ee_wgsl_lookup("post_warp", true);
    const char* warp_wgsl_frag = ee_wgsl_lookup("post_warp", false);
    const char* glitch_wgsl_vert = ee_wgsl_lookup("post_glitch", true);
    const char* glitch_wgsl_frag = ee_wgsl_lookup("post_glitch", false);
    if (!post_gpu.warp_stages.vertex && warp_wgsl_vert && warp_wgsl_frag
        && !sp::gpu::compileShaderStagesWGSL(device, "post_warp",
            warp_wgsl_vert, warp_wgsl_frag,
            kSpv_post_warp_vert, kSpv_post_warp_vert_word_count,
            kSpv_post_warp_frag, kSpv_post_warp_frag_word_count, post_gpu.warp_stages))
        return false;
    if (!post_gpu.glitch_stages.vertex && glitch_wgsl_vert && glitch_wgsl_frag
        && !sp::gpu::compileShaderStagesWGSL(device, "post_glitch",
            glitch_wgsl_vert, glitch_wgsl_frag,
            kSpv_post_glitch_vert, kSpv_post_glitch_vert_word_count,
            kSpv_post_glitch_frag, kSpv_post_glitch_frag_word_count, post_gpu.glitch_stages))
        return false;
#else
    if (!post_gpu.warp_stages.vertex
        && !sp::gpu::compileShaderStages(device, "post_warp",
            kSpv_post_warp_vert, kSpv_post_warp_vert_word_count,
            kSpv_post_warp_frag, kSpv_post_warp_frag_word_count, post_gpu.warp_stages))
        return false;
    if (!post_gpu.glitch_stages.vertex
        && !sp::gpu::compileShaderStages(device, "post_glitch",
            kSpv_post_glitch_vert, kSpv_post_glitch_vert_word_count,
            kSpv_post_glitch_frag, kSpv_post_glitch_frag_word_count, post_gpu.glitch_stages))
        return false;
#endif
    if (!post_gpu.vertex_buffer)
    {
        SDL_GPUBufferCreateInfo info{};
        info.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        info.size = 4 * sizeof(float) * 4;
        post_gpu.vertex_buffer = SDL_CreateGPUBuffer(device, &info);
    }
    if (!post_gpu.index_buffer)
    {
        SDL_GPUBufferCreateInfo info{};
        info.usage = SDL_GPU_BUFFERUSAGE_INDEX;
        info.size = 6 * sizeof(uint16_t);
        post_gpu.index_buffer = SDL_CreateGPUBuffer(device, &info);
        if (post_gpu.index_buffer)
        {
            const uint16_t indices[] = {0, 1, 2, 1, 3, 2};
            SDL_GPUTransferBufferCreateInfo ti{};
            ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            ti.size = sizeof(indices);
            SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device, &ti);
            if (!transfer) return false;
            auto* mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
            if (!mapped) { SDL_ReleaseGPUTransferBuffer(device, transfer); return false; }
            std::memcpy(mapped, indices, sizeof(indices));
            SDL_UnmapGPUTransferBuffer(device, transfer);
            SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
            if (!cmd) { SDL_ReleaseGPUTransferBuffer(device, transfer); return false; }
            SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTransferBufferLocation src{}; src.transfer_buffer = transfer;
            SDL_GPUBufferRegion dst{}; dst.buffer = post_gpu.index_buffer; dst.size = sizeof(indices);
            SDL_UploadToGPUBuffer(copy, &src, &dst, false);
            SDL_EndGPUCopyPass(copy);
            bool ok = sp::gpu::submitAndWait(device, cmd);
            SDL_ReleaseGPUTransferBuffer(device, transfer);
            if (!ok) return false;
        }
    }
    if (!post_gpu.vertex_buffer || !post_gpu.index_buffer)
        return false;
    if (!post_gpu.vertex_uploaded)
    {
        struct PostVertex { float x, y, u, v; };
#ifdef SP_WITH_WEBGPU
        // WebGPU's NDC Y is opposite to the native SDL backends; flip V so the
        // post-processed scene is not presented upside down.
        const PostVertex vertices[4] = {
            {-1, -1, 0, 0}, {-1, 1, 0, 1}, {1, -1, 1, 0}, {1, 1, 1, 1}};
#else
        const PostVertex vertices[4] = {
            {-1, -1, 0, 1}, {-1, 1, 0, 0}, {1, -1, 1, 1}, {1, 1, 1, 0}};
#endif
        if (!sp::gpu::uploadBufferDynamic(device, post_gpu.vertex_buffer, 0,
                vertices, sizeof(vertices)))
            return false;
        post_gpu.vertex_uploaded = true;
    }

    auto create_pipeline = [&](const sp::gpu::ShaderStages& stages) {
        SDL_GPUVertexBufferDescription vb{};
        vb.slot = 0; vb.pitch = sizeof(float) * 4; vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        SDL_GPUVertexAttribute attrs[2]{};
        attrs[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 0};
        attrs[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, sizeof(float) * 2};
        SDL_GPUColorTargetDescription color{}; color.format = format;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = stages.vertex; info.fragment_shader = stages.fragment;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_buffer_descriptions = &vb;
        info.vertex_input_state.num_vertex_attributes = 2;
        info.vertex_input_state.vertex_attributes = attrs;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.rasterizer_state.enable_depth_clip = sp::gpu::depthClampDisabled();
        info.multisample_state.sample_count = static_cast<SDL_GPUSampleCount>(
            sp::RenderTarget::getGpuSampleCount());
        info.depth_stencil_state.enable_depth_test = false;
        info.depth_stencil_state.enable_depth_write = false;
        info.target_info.num_color_targets = 1;
        info.target_info.color_target_descriptions = &color;
        if (depth_format != SDL_GPU_TEXTUREFORMAT_INVALID)
        {
            info.target_info.has_depth_stencil_target = true;
            info.target_info.depth_stencil_format = depth_format;
        }
        return SDL_CreateGPUGraphicsPipeline(device, &info);
    };
    if (!post_gpu.warp_pipeline) post_gpu.warp_pipeline = create_pipeline(post_gpu.warp_stages);
    if (!post_gpu.glitch_pipeline) post_gpu.glitch_pipeline = create_pipeline(post_gpu.glitch_stages);
    return post_gpu.warp_pipeline && post_gpu.glitch_pipeline;
}

SDL_GPUGraphicsPipeline* ensureCosmeticPipeline(SDL_GPUDevice* device, const string& name,
    const sp::gpu::ShaderStages* stages, SDL_GPUTextureFormat format)
{
    if (!device || !stages)
        return nullptr;
    auto found = post_gpu.cosmetic_pipelines.find(name);
    if (found != post_gpu.cosmetic_pipelines.end())
        return found->second;

    SDL_GPUVertexBufferDescription vb{};
    vb.slot = 0;
    vb.pitch = sizeof(float) * 4;
    vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    SDL_GPUVertexAttribute attrs[2]{};
    attrs[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 0};
    attrs[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, sizeof(float) * 2};
    SDL_GPUColorTargetDescription color{};
    color.format = format;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = stages->vertex;
    info.fragment_shader = stages->fragment;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_buffer_descriptions = &vb;
    info.vertex_input_state.num_vertex_attributes = 2;
    info.vertex_input_state.vertex_attributes = attrs;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.enable_depth_clip = sp::gpu::depthClampDisabled();
    info.multisample_state.sample_count = static_cast<SDL_GPUSampleCount>(
        sp::RenderTarget::getGpuSampleCount());
    info.depth_stencil_state.enable_depth_test = false;
    info.depth_stencil_state.enable_depth_write = false;
    info.target_info.num_color_targets = 1;
    info.target_info.color_target_descriptions = &color;
    SDL_GPUTextureFormat depth_format = static_cast<SDL_GPUTextureFormat>(
        sp::RenderTarget::getGpuDepthFormat());
    if (depth_format != SDL_GPU_TEXTUREFORMAT_INVALID)
    {
        info.target_info.has_depth_stencil_target = true;
        info.target_info.depth_stencil_format = depth_format;
    }
    SDL_GPUGraphicsPipeline* pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    if (!pipeline)
        LOG(Error, "[sp-post] Failed to create cosmetic pipeline: ", SDL_GetError());
    else
        post_gpu.cosmetic_pipelines[name] = pipeline;
    return pipeline;
}
}


PostProcessor::ShaderLookup PostProcessor::shader_lookup;

PostProcessor::PostProcessor(string shadername, RenderChain* chain)
: chain(chain), gpu_shadername(shadername)
, enabled{false}
{
}

void PostProcessor::setShaderLookup(ShaderLookup lookup)
{
    shader_lookup = std::move(lookup);
}

PostProcessor::~PostProcessor()
{
    if (sp::gpu::isAvailable())
    {
        auto* device = sp::gpu::getDevice();
        if (gpu_scene_texture) SDL_ReleaseGPUTexture(device, gpu_scene_texture);
        if (gpu_depth_texture) SDL_ReleaseGPUTexture(device, gpu_depth_texture);
    }
}

void PostProcessor::render(sp::RenderTarget& target)
{
    if (!enabled)
    {
        chain->render(target);
        return;
    }

    SDL_GPUDevice* device = sp::gpu::getDevice();
    SDL_GPUCommandBuffer* commands = sp::RenderTarget::getGpuCommands();
    if (!device || !commands)
    {
        chain->render(target);
        return;
    }
    target.finish();
    glm::ivec2 size = target.getPhysicalSize();
    unsigned int format = sp::RenderTarget::getGpuTargetFormat();
    unsigned int depth_format = sp::RenderTarget::getGpuDepthFormat();
    if (!gpu_scene_texture || gpu_scene_size != size || gpu_scene_format != format)
    {
        if (gpu_scene_texture) SDL_ReleaseGPUTexture(device, gpu_scene_texture);
        if (gpu_depth_texture) SDL_ReleaseGPUTexture(device, gpu_depth_texture);
        SDL_GPUTextureCreateInfo color_info{};
        color_info.type = SDL_GPU_TEXTURETYPE_2D;
        color_info.format = static_cast<SDL_GPUTextureFormat>(format);
        color_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        color_info.width = static_cast<Uint32>(size.x);
        color_info.height = static_cast<Uint32>(size.y);
        color_info.layer_count_or_depth = 1;
        color_info.num_levels = 1;
        color_info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        gpu_scene_texture = SDL_CreateGPUTexture(device, &color_info);
        gpu_scene_format = format;
        gpu_depth_format = depth_format;
        if (depth_format)
        {
            SDL_GPUTextureCreateInfo depth_info{};
            depth_info.type = SDL_GPU_TEXTURETYPE_2D;
            depth_info.format = static_cast<SDL_GPUTextureFormat>(depth_format);
            depth_info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
            depth_info.width = static_cast<Uint32>(size.x);
            depth_info.height = static_cast<Uint32>(size.y);
            depth_info.layer_count_or_depth = 1;
            depth_info.num_levels = 1;
            depth_info.sample_count = SDL_GPU_SAMPLECOUNT_1;
            gpu_depth_texture = SDL_CreateGPUTexture(device, &depth_info);
        }
        gpu_scene_size = size;
    }
    if (!gpu_scene_texture || (depth_format && !gpu_depth_texture))
    {
        chain->render(target);
        return;
    }

    sp::RenderTarget::endGpuPass();
    SDL_GPUColorTargetInfo color{};
    color.texture = gpu_scene_texture;
    color.clear_color = {0, 0, 0, 0};
    color.load_op = SDL_GPU_LOADOP_CLEAR;
    color.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPUDepthStencilTargetInfo depth{};
    SDL_GPUDepthStencilTargetInfo* depth_ptr = nullptr;
    if (gpu_depth_texture)
    {
        depth.texture = gpu_depth_texture;
        depth.clear_depth = sp::gpu::depthClearValue(gpu_depth_format);
        depth.load_op = SDL_GPU_LOADOP_CLEAR;
        depth.store_op = SDL_GPU_STOREOP_STORE;
        depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        depth_ptr = &depth;
    }
    sp::RenderTarget::pushGpuTarget(gpu_scene_texture, gpu_depth_texture, size,
        gpu_scene_format, gpu_depth_format);
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, &color, 1, depth_ptr);
    if (pass && target.beginGpuFrame(commands, pass))
    {
        chain->render(target);
        target.endGpuFrame();
    }
    else if (pass)
    {
        SDL_EndGPURenderPass(pass);
    }
    sp::RenderTarget::popGpuTarget();

    pass = sp::RenderTarget::resumeGpuPass();
    SDL_GPUSampler* sampler = sp::gpu::linearClampSampler(device);
    bool is_warp = gpu_shadername.find("warp") != -1;
    bool is_glitch = gpu_shadername.find("glitch") != -1;
    auto pipeline_format = static_cast<SDL_GPUTextureFormat>(sp::RenderTarget::getGpuTargetFormat());
    // ensurePostGpu also initializes the shared full-screen vertex/index buffers.
    if (!pass || !sampler || !ensurePostGpu(device, pipeline_format))
        return;
    float amount = 0.0f, delta = 0.0f;
    auto amount_it = uniforms.find("u_amount");
    if (amount_it != uniforms.end()) amount = amount_it->second;
    auto magnitude_it = uniforms.find("u_magtitude");
    if (magnitude_it != uniforms.end()) amount = magnitude_it->second;
    auto delta_it = uniforms.find("u_delta");
    if (delta_it != uniforms.end()) delta = delta_it->second;
    struct PostUniforms { float a, b, c, d; } post_uniforms{amount, delta, 0.0f, 0.0f};
    SDL_GPUGraphicsPipeline* pipeline = is_glitch ? post_gpu.glitch_pipeline : post_gpu.warp_pipeline;
    if (!is_warp && !is_glitch)
    {
        const sp::gpu::ShaderStages* stages = shader_lookup ? shader_lookup(gpu_shadername) : nullptr;
        pipeline = ensureCosmeticPipeline(device, gpu_shadername, stages, pipeline_format);
        static const Uint64 cosmetic_time_start = SDL_GetTicks();
        const float cosmetic_time =
            static_cast<float>(SDL_GetTicks() - cosmetic_time_start) / 1000.0f;
        post_uniforms = {static_cast<float>(size.x), static_cast<float>(size.y),
            cosmetic_time, 0.0f};
    }
    pass = sp::RenderTarget::getGpuPass();
    if (!pass || !pipeline) return;
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_GPUTextureSamplerBinding binding{gpu_scene_texture, sampler};
    SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
    SDL_PushGPUFragmentUniformData(commands, 0, &post_uniforms, sizeof(post_uniforms));
    SDL_GPUBufferBinding vb{post_gpu.vertex_buffer, 0};
    SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
    SDL_GPUBufferBinding ib{post_gpu.index_buffer, 0};
    SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_16BIT);
    SDL_DrawGPUIndexedPrimitives(pass, 6, 1, 0, 0, 0);
}

void PostProcessor::setUniform(string name, float value)
{
    uniforms[name] = value;
}

void PostProcessor::setUniform(string name, glm::vec2 value)
{
    vec2_uniforms[name] = value;
}

bool PostProcessor::onPointerMove(glm::vec2 position, sp::io::Pointer::ID id)
{
    return chain->onPointerMove(position, id);
}

void PostProcessor::onPointerLeave(sp::io::Pointer::ID id)
{
    chain->onPointerLeave(id);
}

bool PostProcessor::onPointerDown(sp::io::Pointer::Button button, glm::vec2 position, sp::io::Pointer::ID id)
{
    return chain->onPointerDown(button, position, id);
}

void PostProcessor::onPointerDrag(glm::vec2 position, sp::io::Pointer::ID id)
{
    chain->onPointerDrag(position, id);
}

void PostProcessor::onPointerUp(glm::vec2 position, sp::io::Pointer::ID id)
{
    chain->onPointerUp(position, id);
}

void PostProcessor::onMouseWheelScroll(glm::vec2 position, float value)
{
    chain->onMouseWheelScroll(position, value);
}

void PostProcessor::onTextInput(const string& text)
{
    chain->onTextInput(text);
}

void PostProcessor::onTextInput(sp::TextInputEvent e)
{
    chain->onTextInput(e);
}
