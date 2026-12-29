#pragma once

#include <glm/vec2.hpp>
#include <glm/vec4.hpp>
#include <glm/gtc/type_precision.hpp>
#include <string_view>
#include <vector>
#include "nonCopyable.h"
#include "rect.h"
#include "graphics/font.h"
#include "graphics/alignment.h"


class Window;
struct SDL_GPUCommandBuffer;
struct SDL_GPURenderPass;
struct SDL_GPUDevice;
struct SDL_GPUTexture;
namespace sp {
class Texture;

class RenderTarget : sp::NonCopyable
{
public:
    // Public (not just Window) so offscreen targets can be rendered headless
    // in tests; sizing semantics are unchanged.
    RenderTarget(glm::vec2 virtual_size, glm::ivec2 physical_size);
private:
    void finish(sp::Texture* texture);
    void bindTextureBatch(sp::Texture* texture);

    friend class ::Window;
public:
    enum class AtlasSizeMode {
        Automatic,
        Force2K,
        Force4K
    };
    static void setAtlasSizeMode(AtlasSizeMode mode);
    static AtlasSizeMode getAtlasSizeMode();
    static bool is4KAtlasSupported();
    static sp::Texture* getAtlasTexture();
    static glm::ivec2 getAtlasTextureSize();
    static float getAtlasUsageRate();
    void drawAtlasTexture(sp::Rect rect);

    static void setDefaultFont(sp::Font* font);
    static sp::Font* getDefaultFont();
    static int getFontPixelSize();

    void drawSprite(std::string_view texture, glm::vec2 center, float size, glm::u8vec4 color={255,255,255,255});
    void drawSpriteClipped(std::string_view texture, glm::vec2 center, float size, sp::Rect clip_rect, glm::u8vec4 color={255,255,255,255});
    void drawRotatedSprite(std::string_view texture, glm::vec2 center, float size, float rotation, glm::u8vec4 color={255,255,255,255});
    void drawRotatedSpriteBlendAdd(std::string_view texture, glm::vec2 center, float size, float rotation);

    // Line drawing mode preference
    enum class LineDrawingMode {
        Quad,
        GL
    };
    static void setLineDrawingMode(LineDrawingMode mode);
    static LineDrawingMode getLineDrawingMode();

    // Quad-based line drawing
    // Width is in screen-space pixels
    void drawLine(glm::vec2 start, glm::vec2 end, float width, glm::u8vec4 color);
    void drawLine(glm::vec2 start, glm::vec2 end, float width, glm::u8vec4 start_color, glm::u8vec4 end_color);
    void drawLine(const std::vector<glm::vec2>& points, float width, glm::u8vec4 color);
    void drawLineBlendAdd(glm::vec2 start, glm::vec2 end, float width, glm::u8vec4 color);
    void drawLineBlendAdd(const std::vector<glm::vec2>& points, float width, glm::u8vec4 color);
    void drawRectColorMultiply(const sp::Rect& rect, glm::u8vec4 color);
    // Circle point_count=0 uses automatic calculation based on points per pixel
    void drawCircleOutline(glm::vec2 center, float radius, float thickness, glm::u8vec4 color, size_t point_count = 0);
    void fillCircle(glm::vec2 center, float radius, glm::u8vec4 color, size_t point_count = 0);
    void drawTiled(const sp::Rect& rect, std::string_view texture, glm::vec2 offset={0,0});
    void drawRectOutline(const sp::Rect& rect, float width, glm::u8vec4 color);
    void fillRect(const sp::Rect& rect, glm::u8vec4 color);
    void drawPoint(glm::vec2 position, glm::u8vec4 color);
    void drawTriangleStrip(const std::initializer_list<glm::vec2>& points, glm::u8vec4 color);
    void drawTriangleStrip(const std::vector<glm::vec2>& points, glm::u8vec4 color);
    // Draw a triangle strip with a texture applied using a vector of UVs.
    void drawTexturedTriangleStrip(std::string_view texture, const std::vector<glm::vec2>& points, const std::vector<glm::vec2>& uvs, glm::u8vec4 color={255,255,255,255});
    void drawTriangles(const std::vector<glm::vec2>& points, const std::vector<uint16_t>& indices, glm::u8vec4 color);

    // Line-list primitive drawing (1px lines via the SDL3 GPU line topology; no portable line width support)
    void drawGLLine(glm::vec2 start, glm::vec2 end, glm::u8vec4 color);
    void drawGLLine(glm::vec2 start, glm::vec2 end, glm::u8vec4 start_color, glm::u8vec4 end_color);
    void drawGLLine(const std::initializer_list<glm::vec2>& points, glm::u8vec4 color);
    void drawGLLine(const std::vector<glm::vec2>& points, glm::u8vec4 color);
    void drawGLLineBlendAdd(const std::vector<glm::vec2>& points, glm::u8vec4 color);
    void drawGLCircleOutline(glm::vec2 center, float radius, float thickness, glm::u8vec4 color, size_t point_count = 0);
    void drawGLRectOutline(const sp::Rect& rect, glm::u8vec4 color);

    void drawTexturedQuad(std::string_view texture,
        glm::vec2 p0, glm::vec2 p1, glm::vec2 p2, glm::vec2 p3,
        glm::vec2 uv0, glm::vec2 uv1, glm::vec2 uv2, glm::vec2 uv3,
        glm::u8vec4 color);

    /*!
     * Draw a certain text on the screen with horizontal orientation.
     * \param rect Area to draw in
     * \param align Alighment of text.
     * \param text_size Size of the text
     * \param color Color of text
     */
    void drawText(sp::Rect rect, std::string_view text, Alignment align = Alignment::TopLeft, float text_size = 30, sp::Font* font = nullptr, glm::u8vec4 color={255,255,255,255}, int flags=0);
    void drawText(sp::Rect rect, const sp::Font::PreparedFontString& prepared, int flags=0);
    void drawRotatedText(glm::vec2 center, float rotation, std::string_view text, float font_size, sp::Font* font, glm::u8vec4 color);

    void drawStretched(sp::Rect rect, std::string_view texture, glm::u8vec4 color={255,255,255,255});
    void drawStretchedH(sp::Rect rect, std::string_view texture, glm::u8vec4 color={255,255,255,255});
    void drawStretchedV(sp::Rect rect, std::string_view texture, glm::u8vec4 color={255,255,255,255});
    enum class StretchedRotation
    {
        Rotate0,
        Rotate90,
        Rotate180,
        Rotate270
    };
    void drawStretchedHV(sp::Rect rect, float corner_size, std::string_view texture, glm::u8vec4 color={255,255,255,255}, StretchedRotation rotation=StretchedRotation::Rotate0);
    void drawStretchedHVClipped(sp::Rect rect, sp::Rect clip_rect, float corner_size, std::string_view texture, glm::u8vec4 color={255,255,255,255}, StretchedRotation rotation=StretchedRotation::Rotate0);

    void finish();

    // SDL3 GPU frame plumbing (Phases 4-5). Window::render pushes the scene
    // target, begins a pass and the frame around render_chain->render();
    // finish()/pushClipRegion()/popClipRegion() target the active pass.
    // PostProcessor suspends to an offscreen target via the same stack.
    // The SDL3 GPU backend is always enabled.
    static void pushGpuTarget(struct SDL_GPUTexture* color, struct SDL_GPUTexture* depth,
        glm::ivec2 size, unsigned int format, unsigned int depth_format,
        unsigned int sample_count = 0, struct SDL_GPUTexture* resolve_texture = nullptr);
    static void popGpuTarget();
    bool beginGpuFrame(struct SDL_GPUCommandBuffer* commands, struct SDL_GPURenderPass* pass);
    // Install an already-started pass for direct GPU draws only. Unlike
    // beginGpuFrame this does not reconfigure 2D batch pipelines.
    static bool beginGpuDirectPass(struct SDL_GPUCommandBuffer* commands,
        struct SDL_GPURenderPass* pass);
    void endGpuFrame();
    // End the active pass without closing the frame (uploads split passes).
    static void endGpuPass();
    // Re-begin a LOAD pass on the stack-top target (restores viewport+scissor).
    static struct SDL_GPURenderPass* resumeGpuPass();
    // Viewport in target pixels (top-down). Reset to full target by beginGpuFrame.
    static void setGpuViewport(int x, int y, int w, int h);
    static void clearGpuDepthRect(int x, int y, int w, int h);
    static void clearGpuColorDepthRect(int x, int y, int w, int h, glm::u8vec4 color);
    static struct SDL_GPUCommandBuffer* getGpuCommands();
    static struct SDL_GPURenderPass* getGpuPass();
    static struct SDL_GPUTexture* getGpuTargetTexture();
    static struct SDL_GPUTexture* getGpuDepthTexture();
    static glm::ivec2 getGpuTargetSize();
    static glm::ivec4 getGpuViewport();
    static unsigned int getGpuTargetFormat();
    static unsigned int getGpuDepthFormat();
    static unsigned int getGpuSampleCount();
    static void shutdownGpu(struct SDL_GPUDevice* device);
private:
    static void applyGpuViewportAndScissor();
public:

    // Functions for using rect masks with the GPU scissor to clip a render.

    // Stack nested rects to determine the clip region's bounds.
    void pushClipRegion(sp::Rect virtual_rect);
    // Remove a nested rect from the clip region.
    void popClipRegion();
    // GPU-only per-fragment circular clip in virtual coordinates. Unlike an
    // overlay mask, this leaves the pixels outside the circle untouched.
    void pushCircularClip(glm::vec2 virtual_center, float virtual_radius);
    void popCircularClip();

    struct VertexData
    {
        glm::vec2 position;
        glm::u8vec4 color;
        glm::vec2 uv;
    };

    void applyBuffer(sp::Texture* texture, std::vector<VertexData> &data, std::vector<uint16_t> &index, int mode);

    glm::vec2 getVirtualSize();
    glm::ivec2 getPhysicalSize(); //Size in pixels
    glm::ivec2 virtualToPixelPosition(glm::vec2);
    static glm::ivec2 getTextureSize(std::string_view texture);

private:
    glm::vec2 virtual_size;
    glm::ivec2 physical_size;
};

}
