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
  // A surface per layer (material = the layer's name), world-space
  // positions; uv = metres from the terrain's corner (u along +x, v along +y).
  std::vector<mesh::Surface> surfaces;
  // With blending: sheets over `surfaces`, a surface per layer in ascending
  // layer order, each the triangles near which its layer is (see
  // layerCoverage); the same vertices as the opaque surfaces.
  std::vector<mesh::Surface> overlays;
};

// Blending: a triangle's opaque surface is the lowest layer of the samples
// it spans; every higher layer within a sample of it covers it as a sheet
// whose coverage at a sample is layerCoverage (sampled bilinearly between
// samples, as BeamNG blends its layer map). 1 where the sample's layer is
// `layer`, or a higher layer next to it (the 3 x 3 samples around): a layer
// covers those below it up to where a layer above it takes over.
bool layerCoverage(const HeightField &field, uint32_t x, uint32_t y, uint8_t layer);

// Splits the terrain into chunks of `quads` x `quads` cells. `step` > 1
// skips samples (LOD for very large terrains).
//
// maxError > 0 (metres, with step 1 on a terrain of 2^k or 2^k + 1 samples a
// side, and quads a power of two): the surface is simplified (a right-
// triangulated irregular network): a triangle is kept whole when its
// height error at its split points (hypotenuse midpoints, its descendants'
// included) is at most maxError; samples inside it may lie a little further
// off (gridmap_v2 at 2 cm: 3 cm at worst). Splitting is symmetric across shared edges, so
// chunks meet without cracks; no triangle spans more than one chunk. Normals
// remain the full-resolution heightfield's.
// blend: layers as opaque surfaces and sheets (Chunk::overlays); otherwise a
// triangle takes the layer most of its corners and its centre have.
std::vector<Chunk> build(const HeightField &field, const scene::Terrain &placement, uint32_t quads = 64,
                         uint32_t step = 1, float maxError = 0, bool blend = false);

} // namespace beampt::terrain
