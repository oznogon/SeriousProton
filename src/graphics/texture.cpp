#include "graphics/texture.h"
#include "graphics/gpuTexture.h"
#include "graphics/gpuContext.h"

#include <SDL3/SDL.h>

namespace sp {

Texture::Texture() = default;
Texture::~Texture() = default;

#ifndef SP_WITH_SDL_GPU
void BasicTexture::setRepeatedBindless(bool repeated)
{
    SDL_assert(handle != 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, repeated ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, repeated ? GL_REPEAT : GL_CLAMP_TO_EDGE);
}
#endif

void BasicTexture::setRepeated(bool repeated)
{
#ifdef SP_WITH_SDL_GPU
    gpu_repeated = repeated;
#endif
#ifndef SP_WITH_SDL_GPU
    glBindTexture(GL_TEXTURE_2D, handle);
    setRepeatedBindless(repeated);
    glBindTexture(GL_TEXTURE_2D, GL_NONE);
#endif
}

#ifndef SP_WITH_SDL_GPU
void BasicTexture::setSmoothBindless(bool smooth)
{
    SDL_assert(handle != 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, smooth ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, smooth ? GL_LINEAR : GL_NEAREST);
}
#endif

void BasicTexture::setSmooth(bool smooth)
{
#ifdef SP_WITH_SDL_GPU
    gpu_smooth = smooth;
#endif
#ifndef SP_WITH_SDL_GPU
    SDL_assert(handle != 0);
    glBindTexture(GL_TEXTURE_2D, handle);
    setSmoothBindless(smooth);
    glBindTexture(GL_TEXTURE_2D, GL_NONE);
#endif
}


BasicTexture::BasicTexture(const glm::uvec2& size, uint32_t native_format, const void* pixels, size_t byte_count)
{
#ifdef SP_WITH_SDL_GPU
    // No GL context exists in GPU builds; upload the RGBA mirror instead.
    // Compressed sources have no GPU mirror (GPU builds decode via toImage).
    if (native_format == 0)
        uploadGpuMirror(size, pixels);
#else
    glGenTextures(1, &handle);
    glBindTexture(GL_TEXTURE_2D, handle);
    if (native_format == GL_RGBA)
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size.x, size.y, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    else
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, native_format, static_cast<GLsizei>(size.x), static_cast<GLsizei>(size.y), 0, static_cast<GLsizei>(byte_count), pixels);

    setRepeatedBindless(false);
    setSmoothBindless(false);
    glBindTexture(GL_TEXTURE_2D, GL_NONE);
#endif
}

#ifdef SP_WITH_SDL_GPU
void BasicTexture::uploadGpuMirror(const glm::uvec2& size, const void* pixels)
{
    if (!sp::gpu::isAvailable())
        return;
    gpu_texture = sp::gpu::createTexture2D(sp::gpu::getDevice(),
        static_cast<int>(size.x), static_cast<int>(size.y));
    if (!gpu_texture)
        return;
    gpu_size = glm::ivec2{static_cast<int>(size.x), static_cast<int>(size.y)};
    if (pixels && !sp::gpu::uploadTextureRGBA(sp::gpu::getDevice(), gpu_texture,
            gpu_size.x, gpu_size.y, static_cast<const glm::u8vec4*>(pixels)))
    {
        sp::gpu::releaseTexture(sp::gpu::getDevice(), gpu_texture);
        gpu_texture = nullptr;
    }
}
#endif

BasicTexture::BasicTexture(const glm::uvec2& size, const std::vector<uint8_t>& pixels, uint32_t native_format)
    :BasicTexture(size, native_format, pixels.data(), pixels.size())
{
}


BasicTexture::BasicTexture(const Image& image)
#ifdef SP_WITH_SDL_GPU
    :BasicTexture(image.getSize(), 0, image.getPtr(), 0)
#else
    :BasicTexture(image.getSize(), GL_RGBA, image.getPtr(), 0)
#endif
{
}

BasicTexture::~BasicTexture()
{
#ifndef SP_WITH_SDL_GPU
    if (handle) glDeleteTextures(1, &handle);
#else
    if (gpu_texture && sp::gpu::isAvailable())
        sp::gpu::releaseTexture(sp::gpu::getDevice(), gpu_texture);
#endif
}

BasicTexture::BasicTexture(BasicTexture&& other)
#ifndef SP_WITH_SDL_GPU
    :handle{other.handle}
#else
    :gpu_texture{other.gpu_texture}, gpu_size{other.gpu_size},
     gpu_repeated{other.gpu_repeated}, gpu_smooth{other.gpu_smooth}
#endif
{
#ifndef SP_WITH_SDL_GPU
    other.handle = 0;
#else
    other.gpu_texture = nullptr;
#endif
}

BasicTexture& BasicTexture::operator =(BasicTexture&& other)
{
    if (this != &other)
    {
#ifndef SP_WITH_SDL_GPU
        glDeleteTextures(1, &handle);
        handle = other.handle;
        other.handle = 0;
#else
        if (gpu_texture && sp::gpu::isAvailable())
            sp::gpu::releaseTexture(sp::gpu::getDevice(), gpu_texture);
        gpu_texture = other.gpu_texture;
        gpu_size = other.gpu_size;
        gpu_repeated = other.gpu_repeated;
        gpu_smooth = other.gpu_smooth;
        other.gpu_texture = nullptr;
#endif
    }

    return *this;
}

void BasicTexture::bind()
{
#ifndef SP_WITH_SDL_GPU
    glBindTexture(GL_TEXTURE_2D, handle);
#endif
}
} // namespace sp
