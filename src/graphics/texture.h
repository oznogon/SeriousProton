#ifndef SP_GRAPHICS_TEXTURE_H
#define SP_GRAPHICS_TEXTURE_H

#include "nonCopyable.h"
#include "graphics/image.h"

#include <cstdint>
#include <vector>

typedef struct SDL_GPUDevice SDL_GPUDevice;
typedef struct SDL_GPUSampler SDL_GPUSampler;
typedef struct SDL_GPUTexture SDL_GPUTexture;

namespace sp {

// How minification uses a texture's mip chain. None samples the base level
// only; Nearest picks one level (bilinear); Linear blends two (trilinear).
enum class MipmapFilter
{
    None,
    Nearest,
    Linear,
};

// A single level of a pre-built mipmap chain. Size is the logical size of the
// level; pixels holds tightly packed RGBA8 data.
struct TextureMipLevel
{
    glm::uvec2 size;
    std::vector<uint8_t> pixels;
};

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
    explicit BasicTexture(const Image& image, bool allocate_mipmaps = false);
    BasicTexture(const glm::uvec2& size, const std::vector<uint8_t>& pixels, bool allocate_mipmaps = false);
    BasicTexture(const std::vector<TextureMipLevel>& mip_levels);
    ~BasicTexture() override;
    BasicTexture(BasicTexture&&);
    BasicTexture& operator =(BasicTexture&&);

    void setRepeated(bool);
    void setSmooth(bool);

    // Fills levels 1..n from level 0. Only valid when the texture was created
    // with room for a full mip chain; the GPU cannot add levels afterwards.
    bool generateMipmaps();
    bool hasMipmaps() const { return gpu_mip_count > 1; }
    // Takes effect only while the texture has a generated mip chain.
    void setMipmapFilter(MipmapFilter);
    // Clamped to [1, sp::gpu::maxTextureAnisotropy()]. No-op where anisotropic
    // filtering is unsupported.
    void setAnisotropy(float);
    MipmapFilter getMipmapFilter() const { return gpu_mipmap_filter; }
    float getAnisotropy() const { return gpu_anisotropy; }

    // SDL3 GPU mirror, uploaded at construction when the shared device is up
    // (textures are created lazily during rendering, after Window init).
    SDL_GPUTexture* getGpuTexture() const { return gpu_texture; }
    glm::ivec2 getGpuSize() const { return gpu_size; }
    bool getGpuRepeated() const { return gpu_repeated; }
    bool getGpuSmooth() const { return gpu_smooth; }
    // Sampler matching this texture's repeat/smooth/mip settings. Passing
    // use_mipmaps=false forces base-level minification, which the debug model
    // view uses to show the unmipped result without touching the texture.
    SDL_GPUSampler* getGpuSampler(bool use_mipmaps = true) const;
private:
    void uploadGpuMirror(const glm::ivec2& size, const void* pixels, bool allocate_mipmaps);
    static uint32_t fullMipLevelCount(const glm::ivec2& size);
    SDL_GPUTexture* gpu_texture = nullptr;
    glm::ivec2 gpu_size{0};
    bool gpu_repeated = false;
    bool gpu_smooth = false;
    uint32_t gpu_mip_levels_allocated = 1;
    uint32_t gpu_mip_count = 1;
    MipmapFilter gpu_mipmap_filter = MipmapFilter::Nearest;
    float gpu_anisotropy = 1.0f;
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
