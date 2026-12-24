#include "graphics/gpuContext.h"
#include "logging.h"
#include "graphics/gpuTexture.h"

#include <SDL3/SDL.h>

#include <SDL3/SDL_gpu.h>

#ifndef SP_WITH_ANISOTROPY
#define SP_WITH_ANISOTROPY 1
#endif

namespace sp {
namespace gpu {

namespace {
SDL_GPUDevice* shared_device = nullptr;
bool depth_clamp_disabled = false;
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
#ifdef SDL_GPU_SHADERFORMAT_WGSL
    // Present in the experimental SDL3 WebGPU backend (main / commit pin).
    formats |= SDL_GPU_SHADERFORMAT_WGSL;
#endif

    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props)
    {
        LOG(Error, "[sp-gpu] SDL_CreateProperties failed: ", SDL_GetError());
        return nullptr;
    }
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, debug_mode);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN,
        (formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXBC_BOOLEAN,
        (formats & SDL_GPU_SHADERFORMAT_DXBC) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXIL_BOOLEAN,
        (formats & SDL_GPU_SHADERFORMAT_DXIL) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN,
        (formats & SDL_GPU_SHADERFORMAT_MSL) != 0);
#ifdef SDL_PROP_GPU_DEVICE_CREATE_SHADERS_WGSL_BOOLEAN
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_WGSL_BOOLEAN,
        (formats & SDL_GPU_SHADERFORMAT_WGSL) != 0);
#endif

    // EmptyEpsilon never writes gl_ClipDistance, uses indirect draws, or relies
    // on depth clamping. Dropping those optional Vulkan features widens device
    // compatibility, especially on older Android hardware. SDL defaults each
    // property to true, so only opt out where the game does not need it.
    // samplerAnisotropy is optional too; disable it when anisotropic filtering
    // was compiled out.
#if !SP_WITH_ANISOTROPY
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN, false);
#endif
#ifdef ANDROID
    depth_clamp_disabled = true;
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN, false);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, false);
#endif

    shared_device = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props);
    if (!shared_device)
    {
        LOG(Error, "[sp-gpu] SDL_CreateGPUDeviceWithProperties failed: ", SDL_GetError());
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
    depth_clamp_disabled = false;
}

bool depthClampDisabled()
{
    return depth_clamp_disabled;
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
    if (SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        return static_cast<unsigned int>(SDL_GPU_TEXTUREFORMAT_D32_FLOAT);
    if (SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_D24_UNORM,
            SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        return static_cast<unsigned int>(SDL_GPU_TEXTUREFORMAT_D24_UNORM);
    return static_cast<unsigned int>(SDL_GPU_TEXTUREFORMAT_D16_UNORM);
}

bool isReversedDepthFormat(unsigned int depth_format)
{
    return depth_format == static_cast<unsigned int>(SDL_GPU_TEXTUREFORMAT_D32_FLOAT);
}

float depthClearValue(unsigned int depth_format)
{
    return isReversedDepthFormat(depth_format) ? 0.0f : 1.0f;
}

} // namespace gpu
} // namespace sp
