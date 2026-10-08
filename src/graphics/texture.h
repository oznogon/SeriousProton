#ifndef SP_GRAPHICS_TEXTURE_H
#define SP_GRAPHICS_TEXTURE_H

#include "nonCopyable.h"
#include "graphics/image.h"

typedef struct SDL_GPUDevice SDL_GPUDevice;
typedef struct SDL_GPUTexture SDL_GPUTexture;

namespace sp {

class Texture
{
public:
    Texture();
    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;
    virtual ~Texture();
};

class BasicTexture final : public Texture
{
public:
    explicit BasicTexture(const Image& image);
    ~BasicTexture() override;
    BasicTexture(BasicTexture&&);
    BasicTexture& operator =(BasicTexture&&);

    void setRepeated(bool);
    void setSmooth(bool);

    // SDL3 GPU mirror, uploaded at construction when the shared device is up
    // (textures are created lazily during rendering, after Window init).
    SDL_GPUTexture* getGpuTexture() const { return gpu_texture; }
    glm::ivec2 getGpuSize() const { return gpu_size; }
    bool getGpuRepeated() const { return gpu_repeated; }
    bool getGpuSmooth() const { return gpu_smooth; }
private:
    void uploadGpuMirror(const glm::ivec2& size, const void* pixels);
    SDL_GPUTexture* gpu_texture = nullptr;
    glm::ivec2 gpu_size{0};
    bool gpu_repeated = false;
    bool gpu_smooth = false;
};

// Non-owning adapter for a GPU texture owned by an offscreen target. This lets
// RenderTarget's normal texture batching render it without GL handles.
class GpuTextureReference final : public Texture
{
public:
    explicit GpuTextureReference(SDL_GPUTexture* texture, glm::ivec2 size)
        : texture(texture), size(size) {}
    SDL_GPUTexture* getGpuTexture() const { return texture; }
    glm::ivec2 getGpuSize() const { return size; }
private:
    SDL_GPUTexture* texture = nullptr;
    glm::ivec2 size{0};
};

}

#endif//SP_GRAPHICS_TEXTURE_H
