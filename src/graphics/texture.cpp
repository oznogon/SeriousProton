#include "graphics/texture.h"
#include "graphics/gpuTexture.h"
#include "graphics/gpuContext.h"

#include <SDL3/SDL.h>

#include <algorithm>

namespace sp {

Texture::Texture() = default;
Texture::~Texture() = default;

void BasicTexture::setRepeated(bool repeated)
{
    gpu_repeated = repeated;
}

void BasicTexture::setSmooth(bool smooth)
{
    gpu_smooth = smooth;
}

void BasicTexture::setMipmapFilter(MipmapFilter filter)
{
    gpu_mipmap_filter = filter;
}

void BasicTexture::setAnisotropy(float anisotropy)
{
    gpu_anisotropy = std::max(1.0f, anisotropy);
}

uint32_t BasicTexture::fullMipLevelCount(const glm::ivec2& size)
{
    // SDL's generator shifts both dimensions without clamping, so a chain based
    // on the longer side can produce zero-sized levels for non-square textures
    // on some backends. Stop once the shorter side reaches 1; the sampler
    // clamps to the last level for the longer side.
    uint32_t smallest = static_cast<uint32_t>(std::max(1, std::min(size.x, size.y)));
    uint32_t levels = 1;
    while (smallest > 1)
    {
        smallest >>= 1;
        levels++;
    }
    return levels;
}

bool BasicTexture::generateMipmaps()
{
    if (hasMipmaps())
        return true;
    if (gpu_mip_levels_allocated <= 1 || !gpu_texture || !sp::gpu::isAvailable())
        return false;
    if (!sp::gpu::generateTextureMipmaps(sp::gpu::getDevice(), gpu_texture))
        return false;
    gpu_mip_count = gpu_mip_levels_allocated;
    return true;
}

SDL_GPUSampler* BasicTexture::getGpuSampler(bool use_mipmaps) const
{
    if (!sp::gpu::isAvailable())
        return nullptr;
    const MipmapFilter filter = (use_mipmaps && hasMipmaps())
        ? gpu_mipmap_filter : MipmapFilter::None;
    return sp::gpu::textureSampler(sp::gpu::getDevice(), gpu_repeated, gpu_smooth,
        filter, gpu_anisotropy);
}

void BasicTexture::uploadGpuMirror(const glm::ivec2& size, const void* pixels, bool allocate_mipmaps)
{
    if (!sp::gpu::isAvailable())
        return;

    SDL_GPUDevice* device = sp::gpu::getDevice();
    uint32_t levels = allocate_mipmaps ? fullMipLevelCount(size) : 1;
#ifdef SP_WITH_WEBGPU
    // Generated mipmaps are disabled on WebGPU (see generateTextureMipmaps),
    // so do not reserve a chain that would only hold undefined upper levels.
    levels = 1;
    allocate_mipmaps = false;
#endif
    gpu_texture = sp::gpu::createTexture2D(device, size.x, size.y,
        static_cast<int>(levels), allocate_mipmaps);
    if (!gpu_texture && allocate_mipmaps)
    {
        // Some formats/devices cannot carry a generated chain; fall back to a
        // base-level-only mirror rather than dropping the texture.
        levels = 1;
        gpu_texture = sp::gpu::createTexture2D(device, size.x, size.y, 1, false);
    }
    if (!gpu_texture)
        return;

    gpu_size = size;
    gpu_mip_levels_allocated = levels;
    if (pixels && !sp::gpu::uploadTextureRGBA(device, gpu_texture,
            gpu_size.x, gpu_size.y, static_cast<const glm::u8vec4*>(pixels)))
    {
        sp::gpu::releaseTexture(device, gpu_texture);
        gpu_texture = nullptr;
        gpu_mip_levels_allocated = 1;
    }
}

BasicTexture::BasicTexture(const Image& image, bool allocate_mipmaps)
{
    uploadGpuMirror(image.getSize(), image.getPtr(), allocate_mipmaps);
}

BasicTexture::BasicTexture(const glm::uvec2& size, const std::vector<uint8_t>& pixels, bool allocate_mipmaps)
{
    const size_t required = static_cast<size_t>(size.x) * size.y * 4;
    if (size.x == 0 || size.y == 0 || pixels.size() < required)
        return;
    uploadGpuMirror(glm::ivec2(size), pixels.data(), allocate_mipmaps);
}

BasicTexture::BasicTexture(const std::vector<TextureMipLevel>& mip_levels)
{
    if (mip_levels.empty())
        return;

    const glm::ivec2 base_size{static_cast<int>(mip_levels.front().size.x),
        static_cast<int>(mip_levels.front().size.y)};
    if (base_size.x <= 0 || base_size.y <= 0)
        return;

    // Truncate at the first level whose dimensions or payload do not match the
    // chain SDL derives from the base size.
    const uint32_t max_levels = fullMipLevelCount(base_size);
    uint32_t levels = std::min<uint32_t>(static_cast<uint32_t>(mip_levels.size()), max_levels);
    for (uint32_t level = 0; level < levels; level++)
    {
        const glm::ivec2 expected{std::max(1, base_size.x >> level), std::max(1, base_size.y >> level)};
        const auto& source = mip_levels[level];
        const size_t required = static_cast<size_t>(expected.x) * expected.y * 4;
        if (static_cast<int>(source.size.x) != expected.x
            || static_cast<int>(source.size.y) != expected.y
            || source.pixels.size() < required)
        {
            levels = level;
            break;
        }
    }
    if (levels == 0 || !sp::gpu::isAvailable())
        return;

    SDL_GPUDevice* device = sp::gpu::getDevice();
    gpu_texture = sp::gpu::createTexture2D(device, base_size.x, base_size.y,
        static_cast<int>(levels), false);
    if (!gpu_texture)
        return;
    gpu_size = base_size;
    gpu_mip_levels_allocated = levels;

    std::vector<sp::gpu::TextureUploadRegion> regions;
    regions.reserve(levels);
    for (uint32_t level = 0; level < levels; level++)
    {
        sp::gpu::TextureUploadRegion region;
        region.position = {0, 0};
        region.size = {static_cast<int>(mip_levels[level].size.x),
            static_cast<int>(mip_levels[level].size.y)};
        region.pixels = reinterpret_cast<const glm::u8vec4*>(mip_levels[level].pixels.data());
        region.mip_level = level;
        regions.push_back(region);
    }
    if (!sp::gpu::uploadTextureRegions(device, gpu_texture, regions.data(), regions.size()))
    {
        sp::gpu::releaseTexture(device, gpu_texture);
        gpu_texture = nullptr;
        gpu_mip_levels_allocated = 1;
        return;
    }
    // The chain was supplied in full, so it is ready to sample.
    gpu_mip_count = levels;
}

BasicTexture::~BasicTexture()
{
    if (gpu_texture && sp::gpu::isAvailable())
        sp::gpu::releaseTexture(sp::gpu::getDevice(), gpu_texture);
}

BasicTexture::BasicTexture(BasicTexture&& other)
    :gpu_texture{other.gpu_texture}, gpu_size{other.gpu_size},
     gpu_repeated{other.gpu_repeated}, gpu_smooth{other.gpu_smooth},
     gpu_mip_levels_allocated{other.gpu_mip_levels_allocated},
     gpu_mip_count{other.gpu_mip_count},
     gpu_mipmap_filter{other.gpu_mipmap_filter},
     gpu_anisotropy{other.gpu_anisotropy}
{
    other.gpu_texture = nullptr;
}

BasicTexture& BasicTexture::operator =(BasicTexture&& other)
{
    if (this != &other)
    {
        if (gpu_texture && sp::gpu::isAvailable())
            sp::gpu::releaseTexture(sp::gpu::getDevice(), gpu_texture);
        gpu_texture = other.gpu_texture;
        gpu_size = other.gpu_size;
        gpu_repeated = other.gpu_repeated;
        gpu_smooth = other.gpu_smooth;
        gpu_mip_levels_allocated = other.gpu_mip_levels_allocated;
        gpu_mip_count = other.gpu_mip_count;
        gpu_mipmap_filter = other.gpu_mipmap_filter;
        gpu_anisotropy = other.gpu_anisotropy;
        other.gpu_texture = nullptr;
    }

    return *this;
}

} // namespace sp
