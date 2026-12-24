#include "windowManager.h"

#ifdef _WIN32
#include "dynamicLibrary.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "graphics/gpuContext.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include "graphics/gpuTexture.h"
#include "graphics/renderTarget.h"
#include "graphics/gpuShader.h"
#include "graphics/image.h"
#include "resources.h"
#include "Updatable.h"
#include "Renderable.h"
#include "postProcessManager.h"
#include "io/keybinding.h"
#include "timer.h"

#include <glm/gtc/type_ptr.hpp>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <thread>
#include <stdlib.h>

static float auto_screenshot_interval = 0.0f;
static string auto_screenshot_prefix = "screenshot";
static double auto_screenshot_next = 0.0;
static int auto_screenshot_index = 0;

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>

sp::io::Keybinding fullscreen_key{"FULLSCREEN"};
sp::io::Keybinding screenshot_key{"SCREENSHOT"};

PVector<Window> Window::all_windows;

namespace {
// Accumulated SDL acquire time (command buffer + swapchain) for the current
// frame across all windows.
double gpu_acquire_seconds = 0.0;
} // namespace

// Capture and reset gpu_acquire_seconds
float Window::takeGpuAcquireTime()
{
    const float result = static_cast<float>(gpu_acquire_seconds);
    gpu_acquire_seconds = 0.0;
    return result;
}

Window::Window(glm::vec2 virtual_size, Mode mode, RenderChain* render_chain, int fsaa, bool vsync)
: minimal_virtual_size(virtual_size), current_virtual_size(virtual_size), render_chain(render_chain), mode(mode), fsaa(fsaa), vsync(vsync)
{
    srand(static_cast<int32_t>(time(nullptr)));

#ifdef _WIN32
    //On Vista or newer windows, let the OS know we are DPI aware, so we won't have odd scaling issues.
    auto user32 = DynamicLibrary::open("USER32.DLL");
    if (user32)
    {
        auto SetProcessDPIAware = user32->getFunction<BOOL(WINAPI *)(void)>("SetProcessDPIAware");
        if (SetProcessDPIAware)
            SetProcessDPIAware();
    }
#endif

    create();
    switch (fsaa)
    {
    case 0:
        // Expected input for no FSAA.
        break;
    case 2:
    case 4:
    case 8:
        // Expected inputs for FSAA.
        break;
    default:
        LOG(Warning, "[sp-window] FSAA must be off (0), 2x, 4x, or 8x, but ", fsaa , "x was passed and ignored.");
    }

    all_windows.push_back(this);
}

Window::~Window()
{
    if (sp::gpu::isEnabled() && sp::gpu::isAvailable())
    {
        SDL_GPUDevice* device = sp::gpu::getDevice();
        if (gpu_scene_texture)
        {
            SDL_ReleaseGPUTexture(device, gpu_scene_texture);
            gpu_scene_texture = nullptr;
        }
        if (gpu_msaa_scene_texture)
        {
            SDL_ReleaseGPUTexture(device, gpu_msaa_scene_texture);
            gpu_msaa_scene_texture = nullptr;
        }
        if (gpu_depth_texture)
        {
            SDL_ReleaseGPUTexture(device, gpu_depth_texture);
            gpu_depth_texture = nullptr;
        }
        SDL_ReleaseWindowFromGPUDevice(device, window);
        if (all_windows.size() <= 1)
        {
            sp::RenderTarget::shutdownGpu(device);
            sp::gpu::quitShaderCompiler();
            sp::gpu::shutdown();
        }
        if (window) SDL_DestroyWindow(window);
        return;
    }
    if (window) SDL_DestroyWindow(window);
}

void Window::render()
{
    if (fullscreen_key.getDown())
        setMode(getMode() == Mode::Window ? Mode::Fullscreen : Mode::Window);

    // GPU scene path (Phase 5): the render chain draws into a scene
    // texture (+ depth for 3D) which is then copied to the swapchain.
    {
        SDL_GPUDevice* device = sp::gpu::getDevice();
        // Acquiring a command buffer/swapchain texture is where the CPU waits
        // on the GPU when frames are queued faster than they execute; time it
        // separately so engine timing can attribute that backpressure.
        sp::SystemStopwatch acquire_watch;
        bool acquire_recorded = false;
        auto finishAcquire = [&]()
        {
            if (acquire_recorded) return;

            acquire_recorded = true;
            gpu_acquire_seconds += static_cast<double>(acquire_watch.get());
        };
        SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device);
        if (!commands)
        {
            finishAcquire();
            LOG(Error, "[sp-window] SDL_AcquireGPUCommandBuffer failed: ", SDL_GetError());
            return;
        }
        SDL_GPUTexture* swapchain = nullptr;
        Uint32 swapchain_w = 0, swapchain_h = 0;
        if (!SDL_AcquireGPUSwapchainTexture(commands, window, &swapchain, &swapchain_w, &swapchain_h))
        {
            finishAcquire();
            LOG(Error, "[sp-window] SDL_AcquireGPUSwapchainTexture failed: ", SDL_GetError());
            SDL_SubmitGPUCommandBuffer(commands);
            return;
        }
        finishAcquire();
        if (swapchain)
        {
            // A live resize or minimized window can report 0 size and cause div/0.
            // Skip it rather than creating 0-sized scene/depth textures.
            if (swapchain_w <= 0 || swapchain_h <= 0)
                LOG(Debug, "[sp-window] Window width or height reported as 0, skipping GPU texture creation");
            else
            {
                SDL_GPUTextureFormat swapchain_format = SDL_GetGPUSwapchainTextureFormat(device, window);
                glm::ivec2 pixel_size{static_cast<int>(swapchain_w), static_cast<int>(swapchain_h)};
                if (!gpu_scene_texture || gpu_scene_size != pixel_size
                    || gpu_scene_format != static_cast<unsigned int>(swapchain_format))
                {
                    if (gpu_scene_texture)
                        SDL_ReleaseGPUTexture(device, gpu_scene_texture);
                    if (gpu_msaa_scene_texture)
                        SDL_ReleaseGPUTexture(device, gpu_msaa_scene_texture);
                    if (gpu_depth_texture)
                        SDL_ReleaseGPUTexture(device, gpu_depth_texture);
                    gpu_scene_texture = nullptr;
                    gpu_msaa_scene_texture = nullptr;
                    gpu_depth_texture = nullptr;
                    SDL_GPUTextureCreateInfo scene_info{};
                    scene_info.type = SDL_GPU_TEXTURETYPE_2D;
                    scene_info.format = swapchain_format;
                    scene_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                    scene_info.width = swapchain_w;
                    scene_info.height = swapchain_h;
                    scene_info.layer_count_or_depth = 1;
                    scene_info.num_levels = 1;
                    scene_info.sample_count = SDL_GPU_SAMPLECOUNT_1;
                    gpu_scene_texture = SDL_CreateGPUTexture(device, &scene_info);
                    gpu_scene_format = static_cast<unsigned int>(swapchain_format);
                    gpu_depth_format = sp::gpu::pickDepthFormat(device);
                    SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1;
                    if (fsaa >= 8) samples = SDL_GPU_SAMPLECOUNT_8;
                    else if (fsaa >= 4) samples = SDL_GPU_SAMPLECOUNT_4;
                    else if (fsaa >= 2) samples = SDL_GPU_SAMPLECOUNT_2;
                    if (samples != SDL_GPU_SAMPLECOUNT_1
                        && SDL_GPUTextureSupportsSampleCount(device, swapchain_format, samples)
                        && SDL_GPUTextureSupportsSampleCount(device,
                            static_cast<SDL_GPUTextureFormat>(gpu_depth_format), samples))
                    {
                        SDL_GPUTextureCreateInfo msaa_info = scene_info;
                        msaa_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
                        msaa_info.sample_count = samples;
                        gpu_msaa_scene_texture = SDL_CreateGPUTexture(device, &msaa_info);
                        gpu_sample_count = static_cast<unsigned int>(samples);
                    }
                    else
                    {
                        gpu_sample_count = static_cast<unsigned int>(SDL_GPU_SAMPLECOUNT_1);
                        if (fsaa > 0)
                            LOG(Warning, "[sp-window] FSAA ", fsaa, "x is not supported by this GPU target format.");
                    }
                    SDL_GPUTextureCreateInfo depth_info{};
                    depth_info.type = SDL_GPU_TEXTURETYPE_2D;
                    depth_info.format = static_cast<SDL_GPUTextureFormat>(gpu_depth_format);
                    depth_info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                    depth_info.width = swapchain_w;
                    depth_info.height = swapchain_h;
                    depth_info.layer_count_or_depth = 1;
                    depth_info.num_levels = 1;
                    depth_info.sample_count = static_cast<SDL_GPUSampleCount>(gpu_sample_count);
                    gpu_depth_texture = SDL_CreateGPUTexture(device, &depth_info);
                    gpu_scene_size = pixel_size;
                    if (!gpu_scene_texture || !gpu_depth_texture)
                        LOG(Error, "[sp-window] Scene/depth texture creation failed: ", SDL_GetError());
                }
                if (gpu_scene_texture && gpu_depth_texture
                    && (gpu_sample_count == SDL_GPU_SAMPLECOUNT_1 || gpu_msaa_scene_texture))
                {
                    SDL_GPUColorTargetInfo target{};
                    target.texture = gpu_msaa_scene_texture ? gpu_msaa_scene_texture : gpu_scene_texture;
                    target.clear_color = {0.1f, 0.1f, 0.1f, 0.0f};
                    target.load_op = SDL_GPU_LOADOP_CLEAR;
                    target.store_op = gpu_msaa_scene_texture
                        ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_STORE;
                    if (gpu_msaa_scene_texture)
                        target.resolve_texture = gpu_scene_texture;
                    SDL_GPUDepthStencilTargetInfo depth{};
                    depth.texture = gpu_depth_texture;
                    depth.clear_depth = sp::gpu::depthClearValue(gpu_depth_format);
                    depth.load_op = SDL_GPU_LOADOP_CLEAR;
                    depth.store_op = SDL_GPU_STOREOP_DONT_CARE;
                    depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                    depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, &target, 1, &depth);

                    sp::RenderTarget::pushGpuTarget(target.texture, gpu_depth_texture,
                        gpu_scene_size, gpu_scene_format, gpu_depth_format, gpu_sample_count,
                        gpu_msaa_scene_texture ? gpu_scene_texture : nullptr);
                    // Call the first item of the rendering chain.
                    sp::RenderTarget target2d{current_virtual_size, gpu_scene_size};
                    if (target2d.beginGpuFrame(commands, pass))
                    {
                        render_chain->render(target2d);
                        target2d.endGpuFrame();
                    }
                    else
                    {
                        SDL_EndGPURenderPass(pass);
                    }
                    sp::RenderTarget::popGpuTarget();

                    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(commands);
                    SDL_GPUTextureLocation source{};
                    source.texture = gpu_scene_texture;
                    SDL_GPUTextureLocation destination{};
                    destination.texture = swapchain;
                    SDL_CopyGPUTextureToTexture(copy_pass, &source, &destination,
                        swapchain_w, swapchain_h, 1, false);
                    SDL_EndGPUCopyPass(copy_pass);
                }
            }
        }
        SDL_SubmitGPUCommandBuffer(commands);

        // Optional periodic captures for scripted visual tests. The first
        // window writes numbered PNGs while the preference is enabled.
        if (auto_screenshot_interval > 0.0f && !all_windows.empty() && *all_windows.front() == this)
        {
            const double now = static_cast<double>(SDL_GetPerformanceCounter())
                / static_cast<double>(SDL_GetPerformanceFrequency());
            if (auto_screenshot_next == 0.0)
                auto_screenshot_next = now + static_cast<double>(auto_screenshot_interval);
            if (now >= auto_screenshot_next)
            {
                char path[1024];
                std::snprintf(path, sizeof(path), "%s_%04d.png", auto_screenshot_prefix.c_str(), auto_screenshot_index++);
                saveScreenshotToFile(path);
                auto_screenshot_next = now + static_cast<double>(auto_screenshot_interval);
            }
        }
    }

    // If multimonitor, trigger screenshots only on the first window.
    if (*all_windows.front() == this && screenshot_key.getDown())
        saveAllScreenshotsToFile();
    return;
}

void Window::swapBuffers()
{
    // GPU path submits inside render(); nothing left to swap (no GL back buffer).
}

void Window::setAutoScreenshot(float interval, const string& prefix)
{
    auto_screenshot_interval = interval;
    auto_screenshot_prefix = prefix;
    auto_screenshot_next = 0.0;
    auto_screenshot_index = 0;
}

bool Window::saveScreenshotToFile(const string& filename)
{
    SDL_GPUDevice* device = sp::gpu::getDevice();
    if (all_windows.empty() || !device)
        return false;
    Window* w = *all_windows.front();
    if (!w || !w->gpu_scene_texture)
        return false;
    const int width = w->gpu_scene_size.x;
    const int height = w->gpu_scene_size.y;
    std::vector<glm::u8vec4> pixels(static_cast<size_t>(width * height));
    if (!sp::gpu::downloadTextureRGBA(device, w->gpu_scene_texture, width, height, pixels.data()))
    {
        LOG(Error, "[sp-window] Failed to download scene texture for screenshot.");
        return false;
    }
    auto format = static_cast<SDL_GPUTextureFormat>(w->gpu_scene_format);
    if (format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM
        || format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB)
    {
        for (auto& pixel : pixels)
            std::swap(pixel.r, pixel.b);
    }
    if (!stbi_write_png(filename.c_str(), width, height, 4, pixels.data(), width * 4))
    {
        LOG(Error, "[sp-window] Failed to save screenshot: ", filename);
        return false;
    }
    LOG(Info, "[sp-window] Screenshot saved: ", filename);
    return true;
}

void Window::saveAllScreenshotsToFile()
{
    // GPU path: download the scene texture (top-down rows, matching PNG) and
    // encode in the background, mirroring the GL flow minus the flip.
    auto now = time(nullptr);
    char timestamp[32];
    strftime(timestamp, sizeof(timestamp), "screenshot_%Y%m%d_%H%M%S", localtime(&now));

    bool multiple = all_windows.size() > 1;
    int index = 0;
    SDL_GPUDevice* device = sp::gpu::getDevice();
    for (auto w : all_windows)
    {
        if (!w->gpu_scene_texture)
            continue;
        int width = w->gpu_scene_size.x;
        int height = w->gpu_scene_size.y;
        auto pixels = std::make_shared<std::vector<glm::u8vec4>>(static_cast<size_t>(width * height));
        if (!sp::gpu::downloadTextureRGBA(device, w->gpu_scene_texture, width, height, pixels->data()))
        {
            LOG(Error, "[sp-window] Failed to download scene texture for screenshot.");
            continue;
        }
        auto format = static_cast<SDL_GPUTextureFormat>(w->gpu_scene_format);
        if (format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM
            || format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB)
        {
            for (auto& pixel : *pixels)
                std::swap(pixel.r, pixel.b);
        }

        char filename[80];
        if (multiple)
            snprintf(filename, sizeof(filename), "%s_%d.png", timestamp, index);
        else
            snprintf(filename, sizeof(filename), "%s.png", timestamp);

        std::thread([pixels, width, height, filename]()
        {
            const string output_directory = ".";
            string full_path = output_directory + "/" + filename;

            if (stbi_write_png(full_path.c_str(), width, height, 4, pixels->data(), width * 4))
                LOG(Info, "[sp-window] Screenshot saved: ", full_path);
            else
                LOG(Error, "[sp-window] Failed to save screenshot: ", full_path);
        }).detach();

        index++;
    }
    return;
}

void Window::setMode(Mode new_mode)
{
    if (mode == new_mode)
        return;
    mode = new_mode;
    auto size = calculateWindowSize();
    SDL_SetWindowSize(window, size.x, size.y);
    switch(mode)
    {
    case Mode::Window:
        SDL_SetWindowFullscreen(window, false);
        SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        break;
    case Mode::Fullscreen:
        SDL_SetWindowFullscreenMode(window, nullptr);
        SDL_SetWindowFullscreen(window, true);
        break;
    case Mode::ExclusiveFullscreen:
        {
            int num_display_modes = 0;
            SDL_DisplayID display = SDL_GetDisplayForWindow(window);
            SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(display, &num_display_modes);
            if (num_display_modes > 0)
                SDL_SetWindowFullscreenMode(window, modes[0]);
            SDL_free(modes);
            SDL_SetWindowFullscreen(window, true);
        }
        break;
    }
    setupView();
    // Toggling fullscreen can recreate the swapchain, so reapply the requested
    // present mode to keep VSync behavior consistent.
    applyPresentMode();
}

void Window::setFSAA(int new_fsaa)
{
    if (fsaa == new_fsaa) return;

    switch (new_fsaa)
    {
        case 0:
        case 2:
        case 4:
        case 8:
            fsaa = new_fsaa;
            break;
        default:
            LOG(Warning, "[sp-window] FSAA must be off (0), 2x, 4x, or 8x, but ", new_fsaa , "x was passed. Treating as fsaa=0.");
            if (fsaa == 0) return;
            fsaa = 0;
    }

    // Log that a restart is required to recreate the GPU render targets.
    LOG(Warning, "[sp-window] FSAA changed to ", fsaa, "x. Restart required for this change to take effect.");
}

void Window::setVSync(bool enabled)
{
    if (vsync == enabled) return;
    vsync = enabled;
    // Reapply the requested mode to keep vsync consistent.
    applyPresentMode();
}

void Window::applyPresentMode()
{
    // Don't bother with vsync if there's nothing being rendered.
    if (!window) return;
    if (!sp::gpu::isAvailable()) return;

    SDL_GPUDevice* device = sp::gpu::getDevice();
    SDL_GPUPresentMode present_mode = vsync ? SDL_GPU_PRESENTMODE_VSYNC : SDL_GPU_PRESENTMODE_IMMEDIATE;
    if (present_mode != SDL_GPU_PRESENTMODE_VSYNC
        && !SDL_WindowSupportsGPUPresentMode(device, window, present_mode))
    {
        LOG(Warning, "[sp-window] Immediate present mode isn't supported by this display, so VSync stays enabled.");
        vsync = true;
        present_mode = SDL_GPU_PRESENTMODE_VSYNC;
    }
    if (!SDL_SetGPUSwapchainParameters(device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, present_mode))
    {
        LOG(Warning, "[sp-window] Failed to set swapchain present mode. SDL_Error: ", SDL_GetError());
        vsync = true;
    }
}

void Window::setTitle(string title)
{
    SDL_SetWindowTitle(window, title.c_str());
}

void Window::setIcon(string icon_name)
{
    sp::Image image;
    if (!image.loadFromStream(getResourceStream(icon_name)))
    {
        LOG(Warning, "[sp-window] Couldn't load application icon: ", icon_name);
        return;
    }

    auto size = image.getSize();
    SDL_Surface* icon_surface = SDL_CreateSurfaceFrom(
        size.x, size.y,
        SDL_PIXELFORMAT_RGBA32,
        image.getPtr(),
        size.x * 4
    );

    if (!icon_surface)
    {
        LOG(Warning, "[sp-window] Couldn't create SDL surface for application icon: ", icon_name, " SDL_Error: ", SDL_GetError());
        return;
    }

    // Set the window icon, then free the surface.
    SDL_SetWindowIcon(window, icon_surface);
    SDL_DestroySurface(icon_surface);
}

glm::vec2 Window::mapPixelToCoords(const glm::ivec2 point) const
{
    int w, h;
    SDL_GetWindowSize(window, &w, &h);
    if (w <= 0 || h <= 0 || current_virtual_size.x <= 0.0f || current_virtual_size.y <= 0.0f)
        return glm::vec2(0.0f);
    float x = static_cast<float>(point.x) / static_cast<float>(w) * static_cast<float>(current_virtual_size.x);
    float y = static_cast<float>(point.y) / static_cast<float>(h) * static_cast<float>(current_virtual_size.y);
    return glm::vec2(x, y);
}

glm::ivec2 Window::mapCoordsToPixel(const glm::vec2 point) const
{
    int w, h;
    SDL_GetWindowSize(window, &w, &h);
    if (w <= 0 || h <= 0 || current_virtual_size.x <= 0.0f || current_virtual_size.y <= 0.0f)
        return glm::ivec2(0);
    float x = static_cast<float>(point.x) * static_cast<float>(w) / static_cast<float>(current_virtual_size.x);
    float y = static_cast<float>(point.y) * static_cast<float>(h) / static_cast<float>(current_virtual_size.y);
    return glm::ivec2(x, y);
}

void Window::create()
{
    if (window) return;

#ifdef __EMSCRIPTEN__
    // SDL's browser keyboard backend defaults to a non-existent #window
    // element. Attach keyboard events to the actual SDL canvas so hotkeys and
    // text entry work in the web client.
    SDL_SetHint(SDL_HINT_EMSCRIPTEN_KEYBOARD_ELEMENT, "#document");
#endif

    int display_nr = 0;
    for (auto w : all_windows)
    {
        if (w == this) break;
        display_nr ++;
    }

    // Create the window of the application
    auto size = calculateWindowSize();

    int num_displays = 0;
    SDL_DisplayID* display_ids = SDL_GetDisplays(&num_displays);
    SDL_DisplayID target_display = num_displays > display_nr ? display_ids[display_nr] : 0;
    SDL_free(display_ids);

    int flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "");
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(target_display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(target_display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, size.x);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, size.y);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, flags);
    window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);

    if (!window)
    {
        LOG(Error, "[sp-window] Failed to create SDL window. SDL_Error: ", SDL_GetError());
        exit(1);
    }

#ifdef __EMSCRIPTEN__
    // The global keybindings are constructed before SDL video is initialized;
    // on wasm their SDL key/gamepad lookups are deferred until now.
    sp::io::Keybinding::initDefaults();
#endif

    if (mode != Mode::Window)
    {
        if (mode == Mode::ExclusiveFullscreen)
        {
            int num_display_modes = 0;
            SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(target_display, &num_display_modes);
            if (num_display_modes > 0)
                SDL_SetWindowFullscreenMode(window, modes[0]);
            SDL_free(modes);
        }
        SDL_SetWindowFullscreen(window, true);
    }

    {
#if defined(DEBUG)
        constexpr bool gpu_debug = true;
#else
        constexpr bool gpu_debug = false;
#endif
        SDL_GPUDevice* device = sp::gpu::init(gpu_debug);
        if (!device)
        {
            LOG(Error, "[sp-window] Failed to create GPU device. SDL_Error: ", SDL_GetError());
            exit(1);
        }
        if (!SDL_ClaimWindowForGPUDevice(device, window))
        {
            LOG(Error, "[sp-window] Failed to claim window for GPU device (driver: ", sp::gpu::backendName(), "). SDL_Error: ", SDL_GetError());
            exit(1);
        }
        LOG(Info, "[sp-window] Window claimed for GPU device, driver: ", sp::gpu::backendName());
        applyPresentMode();
    }
    setupView();
}

void Window::handleEvent(const SDL_Event& event)
{
    switch (event.type)
    {
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        {
            sp::io::Pointer::Button button = sp::io::Pointer::Button::Unknown;
            switch (event.button.button)
            {
            case SDL_BUTTON_LEFT: button = sp::io::Pointer::Button::Left; break;
            case SDL_BUTTON_MIDDLE: button = sp::io::Pointer::Button::Middle; break;
            case SDL_BUTTON_RIGHT: button = sp::io::Pointer::Button::Right; break;
            default: break;
            }
            mouse_button_down_mask |= 1 << int(event.button.button);
            render_chain->onPointerDown(button, mapPixelToCoords({event.button.x, event.button.y}), sp::io::Pointer::mouse);
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (mouse_button_down_mask)
            render_chain->onPointerDrag(mapPixelToCoords({event.motion.x, event.motion.y}), sp::io::Pointer::mouse);
        else
            render_chain->onPointerMove(mapPixelToCoords({event.motion.x, event.motion.y}), sp::io::Pointer::mouse);
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        mouse_button_down_mask &=~(1 << int(event.button.button));
        render_chain->onPointerUp(mapPixelToCoords({event.button.x, event.button.y}), sp::io::Pointer::mouse);
        if (!mouse_button_down_mask)
            render_chain->onPointerMove(mapPixelToCoords({event.button.x, event.button.y}), sp::io::Pointer::mouse);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        render_chain->onMouseWheelScroll(mapPixelToCoords({static_cast<int>(event.wheel.mouse_x), static_cast<int>(event.wheel.mouse_y)}), event.wheel.y);
        break;
    case SDL_EVENT_FINGER_DOWN:
        render_chain->onPointerDown(sp::io::Pointer::Button::Touch, {event.tfinger.x * current_virtual_size.x, event.tfinger.y * current_virtual_size.y}, event.tfinger.fingerID);
        break;
    case SDL_EVENT_FINGER_MOTION:
        render_chain->onPointerDrag({event.tfinger.x * current_virtual_size.x, event.tfinger.y * current_virtual_size.y}, event.tfinger.fingerID);
        break;
    case SDL_EVENT_FINGER_UP:
        render_chain->onPointerUp({event.tfinger.x * current_virtual_size.x, event.tfinger.y * current_virtual_size.y}, event.tfinger.fingerID);
        break;
    case SDL_EVENT_TEXT_INPUT:
        render_chain->onTextInput(event.text.text);
        break;
    case SDL_EVENT_KEY_DOWN:
        switch(event.key.key)
        {
        case SDLK_KP_4:
            if (event.key.mod & SDL_KMOD_NUM)
                break;
            //fallthrough
        case SDLK_LEFT:
            if (event.key.mod & SDL_KMOD_SHIFT && event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::WordLeftWithSelection);
            else if (event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::WordLeft);
            else if (event.key.mod & SDL_KMOD_SHIFT)
                render_chain->onTextInput(sp::TextInputEvent::LeftWithSelection);
            else
                render_chain->onTextInput(sp::TextInputEvent::Left);
            break;
        case SDLK_KP_6:
            if (event.key.mod & SDL_KMOD_NUM)
                break;
            //fallthrough
        case SDLK_RIGHT:
            if (event.key.mod & SDL_KMOD_SHIFT && event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::WordRightWithSelection);
            else if (event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::WordRight);
            else if (event.key.mod & SDL_KMOD_SHIFT)
                render_chain->onTextInput(sp::TextInputEvent::RightWithSelection);
            else
                render_chain->onTextInput(sp::TextInputEvent::Right);
            break;
        case SDLK_KP_8:
            if (event.key.mod & SDL_KMOD_NUM)
                break;
            //fallthrough
        case SDLK_UP:
            if (event.key.mod & SDL_KMOD_SHIFT)
                render_chain->onTextInput(sp::TextInputEvent::UpWithSelection);
            else
                render_chain->onTextInput(sp::TextInputEvent::Up);
            break;
        case SDLK_KP_2:
            if (event.key.mod & SDL_KMOD_NUM)
                break;
            //fallthrough
        case SDLK_DOWN:
            if (event.key.mod & SDL_KMOD_SHIFT)
                render_chain->onTextInput(sp::TextInputEvent::DownWithSelection);
            else
                render_chain->onTextInput(sp::TextInputEvent::Down);
            break;
        case SDLK_KP_7:
            if (event.key.mod & SDL_KMOD_NUM)
                break;
            //fallthrough
        case SDLK_HOME:
            if (event.key.mod & SDL_KMOD_SHIFT && event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::TextStartWithSelection);
            else if (event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::TextStart);
            else if (event.key.mod & SDL_KMOD_SHIFT)
                render_chain->onTextInput(sp::TextInputEvent::LineStartWithSelection);
            else
                render_chain->onTextInput(sp::TextInputEvent::LineStart);
            break;
        case SDLK_KP_1:
            if (event.key.mod & SDL_KMOD_NUM)
                break;
            //fallthrough
        case SDLK_END:
            if (event.key.mod & SDL_KMOD_SHIFT && event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::TextEndWithSelection);
            else if (event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::TextEnd);
            else if (event.key.mod & SDL_KMOD_SHIFT)
                render_chain->onTextInput(sp::TextInputEvent::LineEndWithSelection);
            else
                render_chain->onTextInput(sp::TextInputEvent::LineEnd);
            break;
        case SDLK_KP_PERIOD:
            if (event.key.mod & SDL_KMOD_NUM)
                break;
            //fallthrough
        case SDLK_DELETE:
            render_chain->onTextInput(sp::TextInputEvent::Delete);
            break;
        case SDLK_BACKSPACE:
            render_chain->onTextInput(sp::TextInputEvent::Backspace);
            break;
        case SDLK_KP_ENTER:
        case SDLK_RETURN:
            if (event.key.mod & SDL_KMOD_ALT)
                setMode(getMode() == Mode::Window ? Mode::Fullscreen : Mode::Window);
            else if (event.key.mod & SDL_KMOD_SHIFT)
                render_chain->onTextInput(sp::TextInputEvent::ReturnWithNewline);
            else
                render_chain->onTextInput(sp::TextInputEvent::Return);
            break;
        case SDLK_TAB:
        case SDLK_KP_TAB:
            if (event.key.mod & SDL_KMOD_SHIFT)
                render_chain->onTextInput(sp::TextInputEvent::Unindent);
            else
                render_chain->onTextInput(sp::TextInputEvent::Indent);
            break;
        case SDLK_A:
            if (event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::SelectAll);
            break;
        case SDLK_C:
            if (event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::Copy);
            break;
        case SDLK_V:
            if (event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::Paste);
            break;
        case SDLK_X:
            if (event.key.mod & SDL_KMOD_CTRL)
                render_chain->onTextInput(sp::TextInputEvent::Cut);
            break;
        }
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        if (!SDL_GetMouseState(nullptr, nullptr))
        {
            render_chain->onPointerLeave(-1);
        }
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (mouse_button_down_mask)
        {
            mouse_button_down_mask = 0;
                float mx_f, my_f;
                SDL_GetMouseState(&mx_f, &my_f);
                int mx = static_cast<int>(mx_f), my = static_cast<int>(my_f);
            render_chain->onPointerUp(mapPixelToCoords({mx, my}), sp::io::Pointer::mouse);
        }
        break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        //close();
        break;
    case SDL_EVENT_WINDOW_RESIZED:
        setupView();
        break;
    case SDL_EVENT_QUIT:
        //close();
        break;
    default:
        break;
    }
}

void Window::setupView()
{
    int w, h;
    SDL_GetWindowSize(window, &w, &h);

    // A live resize or minimized window can report 0 size and cause div/0.
    if (w <= 0 || h <= 0)
    {
        LOG(Debug, "[sp-window] Window width or height reported as 0, skipping setup");
        return;
    }

    glm::vec2 window_size{w, h};

    current_virtual_size = minimal_virtual_size;

    if (window_size.x / window_size.y > current_virtual_size.x / current_virtual_size.y)
        current_virtual_size.x = current_virtual_size.y / window_size.y * window_size.x;
    else
        current_virtual_size.y = current_virtual_size.x / window_size.x * window_size.y;
}

glm::ivec2 Window::calculateWindowSize() const
{
    int display_nr = 0;

    for (auto w : all_windows)
    {
        if (w == this) break;
        display_nr++;
    }

    int num_displays = 0;
    SDL_DisplayID* display_ids = SDL_GetDisplays(&num_displays);
    SDL_DisplayID target_display = num_displays > display_nr
        ? display_ids[display_nr]
        : 0;
    SDL_DisplayID first_display = num_displays > 0 ? display_ids[0] : 0;
    SDL_free(display_ids);

    // Create the window of the application
    auto windowWidth = static_cast<int>(minimal_virtual_size.x);
    auto windowHeight = static_cast<int>(minimal_virtual_size.y);

    SDL_Rect rect{0, 0, 0, 0};
    const glm::ivec2 fallback_dimensions{640, 480};
    const int fallback_size = 240;
    const bool display_bounds = SDL_GetDisplayBounds(target_display, &rect);

    // On failure or 0-sized rect, try the first display as fallback.
    if (!display_bounds || rect.w == 0 || rect.h == 0)
    {
        if (!display_bounds)
        {
            LOG(Debug, "[sp-window] SDL_GetDisplayBounds(target_display, &rect) returned false. target_display: ", target_display);
            const char* sdl_error{SDL_GetError()};
            LOG(Error, "[sp-window] SDL error in Window::calculateWindowSize() at SDL_GetDisplayBounds(target_display, &rect): ", sdl_error);
            SDL_ClearError();
        }
        else
        {
            LOG(Debug, "[sp-window] SDL_GetDisplayBounds(target_display, &rect) succeeded, but at least one rect dimension is still 0. target_display: ", target_display, ", rect.w,h: ", rect.w, ",", rect.h);
        }

        if (first_display != 0 && SDL_GetDisplayBounds(first_display, &rect))
        {
            if (rect.w == 0 || rect.h == 0)
                LOG(Debug, "[sp-window] SDL_GetDisplayBounds(first_display, &rect) succeeded, but at least one rect dimension is still 0. rect.w,h: ", rect.w, ",", rect.h);
        }
        else if (first_display != 0)
        {
            const char* sdl_error{SDL_GetError()};
            LOG(Error, "[sp-window] SDL error in Window::calculateWindowSize() at SDL_GetDisplayBounds(first_display, &rect): ", sdl_error);
            SDL_ClearError();
        }
    }

    // Warn if the rect is too small to use
    if (rect.w < fallback_size || rect.h < fallback_size) LOG(Warning, "[sp-window] SDL_GetDisplayBounds() returned a rect with at least one dimension < ", fallback_size, ": ", rect.w, ",", rect.h);

    if (mode != Mode::Window)
    {
        if (rect.w >= fallback_size && rect.h >= fallback_size)
            return {rect.w, rect.h};
        else
        {
            LOG(Debug, "[sp-window] Calculated window size has at least one dimension of < ", fallback_size, ": ", rect.w, ",", rect.h, ". Falling back to ", fallback_dimensions.x, ",", fallback_dimensions.y, ".");
            return fallback_dimensions;
        }
    }

    int scale = 2;
    int count = 0;
    int max_attempts = 128;
    while ((windowWidth * scale < static_cast<int>(rect.w)
        && windowHeight * scale < static_cast<int>(rect.h))
        && count < max_attempts)
    {
        count++;
        scale++;
    }

    if (count >= max_attempts)
        LOG(Warning, "[sp-window] calculateWindowSize() couldn't solve scale in ", max_attempts, "attempts: ", scale);

    windowWidth *= scale - 1;
    windowHeight *= scale - 1;
    LOG(Debug, "[sp-window] Dimensions before scaling loop: ", windowWidth, ",", windowHeight);

    count = 0;
    max_attempts = 16;
    while ((windowWidth >= static_cast<int>(rect.w) || windowHeight >= static_cast<int>(rect.h) - 100) && count < max_attempts)
    {
        count++;
        windowWidth = static_cast<int>(std::floor(windowWidth * 0.9f));
        windowHeight = static_cast<int>(std::floor(windowHeight * 0.9f));
    }

    if (count >= max_attempts)
        LOG(Warning, "[sp-window] calculateWindowSize() couldn't solve windowWidth and windowHeight in ", max_attempts, " attempts: ", windowWidth, ",", windowHeight);

    if (windowWidth < fallback_size || windowHeight < fallback_size)
    {
        LOG(Debug, "[sp-window] calculateWindowSize() reported at least one window dimension of < ", fallback_size, ": ", windowWidth, ",", windowHeight, ". Falling back to ", fallback_dimensions.x, ",", fallback_dimensions.y, ".");
        return fallback_dimensions;
    }

    return {windowWidth, windowHeight};
}
