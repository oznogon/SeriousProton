#pragma once

// Transitional SDL3 GPU device wrapper (Phase 0 of the OpenGL -> SDL3 GPU migration).
// The existing OpenGL/glad path remains the default; this module is only active
// when built with -DWITH_SDL_GPU=ON (defines SP_WITH_SDL_GPU=1).
// See EmptyEpsilon/SDL3_GPU_MIGRATION_PLAN.md.

typedef struct SDL_GPUDevice SDL_GPUDevice;
typedef struct SDL_GPUCommandBuffer SDL_GPUCommandBuffer;

namespace sp {
namespace gpu {

// True when this build includes the SDL3 GPU backend.
bool isEnabled();

// Create (or return) the shared GPU device. Returns nullptr on failure
// or when built without SP_WITH_SDL_GPU.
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

#ifdef SP_WITH_SDL_GPU
// Pick a depth format supported for DEPTH_STENCIL_TARGET usage,
// preferring 24-bit depth.
unsigned int pickDepthFormat(SDL_GPUDevice* device);
#endif

void shutdown();

} // namespace gpu
} // namespace sp
