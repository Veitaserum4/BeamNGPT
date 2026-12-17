#pragma once
#include <string>

#include <remix/remix_c.h>

// The current level's static world in Remix (the counterpart of SourcePT's
// proxy::bsp): parsed from the level files on a worker thread, then turned into
// textures, materials, meshes and persistent instances on the render thread a
// few milliseconds per frame. The runtime re-submits persistent instances
// itself, so a loaded level costs no per-frame calls.
namespace beampt::world {

// Sets the BeamNG install the level files are read from (once, before loads).
void setInstallDir(const std::string &dir);

// Any thread. Starts reading a level ("/levels/<name>/" or "<name>");
// replaces the current one. An empty name unloads.
void requestLoad(const std::string &levelDir);

// Render thread (the thread that runs Remix's Present), once per frame:
// destroys an unloaded level's handles and creates queued ones for up to
// `budgetMs`.
void update(remixapi_Interface &api, double budgetMs);

// Render thread, before Remix shuts down: destroys every handle (the level
// stays requested and is rebuilt after a restart).
void releaseAll(remixapi_Interface &api);

// The loaded level's sun as a distant light (direction the light travels,
// radiance), false without a level.
bool sun(float direction[3], float radiance[3]);
// Render thread: the camera's position this frame (the ocean's waves follow it).
void setViewer(const float position[3]);
// Whether a point is inside the loaded level's water, and that water's look
// from inside (linear colour, the distance it fades to it over).
bool waterAt(const float eye[3], float color[3], float &fogEnd);
// A spawn point of the loaded level (camera fallback before Lua reports one).
bool spawnPoint(float position[3]);

// One line for the log and the Lua console.
std::string status();

} // namespace beampt::world
