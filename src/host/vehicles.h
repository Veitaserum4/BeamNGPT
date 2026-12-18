#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <remix/remix_c.h>

#include "host/remix_assets.h"

// BeamNG vehicles in Remix. The GE Lua bridge reads each vehicle's deformed
// mesh from the engine (GPUMesh.bng_getGPUMesh) into arrays it keeps, and
// sends their addresses (the layer runs in the game process); the bridge
// thread copies them at once. The render thread builds one mesh per vehicle
// (a surface per material) when its topology changes, updates its vertices
// otherwise, and draws it every frame.
namespace beampt::vehicles {

struct Primitive {
  uint32_t start, count, material;
  // Its material switches (a glow-map mesh's: lights, brake discs): it gets
  // a surface of its own, and onMaterials updates its material.
  bool switches = false;
};

// A light prop (SPOTLIGHT or POINTLIGHT), as jbeam set it up.
struct LightDef {
  int pid = 0;
  bool spot = false;
  float color[3] = {1, 1, 1};
  float brightness = 1, range = 10, innerAngle = 40, outerAngle = 45, sourceRadius = -1;
  std::string cookie; // a spot light's projected texture (virtual path; empty: none)
};

// A lit light this frame: world position, the direction it shines (spot
// lights), its brightness as a fraction of the jbeam one.
struct LitLight {
  int pid = 0;
  float position[3] = {}, direction[3] = {0, 1, 0}, up[3] = {0, 0, 1};
  float scale = 1;
};

// Bridge thread.
// The vehicle's three paints (jbeam paints, colours as linear light).
using Paints = std::array<assets::Paint, 3>;
void onNames(int id, const std::string &model, std::vector<std::string> names, const Paints &paints);
// Where vehicle files are read from (once, before vehicles arrive).
void setInstallDir(const std::string &dir);
void onPrimitives(int id, bool first, const std::vector<Primitive> &primitives);
// The switching primitives' current materials: (primitive index, material id).
void onMaterials(int id, const std::vector<std::pair<uint32_t, uint32_t>> &materials);
void onLightDefs(int id, std::vector<LightDef> lights);
// Every frame the vehicle has (or just had) lights on.
void onLitLights(int id, std::vector<LitLight> lights);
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
