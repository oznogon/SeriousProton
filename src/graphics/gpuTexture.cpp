#include "graphics/gpuTexture.h"
#include "graphics/gpuContext.h"
#include "graphics/renderTarget.h"
#include "logging.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cstring>
#include <vector>

#ifdef SP_WITH_SDL_GPU
#include <SDL3/SDL_gpu.h>
#endif

namespace sp {
namespace gpu {

SDL_GPUTexture* createTexture2D(SDL_GPUDevice* device, int width, int height)
{
#ifdef SP_WITH_SDL_GPU
    if (!device || width <= 0 || height <= 0)
        return nullptr;
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = static_cast<Uint32>(width);
    info.height = static_cast<Uint32>(height);
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(device, &info);
    if (!texture)
        LOG(Error, "[sp-gpu] SDL_CreateGPUTexture failed: ", SDL_GetError());
    return texture;
#else
    (void)device; (void)width; (void)height;
    return nullptr;
#endif
}

void releaseTexture(SDL_GPUDevice* device, SDL_GPUTexture* texture)
{
#ifdef SP_WITH_SDL_GPU
    if (device && texture)
        SDL_ReleaseGPUTexture(device, texture);
#else
    (void)device; (void)texture;
#endif
}

bool uploadTextureRegions(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    const TextureUploadRegion* regions, size_t region_count)
{
#ifdef SP_WITH_SDL_GPU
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
#else
    (void)device; (void)texture; (void)regions; (void)region_count;
    return false;
#endif
}

bool downloadTextureRGBA(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    int width, int height, glm::u8vec4* out_pixels)
{
#ifdef SP_WITH_SDL_GPU
    if (!device || !texture || !out_pixels || width <= 0 || height <= 0)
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
#else
    (void)device; (void)texture; (void)width; (void)height; (void)out_pixels;
    return false;
#endif
}

namespace {
#ifdef SP_WITH_SDL_GPU
SDL_GPUSampler* linear_clamp = nullptr;
SDL_GPUSampler* linear_repeat = nullptr;
SDL_GPUSampler* nearest_clamp = nullptr;
SDL_GPUSampler* nearest_repeat = nullptr;
SDL_GPUTransferBuffer* dynamic_upload = nullptr;
Uint32 dynamic_upload_capacity = 0;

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
#endif
} // namespace

SDL_GPUSampler* linearClampSampler(SDL_GPUDevice* device)
{
#ifdef SP_WITH_SDL_GPU
    if (!device)
        return nullptr;
    return getCachedSampler(device, linear_clamp, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, SDL_GPU_FILTER_LINEAR);
#else
    (void)device;
    return nullptr;
#endif
}

SDL_GPUSampler* linearRepeatSampler(SDL_GPUDevice* device)
{
#ifdef SP_WITH_SDL_GPU
    if (!device)
        return nullptr;
    return getCachedSampler(device, linear_repeat, SDL_GPU_SAMPLERADDRESSMODE_REPEAT, SDL_GPU_FILTER_LINEAR);
#else
    (void)device;
    return nullptr;
#endif
}

SDL_GPUSampler* nearestClampSampler(SDL_GPUDevice* device)
{
#ifdef SP_WITH_SDL_GPU
    if (!device)
        return nullptr;
    return getCachedSampler(device, nearest_clamp, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, SDL_GPU_FILTER_NEAREST);
#else
    (void)device;
    return nullptr;
#endif
}

SDL_GPUSampler* nearestRepeatSampler(SDL_GPUDevice* device)
{
#ifdef SP_WITH_SDL_GPU
    if (!device)
        return nullptr;
    return getCachedSampler(device, nearest_repeat, SDL_GPU_SAMPLERADDRESSMODE_REPEAT, SDL_GPU_FILTER_NEAREST);
#else
    (void)device;
    return nullptr;
#endif
}

void releaseSamplers(SDL_GPUDevice* device)
{
#ifdef SP_WITH_SDL_GPU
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
#else
    (void)device;
#endif
}

bool uploadBufferDynamic(SDL_GPUDevice* device, SDL_GPUBuffer* dst,
    unsigned int dst_offset, const void* data, unsigned int bytes)
{
#ifdef SP_WITH_SDL_GPU
    if (!device || !dst || !data || bytes == 0)
        return false;
    SDL_GPUCommandBuffer* commands = sp::RenderTarget::getGpuCommands();
    if (!commands)
        return false;
    // A copy pass cannot nest inside the render pass: suspend, copy, resume.
    sp::RenderTarget::endGpuPass();
    if (!dynamic_upload || dynamic_upload_capacity < bytes)
    {
        if (dynamic_upload)
            SDL_ReleaseGPUTransferBuffer(device, dynamic_upload);
        dynamic_upload = nullptr;
        dynamic_upload_capacity = std::max<Uint32>(4 * 1024 * 1024, bytes);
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
    }
    // cycle=true gives this CPU mapping a fresh backing region while earlier
    // copies are in flight; a single persistent transfer object avoids an
    // allocation and release for every billboard/particle batch.
    void* mapped = SDL_MapGPUTransferBuffer(device, dynamic_upload, true);
    if (!mapped)
    {
        LOG(Error, "[sp-gpu] Dynamic transfer map failed: ", SDL_GetError());
        return false;
    }
    std::memcpy(mapped, data, bytes);
    SDL_UnmapGPUTransferBuffer(device, dynamic_upload);

    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(commands);
    SDL_GPUTransferBufferLocation source{};
    source.transfer_buffer = dynamic_upload;
    SDL_GPUBufferRegion dest{};
    dest.buffer = dst;
    dest.offset = dst_offset;
    dest.size = bytes;
    SDL_UploadToGPUBuffer(copy_pass, &source, &dest, true);
    SDL_EndGPUCopyPass(copy_pass);
    return sp::RenderTarget::resumeGpuPass() != nullptr;
#else
    (void)device; (void)dst; (void)dst_offset; (void)data; (void)bytes;
    return false;
#endif
}

void shutdownDynamicTransfers(SDL_GPUDevice* device)
{
#ifdef SP_WITH_SDL_GPU
    if (device && dynamic_upload)
        SDL_ReleaseGPUTransferBuffer(device, dynamic_upload);
    dynamic_upload = nullptr;
    dynamic_upload_capacity = 0;
#else
    (void)device;
#endif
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
