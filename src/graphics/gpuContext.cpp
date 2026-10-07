#include "graphics/gpuContext.h"
#include "logging.h"
#include "graphics/gpuTexture.h"

#include <SDL3/SDL.h>

#ifdef SP_WITH_SDL_GPU
#include <SDL3/SDL_gpu.h>
#endif

namespace sp {
namespace gpu {

namespace {
#ifdef SP_WITH_SDL_GPU
SDL_GPUDevice* shared_device = nullptr;
#endif
} // namespace

bool isEnabled()
{
#ifdef SP_WITH_SDL_GPU
    return true;
#else
    return false;
#endif
}

bool isAvailable()
{
#ifdef SP_WITH_SDL_GPU
    return shared_device != nullptr;
#else
    return false;
#endif
}

SDL_GPUDevice* getDevice()
{
#ifdef SP_WITH_SDL_GPU
    return shared_device;
#else
    return nullptr;
#endif
}

const char* backendName()
{
#ifdef SP_WITH_SDL_GPU
    if (!shared_device)
        return "none";
    const char* driver = SDL_GetGPUDeviceDriver(shared_device);
    return driver ? driver : "unknown";
#else
    return "none";
#endif
}

SDL_GPUDevice* init(bool debug_mode)
{
#ifdef SP_WITH_SDL_GPU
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
#else
    (void)debug_mode;
    LOG(Warning, "[sp-gpu] GPU backend not enabled in this build (configure with -DWITH_SDL_GPU=ON).");
    return nullptr;
#endif
}

void shutdown()
{
#ifdef SP_WITH_SDL_GPU
    if (shared_device)
    {
        shutdownDynamicTransfers(shared_device);
        SDL_DestroyGPUDevice(shared_device);
        shared_device = nullptr;
    }
#endif
}

bool submitAndWait(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands)
{
#ifdef SP_WITH_SDL_GPU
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
#else
    (void)device; (void)commands;
    return false;
#endif
}

#ifdef SP_WITH_SDL_GPU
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
#endif

} // namespace gpu
} // namespace sp
