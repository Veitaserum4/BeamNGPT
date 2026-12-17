#pragma once
#include <cstdint>
#include <vector>

#include "level/materials.h"

// CPU helpers for textures BeamPT makes itself (terrain layers): mip chains,
// bilinear reads and a small block-compression encoder (BC1 / BC3), so that
// large baked textures stay compressed on the GPU.
namespace beampt::bake {

// An RGBA8 level (stored values).
struct Level {
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> data; // width * height * 4
};

// The level and its box-filtered mips down to 1 x 1. srgb: colour channels
// averaged as linear light (alpha always as stored).
std::vector<Level> mipChain(Level level, bool srgb);

// RGBA at (u, v) in texture coordinates (repeating), bilinear, 0..1 stored.
void sampleBilinear(const Level &level, float u, float v, float out[4]);

// The mip of `chain` whose texels are nearest `texelsPerUnit` (texels of
// level 0 per unit of the caller's coordinate, against `wanted` per unit).
const Level &levelFor(const std::vector<Level> &chain, float texelsPerUnit, float wanted);

// Encodes every level (largest first) into one image of `format` (BC1,
// BC1_SRGB, BC3 or BC3_SRGB; sRGB only changes the format tag: the values
// are encoded as stored). BC1 drops alpha.
materials::Image encode(const std::vector<Level> &levels, materials::Format format);

// The levels as one uncompressed image (RGBA8 or RGBA8_SRGB).
materials::Image pack(const std::vector<Level> &levels, materials::Format format);

} // namespace beampt::bake
