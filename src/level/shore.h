#pragma once
#include <functional>
#include <vector>

// The ground near a body of water, cut by depth: BeamNG's shore foam and wet
// darkening are functions of how deep the water over the terrain is, and its
// terrain triangles are large where the ground is flat. CPU only.
namespace beampt::shore {

// The water's surface height over (x, y); false where (x, y) is not under it.
using Surface = std::function<bool(float x, float y, float &z)>;

struct Vertex {
  float position[3];
  float normal[3];
  float depth; // surface - ground: > 0 under water
};

// The parts of triangle `tri` (world positions; normals: its corners', or
// null for up) whose depth lies between
// levels.front() and levels.back() (ascending), cut at every level between:
// a function of depth that is linear between neighbouring levels is exact
// when interpolated across the pieces. Their triangles are appended to `out`
// (3 vertices each), wound as `tri`. Depth is taken as linear across the
// triangle (exact for a flat surface). Corners not under the water leave the
// triangle out.
void slice(const float tri[3][3], const float (*normals)[3], const Surface &surface, const std::vector<float> &levels, std::vector<Vertex> &out);

// BeamNG's foam amount at a depth (waterP.hlsl): 1 - (depth / maxDepth)^2,
// faded out in the shallowest water; 0 outside 0..maxDepth.
float foamAmount(float depth, float maxDepth);

// The wet darkening at a depth (underwaterFog.h.hlsl, extended up the shore):
// darkening x saturate((depth + band) / (wetDepth + band)), faded out over
// the last quarter of maxDepth (where the sheet ends).
float wetAmount(float depth, float wetDepth, float darkening, float band, float maxDepth);

} // namespace beampt::shore
