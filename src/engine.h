#pragma once

#include <algorithm>
#include <unordered_map>
#include "stringImproved.h"
#include "ecs/system.h"
#include "P.h"

#ifdef WIN32
#include "dynamicLibrary.h"
#endif

#ifdef STEAMSDK
// Initializes the Steam API. Exits the process if Steam relaunches the app.
void initSteamAPI();
#endif


class Engine;
union SDL_Event;
extern Engine* engine;

class Engine
{
public:
    using EngineTiming = std::map<string, float>;

private:
    bool running = true;
    bool collect_engine_timing = false;

    std::unordered_map<string, P<PObject> > objectMap;
    // Elapsed scenario time, which progresses at a rate defined by game_speed.
    // This doesn't report wall-clock time. See sp::SystemStopwatch.
    float elapsed_time = 0.0f;
    // Time scale. 1.0 is normal, 0.0 is paused.
    float game_speed = 1.0f;
    // Maximum rendered frames per second. 0 means no limit.
    int frame_limit = 0;
    // When > 0, simulation advances by exactly this many seconds per update
    // instead of using wall-clock time. Used by deterministic tests and
    // scripted playback.
    float fixed_timestep = 0.0f;
    // When > 0, stop the main loop after this many update() calls.
    int frame_count_limit = 0;
    int frames_run = 0;

    EngineTiming last_engine_timing;
#ifdef WIN32
    std::unique_ptr<DynamicLibrary> exchndl;
#endif
#ifdef __EMSCRIPTEN__
    bool audio_started = false;
#endif
    std::vector<sp::ecs::System*> systems;
public:
    // init_subsystems=false is for headless clients (and Node-hosted wasm)
    // that must not touch SDL video/audio/joystick. Timing and events still
    // work through the SDL runtime without those subsystems.
    explicit Engine(bool init_subsystems = true);
    ~Engine();

    void setGameSpeed(float speed);
    float getGameSpeed();
    float getElapsedTime();
    EngineTiming getEngineTiming();

    void setFrameLimit(int fps);
    int getFrameLimit() const { return frame_limit; }

    // Deterministic stepping. A fixed timestep makes simulation time
    // independent of wall-clock time; a frame count stops the loop after a
    // known number of update() calls. Both are opt-in so normal gameplay is
    // unchanged.
    void setFixedTimestep(float seconds) { fixed_timestep = std::max(0.0f, seconds); }
    float getFixedTimestep() const { return fixed_timestep; }
    void setFrameCount(int count) { frame_count_limit = std::max(0, count); }
    int getFrameCount() const { return frames_run; }

    // Advance the simulation by one step. Public so tests and alternate
    // platform loops (Emscripten's requestAnimationFrame loop) can drive the
    // engine without the native while() loop.
    EngineTiming update(float delta);

    void registerObject(string name, P<PObject> obj);
    P<PObject> getObject(string name);

    template<class T> void registerSystem() {
        systems.push_back(new T());
    }

    void runMainLoop();
    void shutdown();
    bool isRunning() { return running; }
#ifdef __EMSCRIPTEN__
    // One requestAnimationFrame tick. Public only so the C callback can reach
    // the engine instance.
    void emscriptenFrame();
#endif
    bool isCollectingEngineTiming() { return collect_engine_timing; }
    void setCollectEngineTiming(bool value = true) { collect_engine_timing = value; }
private:
    void handleEvent(SDL_Event& event);
};
