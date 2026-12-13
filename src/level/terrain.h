#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "level/mesh.h"
#include "level/scene.h"
#include "level/vfs.h"

// TerrainBlock heightmaps (Torque TerrainFile, versions 7..9) as world-space
// triangle chunks. CPU only.
namespace beampt::terrain {

struct HeightField {
  uint32_t version = 0;
  uint32_t size = 0;                // samples per side
  std::vector<uint16_t> heights;    // size * size, row-major, y rows
  std::vector<uint8_t> layers;      // size * size material indices
  std::vector<std::string> materials;
};

// Parses a .ter file. False (error set) on an unknown version or truncation.
bool parse(const std::vector<uint8_t> &bytes, HeightField &out, std::string *error = nullptr);

struct Chunk {
  mesh::Surface surface; // world space positions; material = the dominant layer's name
  uint8_t dominantLayer = 0;
};

// Splits the terrain into chunks of `quads` x `quads` cells. `step` > 1
// skips samples (LOD for very large terrains).
std::vector<Chunk> build(const HeightField &field, const scene::Terrain &placement, uint32_t quads = 64,
                         uint32_t step = 1);

} // namespace beampt::terrain
