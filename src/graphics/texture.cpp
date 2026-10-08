#include "graphics/texture.h"
#include "graphics/gpuTexture.h"
#include "graphics/gpuContext.h"

#include <SDL3/SDL.h>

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


void BasicTexture::uploadGpuMirror(const glm::ivec2& size, const void* pixels)
{
    if (!sp::gpu::isAvailable())
        return;
    gpu_texture = sp::gpu::createTexture2D(sp::gpu::getDevice(),
        size.x, size.y);
    if (!gpu_texture)
        return;
    gpu_size = size;
    if (pixels && !sp::gpu::uploadTextureRGBA(sp::gpu::getDevice(), gpu_texture,
            gpu_size.x, gpu_size.y, static_cast<const glm::u8vec4*>(pixels)))
    {
        sp::gpu::releaseTexture(sp::gpu::getDevice(), gpu_texture);
        gpu_texture = nullptr;
    }
}

BasicTexture::BasicTexture(const Image& image)
{
    uploadGpuMirror(image.getSize(), image.getPtr());
}

BasicTexture::~BasicTexture()
{
    if (gpu_texture && sp::gpu::isAvailable())
        sp::gpu::releaseTexture(sp::gpu::getDevice(), gpu_texture);
}

BasicTexture::BasicTexture(BasicTexture&& other)
    :gpu_texture{other.gpu_texture}, gpu_size{other.gpu_size},
     gpu_repeated{other.gpu_repeated}, gpu_smooth{other.gpu_smooth}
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
        other.gpu_texture = nullptr;
    }

    return *this;
}

} // namespace sp
