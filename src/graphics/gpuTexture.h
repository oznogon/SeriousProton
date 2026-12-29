#pragma once

// GPU texture helpers (Phase 3 of the OpenGL -> SDL3 GPU migration).
// Upload/download of RGBA8 pixel data via transfer buffers, a small sampler
// cache, and an RAII GpuTexture for sampled 2D textures.

#include "graphics/texture.h"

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
// mip_level selects the destination level of a mipmapped texture.
struct TextureUploadRegion
{
    glm::ivec2 position{0};
    glm::ivec2 size{0};
    const glm::u8vec4* pixels = nullptr;
    uint32_t mip_level = 0;
};

// Create an RGBA8 sampled 2D texture. num_levels > 1 allocates a mip chain;
// color_target must also be set for textures whose levels are generated with
// SDL_GenerateMipmapsForGPUTexture (SDL requires COLOR_TARGET usage for that).
SDL_GPUTexture* createTexture2D(SDL_GPUDevice* device, int width, int height,
    int num_levels = 1, bool color_target = false);
void releaseTexture(SDL_GPUDevice* device, SDL_GPUTexture* texture);

// Generate levels 1..n from level 0. The texture must have been created with
// num_levels > 1 and COLOR_TARGET usage. Queues the work on its own command
// buffer, so it is safe to call while a frame is being recorded.
bool generateTextureMipmaps(SDL_GPUDevice* device, SDL_GPUTexture* texture);

// Upload regions into a R8G8B8A8 texture (submits + waits; uploads are rare).
bool uploadTextureRegions(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    const TextureUploadRegion* regions, size_t region_count);
inline bool uploadTextureRGBA(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    int width, int height, const glm::u8vec4* pixels)
{
    TextureUploadRegion region;
    region.position = {0, 0};
    region.size = {width, height};
    region.pixels = pixels;
    return uploadTextureRegions(device, texture, &region, 1);
}

// Read a R8G8B8A8 texture back to CPU (used by screenshots + tests).
// mip_level selects the level to read from a mipmapped texture.
bool downloadTextureRGBA(SDL_GPUDevice* device, SDL_GPUTexture* texture,
    int width, int height, glm::u8vec4* out_pixels, int mip_level = 0);

// Shared samplers. Created on first use, valid until releaseSamplers() or
// device destruction. Not thread-safe; call from the render thread.
SDL_GPUSampler* linearClampSampler(SDL_GPUDevice* device);
SDL_GPUSampler* linearRepeatSampler(SDL_GPUDevice* device);
SDL_GPUSampler* nearestClampSampler(SDL_GPUDevice* device);
SDL_GPUSampler* nearestRepeatSampler(SDL_GPUDevice* device);
// Sampler for a texture's repeat/smooth/mipmap/anisotropy settings. Cached by
// the full state, so callers can ask for a variant freely.
SDL_GPUSampler* textureSampler(SDL_GPUDevice* device, bool repeated, bool smooth,
    MipmapFilter filter, float anisotropy);
// Highest anisotropy level the device accepts, or 16 before device init. SDL
// does not expose a query, so this probes once by creating a 16x sampler.
float maxTextureAnisotropy();
void releaseSamplers(SDL_GPUDevice* device);

// Upload into a device-local buffer mid-frame: ends the active render pass,
// copies, and resumes a LOAD pass (SDL forbids nested passes). Used for
// dynamic 3D geometry (spacedust, particles, client arrays).
bool uploadBufferDynamic(SDL_GPUDevice* device, struct SDL_GPUBuffer* dst,
    unsigned int dst_offset, const void* data, unsigned int bytes);
// Reset the per-frame dynamic upload arena. Called when a new command buffer
// frame begins on the outermost render target.
void beginDynamicUploadFrame();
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
