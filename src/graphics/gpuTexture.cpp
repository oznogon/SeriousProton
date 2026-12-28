#include "graphics/gpuTexture.h"
#include "graphics/gpuContext.h"
#include "graphics/renderTarget.h"
#include "logging.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <tuple>
#include <vector>

#include <SDL3/SDL_gpu.h>

#ifndef SP_WITH_ANISOTROPY
#define SP_WITH_ANISOTROPY 1
#endif

namespace sp {
namespace gpu {

SDL_GPUTexture* createTexture2D(SDL_GPUDevice* device, int width, int height,
    int num_levels, bool color_target)
{
    if (!device || width <= 0 || height <= 0)
        return nullptr;
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    // SDL_GenerateMipmapsForGPUTexture renders into the texture, so generated
    // chains need COLOR_TARGET as well as SAMPLER (SDL's debug layer asserts it).
    if (color_target)
        info.usage |= SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    info.width = static_cast<Uint32>(width);
    info.height = static_cast<Uint32>(height);
    info.layer_count_or_depth = 1;
    info.num_levels = static_cast<Uint32>(std::max(1, num_levels));
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(device, &info);
    if (!texture)
        LOG(Error, "[sp-gpu] SDL_CreateGPUTexture failed: ", SDL_GetError());
    return texture;
}

void releaseTexture(SDL_GPUDevice* device, SDL_GPUTexture* texture)
{
    if (device && texture)
        SDL_ReleaseGPUTexture(device, texture);
}

bool generateTextureMipmaps(SDL_GPUDevice* device, SDL_GPUTexture* texture)
{
    // WebGPU builds require the SDL3 patch that defers the temporary render
    // texture's release until its submission completes; otherwise the
    // backend's own deferred-release pass frees a tracked texture. See
    // docs/SDL-WEBGPU-MIPMAP-UAF.md.
    if (!device || !texture)
        return false;
    SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands)
    {
        LOG(Error, "[sp-gpu] SDL_AcquireGPUCommandBuffer failed: ", SDL_GetError());
        return false;
    }
    SDL_GenerateMipmapsForGPUTexture(commands, texture);
    return SDL_SubmitGPUCommandBuffer(commands);
}

bool uploadTextureRegions(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    const TextureUploadRegion* regions, size_t region_count)
{
    if (!device || !texture || !regions || region_count == 0)
        return false;

    size_t total_bytes = 0;
    for (size_t n = 0; n < region_count; n++)
        total_bytes += static_cast<size_t>(regions[n].size.x) * static_cast<size_t>(regions[n].size.y) * 4;

    SDL_GPUTransferBufferCreateInfo transfer_info{};
    transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    transfer_info.size = static_cast<Uint32>(total_bytes);
    SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
    if (!transfer)
    {
        LOG(Error, "[sp-gpu] SDL_CreateGPUTransferBuffer failed: ", SDL_GetError());
        return false;
    }

    auto* mapped = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, transfer, false));
    if (!mapped)
    {
        LOG(Error, "[sp-gpu] SDL_MapGPUTransferBuffer failed: ", SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        return false;
    }
    size_t offset = 0;
    for (size_t n = 0; n < region_count; n++)
    {
        size_t bytes = static_cast<size_t>(regions[n].size.x) * static_cast<size_t>(regions[n].size.y) * 4;
        if (regions[n].pixels)
            std::memcpy(mapped + offset, regions[n].pixels, bytes);
        else
            std::memset(mapped + offset, 0, bytes);
        offset += bytes;
    }
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands)
    {
        LOG(Error, "[sp-gpu] SDL_AcquireGPUCommandBuffer failed: ", SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        return false;
    }
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(commands);
    offset = 0;
    for (size_t n = 0; n < region_count; n++)
    {
        SDL_GPUTextureTransferInfo source{};
        source.transfer_buffer = transfer;
        source.offset = static_cast<Uint32>(offset);
        source.pixels_per_row = static_cast<Uint32>(regions[n].size.x);
        source.rows_per_layer = static_cast<Uint32>(regions[n].size.y);
        SDL_GPUTextureRegion dest{};
        dest.texture = texture;
        dest.mip_level = regions[n].mip_level;
        dest.x = static_cast<Uint32>(regions[n].position.x);
        dest.y = static_cast<Uint32>(regions[n].position.y);
        dest.w = static_cast<Uint32>(regions[n].size.x);
        dest.h = static_cast<Uint32>(regions[n].size.y);
        dest.d = 1;
        SDL_UploadToGPUTexture(pass, &source, &dest, false);
        offset += static_cast<size_t>(regions[n].size.x) * static_cast<size_t>(regions[n].size.y) * 4;
    }
    SDL_EndGPUCopyPass(pass);
    // Texture uploads are queued before their first draw; a later command
    // buffer on the same device observes the copy without stalling the CPU.
    bool ok = SDL_SubmitGPUCommandBuffer(commands);
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    return ok;
}

bool downloadTextureRGBA(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    int width, int height, glm::u8vec4* out_pixels, int mip_level)
{
    if (!device || !texture || !out_pixels || width <= 0 || height <= 0 || mip_level < 0)
        return false;

    size_t total_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    SDL_GPUTransferBufferCreateInfo transfer_info{};
    transfer_info.size = static_cast<Uint32>(total_bytes);
    SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
    if (!transfer)
    {
        LOG(Error, "[sp-gpu] SDL_CreateGPUTransferBuffer failed: ", SDL_GetError());
        return false;
    }

    SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands)
    {
        LOG(Error, "[sp-gpu] SDL_AcquireGPUCommandBuffer failed: ", SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        return false;
    }
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(commands);
    SDL_GPUTextureRegion source{};
    source.texture = texture;
    source.mip_level = static_cast<Uint32>(mip_level);
    source.w = static_cast<Uint32>(width);
    source.h = static_cast<Uint32>(height);
    source.d = 1;
    SDL_GPUTextureTransferInfo dest{};
    dest.transfer_buffer = transfer;
    dest.pixels_per_row = static_cast<Uint32>(width);
    dest.rows_per_layer = static_cast<Uint32>(height);
    SDL_DownloadFromGPUTexture(pass, &source, &dest);
    SDL_EndGPUCopyPass(pass);
    if (!submitAndWait(device, commands))
    {
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        return false;
    }

    auto* mapped = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(device, transfer, false));
    if (!mapped)
    {
        LOG(Error, "[sp-gpu] SDL_MapGPUTransferBuffer failed: ", SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        return false;
    }
    std::memcpy(out_pixels, mapped, total_bytes);
    SDL_UnmapGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    return true;
}

namespace {
SDL_GPUSampler* linear_clamp = nullptr;
SDL_GPUSampler* linear_repeat = nullptr;
SDL_GPUSampler* nearest_clamp = nullptr;
SDL_GPUSampler* nearest_repeat = nullptr;
SDL_GPUTransferBuffer* dynamic_upload = nullptr;
Uint32 dynamic_upload_capacity = 0;
bool dynamic_upload_frame_started = false;
Uint32 dynamic_upload_offset = 0;

struct SamplerKey
{
    bool repeated;
    bool smooth;
    MipmapFilter filter;
    int anisotropy;

    bool operator<(const SamplerKey& other) const
    {
        return std::tie(repeated, smooth, filter, anisotropy)
            < std::tie(other.repeated, other.smooth, other.filter, other.anisotropy);
    }
};

std::map<SamplerKey, SDL_GPUSampler*> sampler_cache;

SDL_GPUSampler* getCachedSampler(SDL_GPUDevice* device, SDL_GPUSampler*& slot,
    SDL_GPUSamplerAddressMode address, SDL_GPUFilter filter)
{
    if (slot)
        return slot;
    SDL_GPUSamplerCreateInfo info{};
    info.min_filter = filter;
    info.mag_filter = filter;
    info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    info.address_mode_u = address;
    info.address_mode_v = address;
    info.address_mode_w = address;
    slot = SDL_CreateGPUSampler(device, &info);
    if (!slot)
        LOG(Error, "[sp-gpu] SDL_CreateGPUSampler failed: ", SDL_GetError());
    return slot;
}
} // namespace

SDL_GPUSampler* linearClampSampler(SDL_GPUDevice* device)
{
    if (!device)
        return nullptr;
    return getCachedSampler(device, linear_clamp, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, SDL_GPU_FILTER_LINEAR);
}

SDL_GPUSampler* linearRepeatSampler(SDL_GPUDevice* device)
{
    if (!device)
        return nullptr;
    return getCachedSampler(device, linear_repeat, SDL_GPU_SAMPLERADDRESSMODE_REPEAT, SDL_GPU_FILTER_LINEAR);
}

SDL_GPUSampler* nearestClampSampler(SDL_GPUDevice* device)
{
    if (!device)
        return nullptr;
    return getCachedSampler(device, nearest_clamp, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, SDL_GPU_FILTER_NEAREST);
}

SDL_GPUSampler* nearestRepeatSampler(SDL_GPUDevice* device)
{
    if (!device)
        return nullptr;
    return getCachedSampler(device, nearest_repeat, SDL_GPU_SAMPLERADDRESSMODE_REPEAT, SDL_GPU_FILTER_NEAREST);
}

SDL_GPUSampler* textureSampler(SDL_GPUDevice* device, bool repeated, bool smooth,
    MipmapFilter filter, float anisotropy)
{
    if (!device)
        return nullptr;

    const float max_anisotropy = maxTextureAnisotropy();
    if (anisotropy < 1.0f)
        anisotropy = 1.0f;
    if (anisotropy > max_anisotropy)
        anisotropy = max_anisotropy;
    const int aniso = anisotropy > 1.0f
        ? std::clamp(static_cast<int>(std::lround(anisotropy)), 2, 16)
        : 1;

    const SamplerKey key{repeated, smooth, filter, aniso};
    auto cached = sampler_cache.find(key);
    if (cached != sampler_cache.end())
        return cached->second;

    SDL_GPUSamplerCreateInfo info{};
    info.min_filter = smooth ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    info.mag_filter = smooth ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    info.mipmap_mode = (filter == MipmapFilter::Linear)
        ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    const SDL_GPUSamplerAddressMode address = repeated
        ? SDL_GPU_SAMPLERADDRESSMODE_REPEAT : SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    info.address_mode_u = address;
    info.address_mode_v = address;
    info.address_mode_w = address;
    // max_lod 0 pins sampling to level 0 when mipmaps are off; generated chains
    // are allowed to reach their last level.
    info.max_lod = (filter == MipmapFilter::None) ? 0.0f : 1000.0f;
#if SP_WITH_ANISOTROPY
    if (aniso > 1)
    {
        info.enable_anisotropy = true;
        info.max_anisotropy = static_cast<float>(aniso);
    }
#endif

    SDL_GPUSampler* sampler = SDL_CreateGPUSampler(device, &info);
    if (!sampler)
    {
        LOG(Error, "[sp-gpu] SDL_CreateGPUSampler failed: ", SDL_GetError());
        return nullptr;
    }
    sampler_cache[key] = sampler;
    return sampler;
}

float maxTextureAnisotropy()
{
#if !SP_WITH_ANISOTROPY
    return 1.0f;
#else
    static float cached = -1.0f;
    if (cached >= 0.0f)
        return cached;

    SDL_GPUDevice* device = getDevice();
    if (!device)
        return 16.0f; // Applied before device init; samplers clamp later.

    // SDL has no anisotropy query. All current GPU backends support 16x, so
    // probe once by creating and releasing a 16x sampler.
    SDL_GPUSamplerCreateInfo info{};
    info.min_filter = SDL_GPU_FILTER_LINEAR;
    info.mag_filter = SDL_GPU_FILTER_LINEAR;
    info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    info.max_lod = 1000.0f;
    info.max_anisotropy = 16.0f;
    info.enable_anisotropy = true;
    SDL_GPUSampler* probe = SDL_CreateGPUSampler(device, &info);
    cached = probe ? 16.0f : 1.0f;
    if (probe)
        SDL_ReleaseGPUSampler(device, probe);
    return cached;
#endif
}

void releaseSamplers(SDL_GPUDevice* device)
{
    if (!device)
        return;
    if (linear_clamp)
    {
        SDL_ReleaseGPUSampler(device, linear_clamp);
        linear_clamp = nullptr;
    }
    if (linear_repeat)
    {
        SDL_ReleaseGPUSampler(device, linear_repeat);
        linear_repeat = nullptr;
    }
    if (nearest_clamp)
    {
        SDL_ReleaseGPUSampler(device, nearest_clamp);
        nearest_clamp = nullptr;
    }
    if (nearest_repeat)
    {
        SDL_ReleaseGPUSampler(device, nearest_repeat);
        nearest_repeat = nullptr;
    }
    for (auto& entry : sampler_cache)
        SDL_ReleaseGPUSampler(device, entry.second);
    sampler_cache.clear();
}

void beginDynamicUploadFrame()
{
    dynamic_upload_frame_started = false;
    dynamic_upload_offset = 0;
}

bool uploadBufferDynamic(SDL_GPUDevice* device, SDL_GPUBuffer* dst,
    unsigned int dst_offset, const void* data, unsigned int bytes)
{
    if (!device || !dst || !data || bytes == 0)
        return false;
    SDL_GPUCommandBuffer* commands = sp::RenderTarget::getGpuCommands();
    if (!commands)
        return false;
    // A copy pass cannot nest inside the render pass: suspend, copy, resume.
    sp::RenderTarget::endGpuPass();
    // WebGPU copies and pseudo-mapped uploads require 4-byte alignment.
    const Uint32 aligned_bytes = (bytes + 3u) & ~3u;
    Uint32 upload_offset = dynamic_upload_frame_started
        ? dynamic_upload_offset
        : 0u;
    if (!dynamic_upload
        || dynamic_upload_capacity < aligned_bytes
        || (dynamic_upload_frame_started
            && dynamic_upload_capacity - dynamic_upload_offset < aligned_bytes)
    )
    {
        if (dynamic_upload)
            SDL_ReleaseGPUTransferBuffer(device, dynamic_upload);

        dynamic_upload = nullptr;
        dynamic_upload_capacity = std::max<Uint32>(4 * 1024 * 1024, aligned_bytes);
        while (dynamic_upload_frame_started
            && dynamic_upload_capacity - dynamic_upload_offset < aligned_bytes
        ) dynamic_upload_capacity *= 2;

        SDL_GPUTransferBufferCreateInfo transfer_info{};
        transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        transfer_info.size = dynamic_upload_capacity;
        dynamic_upload = SDL_CreateGPUTransferBuffer(device, &transfer_info);

        if (!dynamic_upload)
        {
            dynamic_upload_capacity = 0;
            LOG(Error, "[sp-gpu] Dynamic transfer creation failed: ", SDL_GetError());
            return false;
        }

        dynamic_upload_frame_started = false;
        dynamic_upload_offset = 0;
        upload_offset = 0;
    }

    // Be careful with transfer buffer mapping/cycling. For example, Vulkan can
    // allocate 4MB GPU RAM for every upload after the buffer fills up,
    // regardless of the size being uploaded. Work around this by cycling within
    // one dynamic buffer packed by offset.
    // Also don't use download buffers. Thanks a lot WebGPU!!!!!!!
    void* mapped = SDL_MapGPUTransferBuffer(device, dynamic_upload,
        !dynamic_upload_frame_started);

    if (!mapped)
    {
        LOG(Error, "[sp-gpu] Dynamic transfer map failed: ", SDL_GetError());
        return false;
    }

    dynamic_upload_frame_started = true;
    std::memcpy(static_cast<Uint8*>(mapped) + upload_offset, data, bytes);
    dynamic_upload_offset = upload_offset + aligned_bytes;
    SDL_UnmapGPUTransferBuffer(device, dynamic_upload);

    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(commands);
    SDL_GPUTransferBufferLocation source{};
    source.transfer_buffer = dynamic_upload;
    source.offset = upload_offset;
    SDL_GPUBufferRegion dest{};
    dest.buffer = dst;
    dest.offset = dst_offset;
    dest.size = bytes;
    SDL_UploadToGPUBuffer(copy_pass, &source, &dest, true);
    SDL_EndGPUCopyPass(copy_pass);
    return sp::RenderTarget::resumeGpuPass() != nullptr;
}

void shutdownDynamicTransfers(SDL_GPUDevice* device)
{
    if (device && dynamic_upload)
        SDL_ReleaseGPUTransferBuffer(device, dynamic_upload);
    dynamic_upload = nullptr;
    dynamic_upload_capacity = 0;
    dynamic_upload_frame_started = false;
    dynamic_upload_offset = 0;
}

GpuTexture::GpuTexture(SDL_GPUDevice* device, glm::ivec2 size, const glm::u8vec4* pixels)
: device(device), size(size)
{
    texture = createTexture2D(device, size.x, size.y);
    if (texture && pixels)
    {
        if (!uploadTextureRGBA(device, texture, size.x, size.y, pixels))
            release();
    }
}

GpuTexture::~GpuTexture()
{
    release();
}

GpuTexture::GpuTexture(GpuTexture&& other) noexcept
: device(other.device), texture(other.texture), size(other.size)
{
    other.device = nullptr;
    other.texture = nullptr;
}

GpuTexture& GpuTexture::operator=(GpuTexture&& other) noexcept
{
    if (this != &other)
    {
        release();
        device = other.device;
        texture = other.texture;
        size = other.size;
        other.device = nullptr;
        other.texture = nullptr;
    }
    return *this;
}

void GpuTexture::release()
{
    // Only release while the device is still alive (exit-time statics may
    // outlive it; SDL would flag releases against a dead device).
    if (texture && device && isAvailable())
        releaseTexture(device, texture);
    texture = nullptr;
    device = nullptr;
}

} // namespace gpu
} // namespace sp
