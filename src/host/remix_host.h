#pragma once
#include <windows.h>

#include <mutex>

// OpenRemix in the game process: started on the game window once the game's
// own Vulkan device presents (to a hidden window, see layer/vk_layer.cpp), then
// one Remix frame per game present.
namespace beampt::host {

// True on the thread that is inside remixapi Startup: the instance and
// surface it creates are the runtime's, not the game's.
bool creatingRemix();

// The layer saw the game make a surface for this window.
void setGameWindow(HWND window);
HWND gameWindow();

// After each game vkQueuePresentKHR (the game's present thread). Starts Remix
// on the first call, then renders a frame.
void onGamePresent();

// The game destroyed its device: Remix shuts down (it starts again on the
// next game present, after a renderer restart).
void shutdown();

// Lua (GE thread): the main camera. quat is x, y, z, w; fovY in degrees.
void setCamera(const float position[3], const float quat[4], float fovYDeg, float nearPlane, float farPlane);

// The camera as BeamNG's own forward and up vectors (right = forward x up).
void setCameraAxes(const float position[3], const float forward[3], const float up[3], float fovYDeg, float nearPlane,
                   float farPlane);

const char *statusLine();

// Held while the bridge applies one game frame (camera and vehicle poses)
// and while a Remix frame reads them, so a frame never mixes two game frames.
std::mutex &frameLock();

} // namespace beampt::host
