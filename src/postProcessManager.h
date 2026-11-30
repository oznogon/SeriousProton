#pragma once

#include "stringImproved.h"
#include "Updatable.h"
#include "Renderable.h"
#include <glm/vec2.hpp>

#include <functional>
#include <unordered_map>

struct SDL_GPUTexture;

namespace sp { namespace gpu { struct ShaderStages; } }

class PostProcessor : public RenderChain
{
private:
    RenderChain* chain;
    std::unordered_map<string, float> uniforms;
    std::unordered_map<string, glm::vec2> vec2_uniforms;

    SDL_GPUTexture* gpu_scene_texture = nullptr;
    SDL_GPUTexture* gpu_depth_texture = nullptr;
    glm::ivec2 gpu_scene_size{0};
    unsigned int gpu_scene_format = 0;
    unsigned int gpu_depth_format = 0;
    string gpu_shadername;
public:
    bool enabled;

    // Optional lookup for extra post shaders (e.g. cosmetic CRT effects).
    // The returned stages must use the full-screen position/uv layout and a
    // 16-byte fragment block with (screen width, screen height, time_seconds,
    // 0). Shaders that don't need animation can ignore the third component.
    using ShaderLookup = std::function<const sp::gpu::ShaderStages*(const string&)>;
    static void setShaderLookup(ShaderLookup lookup);
    static ShaderLookup shader_lookup;

    PostProcessor(string shadername, RenderChain* chain);
    virtual ~PostProcessor();

    virtual void render(sp::RenderTarget& target) override;

    virtual bool onPointerMove(glm::vec2 position, sp::io::Pointer::ID id) override;
    virtual void onPointerLeave(sp::io::Pointer::ID id) override;
    virtual bool onPointerDown(sp::io::Pointer::Button button, glm::vec2 position, sp::io::Pointer::ID id) override;
    virtual void onPointerDrag(glm::vec2 position, sp::io::Pointer::ID id) override;
    virtual void onMouseWheelScroll(glm::vec2 position, float value) override;
    virtual void onPointerUp(glm::vec2 position, sp::io::Pointer::ID id) override;
    virtual void onTextInput(const string& text) override;
    virtual void onTextInput(sp::TextInputEvent e) override;

    void setUniform(string name, float value);
    void setUniform(string name, glm::vec2 value);
};
