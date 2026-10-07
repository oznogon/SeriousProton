#pragma once

// GPU texture helpers (Phase 3 of the OpenGL -> SDL3 GPU migration).
// Upload/download of RGBA8 pixel data via transfer buffers, a small sampler
// cache, and an RAII GpuTexture for sampled 2D textures.
// All functions are safe no-ops (nullptr/false) without SP_WITH_SDL_GPU.

#include <cstddef>
#include <cstdint>
#include <glm/gtc/type_precision.hpp>
#include <glm/vec2.hpp>

typedef struct SDL_GPUDevice SDL_GPUDevice;
typedef struct SDL_GPUSampler SDL_GPUSampler;
typedef struct SDL_GPUTexture SDL_GPUTexture;
typedef struct SDL_GPUBuffer SDL_GPUBuffer;

namespace sp {
namespace gpu {

// One rectangular pixel upload. Pixels are tightly packed rows of size.x.
struct TextureUploadRegion
{
    glm::ivec2 position{0};
    glm::ivec2 size{0};
    const glm::u8vec4* pixels = nullptr;
};

SDL_GPUTexture* createTexture2D(SDL_GPUDevice* device, int width, int height);
void releaseTexture(SDL_GPUDevice* device, SDL_GPUTexture* texture);

// Upload regions into a R8G8B8A8 texture (submits + waits; uploads are rare).
bool uploadTextureRegions(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    const TextureUploadRegion* regions, size_t region_count);
inline bool uploadTextureRGBA(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    int width, int height, const glm::u8vec4* pixels)
{
    TextureUploadRegion region{{0, 0}, {width, height}, pixels};
    return uploadTextureRegions(device, texture, &region, 1);
}

// Read a R8G8B8A8 texture back to CPU (used by screenshots + tests).
bool downloadTextureRGBA(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    int width, int height, glm::u8vec4* out_pixels);

// Shared samplers. Created on first use, valid until releaseSamplers() or
// device destruction. Not thread-safe; call from the render thread.
SDL_GPUSampler* linearClampSampler(SDL_GPUDevice* device);
SDL_GPUSampler* linearRepeatSampler(SDL_GPUDevice* device);
SDL_GPUSampler* nearestClampSampler(SDL_GPUDevice* device);
SDL_GPUSampler* nearestRepeatSampler(SDL_GPUDevice* device);
void releaseSamplers(SDL_GPUDevice* device);

// Upload into a device-local buffer mid-frame: ends the active render pass,
// copies, and resumes a LOAD pass (SDL forbids nested passes). Used for
// dynamic 3D geometry (spacedust, particles, client arrays).
bool uploadBufferDynamic(SDL_GPUDevice* device, struct SDL_GPUBuffer* dst,
    unsigned int dst_offset, const void* data, unsigned int bytes);
void shutdownDynamicTransfers(SDL_GPUDevice* device);

// RAII sampled 2D texture. Move-only.
class GpuTexture
{
public:
    GpuTexture() = default;
    GpuTexture(SDL_GPUDevice* device, glm::ivec2 size, const glm::u8vec4* pixels);
    ~GpuTexture();

    GpuTexture(const GpuTexture&) = delete;
    GpuTexture& operator=(const GpuTexture&) = delete;
    GpuTexture(GpuTexture&& other) noexcept;
    GpuTexture& operator=(GpuTexture&& other) noexcept;

    SDL_GPUTexture* get() const { return texture; }
    glm::ivec2 getSize() const { return size; }
    bool isValid() const { return texture != nullptr; }

    void release();

private:
    SDL_GPUDevice* device = nullptr;
    SDL_GPUTexture* texture = nullptr;
    glm::ivec2 size{0};
};

} // namespace gpu
} // namespace sp
