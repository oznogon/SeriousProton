#pragma once

#include "P.h"
#include "Renderable.h"

#include <SDL3/SDL.h>
class Window : public virtual PObject
{
public:
    enum class Mode {
        Window,
        Fullscreen,
        ExclusiveFullscreen
    };
    Window(glm::vec2 virtual_size, Mode mode, RenderChain* chain, int fsaa = 0, bool vsync = true);
    virtual ~Window();

    glm::vec2 getVirtualSize() const { return current_virtual_size; }
    void render();
    void swapBuffers();
    // Seconds spent in SDL_AcquireGPUCommandBuffer/_AcquireGPUSwapchainTexture
    // across all windows since the last call. Tracks GPU backpressure on the
    // CPU when the GPU falls behind, for the DebugRenderer timing graph.
    static float takeGpuAcquireTime();
    // Writes each window's framebuffer to a PNG, and adds a numeric suffix if
    // multimonitor is enabled.
    static void saveAllScreenshotsToFile();
    // Download the first window's scene to an explicit path. Used by scripted
    // captures/tests that need deterministic filenames.
    static bool saveScreenshotToFile(const string& filename);
    // Periodic capture for deterministic visual tests (0 disables).
    static void setAutoScreenshot(float interval, const string& prefix);

    Mode getMode() { return mode; }
    void setMode(Mode mode);
    int getFSAA() { return fsaa; }
    void setFSAA(int fsaa);
    bool isVSync() const { return vsync; }
    void setVSync(bool enabled);

    void setTitle(string title);
    void setIcon(string icon_name);

    glm::vec2 mapPixelToCoords(glm::ivec2 point) const;
    glm::ivec2 mapCoordsToPixel(glm::vec2 point) const;

    friend class InputHandler;
    friend class Engine;
private:
    static PVector<Window> all_windows;
    // Per-window scene + depth textures the chains render into.
    struct SDL_GPUTexture* gpu_scene_texture = nullptr;
    struct SDL_GPUTexture* gpu_msaa_scene_texture = nullptr;
    struct SDL_GPUTexture* gpu_depth_texture = nullptr;
    glm::ivec2 gpu_scene_size{0};
    unsigned int gpu_scene_format = 0;
    unsigned int gpu_depth_format = 0;
    unsigned int gpu_sample_count = 0;

    glm::vec2 minimal_virtual_size;
    glm::vec2 current_virtual_size;
    SDL_Window* window = nullptr;
    RenderChain* render_chain;
    int mouse_button_down_mask = 0;
    Mode mode;
    int fsaa;
    bool vsync;

    void handleEvent(const SDL_Event& event);
    void create();
    void applyPresentMode();
    void setupView();
    glm::ivec2 calculateWindowSize() const;
};
