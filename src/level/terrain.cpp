#include "level/terrain.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace beampt::terrain {

bool parse(const std::vector<uint8_t> &bytes, HeightField &out, std::string *error) {
  auto fail = [&](const char *what) {
    if (error)
      *error = what;
    return false;
  };
  if (bytes.size() < 5)
    return fail("truncated header");
  out = HeightField{};
  out.version = bytes[0];
  if (out.version < 7 || out.version > 9)
    return fail("unknown .ter version");
  std::memcpy(&out.size, &bytes[1], 4);
  const uint64_t n = uint64_t(out.size) * out.size;
  if (out.size == 0 || out.size > 16384 || bytes.size() < 5 + n * 3)
    return fail("truncated height/layer maps");
  out.heights.resize(size_t(n));
  std::memcpy(out.heights.data(), &bytes[5], size_t(n * 2));
  out.layers.assign(bytes.begin() + 5 + std::ptrdiff_t(n * 2), bytes.begin() + 5 + std::ptrdiff_t(n * 3));
  // Version 9 may carry a layer texture map of the same size; it is only
  // present when the remainder cannot be the material name table alone.
  size_t pos = size_t(5 + n * 3);
  auto names = [&](size_t at, std::vector<std::string> &list) {
    if (at + 4 > bytes.size())
      return false;
    uint32_t count;
    std::memcpy(&count, &bytes[at], 4);
    at += 4;
    if (count > 256)
      return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (at >= bytes.size())
        return false;
      const uint8_t len = bytes[at++];
      if (at + len > bytes.size())
        return false;
      list.emplace_back(reinterpret_cast<const char *>(&bytes[at]), len);
      at += len;
    }
    return at == bytes.size();
  };
  if (!names(pos, out.materials)) {
    out.materials.clear();
    names(pos + size_t(n), out.materials);
  }
  return true;
}

std::vector<Chunk> build(const HeightField &f, const scene::Terrain &t, uint32_t quads, uint32_t step) {
  std::vector<Chunk> chunks;
  if (f.size < 2)
    return chunks;
  step = std::max<uint32_t>(step, 1);
  const float scale = t.maxHeight / 65535.0f;
  const uint32_t s = f.size;
  auto height = [&](int64_t x, int64_t y) {
    x = std::clamp<int64_t>(x, 0, s - 1);
    y = std::clamp<int64_t>(y, 0, s - 1);
    return float(f.heights[size_t(y * s + x)]) * scale;
  };
  // Cells per side (the last sample row is the far edge).
  const uint32_t cells = (s - 1) / step;
  const float sq = t.squareSize * float(step);
  for (uint32_t cy = 0; cy < cells; cy += quads) {
    for (uint32_t cx = 0; cx < cells; cx += quads) {
      const uint32_t w = std::min(quads, cells - cx), h = std::min(quads, cells - cy);
      Chunk chunk;
      auto &surf = chunk.surface;
      surf.vertices.reserve(size_t(w + 1) * (h + 1));
      uint32_t layerCount[256] = {};
      for (uint32_t j = 0; j <= h; ++j) {
        for (uint32_t i = 0; i <= w; ++i) {
          const int64_t sx = int64_t(cx + i) * step, sy = int64_t(cy + j) * step;
          mesh::Vertex v{};
          v.position[0] = t.position[0] + float(sx) * t.squareSize;
          v.position[1] = t.position[1] + float(sy) * t.squareSize;
          v.position[2] = t.position[2] + height(sx, sy);
          // Central differences.
          const float dx = (height(sx + step, sy) - height(sx - step, sy)) / (2 * sq);
          const float dy = (height(sx, sy + step) - height(sx, sy - step)) / (2 * sq);
          const float len = std::sqrt(dx * dx + dy * dy + 1);
          v.normal[0] = -dx / len;
          v.normal[1] = -dy / len;
          v.normal[2] = 1 / len;
          // World-space UVs; the material's diffuseSize scales them later.
          v.uv[0] = v.position[0];
          v.uv[1] = -v.position[1];
          const uint8_t layer = f.layers[size_t(std::min<int64_t>(sy, s - 1) * s + std::min<int64_t>(sx, s - 1))];
          ++layerCount[layer];
          surf.vertices.push_back(v);
        }
      }
      surf.indices.reserve(size_t(w) * h * 6);
      for (uint32_t j = 0; j < h; ++j) {
        for (uint32_t i = 0; i < w; ++i) {
          const uint32_t a = j * (w + 1) + i, b = a + 1, c = a + (w + 1), d = c + 1;
          // Counter-clockwise seen from +Z (above).
          surf.indices.insert(surf.indices.end(), {a, b, d, a, d, c});
        }
      }
      // 255 marks holes in Torque terrains: never dominant.
      chunk.dominantLayer = uint8_t(std::max_element(layerCount, layerCount + 255) - layerCount);
      if (chunk.dominantLayer < f.materials.size())
        surf.material = f.materials[chunk.dominantLayer];
      else if (chunk.dominantLayer < t.materials.size())
        surf.material = t.materials[chunk.dominantLayer];
      chunks.push_back(std::move(chunk));
    }
  }
  return chunks;
}

} // namespace beampt::terrain
