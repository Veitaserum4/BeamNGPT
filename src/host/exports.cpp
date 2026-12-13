// The C entry points BeamNG's GE Lua calls through LuaJIT's FFI
// (mod/beampt/lua/ge/extensions/beampt.lua). GE thread.
#include "host/level_world.h"
#include "host/log.h"
#include "host/remix_host.h"

#define BEAMPT_EXPORT extern "C" __declspec(dllexport)

BEAMPT_EXPORT int beampt_version() { return 1; }

BEAMPT_EXPORT void beampt_setCamera(const float *position, const float *quat, float fovYDeg, float nearPlane,
                                    float farPlane) {
  if (position && quat)
    beampt::host::setCamera(position, quat, fovYDeg, nearPlane, farPlane);
}

BEAMPT_EXPORT void beampt_loadLevel(const char *levelDir) {
  beampt::log("lua: load level %s", levelDir ? levelDir : "(null)");
  beampt::world::requestLoad(levelDir ? levelDir : "");
}

BEAMPT_EXPORT void beampt_unloadLevel() {
  beampt::log("lua: unload level");
  beampt::world::requestLoad("");
}

BEAMPT_EXPORT const char *beampt_status() { return beampt::host::statusLine(); }
