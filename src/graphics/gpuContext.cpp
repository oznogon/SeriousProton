#include "graphics/gpuContext.h"
#include "logging.h"
#include "graphics/gpuTexture.h"

#include <SDL3/SDL.h>

#include <SDL3/SDL_gpu.h>

namespace sp {
namespace gpu {

namespace {
SDL_GPUDevice* shared_device = nullptr;
} // namespace

bool isEnabled()
{
    return true;
}

bool isAvailable()
{
    return shared_device != nullptr;
}

SDL_GPUDevice* getDevice()
{
    return shared_device;
}

const char* backendName()
{
    if (!shared_device)
        return "none";
    const char* driver = SDL_GetGPUDeviceDriver(shared_device);
    return driver ? driver : "unknown";
}

SDL_GPUDevice* init(bool debug_mode)
{
    if (shared_device)
        return shared_device;

    // Request all portable shader formats so SDL picks the best backend
    // (Metal/MSL, D3D DXIL, Vulkan SPIRV) for the current platform.
    SDL_GPUShaderFormat formats =
        SDL_GPU_SHADERFORMAT_SPIRV |
        SDL_GPU_SHADERFORMAT_DXBC |
        SDL_GPU_SHADERFORMAT_DXIL |
        SDL_GPU_SHADERFORMAT_MSL;
    shared_device = SDL_CreateGPUDevice(formats, debug_mode, nullptr);
    if (!shared_device)
    {
        LOG(Error, "[sp-gpu] SDL_CreateGPUDevice failed: ", SDL_GetError());
        return nullptr;
    }
    LOG(Info, "[sp-gpu] GPU device created, driver: ", backendName());
    return shared_device;
}

void shutdown()
{
    if (shared_device)
    {
        shutdownDynamicTransfers(shared_device);
        SDL_DestroyGPUDevice(shared_device);
        shared_device = nullptr;
    }
}

bool submitAndWait(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands)
{
    if (!device || !commands)
        return false;
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence)
    {
        LOG(Error, "[sp-gpu] SDL_SubmitGPUCommandBufferAndAcquireFence failed: ", SDL_GetError());
        return false;
    }
    bool ok = SDL_WaitForGPUFences(device, true, &fence, 1);
    SDL_ReleaseGPUFence(device, fence);
    return ok;
}

unsigned int pickDepthFormat(SDL_GPUDevice* device)
{
    if (SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_D24_UNORM,
            SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        return static_cast<unsigned int>(SDL_GPU_TEXTUREFORMAT_D24_UNORM);
    if (SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        return static_cast<unsigned int>(SDL_GPU_TEXTUREFORMAT_D32_FLOAT);
    return static_cast<unsigned int>(SDL_GPU_TEXTUREFORMAT_D16_UNORM);
}

} // namespace gpu
} // namespace sp
