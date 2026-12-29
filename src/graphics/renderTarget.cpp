#include "graphics/renderTarget.h"
#include "textureManager.h"
#include "windowManager.h"
#include "engine.h"
#include "vectorUtils.h"

#include "graphics/textureAtlas.h"
#include "graphics/ktx2texture.h"
#include "graphics/gpuShader.h"
#include "graphics/gpuTexture.h"
#include "graphics/gpuUniforms.h"
#include "graphics/gpuContext.h"
#include "graphics/image.h"
#include "resources.h"
#include <SDL3/SDL_gpu.h>
#include "gpu_spv_batch_textured.h"
#include "gpu_spv_batch_color.h"
#ifdef SP_WITH_WEBGPU
#include "gpu_wgsl_all.h"
#endif

#include <glm/gtc/type_ptr.hpp>
#include <variant>
#include <array>

#include <SDL3/SDL.h>

namespace sp {

static sp::Font* default_font = nullptr;
static RenderTarget::LineDrawingMode line_drawing_mode = RenderTarget::LineDrawingMode::Quad;

// Vertex buffers
static std::vector<RenderTarget::VertexData> vertex_data;
static std::vector<uint16_t> index_data;

// Line buffers
static std::vector<RenderTarget::VertexData> lines_vertex_data;
static std::vector<uint16_t> lines_index_data;

// Point buffers
static std::vector<RenderTarget::VertexData> points_vertex_data;
static std::vector<uint16_t> points_index_data;

static std::vector<std::array<int, 4>> clip_region_stack;
struct CircularClip { glm::vec2 center; float radius; };
static std::vector<CircularClip> circular_clip_stack;
// Anti-aliased quad line buffers
static std::vector<RenderTarget::VertexData> quad_lines_vertex_data;
static std::vector<uint16_t> quad_lines_index_data;

// Circle/rect point generation buffer
static thread_local std::vector<glm::vec2> shape_points_buffer;

// Calculate optimal point count for a circle based on its screen-space radius.
// Uses square root scaling: small circles get relatively more points per
// circumference than large circles, since large curves need less detail.
static size_t calculateCirclePointCount(float screen_radius)
{
    size_t count = static_cast<size_t>(std::ceil(4.0f * std::sqrt(screen_radius)));
    // Clamp between reasonable bounds
    return std::max(static_cast<size_t>(16), std::min(count, static_cast<size_t>(360)));
}

struct ImageInfo
{
    Texture* texture;
    glm::ivec2 size;
    Rect uv_rect;
};

static sp::AtlasTexture* atlas_texture;
static sp::Texture* batch_texture = nullptr;
static std::unordered_map<string, ImageInfo> image_info;
static std::unordered_map<sp::Font*, std::unordered_map<int, Rect>> atlas_glyphs;
static RenderTarget::AtlasSizeMode atlas_size_mode = RenderTarget::AtlasSizeMode::Automatic;
enum class GpuBatchBlend { Alpha = 0, Add = 1, Multiply = 2 };

// GPU batch backend (Phase 4). Mirrors the GL immediate-flush design: CPU
// vectors accumulate per texture, applyBuffer() uploads (cycle) + draws.
enum class GpuBatchTopology { Triangles = 0, Lines = 1, Points = 2 };
static GpuBatchBlend gpu_blend = GpuBatchBlend::Alpha;

static void setBatchBlend(GpuBatchBlend blend)
{
    gpu_blend = blend;
}

// Pipelines: [textured=0/color=1][blend][topology], created lazily per target
// format (pipelines are format-specific).
static SDL_GPUGraphicsPipeline* gpu_pipelines[2][3][3] = {};
static SDL_GPUTextureFormat gpu_pipeline_format = SDL_GPU_TEXTUREFORMAT_INVALID;
static SDL_GPUTextureFormat gpu_pipeline_depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
static SDL_GPUSampleCount gpu_pipeline_sample_count = SDL_GPU_SAMPLECOUNT_1;
static sp::gpu::ShaderStages gpu_textured_stages;
static sp::gpu::ShaderStages gpu_color_stages;
static bool gpu_shaders_compiled = false;

// Static device buffers sized for the largest single flush (vectors are
// overflow-guarded to < 65535 elements by every draw* appender).
static constexpr uint32_t gpu_max_batch_verts = 65536;
static constexpr uint32_t gpu_max_batch_indices = 65536;
static SDL_GPUBuffer* gpu_vertex_buffer = nullptr;
static SDL_GPUBuffer* gpu_index_buffer = nullptr;
static SDL_GPUTransferBuffer* gpu_transfer_buffer = nullptr;

// Active frame state, installed by beginGpuFrame().
static SDL_GPUCommandBuffer* gpu_commands = nullptr;
static SDL_GPURenderPass* gpu_pass = nullptr;
struct GpuTargetEntry
{
    SDL_GPUTexture* color = nullptr;
    SDL_GPUTexture* depth = nullptr;
    SDL_GPUTexture* resolve = nullptr;
    glm::ivec2 size{0};
    SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUSampleCount sample_count = SDL_GPU_SAMPLECOUNT_1;
    // GUI clip regions and the viewport use the previous target's pixel space.
    // Offscreen passes start unclipped and restore the caller's state on pop.
    std::vector<std::array<int, 4>> saved_clip_region_stack;
    glm::ivec4 saved_viewport{0};
};
static std::vector<GpuTargetEntry> gpu_target_stack;
static glm::ivec4 gpu_viewport{0}; // x, y, w, h in target pixels; w/h <= 0 means full target.
static bool gpu_buffers_ready = false;
static SDL_GPUTexture* gpu_radar_cutoff_texture = nullptr;

static bool ensureRadarCutoffTexture(SDL_GPUDevice* device)
{
    if (gpu_radar_cutoff_texture)
        return true;
    auto stream = getResourceStream("gui/radarCutoff.png");
    sp::Image image;
    if (!stream || !image.loadFromStream(stream))
    {
        LOG(Warning, "[sp-gpu] Failed to load gui/radarCutoff.png; using geometric circular clip.");
        return false;
    }
    gpu_radar_cutoff_texture = sp::gpu::createTexture2D(device, image.getSize().x, image.getSize().y);
    if (!gpu_radar_cutoff_texture
        || !sp::gpu::uploadTextureRGBA(device, gpu_radar_cutoff_texture,
            image.getSize().x, image.getSize().y, image.getPtr()))
    {
        if (gpu_radar_cutoff_texture)
            sp::gpu::releaseTexture(device, gpu_radar_cutoff_texture);
        gpu_radar_cutoff_texture = nullptr;
        return false;
    }
    return true;
}

static void releaseBatchPipelines(SDL_GPUDevice* device)
{
    for (int s = 0; s < 2; s++)
        for (int b = 0; b < 3; b++)
            for (int t = 0; t < 3; t++)
            {
                if (gpu_pipelines[s][b][t])
                {
                    SDL_ReleaseGPUGraphicsPipeline(device, gpu_pipelines[s][b][t]);
                    gpu_pipelines[s][b][t] = nullptr;
                }
            }
    gpu_pipeline_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    gpu_pipeline_depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
}

static glm::ivec2 computeAtlasSize()
{
    int desired = 2048;
    if (atlas_size_mode == RenderTarget::AtlasSizeMode::Force4K)
        desired = 4096;
    return {desired, desired};
}

static const glm::ivec2& getAtlasSize()
{
    static glm::ivec2 size = computeAtlasSize();
    return size;
}

static glm::vec2 getAtlasWhitePixel()
{
    static glm::vec2 white_pixel = []{
        auto size = getAtlasSize();
        return glm::vec2{
            (static_cast<float>(size.x) - 0.5f) / static_cast<float>(size.x),
            (static_cast<float>(size.y) - 0.5f) / static_cast<float>(size.y)
        };
    }();
    return white_pixel;
}

int RenderTarget::getFontPixelSize()
{
    return getAtlasSize().x >= 4096 ? 64 : 32;
}

static ImageInfo getTextureInfo(std::string_view texture)
{
    auto it = image_info.find(texture);
    if (it != image_info.end()) return it->second;

    P<ResourceStream> stream;
    // filename variants:
    //  name
    //  name.notanextension
    //  name.ext
    //  name.notanext.ext
    // Attempt to load the best version.
    auto last_dot = texture.find_last_of('.');
    // Extension found, try and substitute it.
    if (last_dot != std::string::npos)
        stream = getResourceStream(string(texture.substr(0, static_cast<uint32_t>(last_dot))) + ".ktx2");

    // No extension, or substitution failed (maybe it wasn't an extension), blindly add it.
    if (!stream) stream = getResourceStream(string(texture) + ".ktx2");

    glm::ivec2 atlas_threshold = getAtlasSize().x >= 4096 ? glm::ivec2{256, 256} : glm::ivec2{128, 128};
    KTX2Texture ktxtexture;
    Image image;
    if (stream)
    {
        if (ktxtexture.loadFromStream(stream))
        {
            auto size = ktxtexture.getSize();
            if (size.x > atlas_threshold.x || size.y > atlas_threshold.y)
            {
                auto mip_level = std::min(textureManager.getBaseMipLevel(), ktxtexture.getMipCount() - 1);
                size = ktxtexture.getSize(mip_level);
                auto decoded = ktxtexture.toImage(mip_level);
                if (decoded.has_value())
                {
                    LOG(Info, "[sp-ktx2] Loaded ", texture.data());
                    auto gputexture = new sp::BasicTexture(decoded.value());
                    image_info[texture] = { gputexture, size, {0.0f, 0.0f, 1.0f, 1.0f} };
                    return { gputexture, size, {0.0f, 0.0f, 1.0f, 1.0f} };
                }
                else LOG(Warning, "[sp-ktx2] ", texture.data(), " failed to decode into image.");
            }
            else if (auto to_image = ktxtexture.toImage(); to_image.has_value())
                image = std::move(to_image.value());
            else
                LOG(Warning, "[sp-ktx2] ", texture.data(), " failed to load into image.");
        }
        else LOG(Warning, "[sp-ktx2] ", texture.data(), " failed to read stream.");

        // failed to load from the KTX2 file - fallback on image.
        stream = nullptr;
    }

    if (!stream)
    {
        stream = getResourceStream(texture);
        if (!stream) stream = getResourceStream(string(texture) + ".png");
        if (!stream)
            LOG(Debug, "Failed to load texture at path '", string(texture), "' as a resource stream.");
        image.loadFromStream(stream);
    }

    auto size = image.getSize();
    if (size.x > atlas_threshold.x || size.y > atlas_threshold.y)
    {
        LOG(Info, "[sp-basictexture] Loaded: ", string(texture));
        auto gpu_texture = new sp::BasicTexture(image);
        image_info[texture] = {gpu_texture, size, {0.0f, 0.0f, 1.0f, 1.0f}};
        return {gpu_texture, size, {0.0f, 0.0f, 1.0f, 1.0f}};
    }

    Rect uv_rect = atlas_texture->add(std::move(image), 1);
    image_info[texture] = {nullptr, size, uv_rect};
    if (size.x > 0 && size.y > 0)
        LOG(Debug, "Added ", string(texture), " to atlas@", uv_rect.position, " ", uv_rect.size, "  ", atlas_texture->usageRate() * 100.0f, "%");
    else
        LOG(Debug, "Failed to add ", string(texture), " to atlas@ because its reported size was 0,0.");
    return {nullptr, size, uv_rect};
}

RenderTarget::RenderTarget(glm::vec2 virtual_size, glm::ivec2 physical_size)
: virtual_size(virtual_size), physical_size(physical_size)
{
    setBatchBlend(GpuBatchBlend::Alpha);
    if (!atlas_texture) atlas_texture = new AtlasTexture(getAtlasSize());
}

void RenderTarget::setDefaultFont(sp::Font* font)
{
    default_font = font;
}

sp::Font* RenderTarget::getDefaultFont()
{
    return default_font;
}

void RenderTarget::setAtlasSizeMode(AtlasSizeMode mode)
{
    if (atlas_texture)
    {
        LOG(Warning, "[sp-atlas] Atlas already created. Atlas size mode will apply on next restart.");
        return;
    }

    atlas_size_mode = mode;
}

RenderTarget::AtlasSizeMode RenderTarget::getAtlasSizeMode()
{
    return atlas_size_mode;
}

bool RenderTarget::is4KAtlasSupported()
{
    return true;
}

sp::Texture* RenderTarget::getAtlasTexture()
{
    return atlas_texture;
}

glm::ivec2 RenderTarget::getAtlasTextureSize()
{
    return getAtlasSize();
}

float RenderTarget::getAtlasUsageRate()
{
    if (atlas_texture) return atlas_texture->usageRate();
    return 0.0f;
}

void RenderTarget::drawAtlasTexture(sp::Rect rect)
{
    finish();
    if (!atlas_texture) return;

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
    });

    glm::u8vec4 color{255, 255, 255, 255};
    vertex_data.push_back({{rect.position.x, rect.position.y}, color, {0.0f, 0.0f}});
    vertex_data.push_back({{rect.position.x, rect.position.y + rect.size.y}, color, {0.0f, 1.0f}});
    vertex_data.push_back({{rect.position.x + rect.size.x, rect.position.y}, color, {1.0f, 0.0f}});
    vertex_data.push_back({{rect.position.x + rect.size.x, rect.position.y + rect.size.y}, color, {1.0f, 1.0f}});

    finish(atlas_texture);
}

void RenderTarget::setLineDrawingMode(LineDrawingMode mode)
{
    line_drawing_mode = mode;
}

RenderTarget::LineDrawingMode RenderTarget::getLineDrawingMode()
{
    return line_drawing_mode;
}

void RenderTarget::drawSprite(std::string_view texture, glm::vec2 center, float size, glm::u8vec4 color)
{
    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4U
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - 6U)
        finish();

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
    });
    size *= 0.5f;
    glm::vec2 offset{size / static_cast<float>(info.size.y) * static_cast<float>(info.size.x), size};
    vertex_data.push_back({
        {center.x - offset.x, center.y - offset.y},
        color, {info.uv_rect.position.x, info.uv_rect.position.y}});
    vertex_data.push_back({
        {center.x - offset.x, center.y + offset.y},
        color, {info.uv_rect.position.x, info.uv_rect.position.y + info.uv_rect.size.y}});
    vertex_data.push_back({
        {center.x + offset.x, center.y - offset.y},
        color, {info.uv_rect.position.x + info.uv_rect.size.x, info.uv_rect.position.y}});
    vertex_data.push_back({
        {center.x + offset.x, center.y + offset.y},
        color, {info.uv_rect.position.x + info.uv_rect.size.x, info.uv_rect.position.y + info.uv_rect.size.y}});
}

void RenderTarget::drawSpriteClipped(std::string_view texture, glm::vec2 center, float size, sp::Rect clip_rect, glm::u8vec4 color)
{
    if (clip_rect.size.x < 0 || clip_rect.size.y < 0) return;

    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4U
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - 6U)
        finish();

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
    });

    size *= 0.5f;
    glm::vec2 offset{size / static_cast<float>(info.size.y) * static_cast<float>(info.size.x), size};

    float x0 = center.x - offset.x;
    float x1 = center.x + offset.x;
    float y0 = center.y - offset.y;
    float y1 = center.y + offset.y;

    const auto& uv_rect = info.uv_rect;
    float u0 = uv_rect.position.x;
    float u1 = uv_rect.position.x + uv_rect.size.x;
    float v0 = uv_rect.position.y;
    float v1 = uv_rect.position.y + uv_rect.size.y;

    if (x1 < clip_rect.position.x) return;
    else if (x0 < clip_rect.position.x)
    {
        u0 = u1 - uv_rect.size.x * (clip_rect.position.x - x1) / (x0 - x1);
        x0 = clip_rect.position.x;
    }

    if (x0 > clip_rect.position.x + clip_rect.size.x) return;
    else if (x1 > clip_rect.position.x + clip_rect.size.x)
    {
        u1 = u0 + uv_rect.size.x * ((clip_rect.position.x + clip_rect.size.x) - x0) / (x1 - x0);
        x1 = clip_rect.position.x + clip_rect.size.x;
    }

    if (y1 < clip_rect.position.y) return;
    else if (y0 < clip_rect.position.y)
    {
        v0 = v1 - uv_rect.size.y * (clip_rect.position.y - y1) / (y0 - y1);
        y0 = clip_rect.position.y;
    }

    if (y0 > clip_rect.position.y + clip_rect.size.y) return;
    else if (y1 > clip_rect.position.y + clip_rect.size.y)
    {
        v1 = v0 + uv_rect.size.y * ((clip_rect.position.y + clip_rect.size.y) - y0) / (y1 - y0);
        y1 = clip_rect.position.y + clip_rect.size.y;
    }

    vertex_data.push_back({{x0, y0}, color, {u0, v0}});
    vertex_data.push_back({{x1, y0}, color, {u1, v0}});
    vertex_data.push_back({{x0, y1}, color, {u0, v1}});
    vertex_data.push_back({{x1, y1}, color, {u1, v1}});
}

void RenderTarget::drawRotatedSprite(std::string_view texture, glm::vec2 center, float size, float rotation, glm::u8vec4 color)
{
    if (rotation == 0) return drawSprite(texture, center, size, color);
    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4U
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - 6U)
        finish();
    auto& uv_rect = info.uv_rect;

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n + 0), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
    });

    size *= 0.5f;
    glm::vec2 offset0 = rotateVec2({size / uv_rect.size.y * uv_rect.size.x, size}, rotation);
    glm::vec2 offset1{offset0.y, -offset0.x};

    vertex_data.push_back({
        center - offset0,
        color, {uv_rect.position.x, uv_rect.position.y}
    });
    vertex_data.push_back({
        center - offset1,
        color, {uv_rect.position.x, uv_rect.position.y + uv_rect.size.y}
    });
    vertex_data.push_back({
        center + offset1,
        color, {uv_rect.position.x + uv_rect.size.x, uv_rect.position.y}
    });
    vertex_data.push_back({
        center + offset0,
        color, {uv_rect.position.x + uv_rect.size.x, uv_rect.position.y + uv_rect.size.y}
    });
}

void RenderTarget::drawRotatedSpriteBlendAdd(std::string_view texture, glm::vec2 center, float size, float rotation)
{
    finish();
    setBatchBlend(GpuBatchBlend::Add);
    drawRotatedSprite(texture, center, size, rotation);
    finish();
    setBatchBlend(GpuBatchBlend::Alpha);
}

void RenderTarget::drawGLLine(glm::vec2 start, glm::vec2 end, glm::u8vec4 color)
{
    if (lines_index_data.size() >= std::numeric_limits<uint16_t>::max() - 2U)
        finish();
    auto n = lines_vertex_data.size();
    lines_vertex_data.push_back({start, color, getAtlasWhitePixel()});
    lines_vertex_data.push_back({end, color, getAtlasWhitePixel()});
    lines_index_data.insert(lines_index_data.end(), {
        static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1),
    });
}

void RenderTarget::drawGLLine(glm::vec2 start, glm::vec2 end, glm::u8vec4 start_color, glm::u8vec4 end_color)
{
    if (lines_index_data.size() >= std::numeric_limits<uint16_t>::max() - 2U)
        finish();
    auto n = lines_vertex_data.size();
    lines_vertex_data.push_back({start, start_color, getAtlasWhitePixel()});
    lines_vertex_data.push_back({end, end_color, getAtlasWhitePixel()});
    lines_index_data.insert(lines_index_data.end(), {
        static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1),
    });
}

void RenderTarget::drawGLLine(const std::initializer_list<glm::vec2>& points, glm::u8vec4 color)
{
    if (lines_index_data.size() >= std::numeric_limits<uint16_t>::max() - points.size())
        finish();
    auto n = lines_vertex_data.size();

    for (auto& p : points)
        lines_vertex_data.push_back({p, color, getAtlasWhitePixel()});

    for (unsigned int idx = 0; idx < points.size() - 1;idx++)
    {
        lines_index_data.insert(lines_index_data.end(), {
            static_cast<uint16_t>(n + idx), static_cast<uint16_t>(n + idx + 1),
        });
    }
}

void RenderTarget::drawGLLine(const std::vector<glm::vec2>& points, glm::u8vec4 color)
{
    if (points.size() < 1) return;
    if (lines_index_data.size() >= std::numeric_limits<uint16_t>::max() - points.size())
        finish();
    auto n = lines_vertex_data.size();

    for (auto& p : points)
        lines_vertex_data.push_back({p, color, getAtlasWhitePixel()});

    for (unsigned int idx = 0; idx < points.size() - 1; idx++)
    {
        lines_index_data.insert(lines_index_data.end(), {
            static_cast<uint16_t>(n + idx), static_cast<uint16_t>(n + idx + 1),
        });
    }
}

void RenderTarget::drawGLLineBlendAdd(const std::vector<glm::vec2>& points, glm::u8vec4 color)
{
    if (points.size() < 2) return;
    finish();
    setBatchBlend(GpuBatchBlend::Add);
    auto n = lines_vertex_data.size();

    for (auto& p : points)
        lines_vertex_data.push_back({p, color, getAtlasWhitePixel()});

    for (unsigned int idx = 0; idx < points.size() - 1; idx++)
    {
        lines_index_data.insert(lines_index_data.end(), {
            static_cast<uint16_t>(n + idx), static_cast<uint16_t>(n + idx + 1),
        });
    }

    finish();
    setBatchBlend(GpuBatchBlend::Alpha);
}

void RenderTarget::drawGLCircleOutline(glm::vec2 center, float radius, float thickness, glm::u8vec4 color, size_t point_count)
{
    // Exit early if the window isn't visible.
    if (physical_size.x <= 0) return;

    // Don't draw for invalid thickness or radius values.
    if (thickness <= 0.0f || radius <= 0.0f) return;

    // Use automatic point count if 0.
    size_t actual_point_count = (point_count == 0)
        ? calculateCirclePointCount(radius * static_cast<float>(physical_size.x) / virtual_size.x)
        : point_count;

    // Draw multiple concentric circles in screen pixels to fill the thickness.
    size_t circle_count = std::max(static_cast<size_t>(1), static_cast<size_t>(std::ceil(thickness)));

    for (size_t circle_idx = 0; circle_idx < circle_count; ++circle_idx)
    {
        float current_radius = radius - virtual_size.x / static_cast<float>(physical_size.x) * static_cast<float>(circle_idx);
        if (current_radius <= 0.0f) break;

        shape_points_buffer.clear();
        shape_points_buffer.reserve(actual_point_count + 1);

        for (size_t idx = 0; idx <= actual_point_count; ++idx)
        {
            float f = static_cast<float>(idx) / static_cast<float>(actual_point_count) * static_cast<float>(M_PI) * 2.0f;
            shape_points_buffer.emplace_back(center + glm::vec2{std::sin(f) * current_radius, std::cos(f) * current_radius});
        }

        drawGLLine(shape_points_buffer, color);
    }
}

void RenderTarget::drawGLRectOutline(const sp::Rect& rect, glm::u8vec4 color)
{
    shape_points_buffer.clear();
    shape_points_buffer.reserve(5);
    shape_points_buffer.emplace_back(rect.position);
    shape_points_buffer.emplace_back(glm::vec2(rect.position.x + rect.size.x, rect.position.y));
    shape_points_buffer.emplace_back(rect.position + rect.size);
    shape_points_buffer.emplace_back(glm::vec2(rect.position.x, rect.position.y + rect.size.y));
    shape_points_buffer.emplace_back(rect.position);

    drawGLLine(shape_points_buffer, color);
}

// Generates a quad for a line segment.
static void generateLineQuad(
    glm::vec2 start, glm::vec2 end, float half_width,
    glm::u8vec4 start_color, glm::u8vec4 end_color,
    std::vector<RenderTarget::VertexData>& vertices,
    std::vector<uint16_t>& indices)
{
    glm::vec2 dir = end - start;
    float len = glm::length(dir);
    if (len < 0.0001f) return;

    // Normalize and calculate perpendicular offset
    dir /= len;
    glm::vec2 perp{-dir.y, dir.x};

    glm::vec2 offset = perp * half_width;

    auto n = vertices.size();
    if (n >= std::numeric_limits<uint16_t>::max() - 4U) return;

    // Four corners of the quad:
    vertices.push_back({start - offset, start_color, {}});
    vertices.push_back({start + offset, start_color, {}});
    vertices.push_back({end - offset, end_color, {}});
    vertices.push_back({end + offset, end_color, {}});

    // Quad triangles
    indices.insert(indices.end(), {
        static_cast<uint16_t>(n + 0), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
    });
}

// Generate a bevel join triangle to connect line segments.
static void generateBevelJoin(glm::vec2 joint_point, float half_width, glm::vec2 prev_dir, glm::vec2 next_dir, glm::u8vec4 color, std::vector<RenderTarget::VertexData>& vertices, std::vector<uint16_t>& indices)
{
    // Calculate perpendiculars for both segments.
    glm::vec2 prev_perp{-prev_dir.y, prev_dir.x};
    glm::vec2 next_perp{-next_dir.y, next_dir.x};

    // Determine which side needs the bevel (based on turn direction).
    float cross = prev_dir.x * next_dir.y - prev_dir.y * next_dir.x;

    // Skip if segments are nearly parallel.
    if (std::abs(cross) < 0.001f) return;

    // Bail if there are more vertices than we can count.
    auto n = vertices.size();
    if (n >= std::numeric_limits<uint16_t>::max() - 3U) return;

    // Left turn: bevel on the right side (negative perpendicular)
    if (cross > 0)
    {
        vertices.push_back({joint_point, color, {}});
        vertices.push_back({joint_point - prev_perp * half_width, color, {}});
        vertices.push_back({joint_point - next_perp * half_width, color, {}});
    }
    // Right turn: bevel on the left side (positive perpendicular)
    else
    {
        vertices.push_back({joint_point, color, {}});
        vertices.push_back({joint_point + prev_perp * half_width, color, {}});
        vertices.push_back({joint_point + next_perp * half_width, color, {}});
    }

    indices.insert(indices.end(), {
        static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
    });
}

// Single-color line segment
void RenderTarget::drawLine(glm::vec2 start, glm::vec2 end, float width, glm::u8vec4 color)
{
    if (line_drawing_mode == LineDrawingMode::GL)
    {
        drawGLLine(start, end, color);
        return;
    }

    drawLine(start, end, width, color, color);
}

// Gradient line segment
void RenderTarget::drawLine(glm::vec2 start, glm::vec2 end, float width, glm::u8vec4 start_color, glm::u8vec4 end_color)
{
    bindTextureBatch(atlas_texture);
    // Exit early if the window isn't visible.
    if (physical_size.x <= 0) return;

    if (line_drawing_mode == LineDrawingMode::GL)
    {
        drawGLLine(start, end, start_color, end_color);
        return;
    }

    if (quad_lines_vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4U
        || quad_lines_index_data.size() >= std::numeric_limits<uint16_t>::max() - 6U)
        finish();

    // Convert screen-space pixel width to virtual coordinate width.
    float virtual_width = width * virtual_size.x / static_cast<float>(physical_size.x);
    float half_width = virtual_width * 0.5f;

    generateLineQuad(start, end, half_width, start_color, end_color, quad_lines_vertex_data, quad_lines_index_data);
}

// Multi-segment line with bevel joins
void RenderTarget::drawLine(const std::vector<glm::vec2>& points, float width, glm::u8vec4 color)
{
    bindTextureBatch(atlas_texture);
    // Exit early if the window isn't visible.
    if (physical_size.x <= 0) return;

    // Exit early if the line doesn't exist.
    if (points.size() < 2) return;

    if (line_drawing_mode == LineDrawingMode::GL)
    {
        drawGLLine(points, color);
        return;
    }

    // Convert screen-space pixel width to virtual coordinate width.
    const float virtual_width = width * virtual_size.x / static_cast<float>(physical_size.x);
    float half_width = virtual_width * 0.5f;

    // Draw each segment and add bevel joins between them.
    for (size_t i = 0; i < points.size() - 1; ++i)
    {
        if (quad_lines_vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 7U
            || quad_lines_index_data.size() >= std::numeric_limits<uint16_t>::max() - 12U)
            finish();

        glm::vec2 start = points[i];
        glm::vec2 end = points[i + 1];

        // Generate the line segment quad.
        generateLineQuad(start, end, half_width, color, color, quad_lines_vertex_data, quad_lines_index_data);

        // Add bevel join if there's a next segment.
        if (i + 2 < points.size())
        {
            glm::vec2 next_end = points[i + 2];

            // Calculate direction vectors.
            glm::vec2 curr_dir = end - start;
            glm::vec2 next_dir = next_end - end;
            const float curr_len = glm::length(curr_dir);
            const float next_len = glm::length(next_dir);

            // Skip joining if current or next lines are of neglible size.
            if (curr_len > 0.0001f && next_len > 0.0001f)
            {
                curr_dir /= curr_len;
                next_dir /= next_len;
                generateBevelJoin(end, half_width, curr_dir, next_dir, color, quad_lines_vertex_data, quad_lines_index_data);
            }
        }
    }
}

void RenderTarget::drawLineBlendAdd(glm::vec2 start, glm::vec2 end, float width, glm::u8vec4 color)
{
    finish();
    setBatchBlend(GpuBatchBlend::Add);
    drawLine(start, end, width, color);
    finish();
    setBatchBlend(GpuBatchBlend::Alpha);
}

void RenderTarget::drawLineBlendAdd(const std::vector<glm::vec2>& points, float width, glm::u8vec4 color)
{
    if (points.size() < 2) return;
    finish();
    setBatchBlend(GpuBatchBlend::Add);
    drawLine(points, width, color);
    finish();
    setBatchBlend(GpuBatchBlend::Alpha);
}

void RenderTarget::drawPoint(glm::vec2 position, glm::u8vec4 color)
{
    bindTextureBatch(atlas_texture);
    if (points_vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 1U
        || points_index_data.size() >= std::numeric_limits<uint16_t>::max() - 1U)
        finish();
    points_vertex_data.push_back({position, color, getAtlasWhitePixel()});
    points_index_data.insert(points_index_data.end(), {uint16_t(points_vertex_data.size() - 1)});
}

void RenderTarget::drawRectColorMultiply(const sp::Rect& rect, glm::u8vec4 color)
{
    finish();
    setBatchBlend(GpuBatchBlend::Multiply);
    fillRect(rect, color);
    finish();
    setBatchBlend(GpuBatchBlend::Alpha);
}

void RenderTarget::drawCircleOutline(glm::vec2 center, float radius, float thickness, glm::u8vec4 color, size_t point_count)
{
    if (line_drawing_mode == LineDrawingMode::GL)
    {
        drawGLCircleOutline(center, radius, thickness, color, point_count);
        return;
    }

    // Stroke from radius inward (outer edge at radius, inner edge at radius - thickness)
    float stroke_radius = radius - thickness * 0.5f;

    // Calculate screen-space radius for dynamic point count.
    // Use automatic point count if 0, otherwise use specified count.
    size_t actual_point_count = (point_count == 0)
        ? calculateCirclePointCount(radius * static_cast<float>(physical_size.x) / virtual_size.x)
        : point_count;

    shape_points_buffer.clear();
    shape_points_buffer.reserve(actual_point_count + 1);

    for (size_t idx = 0; idx <= actual_point_count; ++idx)
    {
        float f = static_cast<float>(idx) / static_cast<float>(actual_point_count) * static_cast<float>(M_PI) * 2.0f;
        shape_points_buffer.emplace_back(center + glm::vec2{std::sin(f) * stroke_radius, std::cos(f) * stroke_radius});
    }

    drawLine(shape_points_buffer, thickness, color);
}

void RenderTarget::drawTiled(const sp::Rect& rect, std::string_view texture, glm::vec2 offset)
{
    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);

    glm::vec2 increment = info.size;
    offset.x *= increment.x;
    offset.y *= increment.y;
    glm::ivec2 tile_count{static_cast<int>((rect.size.x + offset.x) / increment.x) + 1, static_cast<int>((rect.size.y + offset.y) / increment.y) + 1};
    for (int x = 0; x < tile_count.x; x++)
    {
        for (int y = 0; y < tile_count.y; y++)
        {
            if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4
                || index_data.size() >= std::numeric_limits<uint16_t>::max() - 6)
                finish();

            auto n = vertex_data.size();
            index_data.insert(index_data.end(), {
                static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
                static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
            });

            glm::vec2 p0 = rect.position + glm::vec2(increment.x * x, increment.y * y) - offset;
            glm::vec2 p1 = rect.position + glm::vec2(increment.x * (x + 1), increment.y * (y + 1)) - offset;
            glm::vec2 uv0 = info.uv_rect.position;
            glm::vec2 uv1 = info.uv_rect.position + info.uv_rect.size;

            if (p0.x < 0)
            {
                uv0.x += info.uv_rect.size.x * -p0.x / increment.x;
                p0.x = 0;
            }

            if (p0.y < 0)
            {
                uv0.y += info.uv_rect.size.y * -p0.y / increment.y;
                p0.y = 0;
            }

            if (p1.x > rect.position.x + rect.size.x)
            {
                uv1.x -= info.uv_rect.size.x * (p1.x - (rect.position.x + rect.size.x)) / increment.x;
                p1.x = rect.position.x + rect.size.x;
            }

            if (p1.y > rect.position.y + rect.size.y)
            {
                uv1.y -= info.uv_rect.size.y * (p1.y - (rect.position.y + rect.size.y)) / increment.y;
                p1.y = rect.position.y + rect.size.y;
            }

            vertex_data.push_back({
                p0, {255, 255, 255, 255},
                {uv0.x, uv0.y}
            });
            vertex_data.push_back({
                {p0.x, p1.y}, {255, 255, 255, 255},
                {uv0.x, uv1.y}
            });
            vertex_data.push_back({
                {p1.x, p0.y}, {255, 255, 255, 255},
                {uv1.x, uv0.y}
            });
            vertex_data.push_back({
                p1, {255, 255, 255, 255},
                {uv1.x, uv1.y}
            });
        }
    }

    if (info.texture)
        finish(info.texture);
}

void RenderTarget::drawTriangleStrip(const std::initializer_list<glm::vec2>& points, glm::u8vec4 color)
{
    bindTextureBatch(atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - points.size()
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - points.size() * 3)
        finish();

    auto n = vertex_data.size();
    for (auto& p : points)
        vertex_data.push_back({p, color, getAtlasWhitePixel()});
    for (unsigned int idx = 0; idx < points.size() - 2; idx++)
    {
        index_data.insert(index_data.end(), {
            static_cast<uint16_t>(n + idx), static_cast<uint16_t>(n + idx + 1), static_cast<uint16_t>(n + idx + 2),
        });
    }
}

void RenderTarget::drawTriangleStrip(const std::vector<glm::vec2>& points, glm::u8vec4 color)
{
    bindTextureBatch(atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - points.size()
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - points.size() * 3)
        finish();

    auto n = vertex_data.size();

    for (auto& p : points)
        vertex_data.push_back({p, color, getAtlasWhitePixel()});

    for (size_t idx = 0; idx < points.size() - 2; idx++)
    {
        index_data.insert(index_data.end(), {
            static_cast<uint16_t>(n + idx), static_cast<uint16_t>(n + idx + 1), static_cast<uint16_t>(n + idx + 2),
        });
    }
}

void RenderTarget::drawTexturedTriangleStrip(std::string_view texture, const std::vector<glm::vec2>& points, const std::vector<glm::vec2>& uvs, glm::u8vec4 color)
{
    // Require UV count to match points count.
    if (points.size() < 3 || points.size() != uvs.size()) return;

    // Load texture and flush if necessary.
    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - points.size()
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - points.size())
        finish();

    // Map UVs to points, and push vertex data as in drawTriangleStrip.
    auto n = vertex_data.size();
    for (size_t i = 0; i < points.size(); i++)
    {
        glm::vec2 mapped_uv{
            info.uv_rect.position.x + info.uv_rect.size.x * uvs[i].x,
            info.uv_rect.position.y + info.uv_rect.size.y * uvs[i].y
        };
        vertex_data.push_back({points[i], color, mapped_uv});
    }

    // Build triangles as in drawTriangleStrip.
    for (size_t idx = 0; idx < points.size() - 2; idx++)
    {
        index_data.insert(index_data.end(), {
            static_cast<uint16_t>(n + idx), static_cast<uint16_t>(n + idx + 1), static_cast<uint16_t>(n + idx + 2),
        });
    }

    // Flush batch.
}

void RenderTarget::drawTriangles(const std::vector<glm::vec2>& points, const std::vector<uint16_t>& indices, glm::u8vec4 color)
{
    bindTextureBatch(atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - points.size())
        finish();

    auto n = vertex_data.size();

    for (auto& p : points)
        vertex_data.push_back({p, color, getAtlasWhitePixel()});

    for (auto idx : indices)
        index_data.push_back(static_cast<uint16_t>(n + idx));
}

void RenderTarget::fillCircle(glm::vec2 center, float radius, glm::u8vec4 color, size_t point_count)
{
    bindTextureBatch(atlas_texture);
    // Calculate screen-space radius for dynamic point count.
    // Use automatic point count if 0, otherwise use specified count.
    // TODO: DRY with outline
    size_t actual_point_count = (point_count == 0)
        ? calculateCirclePointCount(radius * static_cast<float>(physical_size.x) / virtual_size.x)
        : point_count;

    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - actual_point_count)
        finish();

    auto n = vertex_data.size();

    for (size_t idx = 0; idx < actual_point_count; idx++)
    {
        float f = static_cast<float>(idx) / static_cast<float>(actual_point_count) * static_cast<float>(M_PI) * 2.0f;
        vertex_data.push_back({center + glm::vec2{std::sin(f) * radius, std::cos(f) * radius}, color, getAtlasWhitePixel()});
    }

    for (size_t idx = 2; idx < actual_point_count; idx++)
    {
        index_data.insert(index_data.end(), {
            static_cast<uint16_t>(n), static_cast<uint16_t>(n + idx - 1), static_cast<uint16_t>(n + idx),
        });
    }
}

void RenderTarget::drawRectOutline(const sp::Rect& rect, float width, glm::u8vec4 color)
{
    if (line_drawing_mode == LineDrawingMode::GL)
    {
        drawGLRectOutline(rect, color);
        return;
    }

    // Buffer points
    shape_points_buffer.clear();
    shape_points_buffer.reserve(5);
    shape_points_buffer.emplace_back(rect.position);
    shape_points_buffer.emplace_back(glm::vec2(rect.position.x + rect.size.x, rect.position.y));
    shape_points_buffer.emplace_back(rect.position + rect.size);
    shape_points_buffer.emplace_back(glm::vec2(rect.position.x, rect.position.y + rect.size.y));
    shape_points_buffer.emplace_back(rect.position);

    drawLine(shape_points_buffer, width, color);
}

void RenderTarget::fillRect(const sp::Rect& rect, glm::u8vec4 color)
{
    bindTextureBatch(atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4U)
        finish();

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
    });

    vertex_data.push_back({{rect.position.x, rect.position.y}, color, getAtlasWhitePixel()});
    vertex_data.push_back({{rect.position.x, rect.position.y + rect.size.y}, color, getAtlasWhitePixel()});
    vertex_data.push_back({{rect.position.x + rect.size.x, rect.position.y}, color, getAtlasWhitePixel()});
    vertex_data.push_back({{rect.position.x + rect.size.x, rect.position.y + rect.size.y}, color, getAtlasWhitePixel()});
}

void RenderTarget::drawTexturedQuad(std::string_view texture,
    glm::vec2 p0, glm::vec2 p1, glm::vec2 p2, glm::vec2 p3,
    glm::vec2 uv0, glm::vec2 uv1, glm::vec2 uv2, glm::vec2 uv3,
    glm::u8vec4 color)
{
    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4U
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - 6U)
        finish();
    auto& uv_rect = info.uv_rect;

    auto n = vertex_data.size();

    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
    });

    vertex_data.push_back({p0, color,
        {uv_rect.position.x + uv_rect.size.x * uv0.x, uv_rect.position.y + uv_rect.size.y * uv0.y}
    });
    vertex_data.push_back({p1, color,
        {uv_rect.position.x + uv_rect.size.x * uv1.x, uv_rect.position.y + uv_rect.size.y * uv1.y}
    });
    vertex_data.push_back({p3, color,
        {uv_rect.position.x + uv_rect.size.x * uv3.x, uv_rect.position.y + uv_rect.size.y * uv3.y}
    });
    vertex_data.push_back({p2, color,
        {uv_rect.position.x + uv_rect.size.x * uv2.x, uv_rect.position.y + uv_rect.size.y * uv2.y}
    });
}

void RenderTarget::drawText(sp::Rect rect, std::string_view text, Alignment align, float font_size, sp::Font* font, glm::u8vec4 color, int flags)
{
    if (!font) font = default_font;
    auto prepared = font->prepare(text, getFontPixelSize(), font_size, color, rect.size, align, flags);
    drawText(rect, prepared, flags);
}

void RenderTarget::drawText(sp::Rect rect, const sp::Font::PreparedFontString& prepared, int flags)
{
    bindTextureBatch(atlas_texture);
    auto& ags = atlas_glyphs[prepared.getFont()];
    for (auto gd : prepared.data)
    {
        Font::GlyphInfo glyph;
        if (gd.char_code == 0 || !prepared.getFont()->getGlyphInfo(gd.char_code, getFontPixelSize(), glyph))
        {
            glyph.advance = 0.0f;
            glyph.bounds.size.x = 0.0f;
        }

        if (glyph.bounds.size.x > 0.0f)
        {
            Rect uv_rect;
            auto it = ags.find(gd.char_code);
            if (it == ags.end())
            {
                uv_rect = atlas_texture->add(prepared.getFont()->drawGlyph(gd.char_code, getFontPixelSize()), 1);
                ags[gd.char_code] = uv_rect;
                LOG(Debug, "[sp-atlas] Added font glyph '", char(gd.char_code), "' to atlas@", uv_rect.position, " ", uv_rect.size, "  ", atlas_texture->usageRate() * 100.0f, "%");
            }
            else uv_rect = it->second;

            float size_scale = gd.size / static_cast<float>(getFontPixelSize());

            float u0 = uv_rect.position.x;
            float v0 = uv_rect.position.y;
            float u1 = uv_rect.position.x + uv_rect.size.x;
            float v1 = uv_rect.position.y + uv_rect.size.y;

            float left = gd.position.x + glyph.bounds.position.x * size_scale;
            float right = left + glyph.bounds.size.x * size_scale;
            // Adjust font baseline if set.
            float top = gd.position.y - glyph.bounds.position.y * size_scale + (prepared.getFont()->getBaselineOffset() * gd.size / static_cast<float>(getFontPixelSize()));
            float bottom = top + glyph.bounds.size.y * size_scale;

            if (flags & Font::FlagClip)
            {
                if (right < 0) continue;
                if (left < 0)
                {
                    u0 = u1 - uv_rect.size.x * (0 - right) / (left - right);
                    left = 0;
                }

                if (left > rect.size.x) continue;
                if (right > rect.size.x)
                {
                    u1 = u0 + uv_rect.size.x * (rect.size.x - left) / (right - left);
                    right = rect.size.x;
                }

                if (bottom < 0) continue;
                if (top < 0)
                {
                    v0 = v1 - uv_rect.size.y * (0 - bottom) / (top - bottom);
                    top = 0;
                }

                if (top > rect.size.y) continue;
                if (bottom > rect.size.y)
                {
                    v1 = v0 + uv_rect.size.y * (rect.size.y - top) / (bottom - top);
                    bottom = rect.size.y;
                }
            }

            glm::vec2 p0{left, top};
            glm::vec2 p1{right, top};
            glm::vec2 p2{left, bottom};
            glm::vec2 p3{right, bottom};

            if (flags & Font::FlagVertical)
            {
                p0 = {p0.y, rect.size.y - p0.x};
                p1 = {p1.y, rect.size.y - p1.x};
                p2 = {p2.y, rect.size.y - p2.x};
                p3 = {p3.y, rect.size.y - p3.x};
            }

            p0 += rect.position;
            p1 += rect.position;
            p2 += rect.position;
            p3 += rect.position;

            if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4U
                || index_data.size() >= std::numeric_limits<uint16_t>::max() - 6U)
                finish();

            auto n = vertex_data.size();
            index_data.insert(index_data.end(), {
                static_cast<uint16_t>(n + 0), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
                static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
            });

            vertex_data.push_back({p0, gd.color, {u0, v0}});
            vertex_data.push_back({p2, gd.color, {u0, v1}});
            vertex_data.push_back({p1, gd.color, {u1, v0}});
            vertex_data.push_back({p3, gd.color, {u1, v1}});
        }
    }
}

void RenderTarget::drawRotatedText(glm::vec2 center, float rotation, std::string_view text, float font_size, sp::Font* font, glm::u8vec4 color)
{
    bindTextureBatch(atlas_texture);
    if (!font) font = default_font;

    auto prepared = font->prepare(text, getFontPixelSize(), font_size, color, {0.0f, 0.0f}, sp::Alignment::Center, 0);

    auto sin = std::sin(-glm::radians(rotation));
    auto cos = std::cos(-glm::radians(rotation));
    glm::mat2 mat{cos, -sin, sin, cos};

    auto& ags = atlas_glyphs[prepared.getFont()];
    float size_scale = font_size / static_cast<float>(getFontPixelSize());

    for (auto gd : prepared.data)
    {
        Font::GlyphInfo glyph;
        if (gd.char_code == 0 || !prepared.getFont()->getGlyphInfo(gd.char_code, getFontPixelSize(), glyph))
        {
            glyph.advance = 0.0f;
            glyph.bounds.size.x = 0.0f;
        }

        if (glyph.bounds.size.x > 0.0f)
        {
            Rect uv_rect;
            auto it = ags.find(gd.char_code);
            if (it == ags.end())
            {
                uv_rect = atlas_texture->add(prepared.getFont()->drawGlyph(gd.char_code, getFontPixelSize()), 1);
                ags[gd.char_code] = uv_rect;
                LOG(Info, "[sp-atlas] Added font glyph '", char(gd.char_code), "' to atlas@", uv_rect.position, " ", uv_rect.size, "  ", atlas_texture->usageRate() * 100.0f, "%");
            }
            else uv_rect = it->second;

            float u0 = uv_rect.position.x;
            float v0 = uv_rect.position.y;
            float u1 = uv_rect.position.x + uv_rect.size.x;
            float v1 = uv_rect.position.y + uv_rect.size.y;

            float left = gd.position.x + glyph.bounds.position.x * size_scale;
            float right = left + glyph.bounds.size.x * size_scale;
            // Adjust font baseline if set.
            float top = gd.position.y - glyph.bounds.position.y * size_scale + (prepared.getFont()->getBaselineOffset() * gd.size / static_cast<float>(getFontPixelSize()));
            float bottom = top + glyph.bounds.size.y * size_scale;

            glm::vec2 p0 = mat * glm::vec2{left, top} + center;
            glm::vec2 p1 = mat * glm::vec2{right, top} + center;
            glm::vec2 p2 = mat * glm::vec2{left, bottom} + center;
            glm::vec2 p3 = mat * glm::vec2{right, bottom} + center;

            if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 4U
                || index_data.size() >= std::numeric_limits<uint16_t>::max() - 6U)
                finish();

            auto n = vertex_data.size();
            index_data.insert(index_data.end(), {
                static_cast<uint16_t>(n + 0), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
                static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
            });

            vertex_data.push_back({p0, color, {u0, v0}});
            vertex_data.push_back({p2, color, {u0, v1}});
            vertex_data.push_back({p1, color, {u1, v0}});
            vertex_data.push_back({p3, color, {u1, v1}});
        }
    }
}

void RenderTarget::drawStretched(sp::Rect rect, std::string_view texture, glm::u8vec4 color)
{
    if (rect.size.x >= rect.size.y) drawStretchedH(rect, texture, color);
    else drawStretchedV(rect, texture, color);
}

void RenderTarget::drawStretchedH(sp::Rect rect, std::string_view texture, glm::u8vec4 color)
{
    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 8U
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - 16U)
        finish();
    auto& uv_rect = info.uv_rect;

    float w = rect.size.y * 0.5f;
    if (w * 2 > rect.size.x) w = rect.size.x * 0.5f;

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n + 0), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 2), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 4),
        static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 4),
        static_cast<uint16_t>(n + 4), static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 6),
        static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 7), static_cast<uint16_t>(n + 6),
    });

    vertex_data.push_back({
        {rect.position.x, rect.position.y},
        color, {uv_rect.position.x, uv_rect.position.y}
    });
    vertex_data.push_back({
        {rect.position.x, rect.position.y + rect.size.y},
        color, {uv_rect.position.x, uv_rect.position.y + uv_rect.size.y}
    });
    vertex_data.push_back({
        {rect.position.x + w, rect.position.y},
        color, {uv_rect.position.x + uv_rect.size.x * 0.5f, uv_rect.position.y}
    });
    vertex_data.push_back({
        {rect.position.x + w, rect.position.y + rect.size.y},
        color, {uv_rect.position.x + uv_rect.size.x * 0.5f, uv_rect.position.y + uv_rect.size.y}
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x - w, rect.position.y},
        color, {uv_rect.position.x + uv_rect.size.x * 0.5f, uv_rect.position.y}
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x - w, rect.position.y + rect.size.y},
        color, {uv_rect.position.x + uv_rect.size.x * 0.5f, uv_rect.position.y + uv_rect.size.y}
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y},
        color, {uv_rect.position.x + uv_rect.size.x, uv_rect.position.y}
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y + rect.size.y},
        color, {uv_rect.position.x + uv_rect.size.x, uv_rect.position.y + uv_rect.size.y}
    });
}

void RenderTarget::drawStretchedV(sp::Rect rect, std::string_view texture, glm::u8vec4 color)
{
    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 8U
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - 16U)
        finish();
    auto& uv_rect = info.uv_rect;

    float h = rect.size.x * 0.5f;
    if (h * 2 > rect.size.y) h = rect.size.y * 0.5f;

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n + 0), static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 2), static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 4),
        static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 4),
        static_cast<uint16_t>(n + 4), static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 6),
        static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 7), static_cast<uint16_t>(n + 6),
    });

    vertex_data.push_back({
        {rect.position.x, rect.position.y},
        color, {uv_rect.position.x, uv_rect.position.y}
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y},
        color, {uv_rect.position.x, uv_rect.position.y + uv_rect.size.y}
    });
    vertex_data.push_back({
        {rect.position.x, rect.position.y + h},
        color, {uv_rect.position.x + uv_rect.size.x * 0.5f, uv_rect.position.y}
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y + h},
        color, {uv_rect.position.x + uv_rect.size.x * 0.5f, uv_rect.position.y + uv_rect.size.y}
    });
    vertex_data.push_back({
        {rect.position.x, rect.position.y + rect.size.y - h},
        color, {uv_rect.position.x + uv_rect.size.x * 0.5f, uv_rect.position.y}
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y + rect.size.y - h},
        color, {uv_rect.position.x + uv_rect.size.x * 0.5f, uv_rect.position.y + uv_rect.size.y}
    });
    vertex_data.push_back({
        {rect.position.x, rect.position.y + rect.size.y},
        color, {uv_rect.position.x + uv_rect.size.x, uv_rect.position.y}
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y + rect.size.y},
        color, {uv_rect.position.x + uv_rect.size.x, uv_rect.position.y + uv_rect.size.y}
    });
}

void RenderTarget::drawStretchedHV(sp::Rect rect, float corner_size, std::string_view texture, glm::u8vec4 color, StretchedRotation rotation)
{
    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 16U
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - 16U)
        finish();
    auto& uv_rect = info.uv_rect;

    corner_size = std::min(corner_size, rect.size.y * 0.5f);
    corner_size = std::min(corner_size, rect.size.x * 0.5f);

    auto getUV = [&](float u, float v) -> glm::vec2 {
        switch (rotation)
        {
        case StretchedRotation::Rotate90:
            return {uv_rect.position.x + uv_rect.size.x * (1.0f - v), uv_rect.position.y + uv_rect.size.y * u};
        case StretchedRotation::Rotate180:
            return {uv_rect.position.x + uv_rect.size.x * (1.0f - u), uv_rect.position.y + uv_rect.size.y * (1.0f - v)};
        case StretchedRotation::Rotate270:
            return {uv_rect.position.x + uv_rect.size.x * v, uv_rect.position.y + uv_rect.size.y * (1.0f - u)};
        default:
            return {uv_rect.position.x + uv_rect.size.x * u, uv_rect.position.y + uv_rect.size.y * v};
        }
    };

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n + 0), static_cast<uint16_t>(n + 4), static_cast<uint16_t>(n + 1),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 4), static_cast<uint16_t>(n + 5),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 2), static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 6),
        static_cast<uint16_t>(n + 2), static_cast<uint16_t>(n + 6), static_cast<uint16_t>(n + 3),
        static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 6), static_cast<uint16_t>(n + 7),

        static_cast<uint16_t>(n + 4), static_cast<uint16_t>(n + 8), static_cast<uint16_t>(n + 5),
        static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 8), static_cast<uint16_t>(n + 9),
        static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 9), static_cast<uint16_t>(n + 6),
        static_cast<uint16_t>(n + 6), static_cast<uint16_t>(n + 9), static_cast<uint16_t>(n + 10),
        static_cast<uint16_t>(n + 6), static_cast<uint16_t>(n + 10), static_cast<uint16_t>(n + 7),
        static_cast<uint16_t>(n + 7), static_cast<uint16_t>(n + 10), static_cast<uint16_t>(n + 11),

        static_cast<uint16_t>(n + 8), static_cast<uint16_t>(n + 12), static_cast<uint16_t>(n + 9),
        static_cast<uint16_t>(n + 9), static_cast<uint16_t>(n + 12), static_cast<uint16_t>(n + 13),
        static_cast<uint16_t>(n + 9), static_cast<uint16_t>(n + 13), static_cast<uint16_t>(n + 10),
        static_cast<uint16_t>(n + 10), static_cast<uint16_t>(n + 13), static_cast<uint16_t>(n + 14),
        static_cast<uint16_t>(n + 10), static_cast<uint16_t>(n + 14), static_cast<uint16_t>(n + 11),
        static_cast<uint16_t>(n + 11), static_cast<uint16_t>(n + 14), static_cast<uint16_t>(n + 15),
    });

    vertex_data.push_back({
        {rect.position.x, rect.position.y},
        color, getUV(0.0f, 0.0f)
    });
    vertex_data.push_back({
        {rect.position.x + corner_size, rect.position.y},
        color, getUV(0.5f, 0.0f)
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x - corner_size, rect.position.y},
        color, getUV(0.5f, 0.0f)
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y},
        color, getUV(1.0f, 0.0f)
    });

    vertex_data.push_back({
        {rect.position.x, rect.position.y + corner_size},
        color, getUV(0.0f, 0.5f)
    });
    vertex_data.push_back({
        {rect.position.x + corner_size, rect.position.y + corner_size},
        color, getUV(0.5f, 0.5f)
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x - corner_size, rect.position.y + corner_size},
        color, getUV(0.5f, 0.5f)
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y + corner_size},
        color, getUV(1.0f, 0.5f)
    });

    vertex_data.push_back({
        {rect.position.x, rect.position.y + rect.size.y - corner_size},
        color, getUV(0.0f, 0.5f)
    });
    vertex_data.push_back({
        {rect.position.x + corner_size, rect.position.y + rect.size.y - corner_size},
        color, getUV(0.5f, 0.5f)
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x - corner_size, rect.position.y + rect.size.y - corner_size},
        color, getUV(0.5f, 0.5f)
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y + rect.size.y - corner_size},
        color, getUV(1.0f, 0.5f)
    });

    vertex_data.push_back({
        {rect.position.x, rect.position.y + rect.size.y},
        color, getUV(0.0f, 1.0f)
    });
    vertex_data.push_back({
        {rect.position.x + corner_size, rect.position.y + rect.size.y},
        color, getUV(0.5f, 1.0f)
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x - corner_size, rect.position.y + rect.size.y},
        color, getUV(0.5f, 1.0f)
    });
    vertex_data.push_back({
        {rect.position.x + rect.size.x, rect.position.y + rect.size.y},
        color, getUV(1.0f, 1.0f)
    });
}

void RenderTarget::drawStretchedHVClipped(sp::Rect rect, sp::Rect clip_rect, float corner_size, std::string_view texture, glm::u8vec4 color, StretchedRotation rotation)
{
    if (clip_rect.size.x < 0 || clip_rect.size.y < 0) return;

    auto info = getTextureInfo(texture);
    bindTextureBatch(info.texture ? info.texture : atlas_texture);
    if (vertex_data.size() >= std::numeric_limits<uint16_t>::max() - 16U
        || index_data.size() >= std::numeric_limits<uint16_t>::max() - 16U)
        finish();
    const auto& uv_rect = info.uv_rect;

    corner_size = std::min(corner_size, rect.size.y / 2.0f);
    corner_size = std::min(corner_size, rect.size.x / 2.0f);

    auto n = vertex_data.size();
    index_data.insert(index_data.end(), {
        static_cast<uint16_t>(n + 0), static_cast<uint16_t>(n + 4), static_cast<uint16_t>(n + 1),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 4), static_cast<uint16_t>(n + 5),
        static_cast<uint16_t>(n + 1), static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 2),
        static_cast<uint16_t>(n + 2), static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 6),
        static_cast<uint16_t>(n + 2), static_cast<uint16_t>(n + 6), static_cast<uint16_t>(n + 3),
        static_cast<uint16_t>(n + 3), static_cast<uint16_t>(n + 6), static_cast<uint16_t>(n + 7),

        static_cast<uint16_t>(n + 4), static_cast<uint16_t>(n + 8), static_cast<uint16_t>(n + 5),
        static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 8), static_cast<uint16_t>(n + 9),
        static_cast<uint16_t>(n + 5), static_cast<uint16_t>(n + 9), static_cast<uint16_t>(n + 6),
        static_cast<uint16_t>(n + 6), static_cast<uint16_t>(n + 9), static_cast<uint16_t>(n + 10),
        static_cast<uint16_t>(n + 6), static_cast<uint16_t>(n + 10), static_cast<uint16_t>(n + 7),
        static_cast<uint16_t>(n + 7), static_cast<uint16_t>(n + 10), static_cast<uint16_t>(n + 11),

        static_cast<uint16_t>(n + 8), static_cast<uint16_t>(n + 12), static_cast<uint16_t>(n + 9),
        static_cast<uint16_t>(n + 9), static_cast<uint16_t>(n + 12), static_cast<uint16_t>(n + 13),
        static_cast<uint16_t>(n + 9), static_cast<uint16_t>(n + 13), static_cast<uint16_t>(n + 10),
        static_cast<uint16_t>(n + 10), static_cast<uint16_t>(n + 13), static_cast<uint16_t>(n + 14),
        static_cast<uint16_t>(n + 10), static_cast<uint16_t>(n + 14), static_cast<uint16_t>(n + 11),
        static_cast<uint16_t>(n + 11), static_cast<uint16_t>(n + 14), static_cast<uint16_t>(n + 15),
    });

    float x0 = rect.position.x;
    float x1 = rect.position.x + corner_size;
    float x2 = rect.position.x + rect.size.x - corner_size;
    float x3 = rect.position.x + rect.size.x;
    float y0 = rect.position.y;
    float y1 = rect.position.y + corner_size;
    float y2 = rect.position.y + rect.size.y - corner_size;
    float y3 = rect.position.y + rect.size.y;
    float uvx0 = uv_rect.position.x;
    float uvx1 = uv_rect.position.x + uv_rect.size.x * 0.5f;
    float uvx2 = uv_rect.position.x + uv_rect.size.x;
    float uvy0 = uv_rect.position.y;
    float uvy1 = uv_rect.position.y + uv_rect.size.y * 0.5f;
    float uvy2 = uv_rect.position.y + uv_rect.size.y;

    if (x3 < clip_rect.position.x) return;
    else if (x2 < clip_rect.position.x)
    {
        uvx0 = uvx1 = uvx1 + (uvx2 - uvx1) * ((clip_rect.position.x - x2) / (x3 - x2));
        x0 = x1 = x2 = clip_rect.position.x;
    }
    else if (x1 < clip_rect.position.x)
    {
        uvx0 = uvx1;
        x0 = x1 = clip_rect.position.x;
    }
    else if (x0 < clip_rect.position.x)
    {
        uvx0 = uvx0 + (uvx1 - uvx0) * ((clip_rect.position.x - x0) / (x1 - x0));
        x0 = clip_rect.position.x;
    }

    if (x0 > clip_rect.position.x + clip_rect.size.x) return;
    else if (x1 > clip_rect.position.x + clip_rect.size.x)
    {
        uvx1 = uvx2 = uvx0 + (uvx1 - uvx0) * ((clip_rect.position.x + clip_rect.size.x - x0) / (x1 - x0));
        x1 = x2 = x3 = clip_rect.position.x + clip_rect.size.x;
    }
    else if (x2 > clip_rect.position.x + clip_rect.size.x)
    {
        uvx2 = uvx1;
        x2 = x3 = clip_rect.position.x + clip_rect.size.x;
    }
    else if (x3 > clip_rect.position.x + clip_rect.size.x)
    {
        uvx2 = uvx1 + (uvx2 - uvx1) * ((clip_rect.position.x + clip_rect.size.x - x2) / (x3 - x2));
        x3 = clip_rect.position.x + clip_rect.size.x;
    }

    if (y3 < clip_rect.position.y) return;
    else if (y2 < clip_rect.position.y)
    {
        uvy0 = uvy1 = uvy1 + (uvy2 - uvy1) * ((clip_rect.position.y - y2) / (y3 - y2));
        y0 = y1 = y2 = clip_rect.position.y;
    }
    else if (y1 < clip_rect.position.y)
    {
        uvy0 = uvy1;
        y0 = y1 = clip_rect.position.y;
    }
    else if (y0 < clip_rect.position.y)
    {
        uvy0 = uvy0 + (uvy1 - uvy0) * ((clip_rect.position.y - y0) / (y1 - y0));
        y0 = clip_rect.position.y;
    }

    if (y0 > clip_rect.position.y + clip_rect.size.y) return;
    else if (y1 > clip_rect.position.y + clip_rect.size.y)
    {
        uvy1 = uvy2 = uvy0 + (uvy1 - uvy0) * ((clip_rect.position.y + clip_rect.size.y - y0) / (y1 - y0));
        y1 = y2 = y3 = clip_rect.position.y + clip_rect.size.y;
    }
    else if (y2 > clip_rect.position.y + clip_rect.size.y)
    {
        uvy2 = uvy1;
        y2 = y3 = clip_rect.position.y + clip_rect.size.y;
    }
    else if (y3 > clip_rect.position.y + clip_rect.size.y)
    {
        uvy2 = uvy1 + (uvy2 - uvy1) * ((clip_rect.position.y + clip_rect.size.y - y2) / (y3 - y2));
        y3 = clip_rect.position.y + clip_rect.size.y;
    }

    auto rotateUV = [&](float u, float v) -> glm::vec2
    {
        float nu = (u - uv_rect.position.x) / uv_rect.size.x;
        float nv = (v - uv_rect.position.y) / uv_rect.size.y;

        switch (rotation)
        {
        case StretchedRotation::Rotate90:
            return {uv_rect.position.x + uv_rect.size.x * (1.0f - nv), uv_rect.position.y + uv_rect.size.y * nu};
        case StretchedRotation::Rotate180:
            return {uv_rect.position.x + uv_rect.size.x * (1.0f - nu), uv_rect.position.y + uv_rect.size.y * (1.0f - nv)};
        case StretchedRotation::Rotate270:
            return {uv_rect.position.x + uv_rect.size.x * nv, uv_rect.position.y + uv_rect.size.y * (1.0f - nu)};
        default:
            return {u, v};
        }
    };

    vertex_data.push_back({ {x0, y0}, color, rotateUV(uvx0, uvy0) });
    vertex_data.push_back({ {x1, y0}, color, rotateUV(uvx1, uvy0) });
    vertex_data.push_back({ {x2, y0}, color, rotateUV(uvx1, uvy0) });
    vertex_data.push_back({ {x3, y0}, color, rotateUV(uvx2, uvy0) });

    vertex_data.push_back({ {x0, y1}, color, rotateUV(uvx0, uvy1) });
    vertex_data.push_back({ {x1, y1}, color, rotateUV(uvx1, uvy1) });
    vertex_data.push_back({ {x2, y1}, color, rotateUV(uvx1, uvy1) });
    vertex_data.push_back({ {x3, y1}, color, rotateUV(uvx2, uvy1) });

    vertex_data.push_back({ {x0, y2}, color, rotateUV(uvx0, uvy1) });
    vertex_data.push_back({ {x1, y2}, color, rotateUV(uvx1, uvy1) });
    vertex_data.push_back({ {x2, y2}, color, rotateUV(uvx1, uvy1) });
    vertex_data.push_back({ {x3, y2}, color, rotateUV(uvx2, uvy1) });

    vertex_data.push_back({ {x0, y3}, color, rotateUV(uvx0, uvy2) });
    vertex_data.push_back({ {x1, y3}, color, rotateUV(uvx1, uvy2) });
    vertex_data.push_back({ {x2, y3}, color, rotateUV(uvx1, uvy2) });
    vertex_data.push_back({ {x3, y3}, color, rotateUV(uvx2, uvy2) });
}

//--- SDL3 GPU batch backend -------------------------------------------------
// Static lifetime: pipelines/buffers live until
// shutdownGpu() (last Window teardown). Per-frame state (command buffer, pass,
// transfer buffer) is installed by beginGpuFrame().

static_assert(sizeof(RenderTarget::VertexData) == 20, "VertexData packing");

static bool ensureGpuResources(SDL_GPUDevice* device, SDL_GPUTextureFormat format)
{
    const SDL_GPUTextureFormat depth_format = gpu_target_stack.empty()
        ? SDL_GPU_TEXTUREFORMAT_INVALID : gpu_target_stack.back().depth_format;
    const SDL_GPUSampleCount sample_count = gpu_target_stack.empty()
        ? SDL_GPU_SAMPLECOUNT_1 : gpu_target_stack.back().sample_count;
    if (gpu_buffers_ready && gpu_pipeline_format == format
        && gpu_pipeline_depth_format == depth_format
        && gpu_pipeline_sample_count == sample_count && gpu_shaders_compiled)
        return true;

    if (!sp::gpu::initShaderCompiler())
        return false;

    if (!gpu_shaders_compiled)
    {
#ifdef SP_WITH_WEBGPU
        const char* const wgsl_textured_vert = ee_wgsl_lookup("batch_textured", true);
        const char* const wgsl_textured_frag = ee_wgsl_lookup("batch_textured", false);
        const char* const wgsl_color_vert = ee_wgsl_lookup("batch_color", true);
        const char* const wgsl_color_frag = ee_wgsl_lookup("batch_color", false);
        bool textured_ok = wgsl_textured_vert && wgsl_textured_frag
            ? sp::gpu::compileShaderStagesWGSL(device, "batch_textured",
                wgsl_textured_vert, wgsl_textured_frag,
                kSpv_batch_textured_vert, kSpv_batch_textured_vert_word_count,
                kSpv_batch_textured_frag, kSpv_batch_textured_frag_word_count, gpu_textured_stages)
            : sp::gpu::compileShaderStages(device, "batch_textured",
                kSpv_batch_textured_vert, kSpv_batch_textured_vert_word_count,
                kSpv_batch_textured_frag, kSpv_batch_textured_frag_word_count, gpu_textured_stages);
        if (!textured_ok)
            return false;
        bool color_ok = wgsl_color_vert && wgsl_color_frag
            ? sp::gpu::compileShaderStagesWGSL(device, "batch_color",
                wgsl_color_vert, wgsl_color_frag,
                kSpv_batch_color_vert, kSpv_batch_color_vert_word_count,
                kSpv_batch_color_frag, kSpv_batch_color_frag_word_count, gpu_color_stages)
            : sp::gpu::compileShaderStages(device, "batch_color",
                kSpv_batch_color_vert, kSpv_batch_color_vert_word_count,
                kSpv_batch_color_frag, kSpv_batch_color_frag_word_count, gpu_color_stages);
        if (!color_ok)
            return false;
#else
        if (!sp::gpu::compileShaderStages(device, "batch_textured",
                kSpv_batch_textured_vert, kSpv_batch_textured_vert_word_count,
                kSpv_batch_textured_frag, kSpv_batch_textured_frag_word_count, gpu_textured_stages))
            return false;
        if (!sp::gpu::compileShaderStages(device, "batch_color",
                kSpv_batch_color_vert, kSpv_batch_color_vert_word_count,
                kSpv_batch_color_frag, kSpv_batch_color_frag_word_count, gpu_color_stages))
            return false;
#endif
        gpu_shaders_compiled = true;
    }

    if (!gpu_buffers_ready)
    {
        SDL_GPUBufferCreateInfo vertex_info{};
        vertex_info.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        vertex_info.size = gpu_max_batch_verts * static_cast<Uint32>(sizeof(RenderTarget::VertexData));
        gpu_vertex_buffer = SDL_CreateGPUBuffer(device, &vertex_info);
        SDL_GPUBufferCreateInfo index_info{};
        index_info.usage = SDL_GPU_BUFFERUSAGE_INDEX;
        index_info.size = gpu_max_batch_indices * static_cast<Uint32>(sizeof(uint16_t));
        gpu_index_buffer = SDL_CreateGPUBuffer(device, &index_info);
        SDL_GPUTransferBufferCreateInfo transfer_info{};
        transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        // Largest single flush plus headroom; persists until shutdownGpu.
        transfer_info.size = 8 * 1024 * 1024;
        gpu_transfer_buffer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
        if (!gpu_vertex_buffer || !gpu_index_buffer || !gpu_transfer_buffer)
        {
            LOG(Error, "[sp-gpu] Batch buffer creation failed: ", SDL_GetError());
            return false;
        }
        gpu_buffers_ready = true;
    }

    if (gpu_pipeline_format != format || gpu_pipeline_depth_format != depth_format
        || gpu_pipeline_sample_count != sample_count)
    {
        releaseBatchPipelines(device);
        gpu_pipeline_format = format;
        gpu_pipeline_depth_format = depth_format;
        gpu_pipeline_sample_count = sample_count;
    }
    return true;
}

static SDL_GPUGraphicsPipeline* getBatchPipeline(SDL_GPUDevice* device, bool textured,
    GpuBatchBlend blend, GpuBatchTopology topology, SDL_GPUTextureFormat format)
{
    if (!ensureGpuResources(device, format))
        return nullptr;
    SDL_GPUGraphicsPipeline*& slot =
        gpu_pipelines[textured ? 0 : 1][static_cast<int>(blend)][static_cast<int>(topology)];
    if (slot)
        return slot;

    const sp::gpu::ShaderStages& stages = textured ? gpu_textured_stages : gpu_color_stages;

    SDL_GPUVertexBufferDescription buffer_desc{};
    buffer_desc.slot = 0;
    buffer_desc.pitch = static_cast<Uint32>(sizeof(RenderTarget::VertexData));
    buffer_desc.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    SDL_GPUVertexAttribute attributes[3]{};
    attributes[0].location = 0;
    attributes[0].buffer_slot = 0;
    attributes[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
    attributes[0].offset = 0;
    attributes[1].location = textured ? 2 : 1;
    attributes[1].buffer_slot = 0;
    attributes[1].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attributes[1].offset = 8;
    Uint32 attribute_count = 2;
    if (textured)
    {
        attributes[2].location = 1;
        attributes[2].buffer_slot = 0;
        attributes[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attributes[2].offset = 12;
        attribute_count = 3;
    }

    SDL_GPUColorTargetBlendState blend_state{};
    blend_state.enable_blend = true;
    blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
    blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    switch (blend)
    {
    case GpuBatchBlend::Add:
        blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        break;
    case GpuBatchBlend::Multiply:
        blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_DST_COLOR;
        blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_DST_ALPHA;
        blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        break;
    case GpuBatchBlend::Alpha:
    default:
        blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        break;
    }

    SDL_GPUColorTargetDescription color_target{};
    color_target.format = format;
    color_target.blend_state = blend_state;

    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = stages.vertex;
    info.fragment_shader = stages.fragment;
    info.vertex_input_state.num_vertex_buffers = 1;
    info.vertex_input_state.vertex_buffer_descriptions = &buffer_desc;
    info.vertex_input_state.num_vertex_attributes = attribute_count;
    info.vertex_input_state.vertex_attributes = attributes;
    switch (topology)
    {
    case GpuBatchTopology::Lines:
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_LINELIST;
        break;
    case GpuBatchTopology::Points:
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_POINTLIST;
        break;
    case GpuBatchTopology::Triangles:
    default:
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        break;
    }
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.enable_depth_clip = sp::gpu::depthClampDisabled();
    info.multisample_state.sample_count = gpu_target_stack.empty()
        ? SDL_GPU_SAMPLECOUNT_1 : gpu_target_stack.back().sample_count;
    info.target_info.num_color_targets = 1;
    info.target_info.color_target_descriptions = &color_target;
    if (gpu_pipeline_depth_format != SDL_GPU_TEXTUREFORMAT_INVALID)
    {
        info.target_info.has_depth_stencil_target = true;
        info.target_info.depth_stencil_format = gpu_pipeline_depth_format;
        info.depth_stencil_state.enable_depth_test = false;
        info.depth_stencil_state.enable_depth_write = false;
    }

    slot = SDL_CreateGPUGraphicsPipeline(device, &info);
    if (!slot)
        LOG(Error, "[sp-gpu] Batch pipeline creation failed: ", SDL_GetError());
    return slot;
}

// Upload one flushed batch (cycle) and draw it into the active pass.
// SDL forbids copy passes inside a render pass, so the pass is ended,
// uploads are recorded, and a fresh LOAD pass is begun (scissor re-applied).
static void drawGpuBatch(SDL_GPUDevice* device, SDL_GPUTexture* texture, SDL_GPUSampler* sampler,
    const std::vector<RenderTarget::VertexData>& data, const std::vector<uint16_t>& index,
    GpuBatchTopology topology, bool textured, glm::vec2 virtual_size)
{
    if (data.empty() || index.empty() || !gpu_commands || !texture || !sampler)
        return;
    // Defensive: the GPU vertex buffer is gpu_max_batch_verts entries. A missed
    // flush must not overrun it.
    if (data.size() > gpu_max_batch_verts || index.size() > gpu_max_batch_indices)
    {
        LOG(Error, "[sp-gpu] Oversized 2D batch dropped (", data.size(), " verts, ",
            index.size(), " indices).");
        return;
    }
    if (gpu_target_stack.empty() || !gpu_target_stack.back().color)
        return;
    SDL_GPUTextureFormat format = gpu_target_stack.back().format;
    SDL_GPUGraphicsPipeline* pipeline =
        getBatchPipeline(device, textured, gpu_blend, topology, format);
    if (!pipeline)
        return;
    LOG(Debug, "[sp-gpu] batch draw textured=", textured ? 1 : 0,
        " texture=", texture ? 1 : 0, " sampler=", sampler ? 1 : 0,
        " verts=", data.size());

    uint32_t vertex_bytes = static_cast<uint32_t>(data.size() * sizeof(RenderTarget::VertexData));
    uint32_t index_bytes = static_cast<uint32_t>(index.size() * sizeof(uint16_t));

    if (gpu_pass)
    {
        SDL_EndGPURenderPass(gpu_pass);
        gpu_pass = nullptr;
    }
    uint8_t* mapped = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, gpu_transfer_buffer, true));
    if (!mapped)
    {
        LOG(Error, "[sp-gpu] Batch transfer map failed: ", SDL_GetError());
        return;
    }
    std::memcpy(mapped, data.data(), vertex_bytes);
    std::memcpy(mapped + vertex_bytes, index.data(), index_bytes);
    SDL_UnmapGPUTransferBuffer(device, gpu_transfer_buffer);

    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(gpu_commands);
    SDL_GPUTransferBufferLocation vertex_source{};
    vertex_source.transfer_buffer = gpu_transfer_buffer;
    SDL_GPUBufferRegion vertex_dest{};
    vertex_dest.buffer = gpu_vertex_buffer;
    vertex_dest.size = vertex_bytes;
    SDL_UploadToGPUBuffer(copy_pass, &vertex_source, &vertex_dest, true);
    SDL_GPUTransferBufferLocation index_source{};
    index_source.transfer_buffer = gpu_transfer_buffer;
    index_source.offset = vertex_bytes;
    SDL_GPUBufferRegion index_dest{};
    index_dest.buffer = gpu_index_buffer;
    index_dest.size = index_bytes;
    SDL_UploadToGPUBuffer(copy_pass, &index_source, &index_dest, true);
    SDL_EndGPUCopyPass(copy_pass);

    gpu_pass = RenderTarget::resumeGpuPass();
    if (!gpu_pass)
        return;

    sp::gpu::BatchVertexUniforms uniforms;
#ifdef SP_WITH_WEBGPU
    // WebGPU's NDC Y direction is opposite to the native backends SDL wraps;
    // without this the entire 2D GUI is presented vertically mirrored.
    uniforms.proj = {2.0f / virtual_size.x, 2.0f / virtual_size.y, -1.0f, -1.0f};
#else
    uniforms.proj = {2.0f / virtual_size.x, -2.0f / virtual_size.y, -1.0f, 1.0f};
#endif
    SDL_PushGPUVertexUniformData(gpu_commands, 0, &uniforms, sizeof(uniforms));

    // SDL's WebGPU backend clears sampler bindings when a graphics pipeline is
    // bound. Bind the pipeline before the samplers on every backend so the
    // WebGPU fragment group 2 exists at draw time.
    SDL_BindGPUGraphicsPipeline(gpu_pass, pipeline);

    SDL_GPUTextureSamplerBinding sampler_bindings[2]{};
    sampler_bindings[0] = {texture, sampler};
    if (textured)
    {
        SDL_GPUTexture* mask = circular_clip_stack.empty()
            ? texture : (gpu_radar_cutoff_texture ? gpu_radar_cutoff_texture : texture);
        sampler_bindings[1] = {mask, circular_clip_stack.empty()
            ? sampler : sp::gpu::linearClampSampler(device)};
        SDL_BindGPUFragmentSamplers(gpu_pass, 0, sampler_bindings, 2);
    }
    else
    {
        sampler_bindings[0] = {
            circular_clip_stack.empty() || !gpu_radar_cutoff_texture
                ? texture : gpu_radar_cutoff_texture,
            circular_clip_stack.empty() || !gpu_radar_cutoff_texture
                ? sampler : sp::gpu::linearClampSampler(device)};
        SDL_BindGPUFragmentSamplers(gpu_pass, 0, sampler_bindings, 1);
    }
    SDL_GPUBufferBinding vertex_binding{gpu_vertex_buffer, 0};
    SDL_BindGPUVertexBuffers(gpu_pass, 0, &vertex_binding, 1);
    SDL_GPUBufferBinding index_binding{gpu_index_buffer, 0};
    SDL_BindGPUIndexBuffer(gpu_pass, &index_binding, SDL_GPU_INDEXELEMENTSIZE_16BIT);
    glm::vec4 circle_clip{0.0f};
    if (!circular_clip_stack.empty())
    {
        circle_clip = glm::vec4(circular_clip_stack.back().center,
            circular_clip_stack.back().radius,
            gpu_radar_cutoff_texture ? 1.0f : -1.0f);
    }
    SDL_PushGPUFragmentUniformData(gpu_commands, 0, &circle_clip, sizeof(circle_clip));
    SDL_DrawGPUIndexedPrimitives(gpu_pass, static_cast<Uint32>(index.size()), 1, 0, 0, 0);
}

// Resolve the SDL texture + sampler for a batch flush. Mirrors the GL
// texture-unit-0 binding (atlas repeat, BasicTexture flags).
static bool resolveGpuTexture(SDL_GPUDevice* device, sp::Texture* texture,
    SDL_GPUTexture*& out_texture, SDL_GPUSampler*& out_sampler)
{
    if (texture == atlas_texture)
    {
        out_texture = atlas_texture->getGpuTexture(device);
        if (!out_texture)
            return false;
        out_sampler = atlas_texture->isSmooth()
            ? sp::gpu::linearRepeatSampler(device)
            : sp::gpu::nearestRepeatSampler(device);
        return out_sampler != nullptr;
    }
    if (auto basic = dynamic_cast<sp::BasicTexture*>(texture))
    {
        out_texture = basic->getGpuTexture();
        if (!out_texture)
        {
            LOG(Warning, "[sp-gpu] BasicTexture has no GPU mirror; skipping batch.");
            return false;
        }
        out_sampler = basic->getGpuSampler();
        return out_sampler != nullptr;
    }
    if (auto reference = dynamic_cast<sp::GpuTextureReference*>(texture))
    {
        out_texture = reference->getGpuTexture();
        out_sampler = sp::gpu::linearClampSampler(device);
        return out_texture && out_sampler;
    }
    LOG(Warning, "[sp-gpu] Unsupported texture type in 2D batch; skipping.");
    return false;
}
static void drawGpuBatchChunked(SDL_GPUDevice* device, SDL_GPUTexture* texture, SDL_GPUSampler* sampler,
    const std::vector<RenderTarget::VertexData>& data, const std::vector<uint16_t>& index,
    GpuBatchTopology topology, bool textured, glm::vec2 virtual_size)
{
    if (index.size() <= gpu_max_batch_indices)
    {
        drawGpuBatch(device, texture, sampler, data, index, topology, textured, virtual_size);
        return;
    }

    // The GPU index buffer is 16-bit / gpu_max_batch_indices entries. A batch
    // that grew past that (some flush paths only bound the vertex count) would
    // read out of bounds and can hang the driver. Split by whole primitives;
    // indices remain absolute into the shared vertex buffer.
    const size_t stride = topology == GpuBatchTopology::Lines ? 2U : 3U;
    const size_t chunk = gpu_max_batch_indices - (gpu_max_batch_indices % stride);
    std::vector<uint16_t> sub_index;
    for (size_t start = 0; start < index.size(); start += chunk)
    {
        const size_t count = std::min(chunk, index.size() - start);
        sub_index.assign(index.begin() + start, index.begin() + start + count);
        drawGpuBatch(device, texture, sampler, data, sub_index, topology, textured, virtual_size);
    }
}

void RenderTarget::finish()
{
    finish(batch_texture ? batch_texture : atlas_texture);
}

void RenderTarget::bindTextureBatch(sp::Texture* texture)
{
    if (!texture)
        texture = atlas_texture;
    if (batch_texture == texture)
        return;
    if (batch_texture)
        finish(batch_texture);
    batch_texture = texture;
}

void RenderTarget::applyBuffer(sp::Texture* texture, std::vector<VertexData> &data, std::vector<uint16_t> &index, int mode)
{
    if (data.empty())
        return;
    SDL_GPUDevice* device = sp::gpu::getDevice();
    SDL_GPUTexture* gpu_texture = nullptr;
    SDL_GPUSampler* sampler = nullptr;
    if (!resolveGpuTexture(device, texture, gpu_texture, sampler))
    {
        data.clear();
        index.clear();
        return;
    }
    if (mode == 2)
    {
        // GPU point-list rasterization is driver-dependent (point size and
        // coverage vary). Expand each point to a one-physical-pixel quad
        // for stable radar sector dots and debug points across Metal/D3D/Vulkan.
        const float half_width = physical_size.x > 0
            ? 0.5f * virtual_size.x / static_cast<float>(physical_size.x) : 0.5f;
        const float half_height = physical_size.y > 0
            ? 0.5f * virtual_size.y / static_cast<float>(physical_size.y) : 0.5f;
        constexpr size_t max_points_by_index = gpu_max_batch_indices / 6U;
        constexpr size_t max_points_by_vertex = (std::numeric_limits<uint16_t>::max() + 1U) / 4U;
        constexpr size_t max_points_per_batch = std::min(max_points_by_index, max_points_by_vertex);
        for (size_t start = 0; start < data.size(); start += max_points_per_batch)
        {
            const size_t count = std::min(max_points_per_batch, data.size() - start);
            std::vector<VertexData> point_quads;
            std::vector<uint16_t> point_indices;
            point_quads.reserve(count * 4);
            point_indices.reserve(count * 6);
            for (size_t n = 0; n < count; n++)
            {
                const auto& point = data[start + n];
                const uint16_t base = static_cast<uint16_t>(n * 4U);
                point_quads.push_back({point.position + glm::vec2{-half_width, -half_height}, point.color, point.uv});
                point_quads.push_back({point.position + glm::vec2{-half_width, half_height}, point.color, point.uv});
                point_quads.push_back({point.position + glm::vec2{half_width, -half_height}, point.color, point.uv});
                point_quads.push_back({point.position + glm::vec2{half_width, half_height}, point.color, point.uv});
                point_indices.insert(point_indices.end(), {
                    base, static_cast<uint16_t>(base + 1), static_cast<uint16_t>(base + 2),
                    static_cast<uint16_t>(base + 1), static_cast<uint16_t>(base + 3), static_cast<uint16_t>(base + 2)});
            }
            drawGpuBatchChunked(device, gpu_texture, sampler, point_quads, point_indices,
                GpuBatchTopology::Triangles, true, virtual_size);
        }
    }
    else
    {
        GpuBatchTopology topology = mode == 1
            ? GpuBatchTopology::Lines : GpuBatchTopology::Triangles;
        drawGpuBatchChunked(device, gpu_texture, sampler, data, index, topology, true, virtual_size);
    }
    data.clear();
    index.clear();
}

void RenderTarget::finish(sp::Texture* texture)
{
    if (!texture)
        texture = atlas_texture;
    applyBuffer(texture, vertex_data, index_data, 0);
    applyBuffer(texture, lines_vertex_data, lines_index_data, 1);
    applyBuffer(texture, points_vertex_data, points_index_data, 2);

    // Draw quad-based wide lines
    if (quad_lines_vertex_data.size())
    {
        // Color-only pipeline; same current blend mode, no texture needed.
        // A 1x1 sampler binding is still required by SDL, so bind the atlas.
        SDL_GPUDevice* device = sp::gpu::getDevice();
        SDL_GPUTexture* gpu_texture = nullptr;
        SDL_GPUSampler* sampler = nullptr;
        if (resolveGpuTexture(device, atlas_texture, gpu_texture, sampler))
            drawGpuBatchChunked(device, gpu_texture, sampler,
                quad_lines_vertex_data, quad_lines_index_data,
                GpuBatchTopology::Triangles, false, virtual_size);
        quad_lines_vertex_data.clear();
        quad_lines_index_data.clear();
    }

    batch_texture = texture;
}

glm::vec2 RenderTarget::getVirtualSize()
{
    return virtual_size;
}

glm::ivec2 RenderTarget::getPhysicalSize()
{
    return physical_size;
}

glm::ivec2 RenderTarget::virtualToPixelPosition(glm::vec2 virtual_position)
{
    return {virtual_position.x * physical_size.x / virtual_size.x, virtual_position.y * physical_size.y / virtual_size.y};
}

void RenderTarget::pushClipRegion(sp::Rect virtual_rect)
{
    // Flush geometry
    finish();

    glm::ivec2 px_min = virtualToPixelPosition(virtual_rect.position);
    glm::ivec2 px_max = virtualToPixelPosition(virtual_rect.position + virtual_rect.size);
    int px = px_min.x;
    int py = px_min.y;
    int pw = std::max(0, px_max.x - px_min.x);
    int ph = std::max(0, px_max.y - px_min.y);

    // Keep the top-down origin SDL expects.
    std::array<int, 4> new_rect = {px, py, pw, ph};

    // If nested, intersect this rect with the previous rect in the stack.
    // Newly stacked rects shouldn't expand the active clipping region.
    if (!clip_region_stack.empty())
    {
        const auto& prev = clip_region_stack.back();
        int ix = std::max(new_rect[0], prev[0]);
        int iy = std::max(new_rect[1], prev[1]);
        int ix2 = std::min(new_rect[0] + new_rect[2], prev[0] + prev[2]);
        int iy2 = std::min(new_rect[1] + new_rect[3], prev[1] + prev[3]);
        new_rect[0] = ix;
        new_rect[1] = iy;
        new_rect[2] = std::max(0, ix2 - ix);
        new_rect[3] = std::max(0, iy2 - iy);
    }

    // Clip the render to the clip region.
    clip_region_stack.push_back(new_rect);
    if (gpu_pass)
    {
        SDL_Rect scissor{
            new_rect[0], new_rect[1], new_rect[2], new_rect[3]};
        SDL_SetGPUScissor(gpu_pass, &scissor);
    }
}

void RenderTarget::popClipRegion()
{
    // Flush geometry
    finish();

    // Pop the top clip region.
    if (!clip_region_stack.empty()) clip_region_stack.pop_back();

    // If that was the last rect, or there weren't any, stop clipping.
    // Otherwise, clip to the back rect.
    // (SDL has no scissor disable; restore the full target instead.)
    if (gpu_pass)
    {
        const auto& top_target = gpu_target_stack.back();
        SDL_Rect scissor{0, 0, top_target.size.x, top_target.size.y};
        if (!clip_region_stack.empty())
        {
            const auto& top = clip_region_stack.back();
            scissor = SDL_Rect{top[0], top[1], top[2], top[3]};
        }
        SDL_SetGPUScissor(gpu_pass, &scissor);
    }
}

void RenderTarget::pushCircularClip(glm::vec2 virtual_center, float virtual_radius)
{
    finish();
    if (auto* device = sp::gpu::getDevice())
        ensureRadarCutoffTexture(device);
    circular_clip_stack.push_back({virtual_center, std::max(0.0f, virtual_radius)});
}

void RenderTarget::popCircularClip()
{
    finish();
    if (!circular_clip_stack.empty())
        circular_clip_stack.pop_back();
}

glm::ivec2 RenderTarget::getTextureSize(std::string_view texture)
{
    return getTextureInfo(texture).size;
}

void RenderTarget::pushGpuTarget(SDL_GPUTexture* color, SDL_GPUTexture* depth,
    glm::ivec2 size, unsigned int format, unsigned int depth_format, unsigned int sample_count,
    SDL_GPUTexture* resolve_texture)
{
    GpuTargetEntry entry;
    entry.color = color;
    entry.depth = depth;
    entry.resolve = resolve_texture;
    entry.size = size;
    entry.format = static_cast<SDL_GPUTextureFormat>(format);
    entry.depth_format = static_cast<SDL_GPUTextureFormat>(depth_format);
    entry.sample_count = static_cast<SDL_GPUSampleCount>(sample_count);
    // Clip rects and the viewport belong to the target that was active before
    // this one. Keeping them would clip an offscreen render (such as a model
    // preview inside a scroll container) to main-target coordinates.
    entry.saved_clip_region_stack = std::move(clip_region_stack);
    clip_region_stack.clear();
    entry.saved_viewport = gpu_viewport;
    gpu_viewport = glm::ivec4{0};
    gpu_target_stack.push_back(std::move(entry));
}

void RenderTarget::popGpuTarget()
{
    if (!gpu_target_stack.empty())
    {
        clip_region_stack = std::move(gpu_target_stack.back().saved_clip_region_stack);
        gpu_viewport = gpu_target_stack.back().saved_viewport;
        gpu_target_stack.pop_back();
    }
}

bool RenderTarget::beginGpuFrame(SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass)
{
    SDL_GPUDevice* device = sp::gpu::getDevice();
    if (!device || !commands || !pass || gpu_target_stack.empty())
        return false;
    if (!ensureGpuResources(device, gpu_target_stack.back().format))
        return false;
    if (!gpu_commands)
        sp::gpu::beginDynamicUploadFrame();
    gpu_commands = commands;
    gpu_pass = pass;
    // Full-target viewport + scissor until 3D/clip code narrows them.
    gpu_viewport = glm::ivec4{0};
    applyGpuViewportAndScissor();
    return true;
}

bool RenderTarget::beginGpuDirectPass(SDL_GPUCommandBuffer* commands,
    SDL_GPURenderPass* pass)
{
    if (!commands || !pass || gpu_target_stack.empty())
        return false;
    gpu_commands = commands;
    gpu_pass = pass;
    gpu_viewport = glm::ivec4{0};
    applyGpuViewportAndScissor();
    return true;
}

void RenderTarget::endGpuFrame()
{
    // Flush any pending batches into the pass, then close it. Draws may have
    // re-begun the pass (uploads split passes), so the current pass - not the
    // caller's original - is ended here. The transfer buffer persists for the
    // next frame (freed by shutdownGpu).
    finish();
    endGpuPass();
    // Nested offscreen/post passes reuse the window's command buffer; only
    // the outermost target detaches it.
    if (gpu_target_stack.size() <= 1)
        gpu_commands = nullptr;
}

void RenderTarget::endGpuPass()
{
    if (gpu_pass)
    {
        SDL_EndGPURenderPass(gpu_pass);
        gpu_pass = nullptr;
    }
}

SDL_GPURenderPass* RenderTarget::resumeGpuPass()
{
    SDL_GPUDevice* device = sp::gpu::getDevice();
    if (!device || !gpu_commands || gpu_pass || gpu_target_stack.empty())
        return gpu_pass;
    const auto& top = gpu_target_stack.back();
    SDL_GPUColorTargetInfo color{};
    color.texture = top.color;
    color.load_op = SDL_GPU_LOADOP_LOAD;
    color.store_op = top.resolve ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_STORE;
    color.resolve_texture = top.resolve;
    if (top.depth)
    {
        SDL_GPUDepthStencilTargetInfo depth{};
        depth.texture = top.depth;
        depth.load_op = SDL_GPU_LOADOP_LOAD;
        depth.store_op = SDL_GPU_STOREOP_STORE;
        depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        gpu_pass = SDL_BeginGPURenderPass(gpu_commands, &color, 1, &depth);
    }
    else
    {
        gpu_pass = SDL_BeginGPURenderPass(gpu_commands, &color, 1, nullptr);
    }
    if (!gpu_pass)
    {
        LOG(Error, "[sp-gpu] Render pass resume failed: ", SDL_GetError());
        return nullptr;
    }
    applyGpuViewportAndScissor();
    return gpu_pass;
}

void RenderTarget::setGpuViewport(int x, int y, int w, int h)
{
    gpu_viewport = glm::ivec4{x, y, w, h};
    applyGpuViewportAndScissor();
}

void RenderTarget::clearGpuDepthRect(int x, int y, int w, int h)
{
    if (!gpu_commands || gpu_target_stack.empty() || !gpu_target_stack.back().depth)
        return;
    endGpuPass();
    const auto& top = gpu_target_stack.back();
    SDL_GPUColorTargetInfo color{};
    color.texture = top.color;
    color.load_op = SDL_GPU_LOADOP_LOAD;
    color.store_op = top.resolve ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_STORE;
    color.resolve_texture = top.resolve;
    SDL_GPUDepthStencilTargetInfo depth{};
    depth.texture = top.depth;
    depth.clear_depth = sp::gpu::depthClearValue(static_cast<unsigned int>(top.depth_format));
    depth.load_op = SDL_GPU_LOADOP_CLEAR;
    depth.store_op = SDL_GPU_STOREOP_STORE;
    depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    gpu_pass = SDL_BeginGPURenderPass(gpu_commands, &color, 1, &depth);
    if (!gpu_pass)
        return;
    SDL_Rect rect{x, y, w, h};
    SDL_SetGPUScissor(gpu_pass, &rect);
    SDL_GPUViewport viewport{static_cast<float>(x), static_cast<float>(y),
        static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    SDL_SetGPUViewport(gpu_pass, &viewport);
    endGpuPass();
    resumeGpuPass();
}

void RenderTarget::clearGpuColorDepthRect(int x, int y, int w, int h, glm::u8vec4 clear_color)
{
    if (!gpu_commands || gpu_target_stack.empty() || !gpu_target_stack.back().depth)
        return;
    endGpuPass();
    const auto& top = gpu_target_stack.back();
    SDL_GPUColorTargetInfo color{};
    color.texture = top.color;
    color.clear_color = {clear_color.r / 255.0f, clear_color.g / 255.0f,
        clear_color.b / 255.0f, clear_color.a / 255.0f};
    color.load_op = SDL_GPU_LOADOP_CLEAR;
    color.store_op = top.resolve ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_STORE;
    color.resolve_texture = top.resolve;
    SDL_GPUDepthStencilTargetInfo depth{};
    depth.texture = top.depth;
    depth.clear_depth = sp::gpu::depthClearValue(static_cast<unsigned int>(top.depth_format));
    depth.load_op = SDL_GPU_LOADOP_CLEAR;
    depth.store_op = SDL_GPU_STOREOP_STORE;
    depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    gpu_pass = SDL_BeginGPURenderPass(gpu_commands, &color, 1, &depth);
    if (!gpu_pass)
        return;
    SDL_Rect rect{x, y, w, h};
    SDL_SetGPUScissor(gpu_pass, &rect);
    SDL_GPUViewport viewport{static_cast<float>(x), static_cast<float>(y),
        static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    SDL_SetGPUViewport(gpu_pass, &viewport);
    endGpuPass();
    resumeGpuPass();
}

SDL_GPUCommandBuffer* RenderTarget::getGpuCommands()
{
    return gpu_commands;
}

SDL_GPURenderPass* RenderTarget::getGpuPass()
{
    return gpu_pass;
}

SDL_GPUTexture* RenderTarget::getGpuTargetTexture()
{
    if (gpu_target_stack.empty())
        return nullptr;
    return gpu_target_stack.back().color;
}

SDL_GPUTexture* RenderTarget::getGpuDepthTexture()
{
    if (gpu_target_stack.empty())
        return nullptr;
    return gpu_target_stack.back().depth;
}

glm::ivec2 RenderTarget::getGpuTargetSize()
{
    if (gpu_target_stack.empty())
        return glm::ivec2{0};
    return gpu_target_stack.back().size;
}

glm::ivec4 RenderTarget::getGpuViewport()
{
    return gpu_viewport;
}

unsigned int RenderTarget::getGpuTargetFormat()
{
    if (gpu_target_stack.empty())
        return 0;
    return static_cast<unsigned int>(gpu_target_stack.back().format);
}

unsigned int RenderTarget::getGpuDepthFormat()
{
    if (gpu_target_stack.empty())
        return 0;
    return static_cast<unsigned int>(gpu_target_stack.back().depth_format);
}

unsigned int RenderTarget::getGpuSampleCount()
{
    if (gpu_target_stack.empty())
        return SDL_GPU_SAMPLECOUNT_1;
    return static_cast<unsigned int>(gpu_target_stack.back().sample_count);
}

void RenderTarget::applyGpuViewportAndScissor()
{
    if (!gpu_pass || gpu_target_stack.empty())
        return;
    const auto& top = gpu_target_stack.back();
    SDL_GPUViewport viewport{
        static_cast<float>(gpu_viewport.z > 0 ? gpu_viewport.x : 0),
        static_cast<float>(gpu_viewport.z > 0 ? gpu_viewport.y : 0),
        static_cast<float>(gpu_viewport.z > 0 ? gpu_viewport.z : top.size.x),
        static_cast<float>(gpu_viewport.z > 0 ? gpu_viewport.w : top.size.y),
        0.0f, 1.0f};
    SDL_SetGPUViewport(gpu_pass, &viewport);
    SDL_Rect scissor{0, 0, top.size.x, top.size.y};
    if (!clip_region_stack.empty())
    {
        const auto& clip = clip_region_stack.back();
        scissor = SDL_Rect{clip[0], clip[1], clip[2], clip[3]};
    }
    SDL_SetGPUScissor(gpu_pass, &scissor);
}

void RenderTarget::shutdownGpu(SDL_GPUDevice* device)
{
    if (!device)
        return;
    releaseBatchPipelines(device);
    if (gpu_transfer_buffer)
    {
        SDL_ReleaseGPUTransferBuffer(device, gpu_transfer_buffer);
        gpu_transfer_buffer = nullptr;
    }
    if (gpu_vertex_buffer)
    {
        SDL_ReleaseGPUBuffer(device, gpu_vertex_buffer);
        gpu_vertex_buffer = nullptr;
    }
    if (gpu_index_buffer)
    {
        SDL_ReleaseGPUBuffer(device, gpu_index_buffer);
        gpu_index_buffer = nullptr;
    }
    if (gpu_shaders_compiled)
    {
        sp::gpu::releaseShaderStages(device, gpu_textured_stages);
        sp::gpu::releaseShaderStages(device, gpu_color_stages);
        gpu_shaders_compiled = false;
    }
    if (gpu_radar_cutoff_texture)
    {
        SDL_ReleaseGPUTexture(device, gpu_radar_cutoff_texture);
        gpu_radar_cutoff_texture = nullptr;
    }
    sp::gpu::releaseSamplers(device);
    gpu_buffers_ready = false;
    gpu_commands = nullptr;
    gpu_pass = nullptr;
    gpu_target_stack.clear();
    gpu_viewport = glm::ivec4{0};
    clip_region_stack.clear();
    circular_clip_stack.clear();
}

}
