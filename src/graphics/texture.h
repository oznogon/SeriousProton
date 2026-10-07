#ifndef SP_GRAPHICS_TEXTURE_H
#define SP_GRAPHICS_TEXTURE_H

#include "nonCopyable.h"
#include "graphics/image.h"

#ifdef SP_WITH_SDL_GPU
typedef struct SDL_GPUDevice SDL_GPUDevice;
typedef struct SDL_GPUTexture SDL_GPUTexture;
#endif

namespace sp {

class Texture
{
public:
    Texture();
    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;
    virtual ~Texture();
    virtual void bind() = 0;
};

class BasicTexture final : public Texture
{
public:
    explicit BasicTexture(const Image& image);
    BasicTexture(const glm::uvec2& size, const std::vector<uint8_t>& pixels, uint32_t native_format);
    ~BasicTexture() override;
    BasicTexture(BasicTexture&&);
    BasicTexture& operator =(BasicTexture&&);

    void setRepeated(bool);
    void setSmooth(bool);

    virtual void bind() override;

    uint32_t getNativeHandle() const { return handle; }

#ifdef SP_WITH_SDL_GPU
    // SDL3 GPU mirror, uploaded at construction when the shared device is up
    // (textures are created lazily during rendering, after Window init).
    // Compressed (non-RGBA) sources have no GPU mirror; GPU builds avoid
    // constructing them (see RenderTarget KTX2 path).
    SDL_GPUTexture* getGpuTexture() const { return gpu_texture; }
    glm::ivec2 getGpuSize() const { return gpu_size; }
    bool getGpuRepeated() const { return gpu_repeated; }
    bool getGpuSmooth() const { return gpu_smooth; }
#endif
private:
    BasicTexture(const glm::uvec2& size, uint32_t native_format, const void* pixels, size_t byte_count);
    void setSmoothBindless(bool);
    void setRepeatedBindless(bool);
    uint32_t handle = 0;
#ifdef SP_WITH_SDL_GPU
    void uploadGpuMirror(const glm::uvec2& size, const void* pixels);
    SDL_GPUTexture* gpu_texture = nullptr;
    glm::ivec2 gpu_size{0};
    bool gpu_repeated = false;
    bool gpu_smooth = false;
#endif
};

#ifdef SP_WITH_SDL_GPU
// Non-owning adapter for a GPU texture owned by an offscreen target. This lets
// RenderTarget's normal texture batching render it without GL handles.
class GpuTextureReference final : public Texture
{
public:
    explicit GpuTextureReference(SDL_GPUTexture* texture, glm::ivec2 size)
        : texture(texture), size(size) {}
    void bind() override {}
    SDL_GPUTexture* getGpuTexture() const { return texture; }
    glm::ivec2 getGpuSize() const { return size; }
private:
    SDL_GPUTexture* texture = nullptr;
    glm::ivec2 size{0};
};
#endif

}

#endif//SP_GRAPHICS_TEXTURE_H
