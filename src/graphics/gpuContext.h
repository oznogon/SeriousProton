#pragma once

// Transitional SDL3 GPU device wrapper (Phase 0 of the OpenGL -> SDL3 GPU migration).
// This is the process-wide SDL3 GPU device wrapper. See
// EmptyEpsilon/SDL3_GPU_MIGRATION_PLAN.md for architecture and progress.

typedef struct SDL_GPUDevice SDL_GPUDevice;
typedef struct SDL_GPUCommandBuffer SDL_GPUCommandBuffer;

namespace sp {
namespace gpu {

// True when this build includes the SDL3 GPU backend.
bool isEnabled();

// Create (or return) the shared GPU device. Returns nullptr on failure
// or when SDL video/device initialization has failed.
SDL_GPUDevice* init(bool debug_mode);

// Current shared device, or nullptr if not initialized / unavailable.
SDL_GPUDevice* getDevice();

// Human-readable backend driver name (e.g. "metal", "vulkan", "direct3d12"), or "none".
const char* backendName();

// True once init() has succeeded.
bool isAvailable();

// Submit a command buffer and block until it completes (for rare
// upload/readback work; never on the per-frame hot path).
bool submitAndWait(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands);

// Pick a depth format supported for DEPTH_STENCIL_TARGET usage,
// preferring 32-bit float depth (for reversed-Z), then 24-bit.
unsigned int pickDepthFormat(SDL_GPUDevice* device);

// True when the depth format uses the reversed-Z path (near = 1, far = 0).
bool isReversedDepthFormat(unsigned int depth_format);
// Value to clear depth to for the selected depth format.
float depthClearValue(unsigned int depth_format);

// True when the device was created without Vulkan's optional depthClamp
// feature. Pipelines must then set enable_depth_clip (SDL asserts otherwise).
bool depthClampDisabled();

void shutdown();

} // namespace gpu
} // namespace sp
