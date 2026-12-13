#pragma once
#include <cstdint>
#include <string>
#include <vector>

// CPU-side triangle meshes shared by the terrain and shape readers.
namespace beampt::mesh {

struct Vertex {
  float position[3];
  float normal[3];
  float uv[2];
  uint32_t color = 0xFFFFFFFF; // RGBA8, R in the lowest byte
};

struct Surface {
  std::string material; // material name (mapTo / Material name)
  std::vector<Vertex> vertices;
  std::vector<uint32_t> indices; // triangle list
};

struct Bounds {
  float min[3] = {1e30f, 1e30f, 1e30f};
  float max[3] = {-1e30f, -1e30f, -1e30f};
  void add(const float p[3]) {
    for (int i = 0; i < 3; ++i) {
      min[i] = p[i] < min[i] ? p[i] : min[i];
      max[i] = p[i] > max[i] ? p[i] : max[i];
    }
  }
  bool valid() const { return min[0] <= max[0]; }
};

} // namespace beampt::mesh
