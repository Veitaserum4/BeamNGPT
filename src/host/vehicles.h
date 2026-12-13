#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include <remix/remix_c.h>

// BeamNG vehicles in Remix. The GE Lua bridge reads each vehicle's deformed
// mesh from the engine (GPUMesh.bng_getGPUMesh) into arrays it keeps, and
// sends their addresses (the layer runs in the game process); the bridge
// thread copies them at once. The render thread builds one mesh per vehicle
// (a surface per material) when its topology changes, updates its vertices
// otherwise, and draws it every frame.
namespace beampt::vehicles {

struct Primitive {
  uint32_t start, count, material;
};

// Bridge thread.
void onNames(int id, const std::string &model, std::vector<std::string> names, const float paint[3]);
// Where vehicle files are read from (once, before vehicles arrive).
void setInstallDir(const std::string &dir);
void onPrimitives(int id, bool first, const std::vector<Primitive> &primitives);
void onGeometry(int id, uint32_t seq, uint32_t vertexCount, uint32_t indexCount, uint64_t positions, uint64_t normals,
                uint64_t texcoords, uint64_t indices, const float position[3], const float forward[3],
                const float up[3]);
// The vehicle's pose this frame (position, forward, up).
void onPose(int id, const float position[3], const float forward[3], const float up[3]);
void onRemoved(int id);
void clear();

// Render thread, once per frame.
void update(remixapi_Interface &api);
// Render thread, before the runtime shuts down.
void releaseAll(remixapi_Interface &api);

std::string status();

} // namespace beampt::vehicles
